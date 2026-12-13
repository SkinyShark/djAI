/*
 * djai_cast - the analog picture of the goggles in any browser (MIT).
 *
 * While live output is on (analog.cmd: live-start / live-stop) the daemon writes every
 * decoded picture as a JPEG into a FIFO. This program reads that FIFO and hands the
 * pictures to up to DC_MAX viewers over HTTP, through the cable (adb forward) or WiFi:
 *
 *   http://<goggles>:8080/            a page that shows the picture (phone, computer)
 *   http://<goggles>:8080/live.mjpg   the stream itself (VLC, OBS, ffplay)
 *   http://<goggles>:8080/frame.jpg   one picture
 *
 * Live output runs only while someone watches. A slow viewer skips pictures and always
 * gets the newest one; it never holds back the others or the daemon.
 *
 * usage: djai_cast [-p port] [-f max_fps] [-d dir] [-c address]
 *        dir holds analog.cmd and live.mjpg (default /data/local/tmp/odji); this program
 *        writes cast.pid there, and cast.state ("viewers=N fps=N") while it runs.
 *        -c: on the goggles' own hotspot, where every name points here. Phones check for
 *        internet when they join (captive.apple.com, connectivitycheck.gstatic.com, ...);
 *        those checks, and anything else not ours, are sent to http://<address>/, so the
 *        phone opens the picture page by itself.
 */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DC_MAX       4                 /* viewers at once */
#define DC_FRAME_CAP (768 * 1024)      /* one JPEG of the 640x360 picture is ~30..80 KB */
#define DC_IN_CAP    (2 * DC_FRAME_CAP)
#define DC_REQ_CAP   2048
#define DC_BOUNDARY  "djaiframe"
#define DC_IDLE_MS   3000              /* nobody watching this long: live output off */
#define DC_SHOT_MS   3000              /* /frame.jpg waits this long for a picture */

enum { C_FREE, C_REQUEST, C_STREAM, C_SHOT, C_DONE };

typedef struct {
    int fd;
    int state;
    char req[DC_REQ_CAP];
    size_t req_n;
    unsigned char *out;                /* what is being sent: a header, or a part with a picture */
    size_t out_n, out_at;
    unsigned seq;                      /* the last picture this viewer got */
    long last_ms;                      /* when it got it */
    long since_ms;                     /* when it connected */
} dc_client_t;

static const char *g_dir = "/data/local/tmp/odji";
static int g_port = 8080;
static int g_fps = 30;
static const char *g_captive;          /* -c: our address on the own hotspot */
static volatile sig_atomic_t g_stop;

static unsigned char g_in[DC_IN_CAP];  /* bytes from the FIFO, not yet a whole picture */
static size_t g_in_n, g_scan;
static unsigned char g_frame[DC_FRAME_CAP];
static size_t g_frame_n;
static unsigned g_seq;                 /* counts the pictures read */
static dc_client_t g_c[DC_MAX];

static const char PAGE[] =
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>djAI live</title><style>"
    "html,body{margin:0;height:100%;background:#000;color:#b5e33c;font:14px system-ui,sans-serif}"
    "img{width:100%;height:100%;object-fit:contain;display:block}"
    "p{position:fixed;left:14px;bottom:10px;margin:0;opacity:.75}"
    "</style></head><body>"
    "<img src=\"/live.mjpg\" alt=\"\" onerror=\"var i=this;setTimeout(function(){"
    "i.src='/live.mjpg?'+Date.now()},2000)\">"
    "<p>djAI &middot; analog picture from the goggles</p></body></html>";

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void path(char *out, size_t n, const char *name)
{
    snprintf(out, n, "%s/%s", g_dir, name);
}

/* analog.cmd is read as a log that grows: append, never overwrite. */
static void tell_daemon(const char *line)
{
    char p[256];
    path(p, sizeof p, "analog.cmd");
    int fd = open(p, O_WRONLY | O_APPEND | O_CREAT, 0666);
    if (fd < 0) { fprintf(stderr, "cast: cannot write %s: %s\n", p, strerror(errno)); return; }
    char l[64];
    int n = snprintf(l, sizeof l, "%s\n", line);
    if (write(fd, l, (size_t)n) != n) fprintf(stderr, "cast: short write to %s\n", p);
    close(fd);
    fprintf(stderr, "cast: %s\n", line);
}

static void write_small(const char *name, const char *text)
{
    char p[256], tmp[264];
    path(p, sizeof p, name);
    snprintf(tmp, sizeof tmp, "%s.new", p);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    size_t n = strlen(text);
    int ok = write(fd, text, n) == (ssize_t)n;
    close(fd);
    if (ok) rename(tmp, p); else unlink(tmp);
}

/* ------------------------------------------------------------- the FIFO ---- */

/* Opened for reading and writing: the daemon's non-blocking open finds a reader at once,
 * and the FIFO never reads as ended between two pictures. */
static int fifo_open(void)
{
    char p[256];
    path(p, sizeof p, "live.mjpg");
    struct stat st;
    if (stat(p, &st) != 0) mkfifo(p, 0666);
    else if (!S_ISFIFO(st.st_mode)) { fprintf(stderr, "cast: %s is not a FIFO\n", p); return -1; }
    int fd = open(p, O_RDWR | O_NONBLOCK);
    if (fd < 0) fprintf(stderr, "cast: cannot open %s: %s\n", p, strerror(errno));
    g_in_n = g_scan = 0;
    return fd;
}

/* Cut whole pictures (FF D8 ... FF D9) out of what came in; keep the newest. */
static void fifo_take(void)
{
    for (;;) {
        size_t s = 0;                          /* drop anything before a picture start */
        while (s + 1 < g_in_n && !(g_in[s] == 0xFF && g_in[s + 1] == 0xD8)) s++;
        if (s > 0) {
            memmove(g_in, g_in + s, g_in_n - s);
            g_in_n -= s;
            g_scan = 0;
        }
        if (g_in_n < 4) return;
        size_t e = g_scan > 2 ? g_scan : 2;    /* inside the picture, FF is stuffed: FF D9 only ends it */
        while (e + 1 < g_in_n && !(g_in[e] == 0xFF && g_in[e + 1] == 0xD9)) e++;
        if (e + 1 >= g_in_n) {
            g_scan = e;
            if (g_in_n == DC_IN_CAP) g_in_n = g_scan = 0;   /* no end in sight: start over */
            return;
        }
        size_t n = e + 2;
        if (n <= DC_FRAME_CAP) {
            memcpy(g_frame, g_in, n);
            g_frame_n = n;
            g_seq++;
        }
        memmove(g_in, g_in + n, g_in_n - n);
        g_in_n -= n;
        g_scan = 0;
    }
}

/* ------------------------------------------------------------- viewers ---- */

static void drop(dc_client_t *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->state = C_FREE;
    c->out_n = c->out_at = 0;
}

static void queue(dc_client_t *c, const void *head, size_t hn, const void *body, size_t bn,
                  const void *tail, size_t tn)
{
    memcpy(c->out, head, hn);
    if (bn) memcpy(c->out + hn, body, bn);
    if (tn) memcpy(c->out + hn + bn, tail, tn);
    c->out_n = hn + bn + tn;
    c->out_at = 0;
}

static void answer(dc_client_t *c, const char *status, const char *type, const void *body, size_t n)
{
    char h[256];
    int hn = snprintf(h, sizeof h,
                      "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                      "Cache-Control: no-cache\r\nConnection: close\r\n\r\n", status, type, n);
    queue(c, h, (size_t)hn, body, n, "", 0);
    c->state = C_DONE;
}

/* The Host the browser asked for, without a port; "" if none. */
static void host_of(const char *req, char *out, size_t n)
{
    out[0] = 0;
    for (const char *p = req; (p = strchr(p, '\n')) != NULL; p++) {
        if (strncasecmp(p + 1, "Host:", 5)) continue;
        const char *v = p + 6;
        while (*v == ' ' || *v == '\t') v++;
        size_t m = strcspn(v, ":\r\n");
        if (m >= n) m = n - 1;
        memcpy(out, v, m);
        out[m] = 0;
        return;
    }
}

/* Own hotspot: a phone checking for internet, or any other name, goes to our page. */
static int send_home(dc_client_t *c, const char *url)
{
    if (!g_captive) return 0;
    char host[128];
    host_of(c->req, host, sizeof host);
    int ours = !strcmp(url, "/") || !strcmp(url, "/index.html") || !strcmp(url, "/live.mjpg") ||
               !strcmp(url, "/live") || !strcmp(url, "/frame.jpg");
    if (ours && (!host[0] || !strcmp(host, g_captive))) return 0;
    char h[256];
    int hn = g_port == 80
        ? snprintf(h, sizeof h, "HTTP/1.0 302 Found\r\nLocation: http://%s/\r\nCache-Control: no-cache\r\n"
                   "Content-Length: 0\r\nConnection: close\r\n\r\n", g_captive)
        : snprintf(h, sizeof h, "HTTP/1.0 302 Found\r\nLocation: http://%s:%d/\r\nCache-Control: no-cache\r\n"
                   "Content-Length: 0\r\nConnection: close\r\n\r\n", g_captive, g_port);
    queue(c, h, (size_t)hn, "", 0, "", 0);
    c->state = C_DONE;
    return 1;
}

static void request(dc_client_t *c)
{
    c->req[c->req_n] = 0;
    char method[8] = "", url[256] = "";
    if (sscanf(c->req, "%7s %255s", method, url) != 2 || strcmp(method, "GET")) {
        answer(c, "405 Method Not Allowed", "text/plain", "GET only\n", 9);
        return;
    }
    char *q = strchr(url, '?');
    if (q) *q = 0;
    if (send_home(c, url)) return;
    if (!strcmp(url, "/") || !strcmp(url, "/index.html")) {
        answer(c, "200 OK", "text/html; charset=utf-8", PAGE, sizeof PAGE - 1);
    } else if (!strcmp(url, "/live.mjpg") || !strcmp(url, "/live")) {
        static const char h[] =
            "HTTP/1.0 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=" DC_BOUNDARY "\r\n"
            "Cache-Control: no-cache\r\nConnection: close\r\n\r\n";
        queue(c, h, sizeof h - 1, "", 0, "", 0);
        c->state = C_STREAM;
        c->seq = g_seq;                        /* from the next picture on */
        c->last_ms = 0;
    } else if (!strcmp(url, "/frame.jpg")) {
        c->state = C_SHOT;
        c->seq = g_seq;
    } else {
        answer(c, "404 Not Found", "text/plain", "not here\n", 9);
    }
}

/* A viewer with nothing left to send gets the newest picture, at most g_fps a second. */
static void feed(dc_client_t *c, long now)
{
    if (c->out_n || g_seq == c->seq || !g_frame_n) return;
    if (c->state == C_STREAM) {
        if (c->last_ms && now - c->last_ms < 1000 / (g_fps > 0 ? g_fps : 1)) return;
        char h[160];
        int hn = snprintf(h, sizeof h, "--" DC_BOUNDARY "\r\nContent-Type: image/jpeg\r\n"
                          "Content-Length: %zu\r\n\r\n", g_frame_n);
        queue(c, h, (size_t)hn, g_frame, g_frame_n, "\r\n", 2);
        c->seq = g_seq;
        c->last_ms = now;
    } else if (c->state == C_SHOT) {
        answer(c, "200 OK", "image/jpeg", g_frame, g_frame_n);
    }
}

static void on_stop(int sig) { (void)sig; g_stop = 1; }

static int listen_on(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 8) < 0) { close(fd); return -1; }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

int main(int argc, char **argv)
{
    int o;
    while ((o = getopt(argc, argv, "p:f:d:c:")) != -1) {
        if (o == 'p') g_port = atoi(optarg);
        else if (o == 'f') g_fps = atoi(optarg);
        else if (o == 'd') g_dir = optarg;
        else if (o == 'c') g_captive = optarg;
        else { fprintf(stderr, "usage: djai_cast [-p port] [-f max_fps] [-d dir] [-c address]\n"); return 2; }
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);

    int lfd = listen_on(g_port);
    if (lfd < 0) { fprintf(stderr, "cast: cannot listen on TCP %d: %s\n", g_port, strerror(errno)); return 1; }
    for (int i = 0; i < DC_MAX; i++) {
        g_c[i].fd = -1;
        g_c[i].out = malloc(256 + DC_FRAME_CAP + 2);
        if (!g_c[i].out) return 1;
    }
    char pidtext[32];
    snprintf(pidtext, sizeof pidtext, "%d\n", (int)getpid());
    write_small("cast.pid", pidtext);
    fprintf(stderr, "cast: listening on TCP %d, at most %d pictures a second\n", g_port, g_fps);

    int ffd = -1, live = 0;
    long idle_since = now_ms(), count_at = now_ms();
    unsigned count_seq = g_seq;
    int shown_viewers = -1, shown_fps = -1, fps_in = 0;

    while (!g_stop) {
        long now = now_ms();
        int watching = 0;
        for (int i = 0; i < DC_MAX; i++) {
            dc_client_t *c = &g_c[i];
            if (c->state == C_SHOT && now - c->since_ms > DC_SHOT_MS)
                answer(c, "503 Service Unavailable", "text/plain", "no picture: is analog on?\n", 26);
            if (c->state == C_STREAM || c->state == C_SHOT) watching++;
        }

        /* live output on while someone watches, off a little after the last one left */
        if (watching) {
            idle_since = now;
            if (ffd < 0) ffd = fifo_open();
            if (ffd >= 0 && !live) { tell_daemon("live-start"); live = 1; }
        } else if (live && now - idle_since >= DC_IDLE_MS) {
            tell_daemon("live-stop");
            live = 0;
            if (ffd >= 0) close(ffd);
            ffd = -1;
            g_frame_n = 0;
        }

        struct pollfd p[2 + DC_MAX];
        int n = 0, at_fifo = -1, at_c[DC_MAX];
        p[n].fd = lfd; p[n].events = POLLIN; n++;
        if (ffd >= 0) { at_fifo = n; p[n].fd = ffd; p[n].events = POLLIN; n++; }
        for (int i = 0; i < DC_MAX; i++) {
            at_c[i] = -1;
            dc_client_t *c = &g_c[i];
            if (c->state == C_FREE) continue;
            at_c[i] = n;
            p[n].fd = c->fd;
            p[n].events = (short)((c->state == C_REQUEST ? POLLIN : 0) | (c->out_n ? POLLOUT : 0));
            n++;
        }
        if (poll(p, (nfds_t)n, 50) < 0 && errno != EINTR) break;
        now = now_ms();

        if (p[0].revents & POLLIN) {
            int fd;
            while ((fd = accept(lfd, NULL, NULL)) >= 0) {
                int i = 0;
                while (i < DC_MAX && g_c[i].state != C_FREE) i++;
                if (i == DC_MAX) {
                    static const char busy[] = "HTTP/1.0 503 Service Unavailable\r\nConnection: close\r\n\r\n"
                                               "too many viewers\n";
                    if (write(fd, busy, sizeof busy - 1) < 0) { /* nothing to do */ }
                    close(fd);
                    continue;
                }
                fcntl(fd, F_SETFL, O_NONBLOCK);
                int one = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                dc_client_t *c = &g_c[i];
                c->fd = fd;
                c->state = C_REQUEST;
                c->req_n = 0;
                c->out_n = c->out_at = 0;
                c->since_ms = now;
            }
        }

        if (at_fifo >= 0 && (p[at_fifo].revents & POLLIN)) {
            for (;;) {
                ssize_t r = read(ffd, g_in + g_in_n, DC_IN_CAP - g_in_n);
                if (r <= 0) break;
                g_in_n += (size_t)r;
                fifo_take();
            }
        }

        for (int i = 0; i < DC_MAX; i++) {
            dc_client_t *c = &g_c[i];
            if (at_c[i] < 0 || c->state == C_FREE) continue;
            short ev = p[at_c[i]].revents;
            if (ev & (POLLERR | POLLNVAL)) { drop(c); continue; }
            if (c->state == C_REQUEST && (ev & (POLLIN | POLLHUP))) {
                ssize_t r = read(c->fd, c->req + c->req_n, DC_REQ_CAP - 1 - c->req_n);
                if (r <= 0) { drop(c); continue; }
                c->req_n += (size_t)r;
                c->req[c->req_n] = 0;
                if (strstr(c->req, "\r\n\r\n") || strstr(c->req, "\n\n")) request(c);
                else if (c->req_n >= DC_REQ_CAP - 1) { drop(c); continue; }
            }
            if (c->out_n && (ev & POLLOUT)) {
                ssize_t w = write(c->fd, c->out + c->out_at, c->out_n - c->out_at);
                if (w < 0 && errno != EAGAIN) { drop(c); continue; }
                if (w > 0) c->out_at += (size_t)w;
                if (c->out_at == c->out_n) {
                    c->out_n = c->out_at = 0;
                    if (c->state == C_DONE) { drop(c); continue; }
                }
            } else if (c->state != C_REQUEST && (ev & POLLHUP)) {
                drop(c);
                continue;
            }
        }
        for (int i = 0; i < DC_MAX; i++)
            if (g_c[i].state == C_STREAM || g_c[i].state == C_SHOT) feed(&g_c[i], now);

        if (now - count_at >= 2000) {             /* for the menu: who watches, how smooth */
            fps_in = (int)((g_seq - count_seq) * 1000 / (unsigned)(now - count_at));
            count_seq = g_seq;
            count_at = now;
        }
        int viewers = 0;
        for (int i = 0; i < DC_MAX; i++) viewers += g_c[i].state == C_STREAM;
        if (viewers != shown_viewers || fps_in != shown_fps) {
            char t[64];
            snprintf(t, sizeof t, "viewers=%d\nfps=%d\n", viewers, fps_in);
            write_small("cast.state", t);
            if (viewers != shown_viewers) fprintf(stderr, "cast: %d watching\n", viewers);
            shown_viewers = viewers;
            shown_fps = fps_in;
        }
    }

    if (live) tell_daemon("live-stop");
    char p[256];
    path(p, sizeof p, "cast.pid");   unlink(p);
    path(p, sizeof p, "cast.state"); unlink(p);
    fprintf(stderr, "cast: stopped\n");
    return 0;
}
