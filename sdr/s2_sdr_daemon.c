/*
 * s2_sdr_daemon.c — Freestanding aarch64 Sparrow2 Internal SDR Engine for DJI Goggles N3.
 *
 * Runs natively on N3 E3T Linux (ARM64 Cortex-A53, zero libc/libusb dependencies).
 * Bridges Sparrow2 USB 3.0 SuperSpeed (2ca3:1020 iface 10 / usb0bulk10, ep 0x0b/0x8b)
 * to the ODJI UI ecosystem:
 *   - /data/local/tmp/odji/menu.cmd       (native "ODJI" sidebar entry via mod_menu_inject)
 *   - /data/local/tmp/odji/analog.cmd     (mode/channel/scan/antenna/gain/capture from analog-menu)
 *   - /data/local/tmp/odji/analog.status  (atomic status: signal_db, scan_mask[88b], temp_c, frames, die)
 *   - /data/local/tmp/odji/scan-results.txt (per-channel live RF RSSI/peak table)
 *   - /data/local/tmp/odji/sdr-canvas.bin (640x360 ARGB live RF spectrum + waterfall + scanner + FM scope)
 *
 * Strictly receive-only on own hardware. Instant <100 ms DIGITAL <-> ANALOG switching
 * without rebooting Sparrow2 (toggles L1C BW 20/10 MHz + scan slots).
 *
 * Build:
 *   clang --target=aarch64-linux-gnu -mcpu=cortex-a53 -O2 -Wall -Wextra \
 *     -fno-stack-protector -nostdlib -nostdinc -fno-builtin -static \
 *     -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096 \
 *     -o s2_sdr_daemon s2_sdr_daemon.c
 */

typedef unsigned char      u8;
typedef signed char        s8;
typedef unsigned short     u16;
typedef short              s16;
typedef unsigned int       u32;
typedef int                s32;
typedef unsigned long long u64;
typedef long long          s64;
typedef unsigned long      size_t;
#define NULL ((void *)0)

#include "fm_cvbs_demod.h"
#include "x4comb.h"
#include "dvr_mjpeg.h"
#include "dvr_mjdec.h"
#include "dvr_thumb.h"

/* ---- Linux aarch64 syscall numbers ---- */
#define SYS_mkdirat       34
#define SYS_statfs        43
#define SYS_unlinkat      35
#define SYS_renameat      38
#define SYS_ftruncate     46
#define SYS_openat        56
#define SYS_close         57
#define SYS_getdents64    61
#define SYS_lseek         62
#define SYS_read          63
#define SYS_write         64
#define SYS_ppoll         73
#define SYS_ioctl         29
#define SYS_futex         98
#define SYS_sched_setscheduler 119
#define SYS_setpriority   140
#define SYS_sched_setaffinity 122
#define SYS_gettid        178
#define SYS_nanosleep     101
#define SYS_clock_gettime 113
#define FUTEX_WAIT         0u
#define FUTEX_WAKE         1u
#define FUTEX_WAIT_PRIVATE 128u
#define FUTEX_WAKE_PRIVATE 129u
#define SYS_exit_group    94
#define SYS_munmap        215
#define SYS_clone         220
#define SYS_execve        221
#define SYS_mmap          222
#define CLONE_THREAD_FLAGS (0x00000100u | 0x00000200u | 0x00000400u | 0x00000800u | 0x00010000u)
#define SYS_wait4         260
#define SIGCHLD           17

#define PROT_READ         1
#define PROT_WRITE        2
#define MAP_SHARED        1

#define AT_FDCWD          (-100)
#define O_RDONLY          0
#define O_WRONLY          1
#define O_RDWR            2
#define O_CREAT           0100
#define O_EXCL            0200
#define O_TRUNC           01000
#define O_DIRECTORY       040000
#define SEEK_SET          0
#define SEEK_END          2
#define CLOCK_MONOTONIC   1

/* usbfs ioctls (verified ARM64 LP64 sizes: usbdevfs_urb = 56 B = 0x38) */
#define USBDEVFS_BULK             0xc0185502UL
#define USBDEVFS_SUBMITURB        0x8038550aUL
#define USBDEVFS_DISCARDURB       0x0000550bUL
#define USBDEVFS_REAPURB          0x4008550cUL
#define USBDEVFS_REAPURBNDELAY    0x4008550dUL
#define USBDEVFS_CLAIMINTERFACE   0x8004550fUL
#define USBDEVFS_RELEASEINTERFACE 0x80045510UL
#define USBDEVFS_URB_TYPE_BULK    3u

struct usbdevfs_bulktransfer {
    u32 ep;
    u32 len;
    u32 timeout;
    u32 _pad;
    void *data;
};

struct usbdevfs_urb {
    u8   type;
    u8   endpoint;
    s32  status;
    u32  flags;
    void *buffer;
    s32  buffer_length;
    s32  actual_length;
    s32  start_frame;
    u32  number_of_packets;
    s32  error_count;
    u32  signr;
    void *usercontext;
};
_Static_assert(sizeof(struct usbdevfs_urb) == 56, "usbdevfs_urb size mismatch");

struct timespec {
    s64 tv_sec;
    s64 tv_nsec;
};

struct pollfd {
    s32 fd;
    s16 events;
    s16 revents;
};
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010

struct linux_dirent64 {
    u64 d_ino;
    s64 d_off;
    u16 d_reclen;
    u8  d_type;
    char d_name[];
};

/* ---- ODJI Sparrow2 USB 3.0 protocol ---- */
#define VID_DJI          0x2ca3u
#define PID_SPARROW2     0x1020u
#define IFACE_BULK10     10u
#define EP_OUT           0x0bu
#define EP_IN            0x8bu

#define ODJI_MAGIC       0x494a444fu
#define CMD_PING         1u
#define CMD_R32          2u
#define CMD_W32          3u
#define CMD_READ_MEM     4u
#define CMD_IQ_CAPTURE   5u
#define CMD_BENCH_TX     6u
#define CMD_IQ_ARM_ONLY  7u
#define CMD_W32_BATCH    8u
#define CMD_TUNE_5G      9u
#define CMD_SET_BW       10u
#define CMD_SCAN_CH      11u
#define CMD_IQ_STREAM_I8     12u
#define CMD_IQ_STREAM_RAW    13u
#define CMD_RESTORE_DIGITAL  14u
#define CMD_IQ_FIELD_FM      15u
#define CMD_SET_RX_GAIN      16u

struct __attribute__((packed)) odji_req {
    u32 magic, cmd, a0, a1, a2, a3;
};
struct __attribute__((packed)) odji_rsp {
    u32 magic, cmd, status, len;
};

/* ---- IPC file paths (100% compatible with analog-menu v0.3.0 & menu-inject) ---- */
#define ODJI_DIR         "/data/local/tmp/odji"
#define PATH_ANALOG_ON   ODJI_DIR "/analog-on"
#define PATH_ANALOG_CMD  ODJI_DIR "/analog.cmd"
#define PATH_ANALOG_ST   ODJI_DIR "/analog.status"
#define PATH_ANALOG_TMP  ODJI_DIR "/analog.status.tmp"
#define PATH_MENU_CMD    ODJI_DIR "/menu.cmd"
#define PATH_PLAYING     ODJI_DIR "/playing"   /* a clip is playing: sdr-view BACK returns to the gallery */
#define PATH_SCAN_TXT    ODJI_DIR "/scan-results.txt"
#define PATH_DJAI_UI     "/tmp/djai-ui"          /* the djAI menu draws the busy screens itself */
#define PATH_SCAN_NOW    "/tmp/djai-scan.txt"    /* a scan runs: done total band ch best_b best_c best_db */
#define PATH_SCAN_STOP   "/tmp/djai-scan-stop"   /* the menu calls the scan off: "keep" or "digital" */
#define PATH_ANALOG_CONF ODJI_DIR "/analog.conf"
#define PATH_RF_SWITCH   ODJI_DIR "/s2_rf_switch.sh"
#define PATH_RF_SWITCH_V "/vendor/odji/s2_rf_switch.sh"
#define PATH_CANVAS_BIN  "/tmp/odji-sdr-canvas.bin"
#define PATH_CANVAS_TMP  "/tmp/odji-sdr-canvas.bin.tmp"
#define PATH_SHM_BIN     "/tmp/odji-sdr-shm.bin"

/* Shared live canvas header (legacy fallback + analog_menu sentinel) */
#define SDR_CANVAS_MAGIC 0x5244534fu /* "OSDR" */
#define SDR_SHM_MAGIC    0x53484d32u /* "2MHS" */
#define CANVAS_W         640u
#define CANVAS_H         360u

struct sdr_canvas_hdr {
    u32 magic;
    u32 w;
    u32 h;
    u32 seq;
    u32 mode;        /* 0=digital, 1=analog, 2=scanning */
    u32 freq_mhz;
    s32 signal_db;
    u32 ant_sel;     /* 0=AUTO, 1=ANT2, 2=ANT3, 3=RX0, 4=RX1 */
    u32 hsync_score; /* 0..100 analog video sync confidence */
    u32 reserved[7];
};

/* Zero-copy lock-free mmap shared memory (64 B header + 2x 640x360 ARGB).
 * dirty_y0..dirty_y1 enable rolling half-field beam-racing pushes (~10 ms PAL / ~8.3 ms NTSC)
 * while remaining 100% 64-byte ABI-compatible (dirty_y1 == 0 -> full [0..360]). */
struct sdr_shm_buf {
    u32 magic;
    u32 w;
    u32 h;
    volatile u32 seq;
    volatile u32 active_idx;
    u32 mode;        /* 0=digital, 1=analog, 2=scanning */
    u32 freq_mhz;
    s32 signal_db;
    u32 ant_sel;
    u32 hsync_score;
    u64 frame_ts_us; /* CLOCK_MONOTONIC timestamp when slice/frame finished demod */
    u32 dirty_y0;    /* dirty canvas start row [0..360) */
    u32 dirty_y1;    /* dirty canvas end row (0..360]; 0 -> full [0..360] */
    u32 flags;       /* bit0 = 4:3 pillarboxed, bit1 = rolling half-field active */
    u32 reserved3;
    u32 pixels[2][CANVAS_W * CANVAS_H];
};
_Static_assert(__builtin_offsetof(struct sdr_shm_buf, pixels) == 64, "sdr_shm_buf hdr != 64");

/* ---- Syscall wrappers ---- */
static inline s64 sc6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    register u64 x8 __asm__("x8") = nr;
    register u64 x0 __asm__("x0") = a0;
    register u64 x1 __asm__("x1") = a1;
    register u64 x2 __asm__("x2") = a2;
    register u64 x3 __asm__("x3") = a3;
    register u64 x4 __asm__("x4") = a4;
    register u64 x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return (s64)x0;
}

static s64 sys_open(const char *p, int f, int m) { return sc6(SYS_openat, (u64)AT_FDCWD, (u64)p, (u64)f, (u64)m, 0, 0); }
static s64 sys_close(int fd) { return sc6(SYS_close, (u64)fd, 0, 0, 0, 0, 0); }
static s64 sys_lseek(int fd, s64 off, int whence) { return sc6(SYS_lseek, (u64)fd, (u64)off, (u64)whence, 0, 0, 0); }
static s64 sys_read(int fd, void *b, size_t n) { return sc6(SYS_read, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_write(int fd, const void *b, size_t n) { return sc6(SYS_write, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_ioctl(int fd, u64 req, void *a) { return sc6(SYS_ioctl, (u64)fd, req, (u64)a, 0, 0, 0); }
static s64 sys_getdents64(int fd, void *b, size_t n) { return sc6(SYS_getdents64, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_rename(const char *o, const char *n) { return sc6(SYS_renameat, (u64)AT_FDCWD, (u64)o, (u64)AT_FDCWD, (u64)n, 0, 0); }
static s64 sys_unlink(const char *p) { return sc6(SYS_unlinkat, (u64)AT_FDCWD, (u64)p, 0, 0, 0, 0); }
static s64 sys_mkdir(const char *p, int m) { return sc6(SYS_mkdirat, (u64)AT_FDCWD, (u64)p, (u64)m, 0, 0, 0); }
static s64 sys_ftruncate(int fd, u64 len) { return sc6(SYS_ftruncate, (u64)fd, len, 0, 0, 0, 0); }
static void *sys_mmap(void *addr, size_t len, int prot, int flags, int fd, u64 off)
{
    s64 r = sc6(SYS_mmap, (u64)addr, (u64)len, (u64)prot, (u64)flags, (u64)fd, off);
    return (r < 0 && r > -4096) ? (void *)-1 : (void *)r;
}
static s64 sys_munmap(void *addr, size_t len) { return sc6(SYS_munmap, (u64)addr, (u64)len, 0, 0, 0, 0); }

static void sleep_ms(u32 ms)
{
    struct timespec ts;
    ts.tv_sec  = (s64)(ms / 1000u);
    ts.tv_nsec = (s64)((ms % 1000u) * 1000000u);
    sc6(SYS_nanosleep, (u64)&ts, 0, 0, 0, 0, 0);
}

static u64 now_us(void)
{
    struct timespec ts = {0, 0};
    sc6(SYS_clock_gettime, CLOCK_MONOTONIC, (u64)&ts, 0, 0, 0, 0);
    return (u64)ts.tv_sec * 1000000ULL + (u64)ts.tv_nsec / 1000ULL;
}

static void sleep_us(u64 us)
{
    struct timespec ts;
    ts.tv_sec  = (s64)(us / 1000000ULL);
    ts.tv_nsec = (s64)((us % 1000000ULL) * 1000ULL);
    sc6(SYS_nanosleep, (u64)&ts, 0, 0, 0, 0, 0);
}

/* ---- Minimal freestanding string/format helpers ---- */
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == 0 && *b == 0; }
static int starts_with(const char *s, const char *p) { while (*p) { if (*s++ != *p++) return 0; } return 1; }
static int has_char(const char *s, char c) { while (*s) { if (*s++ == c) return 1; } return 0; }
static void scpy(char *d, const char *s) { while ((*d++ = *s++) != 0); }
static void scat(char *d, const char *s) { while (*d) d++; scpy(d, s); }
static void mset(void *d, u8 v, size_t n) { u8 *p = (u8 *)d; while (n--) *p++ = v; }

static void out_str(const char *s) { sys_write(1, s, slen(s)); }
static void err_str(const char *s) { sys_write(2, s, slen(s)); }

static char *buf_str(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }
static char *buf_u64(char *p, u64 v)
{
    char t[24]; int i = 0;
    if (v == 0) { *p++ = '0'; *p = 0; return p; }
    while (v) { t[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (i--) *p++ = t[i];
    *p = 0;
    return p;
}
static char *buf_s64(char *p, s64 v) { if (v < 0) { *p++ = '-'; v = -v; } return buf_u64(p, (u64)v); }
static char *buf_hex16(char *p, u32 v)
{
    static const char H[] = "0123456789abcdef";
    for (int i = 3; i >= 0; i--) *p++ = H[(v >> (i * 4)) & 0xf];
    *p = 0;
    return p;
}

static u32 parse_hex(const char *s)
{
    u32 v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        char c = *s++; u32 d;
        if (c >= '0' && c <= '9') d = (u32)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (u32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (u32)(c - 'A' + 10);
        else break;
        v = (v << 4) | d;
    }
    return v;
}

static s32 parse_dec(const char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return (s32)parse_hex(s);
    s32 v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

static u32 isqrt32(u32 x)
{
    u32 r = 0u, bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

/* Approximate 20*log10(x) in dB for x >= 1 using 6.02 dB/bit + linear mantissa interpolation */
static s32 approx_20log10(u32 x)
{
    if (x <= 1u) return 0;
    u32 bit = 0;
    u32 t = x;
    while (t > 1u) { t >>= 1; bit++; }
    /* frac in [0, 1024): (x - (1<<bit)) / (1<<bit) */
    u32 base = 1u << bit;
    u32 frac = (bit >= 10u) ? ((x - base) >> (bit - 10u)) : ((x - base) << (10u - bit));
    /* 20*log10(2) = 6.0206 dB; scaled x10 -> 60.2 */
    u32 db_x10 = bit * 60u + (frac * 60u) / 1024u;
    return (s32)(db_x10 / 10u);
}

/* ---- Standard 11x8 FPV Band Table (exact match with mods/mods/analog-menu/analog_menu.c) ---- */
static const char *const BAND_NAMES[11] = {
    "A", "B", "E", "F", "R", "L", "D", "U", "O", "H", "X"
};

static const u16 BAND_FREQ[11][8] = {
    {5865,5845,5825,5805,5785,5765,5745,5725}, /* 0: A (Boscam A) */
    {5733,5752,5771,5790,5809,5828,5847,5866}, /* 1: B (Boscam B) */
    {5705,5685,5665,5645,5885,5905,5925,5945}, /* 2: E (Boscam E) */
    {5740,5760,5780,5800,5820,5840,5860,5880}, /* 3: F (Fatshark) */
    {5658,5695,5732,5769,5806,5843,5880,5917}, /* 4: R (Raceband) */
    {5333,5373,5413,5453,5493,5533,5573,5613}, /* 5: L (Lowband)  */
    {5362,5399,5436,5473,5510,5547,5584,5621}, /* 6: D */
    {5325,5348,5371,5394,5417,5440,5463,5486}, /* 7: U */
    {5474,5492,5510,5528,5546,5564,5582,5600}, /* 8: O */
    {5653,5703,5753,5803,5853,5903,5953,6003}, /* 9: H */
    {4990,5020,5050,5080,5110,5140,5170,5200}  /* 10: X */
};

/* Map frequency MHz -> Sparrow2 NF channel (returns 0 if outside calibrated N3 5 GHz ranges) */
static u32 mhz_to_nf(u32 mhz)
{
    if (mhz >= 5130u && mhz <= 5249u) return 2064u + (mhz - 5130u); /* Band 1: 0x0810..0x0887 */
    if (mhz >= 5470u && mhz <= 5969u) return 2284u + (mhz - 5470u); /* Expanded Band 4: 0x08ec..0x0adf */
    return 0u;
}

/* ---- USB 3.0 usbfs transport to 2ca3:1020 iface 10 ---- */
static int read_sys_str(const char *path, char *buf, size_t max)
{
    s64 fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    s64 n = sys_read((int)fd, buf, max - 1);
    sys_close((int)fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    return 0;
}

static void fmt_3dec(char *dst, u32 v)
{
    dst[0] = (char)('0' + (v / 100u) % 10u);
    dst[1] = (char)('0' + (v / 10u) % 10u);
    dst[2] = (char)('0' + v % 10u);
    dst[3] = 0;
}

static int open_sparrow2_bulk10(void)
{
    s64 dfd = sys_open("/sys/bus/usb/devices", O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 0) return -1;
    static u8 dbuf[8192];
    char devpath[64]; devpath[0] = 0;
    for (;;) {
        s64 n = sys_getdents64((int)dfd, dbuf, sizeof(dbuf));
        if (n <= 0) break;
        s64 pos = 0;
        while (pos < n) {
            struct linux_dirent64 *de = (struct linux_dirent64 *)(dbuf + pos);
            pos += de->d_reclen;
            const char *name = de->d_name;
            if (name[0] == '.' || has_char(name, ':')) continue;
            char p[160], tmp[32];
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idVendor");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0 || parse_hex(tmp) != VID_DJI) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idProduct");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0 || parse_hex(tmp) != PID_SPARROW2) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/busnum");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0) continue;
            u32 bus = (u32)parse_dec(tmp);
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/devnum");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0) continue;
            u32 dev = (u32)parse_dec(tmp);
            char b3[4], d3[4]; fmt_3dec(b3, bus); fmt_3dec(d3, dev);
            scpy(devpath, "/dev/bus/usb/"); scat(devpath, b3); scat(devpath, "/"); scat(devpath, d3);
            break;
        }
        if (devpath[0]) break;
    }
    sys_close((int)dfd);
    if (!devpath[0]) return -1;
    s64 fd = sys_open(devpath, O_RDWR, 0);
    if (fd < 0) return -1;
    u32 iface = IFACE_BULK10;
    if (sys_ioctl((int)fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) {
        sys_close((int)fd);
        return -1;
    }
    return (int)fd;
}

static void prereq_reset(void);
static int prereq_is_urb(struct usbdevfs_urb *r);
static void close_sparrow2_bulk10(int fd)
{
    prereq_reset(); /* closing the fd discards any queued URB */
    if (fd < 0) return;
    u32 iface = IFACE_BULK10;
    sys_ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    sys_close(fd);
}

/* The stock usb0bulk10 driver on the AP hangs/resets when a command (OUT) arrives while it is still
 * completing IN requests. A SCHED_FIFO host answers within ~100 us, so keep a minimum gap between the
 * last IN data and the next OUT (set-outgap us, default 300). */
static volatile u32 g_out_gap_us = 300u;
/* set-slack bytes: how far a strip may trail the write pointer before the decoder skips to the live
 * field. Keep it at one USB chunk: a strip that arrives later than that sits next to a stall in the
 * sample stream and is nearly always cut (measured live 09.12.: with 128 KiB the late strips failed with
 * zero locked lines instead of being skipped, 36 per second). */
static volatile u32 g_strip_slack = 131072u;  /* with gap fill the timeline is intact: catch up after a hole */
/* Gap fill (analog.cmd: set-gapfill 0|1). With a signal on air the radio's RX DMA stands still ~6.5 ms,
 * ~29 times per second (measured 09.12. with the hook's DMA-still counter; none without signal). The hook
 * then emits marker bytes (+127 / -128 alternating, flag 8192) for the missing samples, so the sample
 * timeline stays intact. bb_ring_push() replaces the marker by the blank level and records the hole; the
 * strip loop flywheels across failed strips instead of relocking, and the decoder keeps the previous
 * field's rows inside a hole. */
static volatile u32 g_gapfill = 1u;
/* Interlace: the two NTSC fields sit half a line apart. Drawn at the same place the picture bobs up and
 * down by half a line at the field rate (measured in a DVR clip: +-0.6..0.75 canvas px frame to frame).
 * The blit shifts field A and B by -/+ g_bob_q8/256 line (set-bob N, 0 = off). */
static volatile s32 g_bob_q8 = -64;   /* sign measured: -64 = 0.10 px mean shift, +64 = 0.83, 0 = 0.25-0.44 */
/* blit softening across the two fields (set-vsoft 0/1): OSD edges that sit on a line of one field only no
 * longer blink at the field rate */
static volatile s32 g_vsoft = 1;
static volatile u32 g_fill_byte;      /* 0x100 | raw int8 blank level once a strip has measured it */
#define FM_FLAG_GAP_FILL 8192u
#define FM_FLAG_ANT_DIV  32768u   /* hook switches between the two chains of a pair on an envelope fade */
#define FM_FLAG_ANT_DIVTEST 65536u /* DIAG: switch every 100 ms */
#define FM_FLAG_ANT_DIVSCAN 131072u /* also look at the other chains every few seconds (visible noise band) */
static volatile u32 g_ant_div = 0u;      /* analog.cmd: set-div 0|1|2|3 (1 = on for AUTO/fixed, 2 = test, 3 = periodic looks) */
static volatile u32 g_div_mask = 0u;     /* chain mask the hook is on (from its stats), 0 = unknown */
static volatile u32 g_div_switches = 0u; /* hook chain switches (cumulative, 12 bit) */
static u64 g_last_in_us;
static s64 bulk_xfer(int fd, u32 ep, void *buf, u32 len, u32 timeout_ms)
{
    struct usbdevfs_bulktransfer bt = { ep, len, timeout_ms, 0, buf };
    if (!(ep & 0x80u) && g_out_gap_us) {
        u64 t;
        while ((t = now_us()) - g_last_in_us < (u64)g_out_gap_us) {
            u64 left = (u64)g_out_gap_us - (t - g_last_in_us);
            if (left > 60u) sleep_us(left - 50u);
        }
    }
    s64 r = sys_ioctl(fd, USBDEVFS_BULK, &bt);
    if (ep & 0x80u) g_last_in_us = now_us();
    return r;
}

#define ASYNC_URB_N   16u
#define ASYNC_URB_LEN 3072u /* >2048 B to absorb Sparrow2's 2 KiB+ZLP bulk IN packets, exact 3x1024 B SS MPS */
static struct usbdevfs_urb g_async_urbs[ASYNC_URB_N];
static u8                  g_async_buf[ASYNC_URB_N][ASYNC_URB_LEN];

static int bulk_read_exact(int fd, u8 *dst, u32 total, u32 timeout_ms)
{
    u32 got = 0u;

    /* Pipelined async URB bulk IN for full-field payloads (>= 32 KiB, 2 KiB-aligned):
     * Sparrow2 G3's usbd_bulk sends 2048 B + ZLP transfers; probing the first packet
     * detects 2048 B framing and queues 16 x 3 KiB async URBs (~28 MB/s vs ~16 MB/s sync!). */
    if (total >= 32768u && (total & 2047u) == 0u) {
        s64 n0 = bulk_xfer(fd, EP_IN, dst, 65536u, timeout_ms);
        if (n0 < 0) return -1;
        got = (u32)n0;
        if (got >= total) return 0;

        if (n0 == 2048) {
            u32 rem_pkts = (total - got) >> 11;
            u32 pkts_sub = 0u, queued = 0u;
            int ok = 1;
            for (u32 i = 0u; i < ASYNC_URB_N && pkts_sub < rem_pkts; i++) {
                mset(&g_async_urbs[i], 0, sizeof(g_async_urbs[i]));
                g_async_urbs[i].type          = USBDEVFS_URB_TYPE_BULK;
                g_async_urbs[i].endpoint      = EP_IN;
                g_async_urbs[i].buffer        = g_async_buf[i];
                g_async_urbs[i].buffer_length = (s32)ASYNC_URB_LEN;
                if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_async_urbs[i]) < 0) {
                    ok = 0;
                    break;
                }
                pkts_sub++;
                queued++;
            }
            int stop_sub = !ok;
            while (queued > 0u) {
                struct usbdevfs_urb *reaped = NULL;
                s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped);
                if (rr == -11) { /* EAGAIN: wait for next URB completion with timeout */
                    struct pollfd pfd = { fd, POLLOUT, 0 };
                    struct timespec ts = { (s64)(timeout_ms / 1000u), (s64)((timeout_ms % 1000u) * 1000000u) };
                    s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
                    if (pr == -4) continue; /* EINTR */
                    if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) { ok = 0; break; }
                    continue;
                }
                if (rr < 0 || !reaped) { ok = 0; break; }
                if (prereq_is_urb(reaped)) continue;
                queued--;
                if (reaped->status < 0) { ok = 0; break; }
                u32 alen = (u32)reaped->actual_length;
                if (alen > total - got) alen = total - got;
                if (alen > 0u) {
                    const u8 *s = (const u8 *)reaped->buffer;
                    u8 *d = dst + got;
                    /* 64-bit word copy (dst+got & g_async_buf are 8-byte aligned for 2048 B packets) */
                    u32 k = 0u;
                    for (; k + 8u <= alen; k += 8u) *(u64 *)(d + k) = *(const u64 *)(s + k);
                    for (; k < alen; k++) d[k] = s[k];
                    got += alen;
                }
                if (alen != 2048u) stop_sub = 1;
                if (!stop_sub && pkts_sub < rem_pkts) {
                    reaped->status        = 0;
                    reaped->actual_length = 0;
                    reaped->buffer_length = (s32)ASYNC_URB_LEN;
                    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, reaped) < 0) {
                        stop_sub = 1;
                    } else {
                        pkts_sub++;
                        queued++;
                    }
                }
            }
            if (queued > 0u) {
                for (u32 i = 0u; i < ASYNC_URB_N; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_async_urbs[i]);
                while (queued > 0u) {
                    struct usbdevfs_urb *reaped = NULL;
                    if (sys_ioctl(fd, USBDEVFS_REAPURB, &reaped) < 0) break;
                    if (prereq_is_urb(reaped)) continue;
                    queued--;
                }
            }
            if (!ok) return -1;
            if (got == total) return 0;
        }
    }

    while (got < total) {
        u32 rem = total - got;
        u32 chunk = rem > 65536u ? 65536u : rem;
        s64 n = bulk_xfer(fd, EP_IN, dst + got, chunk, timeout_ms);
        if (n < 0) return -1;
        if (n == 0) continue;
        got += (u32)n;
    }
    return 0;
}

/* ---- 20 MHz analog RX: bw=5 + M7 lag-2 FM discriminator + LK-SRAM DMA ring (hook flags 16|32) ----
 * Analog VTX signals are ~18 MHz wide; the 10 MHz filter (bw=4) cuts the FM chroma sidebands. */
#define FM_FLAG_WIDE_LAG2 16u
#define FM_FLAG_RING_LK   32u
#define FM_FLAG_USB_BIGREQ 4096u
#define PATH_RXBW10       ODJI_DIR "/rxbw10"  /* exists -> user chose 10 MHz */
/* Stream epoch = g_epoch_mul x 2 fields (set-epoch N). Every epoch boundary is a USB request/response
 * turnaround during which the hook's DMA ring backs up; 4 (8 fields, ~136 ms NTSC) keeps boundaries rare
 * enough for the M7 to work the backlog off and the 4-strip TBC to stay locked. */
static volatile u32 g_epoch_mul = 16u;  /* long streams: every stream seam can break the sample timeline (measured 09.12.: 4 -> 16 = 53-59 -> 58-60 fps) */
static volatile u32 g_fmflags_off = 0u; /* DIAG: hook FM flags to clear (set-fmflags-off N) */
static volatile u32 g_fmflags_on = 0u;  /* DIAG: hook FM flags to add (set-fmflags-on N) */
static volatile int g_rx_bw20 = 1;  /* user wish: 1 = 20 MHz (default), 0 = 10 MHz */
static int g_bw20_on = 0;           /* hook is at bw=5 and the live RXDFE pair is known */
static u32 g_bw20_base = 0u;        /* asel of the live pair: 0 = RXDFE2/3, 2 = RXDFE0/1 */
static u32 g_bw20_fail = 0u;        /* consecutive bring-up failures; >= 3 -> stay at 10 MHz */

/* ---- Pipelined stream requests (set-prereq 0/1) ----
 * Right after a stream header arrives, the request for the next epoch is already queued as an async
 * OUT URB. The hook picks it up the moment the current stream ends, so the epoch boundary no longer
 * waits for this thread (USB turnaround + Linux scheduling, up to 100 ms under load). Host delays
 * are then absorbed by the hook's 256 KiB TX ring (~17 ms) instead of the 2-4 ms DMA ring.
 * Any other command first consumes the stream the queued request started (prereq_flush). */
static volatile int        g_prereq_on = 0; /* off: an OUT arriving mid-stream resets the AP (stock usb0bulk10 race) */
static struct odji_req     g_prereq;          /* request queued ahead */
static struct usbdevfs_urb g_prereq_urb;
static int g_prereq_urb_busy;  /* URB submitted, not reaped yet */
static int g_prereq_urb_ok;    /* reaped URB status (valid when !busy) */
static int g_prereq_stream;    /* the queued request's stream has not been read yet */
static u32 g_prereq_flushes;   /* DIAG */

static void prereq_reset(void)
{
    g_prereq_urb_busy = 0;
    g_prereq_stream = 0;
}

/* Called by every IN reaper that may see the OUT URB first */
static int prereq_is_urb(struct usbdevfs_urb *r)
{
    if (r != &g_prereq_urb) return 0;
    g_prereq_urb_busy = 0;
    g_prereq_urb_ok = (r->status == 0 && r->actual_length == (s32)sizeof(g_prereq)) ? 1 : 0;
    return 1;
}

static int prereq_reap(int fd, u32 tmo_ms)
{
    u64 t0 = now_us();
    while (g_prereq_urb_busy) {
        struct usbdevfs_urb *r = NULL;
        s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &r);
        if (rr == 0 && r) { (void)prereq_is_urb(r); continue; }
        if (rr != -11) return -1;
        u64 el_ms = (now_us() - t0) / 1000ULL;
        if (el_ms >= tmo_ms) {
            sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_prereq_urb);
            struct usbdevfs_urb *d = NULL;
            sys_ioctl(fd, USBDEVFS_REAPURB, &d);
            g_prereq_urb_busy = 0;
            return -1;
        }
        struct pollfd pfd = { fd, POLLOUT, 0 };
        u32 left = tmo_ms - (u32)el_ms;
        struct timespec ts = { (s64)(left / 1000u), (s64)((left % 1000u) * 1000000u) };
        s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
        if (pr < 0 && pr != -4) return -1;
    }
    return g_prereq_urb_ok ? 0 : -1;
}

static int prereq_submit(int fd, const struct odji_req *req)
{
    g_prereq = *req;
    mset(&g_prereq_urb, 0, sizeof(g_prereq_urb));
    g_prereq_urb.type          = USBDEVFS_URB_TYPE_BULK;
    g_prereq_urb.endpoint      = EP_OUT;
    g_prereq_urb.buffer        = &g_prereq;
    g_prereq_urb.buffer_length = (s32)sizeof(g_prereq);
    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_prereq_urb) < 0) return -1;
    g_prereq_urb_busy = 1;
    g_prereq_stream = 1;
    return 0;
}

static int prereq_flush(int fd, u32 tmo);

/* The alternative hook (sdr/althook, loaded instead of ours when ODJI_DIR/alt_hook exists): four receivers
 * combined on the radio's second core, FM bytes in 32 KiB blocks. Its command numbers from 12 on are not ours,
 * so those are not sent to it; it needs its L1C layout (CMD 15, 60 bytes) before it tunes or streams. */
static int g_alt_hook = -1, g_alt_cfg_fd = -1, g_alt_pending = 0;
static u32 g_alt_tuned = 1u;   /* counts tunes: the setup after a tune runs again */
static void alt_drain(int fd);
static int alt_hook_on(void)
{
    if (g_alt_hook < 0) {
        s64 f = sys_open(ODJI_DIR "/alt_hook", O_RDONLY, 0);
        g_alt_hook = f >= 0;
        if (f >= 0) sys_close((int)f);
    }
    return g_alt_hook;
}
static int alt_set_cfg(int fd)
{
    u32 m[6 + 15] = { ODJI_MAGIC, 15u, 0u, 0u, 0u, 0u,
                      0x46434b52u, 2u, 0x71202780u, 0x71203634u, 0x71248f7cu,
                      0x71286ab0u, 0x71286ab8u, 0x71286abcu, 0x71286ac4u, 0x71286ac8u,
                      0x00040a00u, 0x08560001u, 0x00000005u, 0x00040a00u, 0x00050856u };
    struct odji_rsp r;
    u32 ok = 0u;
    if (bulk_xfer(fd, EP_OUT, m, sizeof(m), 2000) != (s64)sizeof(m)) return -1;
    if (bulk_read_exact(fd, (u8 *)&r, sizeof(r), 3000) != 0 || r.magic != ODJI_MAGIC || r.cmd != 15u) return -1;
    if (r.len == 4u) bulk_read_exact(fd, (u8 *)&ok, 4u, 1000);
    return r.status == 0u ? 0 : -1;
}


/* Their FM bytes sit at a carrier-dependent DC; our decoder wants the sync tip at the
 * level our own hook delivers (-82). Measure the tip per block (median over lines of the
 * lowest 16-sample mean, one block per window) and shift the bytes there on the decoder
 * side, so the USB thread stays as fast as before. */
static s32 g_alt_off16 = 0;            /* offset * 16 */
static s32 g_alt_off = 0;              /* applied by bb_ring_copy_out (decoder side) */
static s32 g_alt_tip_log = 0;
static void alt_level(u8 *p, u32 n)
{
    s8 *x = (s8 *)(void *)p;
    s32 mins[40]; u32 nm = 0u;
    for (u32 l = 0u; l + 983u <= n && nm < 40u; l += 983u) {
        s32 acc = 0, mn = 0x7fffffff;
        for (u32 i = 0u; i < 16u; i++) acc += x[l + i];
        for (u32 i = 16u; i < 983u; i++) { acc += x[l + i] - x[l + i - 16u]; if (acc < mn) mn = acc; }
        mins[nm++] = mn;
    }
    if (nm >= 5u) {
        for (u32 a = 1u; a < nm; a++) { s32 v = mins[a]; u32 b = a; while (b && mins[b - 1u] > v) { mins[b] = mins[b - 1u]; b--; } mins[b] = v; }
        s32 tip16 = mins[nm / 2u];                     /* sync tip * 16 */
        g_alt_tip_log = tip16 / 16;
        s32 want = -82 * 16 - tip16;
        g_alt_off16 += (want - g_alt_off16) / 8;
    }
    __atomic_store_n(&g_alt_off, (g_alt_off16 >= 0 ? g_alt_off16 + 8 : g_alt_off16 - 8) / 16, __ATOMIC_RELAXED);
}

/* The second alternative hook (sdr/tghook, loaded instead of ours when ODJI_DIR/tg_hook exists): the 8-bit I/Q of
 * all four receivers over USB, combined here (tghook/mrc4.c, tghook/iqlp.c) as its own receiver does. Its command 15
 * is its stream (ours is the antenna probe), so 15-17 are never sent to it; a command stops a running stream first. */
#include "tghook/tg_view.h"
static int g_tg_hook = -1, g_tg_run = 0;
static void tg_stop(int fd);
static void tg_gain_idle(int fd, int db);
static int tg_hook_on(void)
{
    if (g_tg_hook < 0) {
        s64 f = sys_open(ODJI_DIR "/tg_hook", O_RDONLY, 0);
        g_tg_hook = f >= 0;
        if (f >= 0) sys_close((int)f);
    }
    return g_tg_hook;
}

static int s2_cmd(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                  struct odji_rsp *rsp, void *payload, u32 max_len, u32 tmo)
{
    struct odji_req req = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    if (alt_hook_on()) {
        if (cmd >= 12u && cmd != CMD_RESTORE_DIGITAL) return -1;
        if (g_alt_pending) alt_drain(fd);
        if (cmd == 9u || cmd == 10u) g_alt_tuned++;
        if (g_alt_cfg_fd != fd) {
            if (alt_set_cfg(fd) != 0) return -1;
            g_alt_cfg_fd = fd;
        }
    }
    if (tg_hook_on()) {
        if (cmd >= 15u && cmd <= 17u) return -1;
        if (g_tg_run) {
            char b[64], *bp = b;
            bp = buf_str(bp, "[tg] stream stopped for cmd "); bp = buf_u64(bp, cmd); *bp++ = '\n';
            sys_write(1, b, (size_t)(bp - b));
            tg_stop(fd);
        }
        if (cmd == CMD_TUNE_5G) tg_gain_idle(fd, 20);
        if (cmd == CMD_R32) { cmd = 4u; req.cmd = 4u; req.a1 = (a1 ? a1 : 1u) * 4u; }   /* its READ_MEM: bytes */    /* tuning opens a window with it (GAIN_FAST_START) */
    }
    if (g_prereq_stream && prereq_flush(fd, tmo < 3000u ? 3000u : tmo) != 0) return -1;
    /* Any retune / bandwidth change may move L1C to the other RXDFE pair: re-detect before streaming */
    if (cmd == CMD_TUNE_5G || cmd == CMD_RESTORE_DIGITAL || (cmd == CMD_SET_BW && a0 != 5u))
        g_bw20_on = 0;
    if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) != (s64)sizeof(req)) return -1;
    if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) return -1;
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != cmd) return -1;
    if (rsp->len > 0) {
        if (!payload || rsp->len > max_len) return -1;
        if (bulk_read_exact(fd, (u8 *)payload, rsp->len, tmo) != 0) return -1;
    }
    g_last_in_us = now_us();
    return 0;
}

/* ---- Read E3T CPU/SoC temperature in Celsius ---- */
static s32 read_soc_temp_c(void)
{
    char tmp[32];
    if (read_sys_str("/sys/class/thermal/thermal_zone0/temp", tmp, sizeof(tmp)) == 0) {
        s32 v = parse_dec(tmp);
        if (v > 1000) v /= 1000;
        if (v >= 0 && v <= 125) return v;
    }
    return 42;
}

/* ---- Atomic file writer ---- */
static int write_file_atomic(const char *tmp_path, const char *final_path, const void *buf, size_t len)
{
    s64 fd = sys_open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    const u8 *p = (const u8 *)buf;
    while (off < len) {
        s64 n = sys_write((int)fd, p + off, len - off);
        if (n <= 0) { sys_close((int)fd); return -1; }
        off += (size_t)n;
    }
    sys_close((int)fd);
    sys_rename(tmp_path, final_path);
    return 0;
}

/* ---- Fixed-point 256-point Radix-2 FFT + FM Discriminator ---- */
/* Q15 sin table for angles 0..64 (0..pi/2), generated with round(32767*sin(k*pi/128)) */
static const s16 SIN_Q15[65] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
     6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767
};

static s16 lut_sin(u32 idx256)
{
    idx256 &= 255u;
    if (idx256 <= 64u)  return SIN_Q15[idx256];
    if (idx256 <= 128u) return SIN_Q15[128u - idx256];
    if (idx256 <= 192u) return (s16)(-SIN_Q15[idx256 - 128u]);
    return (s16)(-SIN_Q15[256u - idx256]);
}
static s16 lut_cos(u32 idx256) { return lut_sin(idx256 + 64u); }

static void fft256(s32 *re, s32 *im)
{
    /* Bit-reversal permutation */
    for (u32 i = 1u, j = 0u; i < 256u; i++) {
        u32 bit = 128u;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            s32 tr = re[i]; re[i] = re[j]; re[j] = tr;
            s32 ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    /* Radix-2 DIT stages */
    for (u32 len = 2u; len <= 256u; len <<= 1) {
        u32 half = len >> 1;
        u32 step = 256u / len;
        for (u32 i = 0u; i < 256u; i += len) {
            u32 ang = 0u;
            for (u32 j = 0u; j < half; j++) {
                s32 wr = lut_cos(ang);
                s32 wi = -lut_sin(ang);
                u32 u = i + j, v = u + half;
                s32 tr = (s32)(((s64)re[v] * wr - (s64)im[v] * wi) >> 15);
                s32 ti = (s32)(((s64)re[v] * wi + (s64)im[v] * wr) >> 15);
                re[v] = (re[u] - tr) >> 1;
                im[v] = (im[u] - ti) >> 1;
                re[u] = (re[u] + tr) >> 1;
                im[u] = (im[u] + ti) >> 1;
                ang += step;
            }
        }
    }
}

/* Fast integer FM phase discriminator: returns instantaneous freq in [-127, +127] */
static inline s32 fast_fm_discrim(s32 i0, s32 q0, s32 i1, s32 q1)
{
    /* z1 * conj(z0) = (i1*i0 + q1*q0) + j*(q1*i0 - i1*q0) */
    s32 dot   = i1 * i0 + q1 * q0;
    s32 cross = q1 * i0 - i1 * q0;
    s32 ad = dot < 0 ? -dot : dot;
    s32 ac = cross < 0 ? -cross : cross;
    s32 denom = ad + ac + 1;
    /* Octant-approximate atan2 scaled to [-127, +127] */
    s32 r;
    if (dot >= 0) {
        r = (cross * 64) / denom;
    } else {
        s32 sgn = (cross >= 0) ? 1 : -1;
        r = sgn * (127 - (ad * 64) / denom);
    }
    return r;
}

/* ---- Global daemon & DSP state (static BSS) ---- */
#define ANALOG_IQ_BYTES  0x00140000u  /* 1,310,720 B (uncontested G3 SHARERAM max) */
#define FM_FIELD_BYTES   327680u      /* 320 KiB = 21.33 ms @ 15.36 MSPS = full PAL/NTSC field */
static u8  g_iq_buf[ANALOG_IQ_BYTES]; /* I/Q or int8 FM baseband receive buffer */
static s16 g_demod_iq[245760 * 2];    /* DC-centered de-interleaved I/Q for legacy path */
static fm_cvbs_demod_t g_demod;
static fm_cvbs_demod_t g_probe_demod;
static int g_demod_inited;
static int g_aspect_16_9  = 0;        /* 0 = 4:3 native FPV (480x360), 1 = 16:9 widescreen (640x360) */
static volatile int g_show_banner = 1; /* 1 = show top 16 px OSD bar, 0 = hide top bar */
static volatile int g_ant_hud     = 1; /* 4:3 side antenna visual: 0 = OFF, 1 = LEFT, 2 = RIGHT */
static volatile int g_locked_ntsc;     /* defined below */
static int g_invert_fm    = 0;        /* 0 = standard FPV FM polarity, 1 = inverted */
static int g_std_override = 0;        /* 0 = AUTO, 1 = NTSC, 2 = PAL */
static volatile int g_video_mode = 0; /* 0 = QUALITY (Color ~31FPS), 1 = FAST B/W (7.68M ~40FPS), 2 = RAW CLR */
static int g_rf_hooked    = 0;        /* 0 = stock O4 digital, 1 = volatile analog RX hook active */
/* The DJI radio service (dji_sdrs_agent, started again by the analog setup for the RF front
 * end) resets the radio chip about 50 s after the analog picture is gone, i.e. with no
 * transmitter: "SDRS Heartbeat hold P1/S1 reset pin", then the stock images are put back
 * and analog stays dead. In analog mode we switch the radio back by ourselves, at growing
 * intervals while nothing is received, so a quad switched on later gets its picture back. */
static u32 g_radio_tries   = 0u;      /* switch-backs in a row that did not last */
static u64 g_radio_lost_us = 0u;      /* when the radio was found reset; 0 = not lost */
static u64 g_radio_back_us = 0u;      /* when it was last switched back */
/* 10 s: let the stock images land first. At most 2 min: a quad switched on later should not
 * wait long, and each try only reloads the radio's RAM (nothing is written for good). */
static const u32 RADIO_RETRY_S[] = { 10u, 30u, 60u, 120u };
static u32 radio_retry_s(void)
{
    u32 n = sizeof(RADIO_RETRY_S) / sizeof(RADIO_RETRY_S[0]);
    return RADIO_RETRY_S[g_radio_tries < n ? g_radio_tries : n - 1u];
}
static u32 g_nf_override  = 0;        /* optional explicit NF hex override */
static u32 g_psd_db[256];             /* latest 256-bin FFT PSD (0..100 dB) */
static u32 g_psd_peak[256];       /* peak-hold PSD */
static u8  g_waterfall[120][256]; /* 120-row scrolling waterfall */
static u32 g_wf_row;
static s8  g_fm_scope[512];       /* demodulated FM baseband waveform preview */
static u32 g_scan_rms[11][8];     /* x100 RMS from last channel scan */
static s32 g_scan_db[11][8];      /* estimated dBm from last channel scan */
static u8  g_scan_hit[11][8];     /* 1 = active carrier above noise floor */
static char g_scan_mask_hex[24] = "0000000000000000000000";
/* For the menu: what we are tuned to (0-based) and how many scans have finished,
 * so it can take over and save the channel a scan found. */
static u32 g_pub_band = 4u, g_pub_ch = 0u, g_scans_done = 0u;

static struct {
    struct sdr_canvas_hdr hdr;
    u32 pixels[CANVAS_W * CANVAS_H];
} g_canvas;

static struct sdr_shm_buf *g_shm = NULL;
static u32 g_shm_slot = 0u;
static volatile int g_play_want;        /* clip playback active */
static volatile int g_play_busy;        /* the playback thread holds a shm buffer */

static int shm_ensure_mapped(void)
{
    if (g_shm) return 0;
    s64 fd = sys_open(PATH_SHM_BIN, O_RDWR | O_CREAT, 0666);
    if (fd < 0) return -1;
    if (sys_ftruncate((int)fd, sizeof(struct sdr_shm_buf)) < 0) {
        sys_close((int)fd);
        return -1;
    }
    void *m = sys_mmap(NULL, sizeof(struct sdr_shm_buf), PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
    sys_close((int)fd);
    if (m == (void *)-1 || !m) return -1;
    g_shm = (struct sdr_shm_buf *)m;
    g_shm->magic = SDR_SHM_MAGIC;
    g_shm->w     = CANVAS_W;
    g_shm->h     = CANVAS_H;
    g_shm->mode  = 1u;
    g_shm_slot   = 0u;
    /* Tiny 64-byte sentinel for analog_menu's am_live_analog_active() check */
    struct sdr_canvas_hdr sentinel;
    mset(&sentinel, 0, sizeof(sentinel));
    sentinel.magic = SDR_CANVAS_MAGIC;
    sentinel.w     = CANVAS_W;
    sentinel.h     = CANVAS_H;
    sentinel.mode  = 1u;
    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &sentinel, sizeof(sentinel));
    return 0;
}

static void shm_close_digital(void)
{
    /* Clip playback draws into this mapping from its own thread. Stop it and wait until it
     * has left the buffer, or its next pixel store hits an unmapped page (SIGSEGV). */
    __atomic_store_n(&g_play_want, 0, __ATOMIC_SEQ_CST);
    sys_unlink(PATH_PLAYING);
    for (int w = 0; w < 250 && __atomic_load_n(&g_play_busy, __ATOMIC_SEQ_CST); w++) sleep_ms(2);
    if (g_shm) {
        g_shm->mode = 0u;
        g_shm->dirty_y0 = 0u;
        g_shm->dirty_y1 = CANVAS_H;
        u32 next_seq = g_shm->seq + 1u;
        __atomic_store_n(&g_shm->seq, next_seq, __ATOMIC_RELEASE);
        sc6(SYS_futex, (u64)&g_shm->seq, (u64)FUTEX_WAKE, 4u, 0, 0, 0);
        sys_munmap(g_shm, sizeof(struct sdr_shm_buf));
        g_shm = NULL;
    }
    sys_unlink(PATH_SHM_BIN);
    sys_unlink(PATH_CANVAS_BIN);
}

static u32 *shm_acquire_slot_buf(u32 slot)
{
    if (shm_ensure_mapped() == 0 && g_shm) {
        return g_shm->pixels[slot & 1u];
    }
    return g_canvas.pixels;
}

static u32 *shm_acquire_draw_buf(u32 *out_slot)
{
    if (shm_ensure_mapped() == 0 && g_shm) {
        u32 s = g_shm_slot ^ 1u;
        if (out_slot) *out_slot = s;
        return g_shm->pixels[s];
    }
    if (out_slot) *out_slot = 0u;
    return g_canvas.pixels;
}

static volatile int g_play_committing;  /* the playback thread is inside a commit */
static volatile u64 g_play_last_commit_us; /* when playback last published a frame */
static void shm_commit_draw_buf_band(u32 slot, u32 mode, u32 freq_mhz, s32 sig_db,
                                     u32 ant_sel, u32 hsync_score, u32 seq,
                                     u32 dirty_y0, u32 dirty_y1, u32 flags)
{
    if (!g_play_committing && __atomic_load_n(&g_play_want, __ATOMIC_ACQUIRE) &&
        (now_us() - g_play_last_commit_us) < 400000ull) return;
    if (g_shm) {
        g_shm->magic       = SDR_SHM_MAGIC;
        g_shm->w           = CANVAS_W;
        g_shm->h           = CANVAS_H;
        g_shm->mode        = mode;
        g_shm->freq_mhz    = freq_mhz;
        g_shm->signal_db   = sig_db;
        g_shm->ant_sel     = ant_sel;
        g_shm->hsync_score = hsync_score;
        g_shm->frame_ts_us = now_us();
        g_shm->dirty_y0    = dirty_y0;
        g_shm->dirty_y1    = dirty_y1;
        g_shm->flags       = flags;
        g_shm_slot         = slot & 1u;
        __atomic_store_n(&g_shm->active_idx, slot & 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_shm->seq, seq, __ATOMIC_RELEASE);
        /* Cross-process FUTEX_WAKE (not _PRIVATE!) wakes mod_sdr_view in < 30 us! */
        sc6(SYS_futex, (u64)&g_shm->seq, (u64)FUTEX_WAKE, 4u, 0, 0, 0);
        return;
    }
    g_canvas.hdr.magic       = SDR_CANVAS_MAGIC;
    g_canvas.hdr.w           = CANVAS_W;
    g_canvas.hdr.h           = CANVAS_H;
    g_canvas.hdr.seq         = seq;
    g_canvas.hdr.mode        = mode;
    g_canvas.hdr.freq_mhz    = freq_mhz;
    g_canvas.hdr.signal_db   = sig_db;
    g_canvas.hdr.ant_sel     = ant_sel;
    g_canvas.hdr.hsync_score = hsync_score;
    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &g_canvas, sizeof(g_canvas));
}

static void shm_commit_draw_buf(u32 slot, u32 mode, u32 freq_mhz, s32 sig_db,
                                u32 ant_sel, u32 hsync_score, u32 seq)
{
    shm_commit_draw_buf_band(slot, mode, freq_mhz, sig_db, ant_sel, hsync_score,
                             seq, 0u, CANVAS_H, 0u);
}

/* Tiny 5x7 ASCII bitmap font (mixed-case + digits + symbols) for canvas HUD */
static u8 font5x7_row(char c, int r)
{
    static const u8 DIG[10][7] = {
        {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e},
        {0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}, {0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e},
        {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e},
        {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, {0x1f,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}
    };
    static const u8 LET[26][7] = {
        {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e},
        {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c},
        {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, {0x11,0x11,0x11,0x1f,0x11,0x11,0x11},
        {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0c},
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1f},
        {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
        {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11},
        {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, {0x1f,0x04,0x04,0x04,0x04,0x04,0x04},
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x11,0x11,0x11,0x11,0x11,0x0a,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11},
        {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}
    };
    static const u8 LOW[26][7] = {
        {0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f}, {0x10,0x10,0x1e,0x11,0x11,0x11,0x1e},
        {0x00,0x00,0x0e,0x10,0x10,0x10,0x0e}, {0x01,0x01,0x0f,0x11,0x11,0x11,0x0f},
        {0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e}, {0x06,0x08,0x1e,0x08,0x08,0x08,0x08},
        {0x00,0x0f,0x11,0x11,0x0f,0x01,0x0e}, {0x10,0x10,0x1e,0x11,0x11,0x11,0x11},
        {0x04,0x00,0x0c,0x04,0x04,0x04,0x0e}, {0x02,0x00,0x06,0x02,0x02,0x12,0x0c},
        {0x10,0x10,0x12,0x14,0x18,0x14,0x12}, {0x0c,0x04,0x04,0x04,0x04,0x04,0x06},
        {0x00,0x00,0x1a,0x15,0x15,0x15,0x11}, {0x00,0x00,0x16,0x19,0x11,0x11,0x11},
        {0x00,0x00,0x0e,0x11,0x11,0x11,0x0e}, {0x00,0x1e,0x11,0x11,0x1e,0x10,0x10},
        {0x00,0x0f,0x11,0x11,0x0f,0x01,0x01}, {0x00,0x00,0x16,0x19,0x10,0x10,0x10},
        {0x00,0x00,0x0f,0x10,0x0e,0x01,0x1e}, {0x08,0x08,0x1e,0x08,0x08,0x09,0x06},
        {0x00,0x00,0x11,0x11,0x11,0x13,0x0d}, {0x00,0x00,0x11,0x11,0x11,0x0a,0x04},
        {0x00,0x00,0x11,0x11,0x15,0x15,0x0a}, {0x00,0x00,0x11,0x0a,0x04,0x0a,0x11},
        {0x00,0x11,0x11,0x0f,0x01,0x02,0x0c}, {0x00,0x00,0x1f,0x02,0x04,0x08,0x1f}
    };
    if (r < 0 || r >= 7) return 0;
    if (c >= '0' && c <= '9') return DIG[c - '0'][r];
    if (c >= 'A' && c <= 'Z') return LET[c - 'A'][r];
    if (c >= 'a' && c <= 'z') return LOW[c - 'a'][r];
    if (c == '-') return (r == 3) ? 0x1f : 0;
    if (c == '+') return (r == 3) ? 0x1f : (r >= 1 && r <= 5) ? 0x04 : 0;
    if (c == '.') return (r == 6) ? 0x04 : 0;
    if (c == ':') return (r == 2 || r == 5) ? 0x04 : 0;
    if (c == '|') return 0x04;
    if (c == '/') return (r >= 1 && r <= 5) ? (u8)(1u << (r - 1)) : 0;
    return 0;
}

static void px_fill_buf(u32 *dst, u32 x, u32 y, u32 w, u32 h, u32 col)
{
    for (u32 j = 0; j < h && (y + j) < CANVAS_H; j++) {
        u32 *row = &dst[(y + j) * CANVAS_W];
        for (u32 i = 0; i < w && (x + i) < CANVAS_W; i++) row[x + i] = col;
    }
}

static void px_text_buf(u32 *dst, u32 x, u32 y, const char *s, u32 col)
{
    while (*s && x + 6 < CANVAS_W) {
        for (int r = 0; r < 7; r++) {
            u8 bits = font5x7_row(*s, r);
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10u >> c)) {
                    if (y + (u32)r < CANVAS_H && x + (u32)c < CANVAS_W)
                        dst[(y + (u32)r) * CANVAS_W + (x + (u32)c)] = col;
                }
            }
        }
        x += 6;
        s++;
    }
}

/* Playback position & state globals (used by the transport bar and the play worker). */
static volatile int g_play_paused;
static volatile s32 g_play_seek_f = -1;
static volatile u32 g_play_nframes;
static volatile u32 g_play_uspf = 33333u;
static volatile u32 g_play_num  = 1u;
static volatile u32 g_play_cur_f;        /* current frame index, for the timeline + relative seek */

/* M:SS formatter for the transport bar's time readout. Returns the end pointer. */
static char *fmt_mmss(char *p, u32 sec)
{
    u32 m = sec / 60u, s = sec % 60u;
    if (m >= 10u) *p++ = (char)('0' + (m / 10u) % 10u);
    *p++ = (char)('0' + m % 10u);
    *p++ = ':';
    *p++ = (char)('0' + (s / 10u) % 10u);
    *p++ = (char)('0' + s % 10u);
    return p;
}

/* On-screen player transport drawn onto a decoded playback frame (640x360 ARGB8888):
 * a timeline/progress bar with play|pause + stop icons and an elapsed/total readout.
 * OK = play/pause, LEFT/RIGHT = seek -/+ 5 s, BACK = stop & back to the gallery. */
static void play_draw_transport(u32 *buf)
{
    const u32 col_bar   = 0xff0a1119u;   /* control bar background */
    const u32 col_track = 0xff203842u;   /* timeline track         */
    const u32 col_fill  = 0xff53b9cfu;   /* elapsed fill (cyan)    */
    const u32 col_knob  = 0xffd8f0f4u;   /* playhead knob          */
    const u32 col_ico   = 0xffe6f4f6u;   /* play/pause/stop icons  */
    const u32 col_txt   = 0xffbfe0e6u;   /* time readout           */
    const u32 y0 = CANVAS_H - 40u, bh = 40u;
    px_fill_buf(buf, 0u, y0, CANVAS_W, bh, col_bar);

    const u32 icy = y0 + 12u;            /* icon block: 16 px tall */
    if (g_play_paused) {                 /* play triangle (points right) */
        for (u32 r = 0u; r < 16u; r++) {
            u32 dd = (r < 8u) ? r : (15u - r);
            px_fill_buf(buf, 22u, icy + r, (dd * 14u) / 8u + 1u, 1u, col_ico);
        }
    } else {                             /* pause: two vertical bars */
        px_fill_buf(buf, 22u, icy, 5u, 16u, col_ico);
        px_fill_buf(buf, 31u, icy, 5u, 16u, col_ico);
    }
    px_fill_buf(buf, 50u, icy + 1u, 14u, 14u, col_ico);   /* stop square */

    const u32 tx = 84u, ty = y0 + 18u, th = 4u;
    const u32 tw = CANVAS_W - tx - 120u;                  /* room for the time readout */
    px_fill_buf(buf, tx, ty, tw, th, col_track);
    u32 den = g_play_nframes ? g_play_nframes : 1u;
    u32 num = g_play_cur_f > den ? den : g_play_cur_f;
    u32 fw  = (u32)(((u64)tw * num) / den);
    px_fill_buf(buf, tx, ty, fw, th, col_fill);
    px_fill_buf(buf, tx + (fw > 3u ? fw - 3u : 0u), ty - 3u, 6u, th + 6u, col_knob);

    u32 uspf = g_play_uspf ? g_play_uspf : 33333u;
    u32 cs = (u32)(((u64)g_play_cur_f * uspf) / 1000000u);
    u32 ts = (u32)(((u64)den * uspf) / 1000000u);
    char tb[20];
    char *bp = fmt_mmss(tb, cs); *bp++ = '/'; bp = fmt_mmss(bp, ts); *bp = 0;
    px_text_buf(buf, CANVAS_W - 108u, y0 + 14u, tb, col_txt);
}

static void px_fill(u32 x, u32 y, u32 w, u32 h, u32 col)
{
    px_fill_buf(g_canvas.pixels, x, y, w, h, col);
}

static void px_text(u32 x, u32 y, const char *s, u32 col)
{
    px_text_buf(g_canvas.pixels, x, y, s, col);
}

static u32 thermal_color(u8 v)
{
    /* Dark blue -> cyan -> green -> yellow -> bright red */
    u32 r, g, b;
    if (v < 64u)       { r = 4; g = v * 2u; b = 32u + v * 3u; }
    else if (v < 128u) { u32 t = v - 64u; r = 4; g = 128u + t * 2u; b = 224u - t * 3u; }
    else if (v < 192u) { u32 t = v - 128u; r = t * 4u; g = 255u; b = 32u - (t >> 1); }
    else               { u32 t = v - 192u; r = 255u; g = 255u - t * 4u; b = t * 2u; }
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static const char *ant_chain_name(u32 idx)
{
    switch (idx & 3u) {
    case 0u: return "ANT2";
    case 1u: return "ANT3";
    case 2u: return "RX0";
    default: return "RX1";
    }
}

static u32 g_live_fps = 0u;
static u64 g_fps_win_us = 0ULL;
static u32 g_fps_win_cnt = 0u;
/* ---- Latency instrumentation: freshest-sample arrival (wake_ts) -> field publish.
 * Measures OUR software pipeline (USB-in/demod/TBC/blit), NOT camera/VTX or the DJI
 * panel. g_cap_wake_us is stamped at the window grab (loop ~3388); the per-field delta
 * is accumulated over a 1 s window and published to analog status as lat_ms_avg/max. */
static volatile u64 g_cap_wake_us = 0ULL;
static u32 g_lat_ms_sum = 0u, g_lat_ms_n = 0u, g_lat_ms_max = 0u;
static volatile u32 g_lat_ms_avg_pub = 0u, g_lat_ms_max_pub = 0u;
static u32 g_auto_ant_idx = 3u; /* Start on RX1 (0x02), probe all 4 chains on lock */
static s32 g_finetune_nf = 0;

/* ---- Async Non-Blocking Analog MJPEG-in-AVI DVR Engine ----------------- */
static u32              g_dvr_ring[2][CANVAS_W * CANVAS_H] __attribute__((aligned(64)));
static dvr_u8           g_dvr_jpg[DVR_JPEG_CAP];
static dvr_idx_entry_t  g_dvr_idx[DVR_MAX_FRAMES];
static u8               g_dvr_stack[65536u] __attribute__((aligned(16)));
static volatile u32     g_dvr_wr = 0u;
static volatile u32     g_dvr_rd = 0u;
static volatile int     g_dvr_want = 0;
static volatile int     g_dvr_recording = 0;
/* Live video output (analog.cmd: live-start / live-stop): the DVR thread writes every encoded picture
 * as a plain MJPEG stream into a FIFO, without touching the SD card. On the computer:
 *   adb exec-out cat /data/local/tmp/odji/live.mjpg | ffplay -f mjpeg -     (or tools/live_view.py) */
static volatile int     g_live_want = 0;
static volatile int     g_live_on = 0;
static volatile u64     g_dvr_start_us = 0ULL;
static volatile u32     g_dvr_frames = 0u;
static int              g_dvr_thread_ok = 0;

/* The info line and the REC pill are drawn into the picture. Clips and the shared picture
 * leave them out unless asked (analog.conf osd_rec=1, analog.cmd set-osd-rec 1): the picture
 * under the top 16 rows is kept before the line is drawn and put back in the copy. */
static volatile int g_osd_rec = 0;
static u32 g_dvr_top[16u * CANVAS_W];
static void dvr_clean_copy(u32 *dst, int side_hud);

static void dvr_submit_frame(const u32 *src, int clean, int side_hud)
{
    if (!g_dvr_thread_ok || !(__atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE) ||
                              __atomic_load_n(&g_live_on, __ATOMIC_ACQUIRE))) return;
    u32 wr = __atomic_load_n(&g_dvr_wr, __ATOMIC_RELAXED);
    u32 rd = __atomic_load_n(&g_dvr_rd, __ATOMIC_ACQUIRE);
    if ((wr - rd) >= 2u) return; /* SD busy: never stall live FPV feed! */
    u32 *dst = g_dvr_ring[wr & 1u];
    for (u32 i = 0u; i < CANVAS_W * CANVAS_H; i++) dst[i] = src[i];
    if (clean) dvr_clean_copy(dst, side_hud);
    __atomic_store_n(&g_dvr_wr, wr + 1u, __ATOMIC_RELEASE);
    sc6(SYS_futex, (u64)&g_dvr_wr, (u64)FUTEX_WAKE_PRIVATE, 1u, 0, 0, 0);
}

/* Ultra-low-latency live Analog FPV video canvas renderer (640x360 -> 3x 1920x1080 OLED).
 * strip_idx / num_strips:
 *   num_strips <= 1: full frame [0..360) (initial lock, snow, aspect change, or 6 ms pause recovery)
 *   num_strips == 4: rolling quarter-field beam-racing strips [0..90), [90..180), [180..270), [270..360)
 *                    (strip 0 draws top 16 px OSD bar; strip 3 ticks FPS/DVR & marks Genlock field-end!) */
static void px_fill_clip(u32 *dst, u32 x, u32 y, u32 w, u32 h, u32 col, u32 dy0, u32 dy1)
{
    u32 y0 = y < dy0 ? dy0 : y;
    u32 y1 = y + h;
    if (y1 > dy1) y1 = dy1;
    if (y1 > CANVAS_H) y1 = CANVAS_H;
    u32 x1 = x + w;
    if (x1 > CANVAS_W) x1 = CANVAS_W;
    for (u32 yy = y0; yy < y1; yy++) {
        u32 *row = &dst[yy * CANVAS_W];
        for (u32 xx = x; xx < x1; xx++) row[xx] = col;
    }
}

static void px_text_clip(u32 *dst, u32 x, u32 y, const char *s, u32 col, u32 dy0, u32 dy1)
{
    while (*s && x + 6u <= CANVAS_W) {
        for (u32 r = 0u; r < 7u; r++) {
            u32 yy = y + r;
            if (yy < dy0 || yy >= dy1 || yy >= CANVAS_H) continue;
            u8 bits = font5x7_row(*s, (int)r);
            u32 *row = &dst[yy * CANVAS_W];
            for (u32 c = 0u; c < 5u; c++) {
                if ((bits & (0x10u >> c)) && (x + c) < CANVAS_W)
                    row[x + c] = col;
            }
        }
        x += 6u;
        s++;
    }
}

/* Compact 4:3 pillarbox Antenna Visual (68x124 canvas px = 204x372 on 1080p OLED):
 * drawn strictly inside the unused left (x=6..73) or right (x=566..633) black bar
 * with zero video pixels obscured and row-clipped cleanly to [dy0..dy1) for SYNC4. */
#define ANT_HUD_Y0 118u
#define ANT_HUD_H  124u

/* A clip without the info line, the REC pill and the antenna bands in the 4:3 side bars */
static void dvr_clean_copy(u32 *dst, int side_hud)
{
    for (u32 i = 0u; i < 16u * CANVAS_W; i++) dst[i] = g_dvr_top[i];
    if (!side_hud) return;
    for (u32 y = ANT_HUD_Y0 - 2u; y < ANT_HUD_Y0 + ANT_HUD_H + 2u && y < CANVAS_H; y++) {
        u32 *row = &dst[y * CANVAS_W];
        for (u32 x = 0u; x < 80u; x++) row[x] = 0xff000000u;
        for (u32 x = 560u; x < CANVAS_W; x++) row[x] = 0xff000000u;
    }
}
#define ANT_HUD_W  68u

static void draw_ant_hud_band(u32 *dst, int side, u32 ant_sel, u32 auto_ant_idx,
                              s32 sig_db, const char *band_lbl, u32 ch_num, int cvbs_ok,
                              int recording, u64 dvr_sec, u32 dy0, u32 dy1)
{
    if (side != 1 && side != 2) return;
    if (dy1 <= ANT_HUD_Y0 || dy0 >= (ANT_HUD_Y0 + ANT_HUD_H)) return;

    const u32 bx = (side == 1) ? 6u : (CANVAS_W - 6u - ANT_HUD_W);
    const u32 by = ANT_HUD_Y0;
    const u32 bw = ANT_HUD_W;
    const u32 bh = ANT_HUD_H;

    u32 act_mask = 0u;
    if (ant_sel >= 5u)      act_mask = (g_div_mask == 0x08u) ? 2u : (g_div_mask == 0x01u) ? 4u :
                                       (g_div_mask == 0x02u) ? 8u : 1u;  /* diversity: chain the hook is on */
    else if (ant_sel == 0u) act_mask = 1u << (auto_ant_idx & 3u);
    else                    act_mask = 1u << ((ant_sel - 1u) & 3u);

    const u32 col_bg     = 0xff09111au;
    const u32 col_border = 0xff1e3448u;
    const u32 col_div    = 0xff162838u;
    const u32 col_on     = cvbs_ok ? ((ant_sel >= 5u) ? 0xff28f29cu : 0xff2ae8ffu) : 0xffffb830u;
    const u32 col_glow   = cvbs_ok ? ((ant_sel >= 5u) ? 0xff126844u : 0xff105e70u) : 0xff6e4c14u;
    const u32 col_off    = 0xff273748u;
    const u32 col_body   = 0xff121f2cu;
    const u32 col_rim    = 0xff2f4a62u;

    /* Card backdrop, subtle 1 px border, top accent bar */
    px_fill_clip(dst, bx, by, bw, bh, col_bg, dy0, dy1);
    px_fill_clip(dst, bx, by, bw, 1u, col_border, dy0, dy1);
    px_fill_clip(dst, bx, by + bh - 1u, bw, 1u, col_border, dy0, dy1);
    px_fill_clip(dst, bx, by, 1u, bh, col_border, dy0, dy1);
    px_fill_clip(dst, bx + bw - 1u, by, 1u, bh, col_border, dy0, dy1);
    px_fill_clip(dst, bx + 1u, by + 1u, bw - 2u, 2u, cvbs_ok ? col_on : col_glow, dy0, dy1);

    /* Mode header */
    const char *hdr = (ant_sel >= 5u) ? "DIV 4CH" : ((ant_sel == 0u) ? "AUTO RX" : "FIX ANT");
    px_text_clip(dst, bx + 13u, by + 6u, hdr, col_on, dy0, dy1);
    px_fill_clip(dst, bx + 4u, by + 16u, bw - 8u, 1u, col_div, dy0, dy1);

    /* Stylized Goggles 3 top paddles: A2 (left) & A3 (right) */
    const u32 ax[2] = { bx + 15u, bx + 49u };
    for (u32 k = 0u; k < 2u; k++) {
        int on = (act_mask & (1u << k)) != 0u;
        if (on) {
            /* Radiating RF wave arcs above active paddle */
            px_fill_clip(dst, ax[k] - 2u, by + 19u, 8u, 1u, col_glow, dy0, dy1);
            px_fill_clip(dst, ax[k] - 3u, by + 20u, 1u, 1u, col_glow, dy0, dy1);
            px_fill_clip(dst, ax[k] + 6u, by + 20u, 1u, 1u, col_glow, dy0, dy1);
            px_fill_clip(dst, ax[k] - 1u, by + 21u, 6u, 1u, col_on,   dy0, dy1);
            px_fill_clip(dst, ax[k] - 1u, by + 24u, 6u, 15u, col_glow, dy0, dy1);
        }
        px_fill_clip(dst, ax[k] + 1u, by + 23u, 2u, 1u,  on ? col_on : col_off, dy0, dy1);
        px_fill_clip(dst, ax[k],      by + 24u, 4u, 15u, on ? col_on : col_off, dy0, dy1);
    }
    /* Coherent MRC bridge indicator between A2 & A3 in DUAL mode */
    if (ant_sel >= 5u) {
        for (u32 xx = ax[0] + 6u; xx + 2u < ax[1]; xx += 4u)
            px_fill_clip(dst, xx, by + 31u, 2u, 1u, col_glow, dy0, dy1);
        px_fill_clip(dst, bx + 33u, by + 29u, 2u, 5u, col_on, dy0, dy1);
        px_fill_clip(dst, bx + 31u, by + 31u, 6u, 1u, col_on, dy0, dy1);
    }

    /* Stylized Goggles visor silhouette (48x18 at bx+10, by+39) with nose bridge notch */
    px_fill_clip(dst, bx + 11u, by + 39u, 46u, 1u,  col_rim,  dy0, dy1);
    px_fill_clip(dst, bx + 10u, by + 40u, 48u, 16u, col_body, dy0, dy1);
    px_fill_clip(dst, bx + 10u, by + 40u, 1u,  16u, col_rim,  dy0, dy1);
    px_fill_clip(dst, bx + 57u, by + 40u, 1u,  16u, col_rim,  dy0, dy1);
    px_fill_clip(dst, bx + 11u, by + 56u, 19u, 1u,  col_rim,  dy0, dy1);
    px_fill_clip(dst, bx + 38u, by + 56u, 19u, 1u,  col_rim,  dy0, dy1);
    /* Nose bridge cutout */
    px_fill_clip(dst, bx + 30u, by + 54u, 8u,  3u,  col_bg,   dy0, dy1);
    px_fill_clip(dst, bx + 31u, by + 53u, 6u,  1u,  col_rim,  dy0, dy1);
    px_fill_clip(dst, bx + 30u, by + 54u, 1u,  2u,  col_rim,  dy0, dy1);
    px_fill_clip(dst, bx + 37u, by + 54u, 1u,  2u,  col_rim,  dy0, dy1);

    /* Internal patch antennas inside visor: R0 (left) & R1 (right) */
    const u32 rx[2] = { bx + 15u, bx + 41u };
    for (u32 k = 0u; k < 2u; k++) {
        int on = (act_mask & (1u << (k + 2u))) != 0u;
        u32 rim_c = on ? col_on : col_off;
        u32 in_c  = on ? col_glow : 0xff080f16u;
        px_fill_clip(dst, rx[k],      by + 44u, 12u, 8u, rim_c, dy0, dy1);
        px_fill_clip(dst, rx[k] + 1u, by + 45u, 10u, 6u, in_c,  dy0, dy1);
        if (on) px_fill_clip(dst, rx[k] + 3u, by + 47u, 6u, 2u, col_on, dy0, dy1);
    }

    px_fill_clip(dst, bx + 4u, by + 60u, bw - 8u, 1u, col_div, dy0, dy1);

    /* Four live antenna status rows (A2, A3, R0, R1) with 6-segment signal meter */
    static const char *const anames[4] = { "A2", "A3", "R0", "R1" };
    s32 bars_active = (sig_db + 96) / 11;
    if (bars_active < 1) bars_active = 1;
    if (bars_active > 6) bars_active = 6;
    if (!cvbs_ok && sig_db <= -85) bars_active = 1;
    u32 bar_col = (bars_active <= 1) ? 0xffff4848u : ((bars_active <= 2) ? 0xffffb830u : col_on);

    for (u32 k = 0u; k < 4u; k++) {
        u32 ry = by + 64u + k * 11u;
        int on = (act_mask & (1u << k)) != 0u;
        if (on) px_fill_clip(dst, bx + 3u, ry - 1u, bw - 6u, 9u, 0xff0f2330u, dy0, dy1);
        px_fill_clip(dst, bx + 6u, ry + 1u, 4u, 5u, on ? col_on : 0xff1e2d3bu, dy0, dy1);
        px_text_clip(dst, bx + 13u, ry, anames[k], on ? 0xffeef8ffu : 0xff4f6478u, dy0, dy1);
        for (s32 b = 0; b < 6; b++) {
            u32 sx = bx + 30u + (u32)b * 5u;
            u32 sh = (u32)(2 + (b * 5) / 6); /* stepped ascending bars: 2..6 px tall */
            u32 sy = ry + 6u - sh;
            u32 sc = (on && b < bars_active) ? bar_col : 0xff152230u;
            px_fill_clip(dst, sx, sy, 4u, sh, sc, dy0, dy1);
        }
    }

    /* Footer divider + compact REC or channel/RSSI readout */
    px_fill_clip(dst, bx + 4u, by + 108u, bw - 8u, 1u, col_div, dy0, dy1);
    if (recording) {
        u32 mm = (u32)((dvr_sec / 60ULL) % 100ULL);
        u32 ss = (u32)(dvr_sec % 60ULL);
        char rb[16];
        rb[0] = 'R'; rb[1] = 'E'; rb[2] = 'C'; rb[3] = ' ';
        rb[4] = (char)('0' + (mm / 10u)); rb[5] = (char)('0' + (mm % 10u));
        rb[6] = ':';
        rb[7] = (char)('0' + (ss / 10u)); rb[8] = (char)('0' + (ss % 10u));
        rb[9] = 0;
        px_fill_clip(dst, bx + 3u, by + 110u, bw - 6u, 11u, 0xff3b0b0bu, dy0, dy1);
        if ((dvr_sec & 1ULL) == 0ULL) px_fill_clip(dst, bx + 5u, by + 113u, 4u, 5u, 0xffff3838u, dy0, dy1);
        px_text_clip(dst, bx + 11u, by + 112u, rb, 0xffffd8d8u, dy0, dy1);
    } else {
        char ft[24], *fp = ft;
        fp = buf_str(fp, band_lbl);
        fp = buf_u64(fp, ch_num);
        fp = buf_str(fp, " ");
        fp = buf_s64(fp, sig_db);
        fp = buf_str(fp, "dB");
        px_text_clip(dst, bx + 7u, by + 112u, ft, cvbs_ok ? 0xff8ab4ccu : 0xff6a7f92u, dy0, dy1);
    }
}
static void render_live_video_band(u32 freq_mhz, const char *band_lbl, u32 ch_num,
                                   s32 sig_db, u32 ant_sel, u32 hsync_score,
                                   u32 seq, int cvbs_ok, const s8 *bb, u32 nbytes,
                                   int strip_idx, int num_strips)
{
    const int is_strip = (num_strips > 1) ? 1 : 0;
    const int is_first = (!is_strip || strip_idx == 0) ? 1 : 0;
    const int is_last  = (!is_strip || strip_idx >= num_strips - 1) ? 1 : 0;

    u64 tnow = now_us();
    if (is_last) {
        /* per-field software latency: freshest sample in hand -> publish */
        u64 cw = g_cap_wake_us;
        if (cw && tnow > cw) {
            u32 ms = (u32)((tnow - cw) / 1000ULL);
            if (ms < 2000u) {          /* ignore absurd outliers (startup / relock) */
                g_lat_ms_sum += ms; g_lat_ms_n++;
                if (ms > g_lat_ms_max) g_lat_ms_max = ms;
            }
        }
        if (g_fps_win_us == 0ULL) {
            g_fps_win_us = tnow;
            g_fps_win_cnt = 1u;
        } else {
            g_fps_win_cnt++;
            u64 dt = tnow - g_fps_win_us;
            if (dt >= 1000000ULL) {
                g_live_fps = (u32)((g_fps_win_cnt * 1000000ULL + (dt >> 1)) / dt);
                g_lat_ms_avg_pub = g_lat_ms_n ? (g_lat_ms_sum / g_lat_ms_n) : 0u;
                g_lat_ms_max_pub = g_lat_ms_max;
                g_lat_ms_sum = 0u; g_lat_ms_n = 0u; g_lat_ms_max = 0u;
                g_fps_win_us = tnow;
                g_fps_win_cnt = 0u;
            }
        }
    }

    /* Always render live video into slot 0 so rolling quarter-field strips [0..90), [90..180),
     * [180..270), [270..360) coexist seamlessly in disjoint raster memory regions (zero tear!). */
    /* four antennas: whole pictures, each into the slot the display is not reading (sdr-view reads in place) */
    const u32 slot = g_tg_hook > 0 ? (g_shm_slot ^ 1u) : 0u;
    u32 *dst = shm_acquire_slot_buf(slot);
    u32 dy0 = 0u, dy1 = CANVAS_H;
    if (is_strip) {
        u32 band_h = CANVAS_H / (u32)num_strips;
        dy0 = (u32)strip_idx * band_h;
        dy1 = is_last ? CANVAS_H : ((u32)(strip_idx + 1) * band_h);
    }

    if (cvbs_ok) {
        if (g_tg_hook > 0) tgv_blit(dst, (int)CANVAS_W, g_aspect_16_9, (int)dy0, (int)dy1);
        else fm_cvbs_blit_band_640x360_aspect(&g_demod, dst, (int)CANVAS_W, g_aspect_16_9, (int)dy0, (int)dy1);
    } else {
        /* Authentic real-time FM-demodulated analog static (respecting 4:3 vs 16:9) */
        u32 x0 = g_aspect_16_9 ? 0u : 80u;
        u32 x1 = g_aspect_16_9 ? CANVAS_W : (CANVAS_W - 80u);
        u32 mask = 0u;
        if (nbytes >= 262144u) mask = 262143u;
        else if (nbytes >= 131072u) mask = 131071u;
        else if (nbytes >= 65536u) mask = 65535u;
        else if (nbytes >= 32768u) mask = 32767u;
        u32 base_off = (seq * 9973u) & mask;
        for (u32 y = dy0; y < dy1; y++) {
            u32 *row = dst + y * CANVAS_W;
            for (u32 x = 0; x < x0; x++) row[x] = 0xff000000u;
            u32 row_off = (base_off + y * 983u) & mask;
            if (bb && mask) {
                for (u32 x = x0; x < x1; x++) {
                    s32 s = (s32)bb[(row_off + x) & mask];
                    s32 v = 128 + ((s * 3) >> 1);
                    if (v < 0) v = 0; else if (v > 255) v = 255;
                    u32 g = (u32)v;
                    row[x] = 0xff000000u | (g << 16) | (g << 8) | g;
                }
            } else {
                for (u32 x = x0; x < x1; x++) row[x] = 0xff101010u;
            }
            for (u32 x = x1; x < CANVAS_W; x++) row[x] = 0xff000000u;
        }
    }

    const int show_banner = __atomic_load_n(&g_show_banner, __ATOMIC_RELAXED) ? 1 : 0;
    const int clean_dvr   = !__atomic_load_n(&g_osd_rec, __ATOMIC_RELAXED) &&
                            (__atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE) ||
                             __atomic_load_n(&g_live_on, __ATOMIC_ACQUIRE));
    if (is_first && clean_dvr)                    /* the picture, before anything is drawn on it */
        for (u32 i = 0u; i < 16u * CANVAS_W; i++) g_dvr_top[i] = dst[i];
    const int ant_hud     = __atomic_load_n(&g_ant_hud, __ATOMIC_RELAXED);
    const int recording   = __atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE) ? 1 : 0;
    const int side_hud    = (!g_aspect_16_9 && (ant_hud == 1 || ant_hud == 2)) ? ant_hud : 0;

    static int s_prev_side_hud = -1;
    int hud_layout_changed = (side_hud != s_prev_side_hud);
    if (hud_layout_changed) {
        s_prev_side_hud = side_hud;
        if (!g_aspect_16_9) {
            /* Wipe both side HUD regions in SHM before sflags flips so sdr-view never copies stale pixels */
            px_fill_clip(dst, 0u,   ANT_HUD_Y0 - 2u, 80u, ANT_HUD_H + 4u, 0xff000000u, 0u, CANVAS_H);
            px_fill_clip(dst, 560u, ANT_HUD_Y0 - 2u, 80u, ANT_HUD_H + 4u, 0xff000000u, 0u, CANVAS_H);
        }
    }

    /* Draw 4:3 pillarbox Antenna Visual cleanly clipped to [dy0..dy1) (or full HUD on layout change) */
    u64 dvr_sec = (recording && g_dvr_start_us > 0ULL && tnow > g_dvr_start_us)
                      ? ((tnow - g_dvr_start_us) / 1000000ULL) : 0ULL;
    if (side_hud) {
        draw_ant_hud_band(dst, side_hud, ant_sel, g_auto_ant_idx, sig_db, band_lbl, ch_num,
                          cvbs_ok, recording, dvr_sec,
                          hud_layout_changed ? 0u : dy0,
                          hud_layout_changed ? CANVAS_H : dy1);
    }

    /* Draw optional compact top OSD strip (16 px) on top strip or full-frame updates */
    if (is_first && show_banner) {
        px_fill_buf(dst, 0, 0, CANVAS_W, 16, 0xff08121c);
        char hud[128], *p = hud;
        p = buf_str(p, "ANALOG ");
        p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
        p = buf_str(p, " "); p = buf_u64(p, freq_mhz);
        if (g_finetune_nf != 0) {
            p = buf_str(p, g_finetune_nf > 0 ? "+" : "");
            p = buf_s64(p, g_finetune_nf);
        }
        p = buf_str(p, "M ");
        p = buf_s64(p, sig_db); p = buf_str(p, "dBm ");
        if (ant_sel == 0u) {
            p = buf_str(p, "AUTO:"); p = buf_str(p, ant_chain_name(g_auto_ant_idx));
        } else if (ant_sel >= 5u) {
            p = buf_str(p, "DIV:");
            p = buf_str(p, (g_div_mask == 0x08u) ? "ANT3" : (g_div_mask == 0x01u) ? "RX0" : (g_div_mask == 0x02u) ? "RX1" : "ANT2");
        } else {
            p = buf_str(p, ant_chain_name(ant_sel - 1u));
        }
        p = buf_str(p, g_aspect_16_9 ? " 16:9 " : " 4:3 ");
        if (cvbs_ok && g_tg_hook > 0) {
            p = buf_str(p, tgv_pal() ? "PAL 20M " : "NTSC 20M ");
            p = buf_str(p, "4ANT ");
            if (g_live_fps > 0u) { p = buf_u64(p, g_live_fps); p = buf_str(p, "FPS"); }
        } else if (cvbs_ok) {
            p = buf_str(p, g_demod.detected_std == CVBS_STD_PAL ? "PAL " : "NTSC ");
            p = buf_str(p, g_bw20_on ? "20M " : "10M ");
            if (g_demod.video_mode == CVBS_VMODE_FAST_BW) {
                p = buf_str(p, "FAST ");
            } else if (g_demod.video_mode == CVBS_VMODE_QUALITY) {
                p = buf_str(p, g_demod.color_locked ? "QLT " : "BW ");
            } else {
                p = buf_str(p, g_demod.color_locked ? "RAW " : "BW ");
            }
            if (g_live_fps > 0u) { p = buf_u64(p, g_live_fps); p = buf_str(p, "FPS"); }
        } else {
            if (g_video_mode == 1) p = buf_str(p, "FAST ");
            if (g_live_fps > 0u) { p = buf_u64(p, g_live_fps); p = buf_str(p, "FPS | "); }
            p = buf_str(p, "NO SIGNAL | HOLD UP: MENU");
        }
        px_text_buf(dst, 8, 5, hud, cvbs_ok ? 0xffe8f7ff : 0xff9ec0d8);
    }
    /* Keep REC pill visible when recording (if top bar hidden and side HUD not already showing it) */
    if (is_first && recording && (show_banner || !side_hud)) {
        u32 mm = (u32)((dvr_sec / 60ULL) % 100ULL);
        u32 ss = (u32)(dvr_sec % 60ULL);
        char rb[24];
        rb[0] = 'R'; rb[1] = 'E'; rb[2] = 'C'; rb[3] = ' ';
        rb[4] = (char)('0' + (mm / 10u)); rb[5] = (char)('0' + (mm % 10u));
        rb[6] = ':';
        rb[7] = (char)('0' + (ss / 10u)); rb[8] = (char)('0' + (ss % 10u));
        rb[9] = 0;
        px_fill_buf(dst, 562, 2, 74, 12, 0xff400a0a);
        if ((dvr_sec & 1ULL) == 0ULL) px_fill_buf(dst, 566, 5, 6, 6, 0xffff3838);
        px_text_buf(dst, 576, 5, rb, 0xffffd8d8);
    }
    if (is_last) {
        dvr_submit_frame(dst, clean_dvr, side_hud);
    }
    /* SHM flags:
     *   bit 0: 4:3 pillarboxed
     *   bit 1: rolling multi-strip beam-racing active
     *   bit 2: live signal is 59.94 Hz NTSC (sticky to the last locked standard: no OLED timing flicker)
     *   bit 3: locked field-complete marker (only when cvbs_ok so Genlock never hunts on snow!)
     *   bit 4: left 4:3 pillarbox hosts live Antenna HUD
     *   bit 5: right 4:3 pillarbox hosts live Antenna HUD */
    int std_ntsc = g_tg_hook > 0 ? !tgv_pal() : cvbs_ok ? ((g_demod.detected_std == CVBS_STD_NTSC) ? 1 : 0)
                           : (g_locked_ntsc ? 1 : 0);
    u32 sflags = (g_aspect_16_9 ? 0u : 1u) |
                 (is_strip ? 2u : 0u) |
                 (std_ntsc ? 4u : 0u) |
                 ((cvbs_ok && is_last) ? 8u : 0u) |
                 ((side_hud == 1) ? 16u : 0u) |
                 ((side_hud == 2) ? 32u : 0u);
    shm_commit_draw_buf_band(slot, 1u, freq_mhz, sig_db, ant_sel, hsync_score,
                             seq, dy0, dy1, sflags);
}

static void render_live_video_canvas(u32 freq_mhz, const char *band_lbl, u32 ch_num,
                                     s32 sig_db, u32 ant_sel, u32 hsync_score,
                                     u32 seq, int cvbs_ok, const s8 *bb, u32 nbytes)
{
    render_live_video_band(freq_mhz, band_lbl, ch_num, sig_db, ant_sel, hsync_score,
                           seq, cvbs_ok, bb, nbytes, 0, 1);
}

static void render_canvas(u32 mode, u32 freq_mhz, const char *band_lbl, u32 ch_num,
                          s32 sig_db, u32 ant_sel, u32 hsync_score, u32 seq, int use_cvbs)
{
    g_canvas.hdr.magic       = SDR_CANVAS_MAGIC;
    g_canvas.hdr.w           = CANVAS_W;
    g_canvas.hdr.h           = CANVAS_H;
    g_canvas.hdr.seq         = seq;
    g_canvas.hdr.mode        = mode;
    g_canvas.hdr.freq_mhz    = freq_mhz;
    g_canvas.hdr.signal_db   = sig_db;
    g_canvas.hdr.ant_sel     = ant_sel;
    g_canvas.hdr.hsync_score = hsync_score;

    if (use_cvbs) {
        fm_cvbs_blit_640x360_aspect(&g_demod, g_canvas.pixels, (int)CANVAS_W, g_aspect_16_9);
        px_fill(0, 0, CANVAS_W, 24, 0xd0102434);
        px_fill(0, 23, CANVAS_W, 1, 0xff2fd3c8);
        char hud[128], *p = hud;
        p = buf_str(p, "ODJI SDR ");
        p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
        p = buf_str(p, " "); p = buf_u64(p, freq_mhz); p = buf_str(p, "M | ");
        p = buf_s64(p, sig_db); p = buf_str(p, "dBm | ");
        p = buf_str(p, g_demod.detected_std == CVBS_STD_PAL ? "PAL " : "NTSC ");
        p = buf_str(p, g_demod.color_locked ? "CLR " : "BW ");
        p = buf_str(p, g_aspect_16_9 ? "16:9 | H" : "4:3 | H");
        p = buf_u64(p, g_demod.hsync_count);
        p = buf_str(p, " V"); p = buf_u64(p, g_demod.vsync_count);
        px_text(8, 8, hud, 0xffe8f7ff);
        write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &g_canvas, sizeof(g_canvas));
        return;
    }

    /* Background */
    px_fill(0, 0, CANVAS_W, CANVAS_H, 0xff08121a);

    /* Top HUD bar (24 px) */
    px_fill(0, 0, CANVAS_W, 24, 0xff102434);
    px_fill(0, 23, CANVAS_W, 1, 0xff2fd3c8);
    char hud[128], *p = hud;
    p = buf_str(p, "ODJI SPARROW2 SDR | ");
    p = buf_str(p, mode == 2 ? "SCANNING " : (mode == 1 ? "ANALOG " : "DIGITAL "));
    p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
    p = buf_str(p, " "); p = buf_u64(p, freq_mhz); p = buf_str(p, " MHZ | ");
    p = buf_s64(p, sig_db); p = buf_str(p, " DBM | ");
    p = buf_str(p, ant_sel == 2 ? "ANT3" : (ant_sel == 1 ? "ANT2" : "AUTO"));
    p = buf_str(p, " | SYNC "); p = buf_u64(p, hsync_score);
    px_text(8, 8, hud, 0xffe8f7ff);

    /* Left top: 256-bin live RF Spectrum (x=12..524, y=32..148 -> 512x116) */
    px_fill(12, 32, 512, 116, 0xff050c12);
    for (u32 gy = 48; gy < 148; gy += 24) px_fill(12, gy, 512, 1, 0xff142636);
    px_fill(12 + 256, 32, 1, 116, 0xff244056); /* center freq marker */
    for (u32 i = 0; i < 256; i++) {
        u32 v = g_psd_db[i]; if (v > 100u) v = 100u;
        u32 pk = g_psd_peak[i]; if (pk > 100u) pk = 100u;
        u32 h  = (v * 110u) / 100u;
        u32 hp = (pk * 110u) / 100u;
        u32 x  = 12u + i * 2u;
        if (h > 0) px_fill(x, 146u - h, 2, h, 0xff2fd3c8);
        px_fill(x, 146u - hp, 2, 2, 0xffb6ff3b);
    }
    px_text(16, 35, "LIVE 15.36 MSPS RF SPECTRUM (ANT2/3)", 0xff7de3ff);

    /* Left bottom: 120-row scrolling RF Waterfall (x=12..524, y=156..276) */
    for (u32 r = 0; r < 120u; r++) {
        u32 src_r = (g_wf_row + 120u - 1u - r) % 120u;
        u32 *dst = &g_canvas.pixels[(156u + r) * CANVAS_W + 12u];
        for (u32 i = 0; i < 256u; i++) {
            u32 col = thermal_color(g_waterfall[src_r][i]);
            dst[i * 2u] = col;
            dst[i * 2u + 1u] = col;
        }
    }
    px_text(16, 159, "WATERFALL", 0xffe8f7ff);

    /* Bottom strip: Demodulated FM Baseband Scope (x=12..524, y=284..352) */
    px_fill(12, 284, 512, 68, 0xff050c12);
    px_fill(12, 318, 512, 1, 0xff142636);
    for (u32 i = 0; i < 512u; i++) {
        s32 y = 318 - ((s32)g_fm_scope[i] * 28) / 128;
        if (y < 286) y = 286;
        if (y > 350) y = 350;
        g_canvas.pixels[(u32)y * CANVAS_W + 12u + i] = 0xffb6ff3b;
    }
    px_text(16, 287, "FM VIDEO DISCRIMINATOR BASEBAND", 0xff7c93a3);

    /* Right column: 5.8 GHz Raceband R1-R8 Live Channel Scanner Bars (x=532..632, y=32..352) */
    px_fill(532, 32, 100, 320, 0xff0c1a26);
    px_text(538, 38, "RACEBAND R1-R8", 0xffb6ff3b);
    for (u32 c = 0; c < 8u; c++) {
        u32 y = 56u + c * 36u;
        char lbl[16], *lp = lbl;
        lp = buf_str(lp, "R"); lp = buf_u64(lp, c + 1u);
        lp = buf_str(lp, " "); lp = buf_u64(lp, BAND_FREQ[4][c]);
        u32 col_txt = (BAND_FREQ[4][c] == freq_mhz) ? 0xffb6ff3b : 0xffe8f7ff;
        px_text(538, y, lbl, col_txt);
        /* Signal bar */
        s32 db = g_scan_db[4][c];
        if (db == 0) db = -105;
        s32 norm = db + 110;
        if (norm < 2) norm = 2;
        if (norm > 80) norm = 80;
        u32 bw = (u32)((norm * 86) / 80);
        u32 bcol = g_scan_hit[4][c] ? 0xffb6ff3b : 0xff2fd3c8;
        px_fill(538, y + 12u, 86, 10, 0xff142838);
        px_fill(538, y + 12u, bw, 10, bcol);
    }

    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &g_canvas, sizeof(g_canvas));
}

static void save_canvas_ppm(const char *path)
{
    s64 fd = sys_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    const char *hdr = "P6\n640 360\n255\n";
    sys_write((int)fd, hdr, slen(hdr));
    static u8 row_rgb[CANVAS_W * 3u];
    for (u32 y = 0; y < CANVAS_H; y++) {
        for (u32 x = 0; x < CANVAS_W; x++) {
            u32 p = g_canvas.pixels[y * CANVAS_W + x];
            row_rgb[x * 3u + 0u] = (u8)((p >> 16) & 0xffu);
            row_rgb[x * 3u + 1u] = (u8)((p >> 8)  & 0xffu);
            row_rgb[x * 3u + 2u] = (u8)(p & 0xffu);
        }
        sys_write((int)fd, row_rgb, sizeof(row_rgb));
    }
    sys_close((int)fd);
}

/* ---- Build 88-bit hex scan_mask matching analog_menu.c (11 bands x 8 channels) ---- */
static void update_scan_mask_hex(void)
{
    static const char H[] = "0123456789abcdef";
    /* analog_menu.c checks bit (b*8 + c) from LSB of the hex string (22 hex digits = 88 bits) */
    for (int nib = 21; nib >= 0; nib--) {
        u32 v = 0;
        for (int k = 0; k < 4; k++) {
            int bit = nib * 4 + k;
            int b = bit / 8;
            int c = bit % 8;
            if (b < 11 && c < 8 && g_scan_hit[b][c]) v |= (1u << k);
        }
        g_scan_mask_hex[21 - nib] = H[v & 0xfu];
    }
    g_scan_mask_hex[22] = 0;
}

/* ---- Write atomic /data/local/tmp/odji/analog.status ---- */
static void write_analog_status(int link, s32 signal_db, u32 frames, u32 uptime_s)
{
    char buf[512], *p = buf;
    s32 tc = read_soc_temp_c();
    p = buf_str(p, "link=");      p = buf_u64(p, (u64)(link ? 1 : 0)); p = buf_str(p, "\n");
    p = buf_str(p, "armed=0\n");
    p = buf_str(p, "radio_analog="); p = buf_u64(p, (u64)(g_rf_hooked ? 1 : 0)); p = buf_str(p, "\n");
    p = buf_str(p, "signal_db="); p = buf_s64(p, signal_db);           p = buf_str(p, "\n");
    p = buf_str(p, "rx_bw_mhz="); p = buf_u64(p, g_bw20_on ? 20u : 10u); p = buf_str(p, "\n");
    p = buf_str(p, "rx_bw20_pair="); p = buf_u64(p, g_bw20_on ? (g_bw20_base == 0u ? 23u : 1u) : 0u);
    p = buf_str(p, "\n");
    p = buf_str(p, "temp_c=");    p = buf_s64(p, tc);                  p = buf_str(p, "\n");
    p = buf_str(p, "frames=");    p = buf_u64(p, frames);              p = buf_str(p, "\n");
    p = buf_str(p, "live_fps=");  p = buf_u64(p, g_live_fps);          p = buf_str(p, "\n");
    p = buf_str(p, "lat_ms_avg="); p = buf_u64(p, g_lat_ms_avg_pub);   p = buf_str(p, "\n");
    p = buf_str(p, "lat_ms_max="); p = buf_u64(p, g_lat_ms_max_pub);   p = buf_str(p, "\n");
    p = buf_str(p, "uptime_s=");  p = buf_u64(p, uptime_s);            p = buf_str(p, "\n");
    p = buf_str(p, "recording="); p = buf_u64(p, (u64)(__atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE) ? 1 : 0)); p = buf_str(p, "\n");
    p = buf_str(p, "die=");       p = buf_str(p, g_rf_hooked ? "Sparrow2-Analog-RX\n" : "Stock-O4-Digital\n");
    p = buf_str(p, "air_model=Sparrow2-Internal-SDR\n");
    p = buf_str(p, "air_sw=");    p = buf_str(p, g_rf_hooked ? "s2-volatile-rx\n" : "stock-o4\n");
    p = buf_str(p, "air_hw=Sparrow2-RXDFE\n");
    p = buf_str(p, "scan_mask="); p = buf_str(p, g_scan_mask_hex);     p = buf_str(p, "\n");
    p = buf_str(p, "tuned_band="); p = buf_u64(p, g_pub_band);         p = buf_str(p, "\n");
    p = buf_str(p, "tuned_ch=");   p = buf_u64(p, g_pub_ch);           p = buf_str(p, "\n");
    p = buf_str(p, "scan_seq=");   p = buf_u64(p, g_scans_done);         p = buf_str(p, "\n");
    p = buf_str(p, "radio_lost="); p = buf_u64(p, g_radio_lost_us ? 1u : 0u); p = buf_str(p, "\n");
    p = buf_str(p, "radio_tries="); p = buf_u64(p, g_radio_tries);       p = buf_str(p, "\n");
    write_file_atomic(PATH_ANALOG_TMP, PATH_ANALOG_ST, buf, (size_t)(p - buf));
}

/* ---- Process raw auto-shifted int8 I/Q field 100% on E3T Cortex-A55 (ZERO M7 FM math!) ---- */
static u32 g_nolock_streak = 0;
static u32 g_poor_streak   = 0;
/* RFIC RX gain steps (register r25, r21 stays 0x7c), lowest gain first. The hook's own 14-step table
 * jumps from 0x08 to 0x0e (12..20 dB, measured on air); 0x09..0x0c fill that hole in 2..3.5 dB steps
 * (0x0d is the same gain as 0x0c). The steps go to the hook as raw values (0x80 | r25).
 * g_gain_db: attenuation against the stock search gain 0x16, measured below 0x0e, 2 dB per step above. */
#define GAIN_N     18
#define GAIN_STOCK 16
static const u8 g_gain_r25[GAIN_N] = {
    0x00u, 0x02u, 0x04u, 0x06u, 0x08u, 0x09u, 0x0au, 0x0bu, 0x0cu,
    0x0eu, 0x0fu, 0x10u, 0x11u, 0x12u, 0x13u, 0x14u, 0x16u, 0x17u
};
static const s8 g_gain_db[GAIN_N] = {
    39, 36, 33, 30, 26, 24, 22, 20, 17,
    14, 12, 10, 8, 6, 4, 2, 0, -2
};
static volatile s32 g_rf_gain_mode = 0;  /* 0=AUTO, 1=LOW, 2=MED, 3=HIGH, 4=MAX, 100..117=exact idx */
static volatile s32 g_rf_gain_idx  = GAIN_STOCK; /* index into g_gain_r25 */
static u32          g_agc_hi_streak  = 0u;
static u32          g_agc_low_streak = 0u;

static volatile int   g_bb_active;   /* (defined below) stream worker running: the gain goes out with its requests */
static void apply_rf_gain_idx(int fd, s32 idx)
{
    if (idx < 0) idx = 0;
    if (idx > GAIN_N - 1) idx = GAIN_N - 1;
    if (__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE)) {
        /* A command between two pipelined stream requests gets its answer mixed into the stream
         * data ("stream FAILED at hdrbad", no picture until the next mode switch). */
        g_rf_gain_idx = idx;
        char lbuf[80], *lp = lbuf;
        lp = buf_str(lp, "[sdr] HW RFIC gain -> idx="); lp = buf_u64(lp, (u64)idx);
        lp = buf_str(lp, " (in-stream, fixed)\n");
        sys_write(1, lbuf, (size_t)(lp - lbuf));
        return;
    }
    if (fd >= 0) {
        struct odji_rsp rsp;
        u32 res[4] = {0};
        if (s2_cmd(fd, CMD_SET_RX_GAIN, 0x80000000u | (0x7cu << 8) | (u32)g_gain_r25[idx], 0u, 0u, 0u,
                   &rsp, res, sizeof(res), 1000) == 0) {
            g_rf_gain_idx = idx;
            char lbuf[128], *lp = lbuf;
            lp = buf_str(lp, "[sdr] HW RFIC gain -> idx="); lp = buf_u64(lp, (u64)idx);
            lp = buf_str(lp, " r21=0x"); lp = buf_hex16(lp, res[0]);
            lp = buf_str(lp, " r25=0x"); lp = buf_hex16(lp, res[1]);
            lp = buf_str(lp, " tpls=");  lp = buf_u64(lp, res[2]);
            lp = buf_str(lp, " rb=0x");  lp = buf_hex16(lp, res[3]);
            *lp++ = '\n';
            sys_write(1, lbuf, (size_t)(lp - lbuf));
        }
    }
}
static int g_pol_locked    = 0;
static u64 g_last_good_us  = 0;
static s32 g_ant_scores[4] = { -1000, -1000, -1000, -1000 };
static volatile u32 g_ant_probe_rem = 4u; /* Sweep all 4 G3 RX chains on fresh lock */
static volatile u32 g_ant_probe_idx = 0u;

static int rxdfe_ticks(int fd, u32 out[4])
{
    struct odji_rsp rsp;
    for (u32 c = 0u; c < 4u; c++) {
        u32 v = 0u;
        if (s2_cmd(fd, CMD_R32, 0x520410b8u + (c << 12), 1u, 0, 0, &rsp, &v, 4u, 1000) != 0) return -1;
        out[c] = v;
    }
    return 0;
}

/* Switch the hook to bw=5 and find the RXDFE pair L1C clocks at 20 MHz. It alternates between
 * RXDFE0/1 and RXDFE2/3 across bring-ups, and only the ticking pair delivers DMA data. */
static int bw20_apply(int fd)
{
    struct odji_rsp rsp;
    u32 rb = 0u;
    if (s2_cmd(fd, CMD_SET_BW, 5u, 0, 0, 0, &rsp, &rb, 4u, 3000) != 0 || rsp.status != 0u) return -1;
    for (u32 t = 0u; t < 20u; t++) {
        u32 a[4], b[4];
        sleep_ms(100);
        if (rxdfe_ticks(fd, a) != 0) return -1;
        sleep_ms(5);
        if (rxdfe_ticks(fd, b) != 0) return -1;
        int live01 = (a[0] != b[0]) && (a[1] != b[1]);
        int live23 = (a[2] != b[2]) && (a[3] != b[3]);
        if (live01 || live23) {
            g_bw20_base = live23 ? 0u : 2u;
            for (u32 i = 0u; i < 4u; i++) g_ant_scores[i] = -1000;
            g_ant_probe_idx = 0u;
            g_bw20_on = 1;
            return 0;
        }
    }
    return -1;
}
static int g_last_std_applied = -1;

static s32 process_raw_iq_field_i8(const s8 *iq8, u32 nbytes, u32 pk_iq, u32 ant_mode,
                                   u32 chain_used, u32 *out_hsync, int *out_cvbs_ok)
{
    u32 nsamps = nbytes >> 1; /* 2 bytes (I:s8, Q:s8) per complex sample */
    if (!g_demod_inited) {
        fm_cvbs_init(&g_demod, 15360000u, 1);
        g_demod.invert_fm = g_invert_fm;
        g_demod_inited = 1;
        g_nolock_streak = 0;
        g_poor_streak   = 0;
        g_last_std_applied = -1;
    } else if (g_demod.invert_fm != g_invert_fm) {
        g_demod.invert_fm = g_invert_fm;
    }
    if (g_last_std_applied != g_std_override) {
        cvbs_std_t st = (g_std_override == 1) ? CVBS_STD_NTSC :
                        (g_std_override == 2) ? CVBS_STD_PAL  : CVBS_STD_AUTO;
        fm_cvbs_set_standard(&g_demod, st);
        g_last_std_applied = g_std_override;
    }

    /* Align each disjoint 20.0 ms raw I/Q capture to exact V-sync vertical line on E3T */
    int vend = fm_cvbs_find_vsync_end_iq8(iq8, nsamps, g_demod.invert_fm);
    int field_lines = (g_demod.detected_std == CVBS_STD_PAL) ? 312 : 262;
    float l_samp = (g_demod.detected_std == CVBS_STD_PAL)
                       ? (15360000.0f / 15625.0f)
                       : (15360000.0f / 15734.2657f);
    int start_line = 0;
    if (vend > 0) {
        int lines_before = (int)((float)vend / l_samp + 0.5f);
        start_line = (field_lines + 5 - lines_before) % field_lines;
        if (start_line < 0) start_line += field_lines;
    }
    fm_cvbs_begin_disjoint_field(&g_demod, start_line);

    u32 h_before = g_demod.hsync_count;
    u32 c_before = g_demod.color_lines_count;
    /* Full float32 complex DC removal + envelope click blanking + atan2f FM demod + PAL/NTSC color on E3T! */
    fm_cvbs_process_i8(&g_demod, iq8, nsamps);
    u32 h_gain   = g_demod.hsync_count - h_before;
    u32 clr_gain = g_demod.color_lines_count - c_before;

    /* Populate baseband scope preview */
    for (u32 k = 0; k < 512u && (k * 8u) < nbytes; k++) {
        g_fm_scope[k] = iq8[k * 8u];
    }

    int cvbs_ok = (h_gain >= 35u) ? 1 : 0;
    /* True video quality score: rewards locked H-sync + color, penalizes clipping clicks! */
    s32 click_pen = (s32)(g_demod.click_rate * 400.0f);
    s32 qscore = (s32)h_gain * 4 + (s32)clr_gain * 2 - click_pen;
    if (chain_used < 4u) g_ant_scores[chain_used] = qscore;

    if (ant_mode == 0u && g_ant_probe_rem > 0u) {
        /* 4-chain quality sweep: pick the chain with the cleanest H-sync + lowest clipping! */
        u32 rem = g_ant_probe_rem - 1u;
        g_ant_probe_rem = rem;
        if (rem == 0u) {
            u32 best_i = g_auto_ant_idx & 3u;
            s32 best_s = g_ant_scores[best_i];
            for (u32 i = 0u; i < 4u; i++) {
                if (g_ant_scores[i] > best_s) {
                    best_s = g_ant_scores[i];
                    best_i = i;
                }
            }
            g_auto_ant_idx = best_i;
            g_poor_streak = 0u;
        }
    }

    if (cvbs_ok) {
        g_nolock_streak = 0;
        g_pol_locked = 1;
        g_last_good_us = now_us();
        if (ant_mode == 0u && g_ant_probe_rem == 0u) {
            if (qscore < 320 && pk_iq >= 200u) {
                if (++g_poor_streak >= 6u) {
                    g_poor_streak = 0u;
                    for (u32 i = 0u; i < 4u; i++) g_ant_scores[i] = -1000;
                    g_ant_probe_idx = 0u;
                    g_ant_probe_rem = 4u;
                }
            } else {
                g_poor_streak = 0u;
            }
        }
    } else if (pk_iq >= 200u) {
        g_nolock_streak++;
        if ((!g_pol_locked && (g_nolock_streak % 2u) == 0u) ||
            (g_pol_locked  && (g_nolock_streak >= 8u && (g_nolock_streak % 4u) == 0u))) {
            g_invert_fm ^= 1;
            g_demod.invert_fm = g_invert_fm;
        }
        if (ant_mode == 0u && g_ant_probe_rem == 0u && (g_nolock_streak % 4u) == 0u) {
            for (u32 i = 0u; i < 4u; i++) g_ant_scores[i] = -1000;
            g_ant_probe_idx = 0u;
            g_ant_probe_rem = 4u;
        }
    }

    if (out_cvbs_ok) *out_cvbs_ok = cvbs_ok;
    if (out_hsync) {
        u32 sc = h_gain > 100u ? 100u : h_gain;
        *out_hsync = sc;
    }

    s32 dbm = -112 + approx_20log10(pk_iq * 4u + 1u) - 10;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

/* Fast Raceband R1-R8 scan (~0.35 s) used on initial Analog entry when default channel is empty */
static int quick_scan_raceband(int fd, u32 *io_band, u32 *io_ch, u32 *io_freq)
{
    struct odji_rsp rsp;
    u32 rms_vals[8] = {0};
    u32 best_rms = 0, best_c = 0;
    for (u32 c = 0; c < 8u; c++) {
        u32 nf = mhz_to_nf(BAND_FREQ[4][c]);
        if (!nf) continue;
        u32 res[8] = {0};
        if (s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof(res), 2500) == 0) {
            u32 r = res[4] > res[6] ? res[4] : res[6]; /* max(ANT2, ANT3) x100 */
            rms_vals[c] = r;
            if (r > best_rms) { best_rms = r; best_c = c; }
        }
    }
    /* Compute median noise floor across R1..R8 */
    u32 sorted[8];
    for (u32 i = 0; i < 8u; i++) sorted[i] = rms_vals[i];
    for (u32 i = 0; i < 8u; i++) {
        for (u32 j = i + 1u; j < 8u; j++) {
            if (sorted[j] < sorted[i]) { u32 t = sorted[i]; sorted[i] = sorted[j]; sorted[j] = t; }
        }
    }
    u32 med = sorted[4];
    if (best_rms >= med * 2u + 450u) {
        *io_band = 4u;
        *io_ch   = best_c + 1u;
        *io_freq = BAND_FREQ[4][best_c];
        char msg[128], *mp = msg;
        mp = buf_str(mp, "s2_sdr_daemon: auto-locked active VTX on R");
        mp = buf_u64(mp, best_c + 1u);
        mp = buf_str(mp, " ("); mp = buf_u64(mp, *io_freq);
        mp = buf_str(mp, " MHz, rms="); mp = buf_u64(mp, best_rms / 100u);
        mp = buf_str(mp, " vs med="); mp = buf_u64(mp, med / 100u);
        mp = buf_str(mp, ")\n");
        out_str(msg);
        return 1;
    }
    return 0;
}

/* ---- Unroll wrapped circular DMA snapshot in-place if needed ---- */
static __attribute__((unused)) void unroll_iq_buf(u32 nbytes, u32 st_reg)
{
    if ((st_reg & 1u) == 0u || nbytes < 16u) return;
    u32 base_dst = 0x731d8000u;
    if (st_reg <= base_dst) return;
    u32 off = (st_reg - base_dst) & ~7u;
    if (off == 0u || off >= nbytes) return;
    /* Shift via spare half of g_demod_iq or chunked temp swap in stack? Rotate cleanly in 4 KiB blocks */
    static u8 rot_tmp[0x001e0000u];
    u32 tail = nbytes - off;
    const u8 *src = g_iq_buf;
    for (u32 i = 0; i < tail; i++) rot_tmp[i] = src[off + i];
    for (u32 i = 0; i < off; i++)  rot_tmp[tail + i] = src[i];
    for (u32 i = 0; i < nbytes; i++) g_iq_buf[i] = rot_tmp[i];
}

/* ---- Process live I/Q buffer: FFT + Waterfall + FM Discriminator + FM-CVBS Video + RSSI ---- */
static s32 process_iq_frame(const u8 *raw, u32 nbytes, u32 ant_sel, int single_ant,
                            u32 *out_hsync, int *out_cvbs_ok)
{
    u32 npairs = nbytes / 8u;
    if (npairs < 512u) {
        if (out_hsync) *out_hsync = 0;
        if (out_cvbs_ok) *out_cvbs_ok = 0;
        return -110;
    }
    const s16 *s = (const s16 *)raw;

    /* Measure RMS & DC on first 4096 samples */
    u32 n_meas = npairs < 4096u ? npairs : 4096u;
    s64 si2 = 0, sq2 = 0, si3 = 0, sq3 = 0;
    for (u32 k = 0; k < n_meas; k++) {
        si2 += s[4u * k + 0u]; sq2 += s[4u * k + 1u];
        si3 += s[4u * k + 2u]; sq3 += s[4u * k + 3u];
    }
    s32 mi2 = (s32)(si2 / (s64)n_meas), mq2 = (s32)(sq2 / (s64)n_meas);
    s32 mi3 = (s32)(si3 / (s64)n_meas), mq3 = (s32)(sq3 / (s64)n_meas);
    u64 e2 = 0, e3 = 0;
    for (u32 k = 0; k < n_meas; k++) {
        s32 di2 = s[4u * k + 0u] - mi2, dq2 = s[4u * k + 1u] - mq2;
        s32 di3 = s[4u * k + 2u] - mi3, dq3 = s[4u * k + 3u] - mq3;
        e2 += (u64)(di2 * di2 + dq2 * dq2);
        e3 += (u64)(di3 * di3 + dq3 * dq3);
    }
    u32 rms2 = isqrt32((u32)((e2 * 100ULL) / n_meas)); /* x10 */
    u32 rms3 = isqrt32((u32)((e3 * 100ULL) / n_meas));
    u32 use_a3 = single_ant ? 0u : ((ant_sel == 2u) || (ant_sel == 0u && rms3 > rms2));
    u32 off = use_a3 ? 2u : 0u;
    s32 mi = use_a3 ? mi3 : mi2, mq = use_a3 ? mq3 : mq2;
    u32 rms_x10 = use_a3 ? rms3 : rms2;

    /* Run real-time FM-CVBS demodulator on single-antenna un-duplicated 15.36 MSPS stream */
    int cvbs_ok = 0;
    if (single_ant && npairs <= 245760u && rms_x10 >= 800u) {
        if (!g_demod_inited) {
            fm_cvbs_init(&g_demod, 15360000u, 1);
            g_demod_inited = 1;
        }
        s64 full_si = 0, full_sq = 0;
        for (u32 k = 0; k < npairs; k++) {
            full_si += s[4u * k + 0u];
            full_sq += s[4u * k + 1u];
        }
        s32 fmi = (s32)(full_si / (s64)npairs);
        s32 fmq = (s32)(full_sq / (s64)npairs);
        for (u32 k = 0; k < npairs; k++) {
            s32 vi = (s32)s[4u * k + 0u] - fmi;
            s32 vq = (s32)s[4u * k + 1u] - fmq;
            if (vi >  32767) vi =  32767; else if (vi < -32768) vi = -32768;
            if (vq >  32767) vq =  32767; else if (vq < -32768) vq = -32768;
            g_demod_iq[2u * k + 0u] = (s16)vi;
            g_demod_iq[2u * k + 1u] = (s16)vq;
        }
        u32 h_before = g_demod.hsync_count;
        fm_cvbs_process_i16(&g_demod, g_demod_iq, npairs);
        u32 h_gain = g_demod.hsync_count - h_before;
        if (h_gain >= 20u || (g_demod.hsync_locked && g_demod.hsync_count >= 50u)) {
            cvbs_ok = 1;
        }
    }
    if (out_cvbs_ok) *out_cvbs_ok = cvbs_ok;

    /* Averaged 256-point FFT across up to 16 non-overlapping blocks */
    u32 nblks = npairs / 256u;
    if (nblks > 16u) nblks = 16u;
    u64 psd_acc[256];
    mset(psd_acc, 0, sizeof(psd_acc));
    for (u32 b = 0; b < nblks; b++) {
        s32 re[256], im[256];
        for (u32 k = 0; k < 256u; k++) {
            u32 idx = b * 256u + k;
            /* Hann window: (1 - cos(2*pi*k/256))/2 */
            s32 w = (32768 - (s32)lut_cos(k)) >> 1; /* 0..32767 */
            re[k] = (((s32)s[4u * idx + off]     - mi) * w) >> 11;
            im[k] = (((s32)s[4u * idx + off + 1] - mq) * w) >> 11;
        }
        fft256(re, im);
        for (u32 k = 0; k < 256u; k++) {
            u32 sk = (k + 128u) & 255u; /* fftshift */
            psd_acc[sk] += (u64)((s64)re[k] * re[k] + (s64)im[k] * im[k]);
        }
    }
    for (u32 k = 0; k < 256u; k++) {
        u32 pavg = (u32)(psd_acc[k] / (nblks ? nblks : 1u));
        u32 mag  = isqrt32(pavg);
        u32 db   = (u32)approx_20log10(mag + 1u);
        if (db > 100u) db = 100u;
        g_psd_db[k] = db;
        if (db > g_psd_peak[k]) g_psd_peak[k] = db;
        else if (g_psd_peak[k] > 0) g_psd_peak[k]--;
        u32 wf = (db * 255u) / 85u;
        g_waterfall[g_wf_row][k] = (u8)(wf > 255u ? 255u : wf);
    }
    g_wf_row = (g_wf_row + 1u) % 120u;

    /* Fast FM discriminator over 2048 samples -> 512-pt decimated baseband scope + H-sync score */
    u32 n_fm = npairs < 2048u ? npairs : 2048u;
    s32 pi = s[off] - mi, pq = s[off + 1u] - mq;
    u32 sync_dips = 0;
    for (u32 k = 1u; k < n_fm; k++) {
        s32 ci = s[4u * k + off] - mi, cq = s[4u * k + off + 1u] - mq;
        s32 f  = fast_fm_discrim(pi, pq, ci, cq);
        pi = ci; pq = cq;
        if (f < -75) sync_dips++;
        if ((k & 3u) == 0u && (k >> 2) < 512u) g_fm_scope[k >> 2] = (s8)f;
    }
    if (out_hsync) {
        if (cvbs_ok) {
            u32 sc = g_demod.hsync_count > 100u ? 100u : g_demod.hsync_count;
            *out_hsync = sc;
        } else {
            u32 sc = (sync_dips * 100u) / 160u;
            *out_hsync = sc > 100u ? 100u : sc;
        }
    }

    /* Calibrated dBm estimate: rms_x10=30 (rms=3.0 noise floor) -> ~-102 dBm, rms=1000 -> -52 dBm */
    s32 dbm = -112 + approx_20log10(rms_x10 + 1u) - 10;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

/* Live scan progress card rendered directly into zero-copy SHM so the screen never freezes! */
static u32 g_scan_seq = 1u;
static void render_scan_progress(u32 done, u32 total, u32 cur_b, u32 cur_c, u32 cur_mhz,
                                 u32 best_b, u32 best_c, s32 best_db)
{
    u32 slot = 0u;
    u32 *dst = shm_acquire_draw_buf(&slot);

    px_fill_buf(dst, 0, 0, CANVAS_W, CANVAS_H, 0xff08121c);
    {
        s64 ui = sys_open(PATH_DJAI_UI, O_RDONLY, 0);
        if (ui >= 0) {                          /* the djAI menu shows the scan: plain canvas only */
            sys_close((int)ui);
            shm_commit_draw_buf(slot, 2u, cur_mhz, best_db, 0u, 0u, ++g_scan_seq);
            return;
        }
    }
    px_fill_buf(dst, 110, 112, 420, 136, 0xff102436);
    px_fill_buf(dst, 110, 112, 420, 2, 0xff2fd3c8);
    px_fill_buf(dst, 110, 246, 420, 2, 0xff2fd3c8);
    px_fill_buf(dst, 110, 112, 2, 136, 0xff2fd3c8);
    px_fill_buf(dst, 528, 112, 2, 136, 0xff2fd3c8);

    px_text_buf(dst, 132, 128, "AUTO SCANNING 5.8 GHZ ANALOG CHANNELS", 0xffe8f7ff);
    char l1[96], *p = l1;
    p = buf_str(p, "CHECKING ");
    p = buf_str(p, BAND_NAMES[cur_b]); p = buf_u64(p, cur_c + 1u);
    p = buf_str(p, " "); p = buf_u64(p, cur_mhz); p = buf_str(p, " MHZ   (");
    p = buf_u64(p, done); p = buf_str(p, " / "); p = buf_u64(p, total); p = buf_str(p, ")");
    px_text_buf(dst, 132, 152, l1, 0xff7de3ff);

    /* Progress bar */
    px_fill_buf(dst, 132, 174, 376, 16, 0xff061018);
    u32 pw = total ? (done * 372u) / total : 0u;
    if (pw > 372u) pw = 372u;
    if (pw > 0u) px_fill_buf(dst, 134, 176, pw, 12, 0xff2fd3c8);

    char l2[96], *q = l2;
    q = buf_str(q, "STRONGEST: ");
    q = buf_str(q, BAND_NAMES[best_b]); q = buf_u64(q, best_c + 1u);
    q = buf_str(q, " "); q = buf_u64(q, BAND_FREQ[best_b][best_c]);
    q = buf_str(q, " MHZ  "); q = buf_s64(q, best_db); q = buf_str(q, " DBM");
    px_text_buf(dst, 132, 206, l2, 0xffb6ff3b);
    px_text_buf(dst, 132, 224, "TUNING AUTOMATICALLY WHEN DONE...", 0xff9ec0d8);

    shm_commit_draw_buf(slot, 2u, cur_mhz, best_db, 0u, 0u, ++g_scan_seq);
}

/* The radio was reset (no transmitter, see g_radio_tries): say so instead of a frozen picture.
 * wait_s = seconds until the radio is switched back; 0 = switching now. */
static void render_radio_lost(u32 freq_mhz, u32 wait_s)
{
    u32 slot = 0u;
    u32 *dst = shm_acquire_draw_buf(&slot);
    px_fill_buf(dst, 0, 0, CANVAS_W, CANVAS_H, 0xff08121c);
    px_fill_buf(dst, 100, 120, 440, 120, 0xff102436);
    px_fill_buf(dst, 100, 120, 440, 2, 0xffe0a030);
    px_fill_buf(dst, 100, 238, 440, 2, 0xffe0a030);
    px_fill_buf(dst, 100, 120, 2, 120, 0xffe0a030);
    px_fill_buf(dst, 538, 120, 2, 120, 0xffe0a030);
    char l1[64], *p = l1;
    p = buf_str(p, "NO TRANSMITTER ON "); p = buf_u64(p, freq_mhz); p = buf_str(p, " MHZ");
    px_text_buf(dst, 124, 140, l1, 0xffe8f7ff);
    px_text_buf(dst, 124, 164, "THE RADIO WAS RESET BY THE GOGGLES.", 0xff9ec0d8);
    char l2[64], *q = l2;
    if (wait_s) { q = buf_str(q, "SWITCHING IT BACK TO ANALOG IN "); q = buf_u64(q, wait_s); q = buf_str(q, " S"); }
    else q = buf_str(q, "SWITCHING IT BACK TO ANALOG NOW...");
    px_text_buf(dst, 124, 184, l2, 0xff7de3ff);
    px_text_buf(dst, 124, 212, "SWITCH YOUR QUAD ON - OR HOLD UP FOR THE MENU", 0xffb6ff3b);
    shm_commit_draw_buf(slot, 2u, freq_mhz, -110, 0u, 0u, ++g_scan_seq);
}

/* ---- Live hardware 5.8 GHz channel scan (common=A,B,E,F,R,H | all=all 11 bands) ---- */
/* The djAI menu asked to call the scan off? to_dji: the scan was started over the DJI
 * home, so no picture afterwards (the radio stays analog, the menu comes back). */
static int scan_stop_asked(int *to_dji)
{
    char b[16];
    s64 sf = sys_open(PATH_SCAN_STOP, O_RDONLY, 0);
    if (sf < 0) return 0;
    s64 n = sys_read((int)sf, b, sizeof(b) - 1);
    sys_close((int)sf);
    sys_unlink(PATH_SCAN_STOP);
    if (n < 0) n = 0;
    b[n] = 0;
    *to_dji = starts_with(b, "menu") || starts_with(b, "digital");   /* no picture after it */
    return 1;
}

static void write_scan_now(u32 done, u32 total, u32 b, u32 c, u32 bb, u32 bc, s32 bdb)
{
    char t[96], *p = t;
    p = buf_u64(p, done); p = buf_str(p, " "); p = buf_u64(p, total); p = buf_str(p, " ");
    p = buf_u64(p, b);    p = buf_str(p, " "); p = buf_u64(p, c);     p = buf_str(p, " ");
    p = buf_u64(p, bb);   p = buf_str(p, " "); p = buf_u64(p, bc);    p = buf_str(p, " ");
    p = buf_s64(p, bdb);  p = buf_str(p, "\n");
    write_file_atomic("/tmp/djai-scan.tmp", PATH_SCAN_NOW, t, (size_t)(p - t));
}

static u32 run_live_scan(int fd, int scan_all, u32 *out_best_b, u32 *out_best_c, s32 *out_best_db,
                         int *out_stopped, int *out_to_dji)
{
    *out_stopped = 0;
    *out_to_dji = 0;
    struct odji_rsp rsp;
    u32 rb = 0;
    /* Set 10 MHz BW (bw=4, 15.36 MSPS) for optimal 8 MHz analog channel selectivity */
    s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, &rsp, &rb, 4u, 3000);

    mset(g_scan_rms, 0, sizeof(g_scan_rms));
    mset(g_scan_db,  0, sizeof(g_scan_db));
    mset(g_scan_hit, 0, sizeof(g_scan_hit));

    static char report[8192];
    char *rp = report;
    rp = buf_str(rp, "# ODJI Sparrow2 Live 5 GHz Hardware Channel Scan\n");
    rp = buf_str(rp, "# band ch freq_mhz nf_hex rms2 rms3 pk2 pk3 est_dbm hit\n");

    u32 total_ch = 0u;
    for (u32 b = 0; b < 11u; b++) {
        if (!scan_all && b >= 5u && b != 9u) continue;
        for (u32 c = 0; c < 8u; c++) {
            if (mhz_to_nf(BAND_FREQ[b][c]) != 0u) total_ch++;
        }
    }

    u32 scanned = 0;
    u32 rms_list[88];
    u32 best_rms = 0, best_b = 4, best_c = 0;
    s32 best_db = -110;

    for (u32 b = 0; b < 11u && !*out_stopped; b++) {
        if (!scan_all && b >= 5u && b != 9u) continue; /* common: A,B,E,F,R + H */
        for (u32 c = 0; c < 8u; c++) {
            u32 mhz = BAND_FREQ[b][c];
            u32 nf  = mhz_to_nf(mhz);
            if (nf == 0u) continue;
            if (scan_stop_asked(out_to_dji)) { *out_stopped = 1; break; }
            write_scan_now(scanned, total_ch, b, c, best_b, best_c, best_db);
            u32 res[8] = {0};
            if (s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof(res), 4000) != 0)
                continue;
            u32 rms = res[4] > res[6] ? res[4] : res[6]; /* max(ANT2, ANT3) x100 */
            s32 dbm = -112 + approx_20log10((rms / 10u) + 1u) - 10;
            if (dbm < -115) dbm = -115;
            if (dbm > -20)  dbm = -20;
            g_scan_rms[b][c] = rms;
            g_scan_db[b][c]  = dbm;
            if (scanned < 88u) rms_list[scanned] = rms;
            scanned++;
            if (rms > best_rms) { best_rms = rms; best_b = b; best_c = c; best_db = dbm; }
            if (scanned == 1u || (scanned & 1u) == 0u || scanned == total_ch) {
                render_scan_progress(scanned, total_ch, b, c, mhz, best_b, best_c, best_db);
            }
        }
    }

    sys_unlink(PATH_SCAN_NOW);
    if (*out_stopped) {                   /* called off: nothing found, the old channel stays */
        out_str("SCAN CALLED OFF by the djAI menu\n");
        return scanned;
    }

    /* Simple bubble sort to find median noise floor RMS */
    for (u32 i = 0; i < scanned; i++) {
        for (u32 j = i + 1; j < scanned; j++) {
            if (rms_list[j] < rms_list[i]) {
                u32 t = rms_list[i]; rms_list[i] = rms_list[j]; rms_list[j] = t;
            }
        }
    }
    u32 med_rms = scanned ? rms_list[scanned / 2u] : 350u;
    u32 thresh  = med_rms * 2u + 400u; /* > +6 dB over median noise floor */

    u32 hits = 0;
    for (u32 b = 0; b < 11u; b++) {
        for (u32 c = 0; c < 8u; c++) {
            if (g_scan_rms[b][c] == 0u) continue;
            if (g_scan_rms[b][c] >= thresh) { g_scan_hit[b][c] = 1u; hits++; }
            u32 nf = mhz_to_nf(BAND_FREQ[b][c]);
            rp = buf_str(rp, BAND_NAMES[b]); rp = buf_str(rp, " ");
            rp = buf_u64(rp, c + 1u);        rp = buf_str(rp, " ");
            rp = buf_u64(rp, BAND_FREQ[b][c]); rp = buf_str(rp, " 0x");
            rp = buf_hex16(rp, nf);          rp = buf_str(rp, " ");
            rp = buf_u64(rp, g_scan_rms[b][c] / 100u); rp = buf_str(rp, ".");
            if ((g_scan_rms[b][c] % 100u) < 10u) rp = buf_str(rp, "0");
            rp = buf_u64(rp, g_scan_rms[b][c] % 100u); rp = buf_str(rp, " ");
            rp = buf_s64(rp, g_scan_db[b][c]); rp = buf_str(rp, " ");
            rp = buf_u64(rp, g_scan_hit[b][c]); rp = buf_str(rp, "\n");
        }
    }
    update_scan_mask_hex();
    write_file_atomic(ODJI_DIR "/scan-results.txt.tmp", PATH_SCAN_TXT, report, (size_t)(rp - report));

    if (out_best_b) *out_best_b = best_b;
    if (out_best_c) *out_best_c = best_c;
    if (out_best_db) *out_best_db = best_db;

    char summary[160], *sp = summary;
    sp = buf_str(sp, "SCAN DONE: ch="); sp = buf_u64(sp, scanned);
    sp = buf_str(sp, " hits="); sp = buf_u64(sp, hits);
    sp = buf_str(sp, " med_rms="); sp = buf_u64(sp, med_rms / 100u);
    sp = buf_str(sp, " best="); sp = buf_str(sp, BAND_NAMES[best_b]); sp = buf_u64(sp, best_c + 1u);
    sp = buf_str(sp, "("); sp = buf_u64(sp, BAND_FREQ[best_b][best_c]); sp = buf_str(sp, "MHz ");
    sp = buf_s64(sp, best_db); sp = buf_str(sp, "dBm) mask="); sp = buf_str(sp, g_scan_mask_hex);
    sp = buf_str(sp, "\n");
    out_str(summary);
    return scanned;
}

/* ---- Run on-device volatile RF switcher script (/vendor/odji or /data/local/tmp/odji) ---- */
static int run_rf_switch(const char *action)
{
    const char *script = PATH_RF_SWITCH;
    s64 vfd = sys_open(PATH_RF_SWITCH_V, O_RDONLY, 0);
    if (vfd >= 0) {
        sys_close((int)vfd);
        script = PATH_RF_SWITCH_V;
    }
    s64 pid = sc6(SYS_clone, (u64)SIGCHLD, 0, 0, 0, 0, 0);
    if (pid < 0) return -1;
    if (pid == 0) {
        const char *argv[4];
        argv[0] = "/system/bin/sh";
        argv[1] = script;
        argv[2] = action;
        argv[3] = NULL;
        const char *envp[2];
        envp[0] = "PATH=/system/bin:/vendor/bin:/vendor/odji:/data/local/tmp";
        envp[1] = NULL;
        sc6(SYS_execve, (u64)argv[0], (u64)argv, (u64)envp, 0, 0, 0);
        sc6(SYS_exit_group, 127, 0, 0, 0, 0, 0);
    }
    int status = 0;
    for (;;) {
        s64 w = sc6(SYS_wait4, (u64)pid, (u64)&status, 0, 0, 0, 0);
        if (w == -4) continue; /* EINTR */
        if (w < 0) return -1;
        break;
    }
    return ((status & 0x7f) == 0) ? ((status >> 8) & 0xff) : -1;
}

static int probe_hook_live(int *fdp)
{
    struct odji_rsp rsp;
    u32 pinfo[8] = {0};
    if (*fdp < 0) *fdp = open_sparrow2_bulk10();
    if (*fdp < 0) return 0;
    if (s2_cmd(*fdp, CMD_PING, 0, 0, 0, 0, &rsp, pinfo, sizeof(pinfo), 250) == 0) {
        g_rf_hooked = 1;
        return 1;
    }
    out_str("[sdr] hook PING failed -> hook not answering\n");
    close_sparrow2_bulk10(*fdp);
    *fdp = -1;
    g_rf_hooked = 0;
    return 0;
}

static int ensure_analog_rf_ex(int *fdp, int keep_menu)
{
    if (probe_hook_live(fdp)) return 0;
    /* Hide analog-menu overlay so user sees the centered volatile RF setup popup cleanly */
    if (!keep_menu) sys_unlink(PATH_ANALOG_ON);
    out_str("s2_sdr_daemon: running on-device volatile Analog RF setup...\n");
    int rc = run_rf_switch("setup");
    if (rc != 0) {
        err_str("s2_sdr_daemon: volatile Analog RF setup failed\n");
        g_rf_hooked = 0;
        return -1;
    }
    if (probe_hook_live(fdp)) {
        out_str("s2_sdr_daemon: volatile Analog RF online\n");
        return 0;
    }
    err_str("s2_sdr_daemon: post-setup ping failed\n");
    g_rf_hooked = 0;
    return -1;
}

/* With the djAI menu the switch happens behind the open menu: it stays open and says so. */
static int djai_ui_here(void)
{
    s64 ui = sys_open(PATH_DJAI_UI, O_RDONLY, 0);
    if (ui < 0) return 0;
    sys_close((int)ui);
    return 1;
}

static int ensure_analog_rf(int *fdp) { return ensure_analog_rf_ex(fdp, djai_ui_here()); }

/* Bandwidth and channel onto a radio that was just switched to analog; the nf tuned, 0 = none. */
static u32 analog_tune_fresh(int fd, u32 freq_mhz, struct odji_rsp *rsp)
{
    u32 rb = 0u, tres[2] = {0};
    s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, rsp, &rb, 4u, 3000);
    u32 nf = g_nf_override ? g_nf_override : mhz_to_nf(freq_mhz);
    if (nf && !g_nf_override && g_finetune_nf != 0) {
        u32 fnf = (u32)((s32)nf + g_finetune_nf);
        if (fnf >= 0x08ecu && fnf <= 0x0adfu) nf = fnf;
    }
    if (nf) s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, rsp, tres, sizeof(tres), 3000);
    return nf;
}

static void revert_to_stock_digital(int *fdp)
{
    sys_unlink(PATH_ANALOG_ON);
    shm_close_digital();
    if (*fdp >= 0) {
        close_sparrow2_bulk10(*fdp);
        *fdp = -1;
    }
    out_str("s2_sdr_daemon: reverting Sparrow2 to stock DJI O4 digital RF...\n");
    run_rf_switch("revert");
    g_rf_hooked = 0;
}

static void load_analog_conf(u32 *band, u32 *ch, u32 *freq, u32 *ant)
{
    static char buf[2048];
    {
        s64 bf = sys_open(PATH_RXBW10, O_RDONLY, 0);
        g_rx_bw20 = (bf >= 0) ? 0 : 1;
        if (bf >= 0) sys_close((int)bf);
    }
    s64 fd = sys_open(PATH_ANALOG_CONF, O_RDONLY, 0);
    if (fd < 0) return;
    s64 n = sys_read((int)fd, buf, sizeof(buf) - 1);
    sys_close((int)fd);
    if (n <= 0) return;
    buf[n] = 0;
    char *line = buf;
    while (*line) {
        char *nl = line;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char saved = *nl; *nl = 0;
        if (starts_with(line, "aspect=")) {
            int v = parse_dec(line + 7);
            g_aspect_16_9 = (v == 1 || v == 2) ? 1 : 0;
        } else if (starts_with(line, "banner=")) {
            int v = parse_dec(line + 7);
            __atomic_store_n(&g_show_banner, v ? 1 : 0, __ATOMIC_RELAXED);
        } else if (starts_with(line, "osd_rec=")) {
            __atomic_store_n(&g_osd_rec, parse_dec(line + 8) ? 1 : 0, __ATOMIC_RELAXED);
        } else if (starts_with(line, "ant_hud=")) {
            int v = parse_dec(line + 8);
            if (v < 0) v = 0;
            if (v > 2) v = 2;
            __atomic_store_n(&g_ant_hud, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "standard=")) {
            g_std_override = parse_dec(line + 9);
        } else if (starts_with(line, "video_mode=")) {
            const char *vv = line + 11;
            if (starts_with(vv, "fast") || starts_with(vv, "bw")) g_video_mode = 1;
            else if (starts_with(vv, "raw")) g_video_mode = 2;
            else if (starts_with(vv, "quality")) g_video_mode = 0;
            else {
                int v = parse_dec(vv);
                if (v >= 0 && v <= 2) g_video_mode = v;
            }
        } else if (starts_with(line, "antenna=")) {
            int v = parse_dec(line + 8);
            if (v >= 0 && v <= 8) *ant = (v >= 5) ? 5u : (u32)v;
        } else if (starts_with(line, "finetune=")) {
            int v = parse_dec(line + 9);
            if (v >= -2 && v <= 2) g_finetune_nf = v;
        } else if (starts_with(line, "band=")) {
            for (u32 bi = 0; bi < 11u; bi++)
                if (BAND_NAMES[bi][0] == line[5]) *band = bi;
        } else if (starts_with(line, "channel=")) {
            int v = parse_dec(line + 8);
            if (v >= 0 && v < 8) *ch = (u32)(v + 1);
        } else if (starts_with(line, "freq_mhz=")) {
            int v = parse_dec(line + 9);
            if (v >= 5470 && v <= 5970) *freq = (u32)v;
        }
        if (!saved) break;
        line = nl + 1;
        while (*line == '\n' || *line == '\r') line++;
    }
}

/* ---- Restore stock O4 digital scanning (<100 ms, no die reboot!) ---- */
static void __attribute__((unused)) restore_digital_mode(int fd)
{
    struct odji_rsp rsp;
    u32 rb = 0;
    s2_cmd(fd, CMD_RESTORE_DIGITAL, 0, 0, 0, 0, &rsp, &rb, 4u, 3000);
}

/* ---- Load persisted scan-results.txt so Raceband R1-R8 bars show immediately ---- */
static void load_saved_scan_results(void)
{
    static char buf[8192];
    s64 fd = sys_open(PATH_SCAN_TXT, O_RDONLY, 0);
    if (fd < 0) return;
    s64 n = sys_read((int)fd, buf, sizeof(buf) - 1);
    sys_close((int)fd);
    if (n <= 0) return;
    buf[n] = 0;
    char *line = buf;
    while (*line) {
        char *nl = line;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char saved = *nl; *nl = 0;
        if (line[0] && line[0] != '#') {
            int bi = -1;
            for (int b = 0; b < 11; b++) if (BAND_NAMES[b][0] == line[0]) { bi = b; break; }
            if (bi >= 0 && line[1] == ' ') {
                const char *p = line + 2;
                int ch = parse_dec(p);
                /* skip ch, freq, nf, rms -> parse est_dbm & hit */
                for (int f = 0; f < 4 && *p; f++) {
                    while (*p && *p != ' ') p++;
                    while (*p == ' ') p++;
                }
                s32 dbm = parse_dec(p);
                while (*p && *p != ' ') p++;
                while (*p == ' ') p++;
                int hit = parse_dec(p);
                if (ch >= 1 && ch <= 8) {
                    g_scan_db[bi][ch - 1] = dbm;
                    g_scan_hit[bi][ch - 1] = (u8)(hit ? 1 : 0);
                }
            }
        }
        if (!saved) break;
        line = nl + 1;
        while (*line == '\n' || *line == '\r') line++;
    }
    update_scan_mask_hex();
}

/* ---- Zero-Queue Lock-Free Streaming Ring + Rolling Half-Field Beam-Racing Pipeline (v9.0) ----
 * Sparrow2 streams continuous 8 KiB (0.53 ms!) FM-S8 chunks over USB 3.0 in ~41 ms warm epochs
 * (0 inter-field drain stalls, 0 command roundtrips inside an epoch, 0 CherryUSB deadlock risk).
 * USB thread writes every 2048 B (133 us!) async URB directly into a 1 MiB circular ring (g_bb_ring)
 * and wakes demod_worker_main at the EXACT packet completing each half-field (~10 ms PAL / ~8.3 ms NTSC).
 * ZERO 2-slot blocking FIFO -> ZERO stale queued fields -> ~25-35 ms glass-to-glass latency! */
#define FM_FIELD_PAL_B      315392u               /* 20.53 ms = 320.8 PAL lines (full 288 active + VBI!) */
#define FM_FIELD_NTSC_B     262144u               /* 17.07 ms = 268.5 NTSC lines (full 240 active + VBI!) */
#define FM_EPOCH_PAL_B      630784u               /* 41.07 ms = 2 PAL fields = 77x8192 B = 308x2048 B */
#define FM_EPOCH_NTSC_B     524288u               /* 34.13 ms = 2 NTSC fields = 64x8192 B = 256x2048 B */
#define RAW_IQ8_FIELD_BYTES 614400u
#define BB_RING_SZ          1048576u              /* 1 MiB = 68.3 ms @ 15.36 MSPS (> 3.3 PAL fields) */
#define BB_RING_MASK        (BB_RING_SZ - 1u)

static u8             g_bb_ring[BB_RING_SZ]       __attribute__((aligned(64)));
static u8             g_slice_buf[FM_FIELD_PAL_B] __attribute__((aligned(64)));
static u8             g_probe_buf[FM_FIELD_PAL_B] __attribute__((aligned(64)));
static volatile u64   g_bb_wr             = 0ULL;
static volatile u64   g_bb_epoch_start_wr = 0ULL;
/* Where the last stream began in the ring. When the next request reaches the hook too late, the hook
 * restarts at the live DMA edge and the samples in between are gone, unmarked: the field after such a
 * seam can sit on the wrong rows. Strips of a field that a seam crosses keep the old picture, and the
 * next field measures its V-sync (set-seam 0/1). */
static volatile u64   g_bb_seam_wr = 0ULL;
static volatile int   g_seam_guard = 1;
static volatile u64   g_bb_wake_target    = ~0ULL;
static volatile u64   g_bb_wake_ts_us     = 0ULL;
static volatile u64   g_bb_last_write_us  = 0ULL; /* unconditional: time of the most recent ring write (latency cap ref) */
static volatile u32   g_bb_wake_seq       = 0u;
static volatile u32   g_bb_epoch          = 0u;
static volatile u32   g_bb_pk_iq          = 0u;
static volatile u32   g_bb_overruns       = 0u;
static volatile u32   g_bb_ovr_total      = 0u;  /* sum of hook DMA-ring overruns (all streams) */
static volatile u32   g_bb_ovr_streams    = 0u;  /* streams that reported >= 1 overrun */
static volatile u32   g_bb_usb_ms         = 0u;
static volatile u32   g_bb_freq           = 5806u;
static volatile u32   g_bb_band           = 4u;
static volatile u32   g_bb_ch             = 5u;
static volatile u32   g_bb_ant            = 0u;
static volatile u32   g_bb_chain          = 3u;
static volatile u32   g_bb_vmode          = 0u;
static volatile u32   g_bb_reset_epoch    = 0u;
static volatile int   g_bb_active         = 0;
static volatile int   g_bb_pause_req      = 0;
static volatile u32   g_bb_paused         = 1u;
static int            g_usb_2k_framing    = 0;

static volatile u32   g_pipe_frames       = 0u;
static volatile u32   g_shm_seq_counter   = 0u;
static volatile s32   g_pipe_dbm          = -105;
static volatile u32   g_pipe_hsync        = 0u;
static volatile u64   g_pipe_t_start      = 0ULL;
static volatile int   g_locked_ntsc       = 0;
static volatile u32   g_last_pk_iq        = 0u;
static u8             g_worker_stack[65536u] __attribute__((aligned(16)));



static __attribute__((naked, noinline)) s64 spawn_worker_thread(void (*fn)(void), void *stack_top, u64 flags)
{
    __asm__ volatile(
        "sub x1, x1, #16\n\t"
        "str x0, [x1]\n\t"
        "mov x0, x2\n\t"
        "mov x2, #0\n\t"
        "mov x3, #0\n\t"
        "mov x4, #0\n\t"
        "mov x8, #220\n\t"
        "svc #0\n\t"
        "cbnz x0, 1f\n\t"
        "ldr x9, [sp]\n\t"
        "blr x9\n\t"
        "mov x0, #0\n\t"
        "mov x8, #93\n\t"
        "svc #0\n\t"
        "1:\n\t"
        "ret\n\t"
    );
}

/* ---- 3-Core Lock-Free Slice Worker Pool for E3T Quad Cortex-A55 ----
 * Splits TBC analysis, line rendering, Quality post-proc & NEON blit across 3 cores! */
static u8                       g_par_stack[2][65536u] __attribute__((aligned(16)));
static volatile u32             g_par_gen  = 0u;
static volatile u32             g_par_done[2] = { 0u, 0u };
static volatile int             g_par_rows = 0;
static volatile fm_cvbs_slice_fn g_par_fn  = NULL;
static void *volatile           g_par_ctx  = NULL;
static int                      g_par_ok   = 0;

static void futex_wait(volatile u32 *addr, u32 expected)
{
    sc6(SYS_futex, (u64)addr, (u64)FUTEX_WAIT_PRIVATE, (u64)expected, 0, 0, 0);
}

static void futex_wake(volatile u32 *addr, u32 count)
{
    sc6(SYS_futex, (u64)addr, (u64)FUTEX_WAKE_PRIVATE, (u64)count, 0, 0, 0);
}

/* DIAG: arrival jitter of the sample stream (stream thread only writes; the worker reads and clears).
 * Timer ticks of cntvct_el0, no syscall. gap = time between two pushes into the ring. */
static volatile u32 g_arr_gap_max_tk, g_arr_gap_n4, g_arr_gap_n8, g_arr_bnd_max_tk;
static u64 g_arr_last_tk;
static int g_arr_bnd;      /* next push is the first one of a new stream */

/* Holes (gap-fill marker runs) in absolute stream positions. Single writer: the stream thread. */
#define BB_HOLES 32u
static struct { u64 s, e; } g_bb_holes[BB_HOLES];
static volatile u32 g_bb_hole_n;          /* holes recorded so far (index = n % BB_HOLES) */
static volatile u64 g_bb_hole_open;       /* start + 1 of a hole that still runs at the ring head, else 0 */
static u32 g_bb_hole_total;               /* DIAG */

static inline int bb_is_mark(u8 b) { return (b == 0x7fu || b == 0x80u) ? 1 : 0; }
static inline int bb_mark8(const u8 *p)
{
    if (!bb_is_mark(p[0]) || (u8)(p[0] ^ p[1]) != 0xffu) return 0;
    return (p[2] == p[0] && p[3] == p[1] && p[4] == p[0] && p[5] == p[1] && p[6] == p[0] && p[7] == p[1]) ? 1 : 0;
}
static void bb_hole_record(u64 s, u64 e)
{
    u32 n = g_bb_hole_n;
    g_bb_holes[n % BB_HOLES].s = s;
    g_bb_holes[n % BB_HOLES].e = e;
    __atomic_store_n(&g_bb_hole_n, n + 1u, __ATOMIC_RELEASE);
    g_bb_hole_total++;
}
/* DMA gaps of the receiver since the last perf line */
static u32 perf_gaps(void)
{
    static u32 s_last;
    const u32 n = __atomic_load_n(&g_bb_hole_n, __ATOMIC_ACQUIRE);
    const u32 d = n - s_last;
    s_last = n;
    return d;
}
static void bb_ring_fill(u64 pos, u32 n, u8 v)
{
    for (u32 k = 0u; k < n; k++) g_bb_ring[(u32)((pos + k) & (u64)BB_RING_MASK)] = v;
}
/* Find marker runs in a chunk about to land at stream position wr. Returns the ranges to blank. */
static u32 bb_hole_scan(const u8 *src, u32 n, u64 wr, u32 pa[4], u32 pb[4])
{
    u32 np = 0u, i = 0u;
    u64 open = g_bb_hole_open;
    if (open) {
        while (i < n && bb_is_mark(src[i])) i++;
        pa[np] = 0u; pb[np] = i; np++;
        if (i >= n) return np;
        bb_hole_record(open - 1ULL, wr + i);
        __atomic_store_n(&g_bb_hole_open, 0ULL, __ATOMIC_RELEASE);
    }
    for (; i + 8u <= n && np < 4u; i += 64u) {
        if (!bb_mark8(src + i)) continue;
        u32 a = i, b = i + 8u;
        while (a > 0u && bb_is_mark(src[a - 1u])) a--;
        while (b < n && bb_is_mark(src[b])) b++;
        if (b < n && b - a < 256u) { i = b & ~63u; continue; }
        u64 hs = wr + a;
        if (a == 0u) {   /* the run may have started in the tail of the previous chunk */
            u32 back = 0u;
            while (back < 128u && hs > 0ULL && bb_is_mark(g_bb_ring[(u32)((hs - 1ULL) & (u64)BB_RING_MASK)])) { hs--; back++; }
            if (back) bb_ring_fill(hs, back, (u8)(g_fill_byte & 0xffu));
        }
        pa[np] = a; pb[np] = b; np++;
        if (b >= n) { __atomic_store_n(&g_bb_hole_open, hs + 1ULL, __ATOMIC_RELEASE); return np; }
        bb_hole_record(hs, wr + b);
        i = b & ~63u;
    }
    return np;
}

static void bb_ring_push(const u8 *src, u32 n)
{
    if (n == 0u) return;
    {
        u64 tk, frq;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(tk));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
        if (g_arr_last_tk) {
            u32 d = (u32)(tk - g_arr_last_tk);
            if (g_arr_bnd) { if (d > g_arr_bnd_max_tk) g_arr_bnd_max_tk = d; }
            else if (d > g_arr_gap_max_tk) g_arr_gap_max_tk = d;
            if ((u64)d * 250ULL > frq) g_arr_gap_n4++;
            if ((u64)d * 125ULL > frq) g_arr_gap_n8++;
        }
        g_arr_bnd = 0;
        g_arr_last_tk = tk;
    }
    u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_RELAXED);
    u32 hpa[4], hpb[4];
    const u32 hnp = g_gapfill ? bb_hole_scan(src, n, wr, hpa, hpb) : 0u;
    u32 off = (u32)(wr & (u64)BB_RING_MASK);
    u32 first = BB_RING_SZ - off;
    if (first > n) first = n;
    u8 *d0 = g_bb_ring + off;
    u32 k = 0u;
    if (((u64)d0 & 7u) == 0u && ((u64)src & 7u) == 0u) {
        for (; k + 8u <= first; k += 8u) *(u64 *)(d0 + k) = *(const u64 *)(src + k);
    }
    for (; k < first; k++) d0[k] = src[k];
    if (first < n) {
        u32 rem = n - first;
        const u8 *s1 = src + first;
        u8 *d1 = g_bb_ring;
        k = 0u;
        if (((u64)s1 & 7u) == 0u) {
            for (; k + 8u <= rem; k += 8u) *(u64 *)(d1 + k) = *(const u64 *)(s1 + k);
        }
        for (; k < rem; k++) d1[k] = s1[k];
    }
    for (u32 h = 0u; h < hnp; h++)
        if (hpb[h] > hpa[h]) bb_ring_fill(wr + hpa[h], hpb[h] - hpa[h], (u8)(g_fill_byte & 0xffu));
    u64 nwr = wr + (u64)n;
    __atomic_store_n(&g_bb_wr, nwr, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_last_write_us, now_us(), __ATOMIC_RELAXED); /* latency cap ref */
    u64 tgt = __atomic_load_n(&g_bb_wake_target, __ATOMIC_RELAXED);
    if (nwr >= tgt) {
        __atomic_store_n(&g_bb_wake_ts_us, now_us(), __ATOMIC_RELAXED);
        __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
        u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
        futex_wake(&g_bb_wake_seq, 1u);
    }
}

static void bb_ring_copy_out(u64 start_pos, u8 *dst, u32 len)
{
    u32 off = (u32)(start_pos & (u64)BB_RING_MASK);
    u32 first = BB_RING_SZ - off;
    if (first > len) first = len;
    const u8 *s0 = g_bb_ring + off;
    u32 k = 0u;
    if (((u64)s0 & 7u) == 0u && ((u64)dst & 7u) == 0u) {
        for (; k + 8u <= first; k += 8u) *(u64 *)(dst + k) = *(const u64 *)(s0 + k);
    }
    for (; k < first; k++) dst[k] = s0[k];
    if (first < len) {
        u32 rem = len - first;
        const u8 *s1 = g_bb_ring;
        u8 *d1 = dst + first;
        k = 0u;
        if (((u64)d1 & 7u) == 0u) {
            for (; k + 8u <= rem; k += 8u) *(u64 *)(d1 + k) = *(const u64 *)(s1 + k);
        }
        for (; k < rem; k++) d1[k] = s1[k];
    }
    const s32 ao = __atomic_load_n(&g_alt_off, __ATOMIC_RELAXED);
    if (ao) {
        s8 *d = (s8 *)(void *)dst;
        for (u32 i = 0u; i < len; i++) { s32 v = d[i] + ao; d[i] = (s8)(v > 127 ? 127 : v < -128 ? -128 : v); }
    }
}

static void bb_signal_epoch(int reset_demod)
{
    if (reset_demod) {
        u32 re = __atomic_load_n(&g_bb_reset_epoch, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_bb_reset_epoch, re, __ATOMIC_RELEASE);
    }
    u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_bb_epoch_start_wr, wr, __ATOMIC_RELEASE);
    u32 ep = __atomic_load_n(&g_bb_epoch, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_epoch, ep, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
}

static void bb_pause_worker(void)
{
    __atomic_store_n(&g_bb_pause_req, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_active, 0, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
    for (int i = 0; i < 400; i++) {
        if (__atomic_load_n(&g_bb_paused, __ATOMIC_ACQUIRE) != 0u) break;
        sleep_ms(1);
    }
}

static void bb_resume_worker(void)
{
    __atomic_store_n(&g_bb_pause_req, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_active, 1, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
}

/* Stream exact `total` bytes directly from USB 3.0 Bulk IN into g_bb_ring as EVERY 2048 B
 * (133 us!) async URB completes! Remembers 2048 B CherryUSB framing after first transfer so
 * subsequent epochs skip the sync probe and launch all 16 async URBs immediately! */
static s64 g_stream_fail_rc;   /* DIAG: errno of the failing IN read */
static u32 g_stream_fail_got;  /* DIAG: bytes received before it failed */
static int bulk_read_stream_to_ring(int fd, u32 total, u32 timeout_ms)
{
    u32 got = 0u;
    if (total >= 32768u && (total & 2047u) == 0u) {
        if (!g_usb_2k_framing) {
            s64 n0 = bulk_xfer(fd, EP_IN, g_async_buf[0], 65536u, timeout_ms);
            if (n0 < 0) return -1;
            if (n0 > 0) {
                u32 take = ((u32)n0 > total) ? total : (u32)n0;
                bb_ring_push(g_async_buf[0], take);
                got = take;
            }
            if (got >= total) return 0;
            if (n0 == 2048) g_usb_2k_framing = 1;
        }
        if (g_usb_2k_framing) {
            u32 rem_pkts = (total - got) >> 11;
            u32 pkts_sub = 0u, queued = 0u;
            int ok = 1;
            for (u32 i = 0u; i < ASYNC_URB_N && pkts_sub < rem_pkts; i++) {
                mset(&g_async_urbs[i], 0, sizeof(g_async_urbs[i]));
                g_async_urbs[i].type          = USBDEVFS_URB_TYPE_BULK;
                g_async_urbs[i].endpoint      = EP_IN;
                g_async_urbs[i].buffer        = g_async_buf[i];
                g_async_urbs[i].buffer_length = (s32)ASYNC_URB_LEN;
                if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_async_urbs[i]) < 0) { ok = 0; break; }
                pkts_sub++;
                queued++;
            }
            int stop_sub = !ok;
            while (queued > 0u) {
                struct usbdevfs_urb *reaped = NULL;
                s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped);
                if (rr == -11) {
                    struct pollfd pfd = { fd, POLLOUT, 0 };
                    struct timespec ts = { (s64)(timeout_ms / 1000u), (s64)((timeout_ms % 1000u) * 1000000u) };
                    s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
                    if (pr == -4) continue;
                    if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) { ok = 0; break; }
                    continue;
                }
                if (rr < 0 || !reaped) { ok = 0; break; }
                if (prereq_is_urb(reaped)) continue;
                queued--;
                if (reaped->status < 0) { ok = 0; break; }
                u32 alen = (u32)reaped->actual_length;
                if (alen > total - got) alen = total - got;
                if (alen > 0u) {
                    bb_ring_push((const u8 *)reaped->buffer, alen);
                    got += alen;
                }
                if (alen != 2048u) {
                    stop_sub = 1;
                    if (alen > 2048u) g_usb_2k_framing = 0;
                }
                if (!stop_sub && pkts_sub < rem_pkts) {
                    reaped->status        = 0;
                    reaped->actual_length = 0;
                    reaped->buffer_length = (s32)ASYNC_URB_LEN;
                    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, reaped) < 0) stop_sub = 1;
                    else { pkts_sub++; queued++; }
                }
            }
            if (queued > 0u) {
                for (u32 i = 0u; i < ASYNC_URB_N; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_async_urbs[i]);
                while (queued > 0u) {
                    struct usbdevfs_urb *reaped = NULL;
                    if (sys_ioctl(fd, USBDEVFS_REAPURB, &reaped) < 0) break;
                    if (prereq_is_urb(reaped)) continue;
                    queued--;
                }
            }
            if (!ok) return -1;
            if (got == total) return 0;
        }
    }
    /* Fallback for non-2048 B USB framing (e.g. N3): 16 KiB (1.07 ms) live streaming reads */
    static u8 s_fb_chunk[16384u] __attribute__((aligned(64)));
    while (got < total) {
        u32 rem = total - got;
        u32 chunk = rem > sizeof(s_fb_chunk) ? (u32)sizeof(s_fb_chunk) : rem;
        s64 n = bulk_xfer(fd, EP_IN, s_fb_chunk, chunk, timeout_ms);
        if (n < 0) {
            g_stream_fail_rc = n;
            g_stream_fail_got = got;
            return -1;
        }
        if (n == 0) continue;
        bb_ring_push(s_fb_chunk, (u32)n);
        got += (u32)n;
    }
    return 0;
}

static u64 g_stream_hdr_us; /* DIAG: when the last stream header arrived */

static void stream_fail_log(const char *step, s64 rc)
{
    char b[96], *bp = b;
    bp = buf_str(bp, "[sdr] stream FAILED at ");
    bp = buf_str(bp, step);
    bp = buf_str(bp, " rc=");
    if (rc < 0) { *bp++ = '-'; rc = -rc; }
    bp = buf_u64(bp, (u64)rc);
    *bp++ = '\n';
    sys_write(1, b, (size_t)(bp - b));
}

/* prio 0 = SCHED_OTHER, 1..99 = SCHED_FIFO for the calling thread (analog.cmd: set-rt N) */
static void set_stream_rt_prio(int prio)
{
    int param = prio;
    s64 r = sc6(SYS_sched_setscheduler, 0u, (u64)(prio > 0 ? 1 : 0), (u64)&param, 0, 0, 0);
    char b[64], *bp = b;
    bp = buf_str(bp, "[sdr] stream thread prio=");
    bp = buf_u64(bp, (u64)prio);
    bp = buf_str(bp, r == 0 ? " ok\n" : " FAILED\n");
    sys_write(1, b, (size_t)(bp - b));
}
/* CFS nice for the decoder threads (demod worker + 2 parfor helpers) and the USB stream thread.
 * Measured with sdr/tools/bench_strip on the goggles under their normal load (dji_glasses keeps
 * ~1.5 cores busy): one NTSC quarter-field strip takes 7.1 ms at nice 0 but 1.8 ms at nice -20,
 * against a 4.17 ms budget. The decoder threads are raised only while video is locked, so decoding
 * noise never starves the goggles' own UI. analog.cmd: set-nice-dec N, set-nice-usb N (-20..19). */
static volatile s32 g_nice_dec = -20;
static volatile s32 g_nice_usb = -20;
static volatile s32 g_nice_dvr = -10;      /* DVR thread while recording (JPEG ~11 ms/frame at full CPU) */
static volatile s32 g_dec_tid[3];          /* demod worker, parfor helper 0, helper 1 */
static s32          g_dec_nice_applied;    /* touched by the demod worker only */

static s32 clamp_nice(s32 v) { return v < -20 ? -20 : (v > 19 ? 19 : v); }

static s64 set_thread_nice(s32 tid, s32 nice)
{
    return sc6(SYS_setpriority, 0u /* PRIO_PROCESS: one thread */, (u64)(s64)tid, (u64)(s64)nice, 0, 0, 0);
}

static void log_nice(const char *who, s32 nice, s64 r)
{
    char b[64], *bp = b;
    bp = buf_str(bp, "[sdr] ");
    bp = buf_str(bp, who);
    bp = buf_str(bp, " nice=");
    if (nice < 0) { *bp++ = '-'; nice = -nice; }
    bp = buf_u64(bp, (u64)nice);
    bp = buf_str(bp, r == 0 ? " ok\n" : " FAILED\n");
    sys_write(1, b, (size_t)(bp - b));
}

/* Core split: the USB stream thread alone on CPU 0, the three decoder threads on CPUs 1-3. With all of
 * them at nice -20 on any core, the decoders pushed the stream thread off the CPU and 25 % of the streams
 * lost samples at their boundary (7 % before). analog.cmd: set-affinity 0|1. */
static volatile int g_affinity_on = 1;
#define CPU_MASK_STREAM 0x1ULL
#define CPU_MASK_DEC    0xeULL
#define CPU_MASK_ALL    0xfULL

static s64 set_thread_affinity(s32 tid, u64 mask)
{
    return sc6(SYS_sched_setaffinity, (u64)(s64)tid, sizeof(mask), (u64)&mask, 0, 0, 0);
}

static void apply_affinity(void)   /* called from the stream thread */
{
    const int on = g_affinity_on;
    s64 r = set_thread_affinity(0, on ? CPU_MASK_STREAM : CPU_MASK_ALL);
    for (int i = 0; i < 3; i++) {
        if (g_dec_tid[i] > 0 && set_thread_affinity(g_dec_tid[i], on ? CPU_MASK_DEC : CPU_MASK_ALL) != 0) r = -1;
    }
    char b[64], *bp = b;
    bp = buf_str(bp, "[sdr] affinity ");
    bp = buf_str(bp, on ? "stream=cpu0 decoder=cpu1-3" : "off");
    bp = buf_str(bp, r == 0 ? " ok\n" : " FAILED\n");
    sys_write(1, b, (size_t)(bp - b));
}

/* SCHED_FIFO for the three decoder threads (analog.cmd: set-rt-dec N, 0 = off), each pinned to its own
 * core (worker cpu1, helpers cpu2/cpu3) so that their spin-waits can never starve each other. Under CFS the
 * goggles' own real-time and nice-0 threads still delay a strip by several ms (strip 2.7-3 ms live vs
 * 1.65 ms on the bench). */
static volatile u32 g_rt_dec = 10u;   /* default on: measured live 09.12. strip 2.9 -> 1.4 ms, max 15-28 -> < 3 ms */
extern int fmcvbs_par_analyze;

static void apply_rt_dec(void)
{
    const int prio = (int)g_rt_dec;
    s64 r = 0;
    for (int i = 0; i < 3; i++) {
        if (g_dec_tid[i] <= 0) { r = -1; continue; }
        int param = prio;
        if (sc6(SYS_sched_setscheduler, (u64)(s64)g_dec_tid[i], (u64)(prio > 0 ? 1 : 0), (u64)&param, 0, 0, 0) != 0) r = -1;
        u64 mask = prio > 0 ? (0x2ULL << i) : (g_affinity_on ? CPU_MASK_DEC : CPU_MASK_ALL);
        if (set_thread_affinity(g_dec_tid[i], mask) != 0) r = -1;
    }
    char b[80], *bp = b;
    bp = buf_str(bp, "[sdr] decoder threads prio=");
    bp = buf_u64(bp, (u64)prio);
    bp = buf_str(bp, prio > 0 ? " (FIFO, cpu1/2/3)" : " (CFS)");
    bp = buf_str(bp, r == 0 ? " ok\n" : " FAILED\n");
    sys_write(1, b, (size_t)(bp - b));
}

static void dec_nice_update(int locked)
{
    s32 want = locked ? g_nice_dec : 0;
    if (want == g_dec_nice_applied) return;
    g_dec_nice_applied = want;
    s64 r = 0;
    for (int i = 0; i < 3; i++) {
        if (g_dec_tid[i] > 0 && set_thread_nice(g_dec_tid[i], want) != 0) r = -1;
    }
    log_nice("decoder", want, r);
}

/* AGC on the stream header (mean |IQ| at the end of the previous stream). With pipelined requests a
 * change goes out with the next queued request, so the header after it still shows the old gain:
 * skip that one decision (settle) instead of stepping twice. */
static u32 g_agc_settle;
static volatile u32 g_hdr_pk;   /* mean |IQ| of the last stream header */
static void agc_on_header(u32 cur_pk_iq)
{
    if (g_rf_gain_mode != 0) return;
    if (g_agc_settle) { g_agc_settle--; return; }
    s32 old_idx = g_rf_gain_idx, idx = old_idx;
    /* Hold mean |IQ| between 350 and 700. The receiver pauses its DMA for 6 ms at random while a
     * signal is on air, and the more often the lower the gain setting: 20..40 pauses per second at
     * the low steps against 3..6 just below clipping (which starts near 1000). The old window
     * (85..680, across the 0x08 -> 0x0e hole) parked a weak signal at the bottom of it. */
    u32 up_cnt = 7u;
    u32 hi_cnt = 2u;
    /* streak counts are per 2-field epoch: keep the same reaction time for longer epochs */
    if (g_epoch_mul > 1u) {
        up_cnt = (up_cnt + g_epoch_mul - 1u) / g_epoch_mul;
        hi_cnt = 1u;
    }
    if (cur_pk_iq >= 950u && idx >= 3) {
        /* at or near clipping the reading no longer tells by how much: three steps (6..9 dB) */
        g_agc_hi_streak = 0u;
        g_agc_low_streak = 0u;
        idx -= 3;
    } else if (cur_pk_iq >= 700u && idx > 0) {
        g_agc_low_streak = 0u;
        if (++g_agc_hi_streak >= hi_cnt) { g_agc_hi_streak = 0u; idx -= 1; }
    } else if (cur_pk_iq < 350u && idx < GAIN_STOCK) {
        g_agc_hi_streak = 0u;
        if (++g_agc_low_streak >= up_cnt) { g_agc_low_streak = 0u; idx += 1; }
    } else {
        g_agc_hi_streak = 0u;
        g_agc_low_streak = 0u;
    }
    if (idx != old_idx) {
        if (idx < 0) idx = 0;
        if (idx > GAIN_N - 1) idx = GAIN_N - 1;
        g_rf_gain_idx = idx;
        g_agc_settle = 1u;
        char lbuf[80], *lp = lbuf;
        lp = buf_str(lp, "[sdr] HW RFIC gain -> idx="); lp = buf_u64(lp, (u64)idx);
        lp = buf_str(lp, " (in-stream) pk="); lp = buf_u64(lp, (u64)cur_pk_iq);
        *lp++ = '\n';
        sys_write(1, lbuf, (size_t)(lp - lbuf));
    }
}

static int stream_req_same(const struct odji_req *a, const struct odji_req *b)
{
    return a->cmd == b->cmd && a->a0 == b->a0 && a->a1 == b->a1 && a->a3 == b->a3 &&
           (a->a2 & 0xffu) == (b->a2 & 0xffu);
}

/* Header + data of one FM stream into g_bb_ring. agc: run the AGC on this header. */
static int stream_read_one(int fd, u32 cmd, struct odji_rsp *rsp, u32 tmo, const struct odji_req *next)
{
    if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) { stream_fail_log("hdr", -1); return -1; }
    g_stream_hdr_us = now_us();
    g_arr_bnd = 1;
    if (g_prereq_urb_busy && prereq_reap(fd, tmo) != 0) { stream_fail_log("prereq", -1); return -1; }
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != cmd || rsp->len == 0u) { stream_fail_log("hdrbad", (s64)rsp->cmd); return -1; }
    __atomic_store_n(&g_bb_pk_iq,    (rsp->status >> 16) & 0xffffu, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_overruns, rsp->status & 0x3fu,           __ATOMIC_RELAXED);
    if (rsp->status & 0x3fu) {
        g_bb_ovr_total += rsp->status & 0x3fu;  /* single writer (stream thread) */
        g_bb_ovr_streams += 1u;
    }
    if (next) {
        g_hdr_pk = (rsp->status >> 16) & 0xffffu;
        agc_on_header(g_hdr_pk);
        struct odji_req nr = *next;
        nr.a2 = (nr.a2 & 0xffu) | (0x80000000u | ((0x80u | (u32)g_gain_r25[g_rf_gain_idx]) << 16));
        if (g_prereq_on && !g_usb_2k_framing && prereq_submit(fd, &nr) != 0) prereq_reset();
    }
    g_stream_fail_rc = 0; g_stream_fail_got = 0u;
    if (bulk_read_stream_to_ring(fd, rsp->len, tmo) != 0) {
        stream_fail_log("data errno", g_stream_fail_rc);
        stream_fail_log("data got", (s64)g_stream_fail_got);
        stream_fail_log("data after_ms", (s64)((now_us() - g_stream_hdr_us) / 1000ULL));
        return -1;
    }
    g_last_in_us = now_us();
    return 0;
}

static int prereq_flush(int fd, u32 tmo)
{
    if (!g_prereq_stream) return 0;
    g_prereq_stream = 0;
    g_prereq_flushes++;
    struct odji_rsp r;
    if (stream_read_one(fd, g_prereq.cmd, &r, tmo, NULL) != 0) { prereq_reset(); return -1; }
    return 0;
}

static int s2_cmd_stream_to_ring(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                                 struct odji_rsp *rsp, u32 tmo)
{
    struct odji_req req = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    req.a2 = (a2 & 0xffu) | (0x80000000u | ((0x80u | (u32)g_gain_r25[g_rf_gain_idx]) << 16));
    __atomic_store_n(&g_bb_seam_wr, __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    if (g_prereq_stream && stream_req_same(&g_prereq, &req)) {
        g_prereq_stream = 0;              /* already on its way: just read it */
    } else {
        if (g_prereq_stream && prereq_flush(fd, tmo) != 0) return -1;
        s64 wr = bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000);
        if (wr != (s64)sizeof(req)) { stream_fail_log("req", wr); return -1; }
    }
    return stream_read_one(fd, cmd, rsp, tmo, &req);
}


/* ---- Four receivers live (set-x4 0/1) ----
 * The hook's framed four-receiver stream (CMD_IQ_STREAM_X4): frames of {magic, seq, records lost before
 * this frame, records} with 8-byte records [I0 Q0 .. I3 Q3] at the sample rate. Each frame is combined
 * here (maximal ratio, x4comb.c) into the same int8 baseband the single-receiver stream carries and goes
 * into the ring; records the hook lost become a fill-marker run of the same length, so the decoder keeps
 * its line and field timing across them as across the receiver's pauses. Needs a hook that serves the
 * command: after 3 failed streams in a row the daemon goes back to the single-receiver stream. */
#ifndef CMD_IQ_STREAM_X4
#define CMD_IQ_STREAM_X4 19u
#endif
#define X4L_MAGIC  0x31463458u
#define X4L_N      7680u                 /* records a frame: 60 KiB, sent straight from the hook's ring (12 a ring) */
#define X4L_URBS   48u
#define X4L_BUFLEN (16u + X4L_N * 8u + 64u)  /* a request reads at +16: the records of a frame, a header before them goes to 0 */
/* set-x4 4: the four receivers combined on the radio's second core and the phase taken by the hook; a frame is
 * X4F_N phase bytes (127 = pi), straight to the decoder */
#define X4F_N      8192u
#define X4L_FRAMES 65000u                /* frames a stream: 32.5 s. Each start costs up to 0.6 s while the hook waits for two radio windows, a dropped stretch of picture; more frames would overflow the 32-bit reply length */
static volatile u32 g_x4_live = 0u;
static fm_cvbs_x4_t g_x4l;
static int g_x4l_reset = 1;
static u32 g_x4l_fail;
static u8 g_x4l_buf[X4L_URBS][X4L_BUFLEN] __attribute__((aligned(64)));
static struct usbdevfs_urb g_x4l_urbs[X4L_URBS];
static s8 g_x4l_bb[X4L_N] __attribute__((aligned(64)));
static u8 g_x4l_mark[2048] __attribute__((aligned(64)));
static u64 g_x4l_frames, g_x4l_recs, g_x4l_lost, g_x4l_bad, g_x4l_comb_tk, g_x4l_log_us;
static u64 g_x4l_back_tk;
static u32 g_x4q_drop, g_x4q_max;

static void x4l_fill(u32 n)
{
    u8 *const m = g_x4l_mark;
    if (n < 256u) {      /* too short to be taken for a hole: the blank level */
        for (u32 i = 0u; i < n; i++) m[i] = (u8)(g_fill_byte & 0xffu);
        bb_ring_push(m, n);
        return;
    }
    for (u32 i = 0u; i < sizeof(g_x4l_mark); i++) m[i] = (i & 1u) ? 0x80u : 0x7fu;
    while (n > 0u) {
        const u32 k = n > sizeof(g_x4l_mark) ? (u32)sizeof(g_x4l_mark) : n;
        bb_ring_push(m, k);
        n -= k;
    }
}

static void x4l_log(void)
{
    const u64 now = now_us();
    if (now - g_x4l_log_us < 4000000ULL) return;
    g_x4l_log_us = now;
    u64 frq; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    char b[200], *bp = b;
    bp = buf_str(bp, "[x4] frames="); bp = buf_u64(bp, g_x4l_frames);
    bp = buf_str(bp, " lost_pm="); bp = buf_u64(bp, (g_x4l_recs + g_x4l_lost) ? g_x4l_lost * 1000ULL / (g_x4l_recs + g_x4l_lost) : 0ULL);
    bp = buf_str(bp, " bad="); bp = buf_u64(bp, g_x4l_bad);
    bp = buf_str(bp, " front_ns="); bp = buf_u64(bp, (g_x4l_recs && frq) ? g_x4l_comb_tk * 1000000000ULL / frq / g_x4l_recs : 0ULL);
    bp = buf_str(bp, " back_ns="); bp = buf_u64(bp, (g_x4l_recs && frq) ? g_x4l_back_tk * 1000000000ULL / frq / g_x4l_recs : 0ULL);
    bp = buf_str(bp, " q_max="); bp = buf_u64(bp, g_x4q_max);
    bp = buf_str(bp, " q_drop="); bp = buf_u64(bp, g_x4q_drop);
    bp = buf_str(bp, " ref="); bp = buf_u64(bp, (u64)(u32)(g_x4l.ref < 0 ? 9 : g_x4l.ref));
    bp = buf_str(bp, " p0..3=");
    for (int r = 0; r < 4; r++) { bp = buf_u64(bp, (u64)(u32)g_x4l.p[r]); *bp++ = r < 3 ? '/' : '\n'; }
    sys_write(1, b, (size_t)(bp - b));
    g_x4l_frames = g_x4l_recs = g_x4l_lost = g_x4l_bad = g_x4l_comb_tk = g_x4l_back_tk = 0ULL;
    g_x4q_max = 0u; g_x4q_drop = 0u;
}

/* Two cores: the stream thread reaps the frames and runs the front half (weights, combining, low-pass)
 * into a queue; the back thread takes the phase steps on another core and writes the ring. */
#define X4Q_N 96u                         /* 48 ms of frames */
typedef struct {
    u32 n, lost, seam;
    int16_t f_re[X4L_N + 8], f_im[X4L_N + 8];
    const int8_t *src;                    /* the frame's records, in the USB request's buffer */
    u32 fused;                            /* src is combined int16 I/Q (set-x4 4), not four receivers' records */
    struct usbdevfs_urb *urb;             /* that request: the stream thread sends it out again after the front half */
} x4q_slot_t;
static x4q_slot_t g_x4q[X4Q_N] __attribute__((aligned(64)));
static volatile u32 g_x4q_head, g_x4q_tail;   /* written by the stream thread / the back thread only */
static volatile u32 g_x4q_wait;              /* the back thread sleeps on g_x4q_head */
static u32 g_x4q_seam;
static u8 g_x4b_stack[65536u] __attribute__((aligned(16)));
static volatile u32 g_x4b_cpu = 3u;          /* set-x4-cpu N */
static volatile u32 g_x4q_mid;               /* slots up to here have their front half done (front thread only) */
static volatile u32 g_x4q_fwait;             /* the front thread sleeps on g_x4q_head */
static u8 g_x4f_stack[65536u] __attribute__((aligned(16)));

static void x4_front_main(void)
{
    {
        (void)set_thread_affinity(0, 1ULL << 2);
        int param = 11;
        (void)sc6(SYS_sched_setscheduler, 0u, 1u, (u64)&param, 0, 0, 0);
    }
    for (;;) {
        u32 m = g_x4q_mid;
        u32 h = __atomic_load_n(&g_x4q_head, __ATOMIC_ACQUIRE);
        if (m == h) {
            __atomic_store_n(&g_x4q_fwait, 1u, __ATOMIC_SEQ_CST);
            h = __atomic_load_n(&g_x4q_head, __ATOMIC_ACQUIRE);
            if (m == h) futex_wait(&g_x4q_head, h);
            __atomic_store_n(&g_x4q_fwait, 0u, __ATOMIC_RELAXED);
            continue;
        }
        x4q_slot_t *q = &g_x4q[m % X4Q_N];
        u64 t0, t1;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t0));
        if (q->fused) {   /* the phase bytes, out of the request's buffer (sent out again after this) */
            const u64 *s8 = (const u64 *)(const void *)q->src;
            u64 *d8 = (u64 *)(void *)q->f_re;
            for (u32 k = 0u; k < q->n / 8u; k++) d8[k] = s8[k];
        }
        else q->n = fm_cvbs_x4_front(&g_x4l, q->src, q->n, q->f_re, q->f_im);
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t1));
        g_x4l_comb_tk += t1 - t0;
        __atomic_store_n(&g_x4q_mid, m + 1u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g_x4q_wait, __ATOMIC_SEQ_CST)) futex_wake(&g_x4q_mid, 1u);
    }
}

static void x4_back_main(void)
{
    {   /* its own core, above the decoder threads (FIFO 10): it has to keep up with the stream */
        u64 mask = 1ULL << g_x4b_cpu;
        (void)set_thread_affinity(0, mask);
        int param = 11;
        (void)sc6(SYS_sched_setscheduler, 0u, 1u, (u64)&param, 0, 0, 0);
    }
    int16_t prev[2] = { 0, 0 };
    for (;;) {
        u32 t = g_x4q_tail;
        u32 h = __atomic_load_n(&g_x4q_mid, __ATOMIC_ACQUIRE);
        if (t == h) {
            __atomic_store_n(&g_x4q_wait, 1u, __ATOMIC_SEQ_CST);
            h = __atomic_load_n(&g_x4q_mid, __ATOMIC_ACQUIRE);
            if (t == h) futex_wait(&g_x4q_mid, h);
            __atomic_store_n(&g_x4q_wait, 0u, __ATOMIC_RELAXED);
            continue;
        }
        x4q_slot_t *q = &g_x4q[t % X4Q_N];
        if (q->seam) {
            __atomic_store_n(&g_bb_seam_wr, __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
            prev[0] = 0; prev[1] = 0;
        }
        if (q->lost) x4l_fill(q->lost);
        u64 t0, t1;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t0));
        if (!q->fused) fm_cvbs_x4_back(prev, q->f_re, q->f_im, q->n, (int8_t *)g_x4l_bb);
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t1));
        g_x4l_back_tk += t1 - t0;
        bb_ring_push(q->fused ? (const u8 *)q->f_re : (const u8 *)g_x4l_bb, q->n);
        __atomic_store_n(&g_x4q_tail, t + 1u, __ATOMIC_RELEASE);
    }
}

/* the stream thread: wait until the back thread has written everything queued (before the
 * single-receiver stream writes the ring again) */
static void x4q_drain(void)
{
    for (u32 i = 0u; i < 20000u && __atomic_load_n(&g_x4q_tail, __ATOMIC_ACQUIRE) != g_x4q_head; i++) {
        struct timespec ts = { 0, 100000 };
        sc6(SYS_nanosleep, (u64)&ts, 0u, 0u, 0u, 0u, 0u);
    }
}

/* "x4-bench m": the hook's USB send rate. 60 MiB from radio memory, m 0 through the driver's copying write,
 * 1 without the copy in 24 KiB requests, 2 without the copy in 64 KiB requests; read with the x4 URB queue */
static void x4_bench(int fd, u32 mode)
{
    const u32 total = 24576u * 2560u;
    struct odji_req req = { ODJI_MAGIC, CMD_BENCH_TX, total, 0u, mode ? 1u : 0u, mode == 2u ? 65536u : 24576u };
    struct odji_rsp hr;
    u64 t0 = 0, t1 = 0;
    u32 got = 0u, sub = 0u, queued = 0u, urbs = 0u, shortp = 0u;
    int ok = (!g_prereq_stream || prereq_flush(fd, 3000u) == 0) &&
             bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) == (s64)sizeof(req) &&
             bulk_read_exact(fd, (u8 *)&hr, sizeof(hr), 3000) == 0 && hr.magic == ODJI_MAGIC && hr.cmd == CMD_BENCH_TX;
    const u32 nurb = (total + X4L_BUFLEN - 1u) / X4L_BUFLEN;
    if (ok) t0 = now_us();
    for (u32 i = 0u; ok && i < X4L_URBS && sub < nurb; i++) {
        mset(&g_x4l_urbs[i], 0, sizeof(g_x4l_urbs[i]));
        g_x4l_urbs[i].type = USBDEVFS_URB_TYPE_BULK; g_x4l_urbs[i].endpoint = EP_IN;
        g_x4l_urbs[i].buffer = g_x4l_buf[i]; g_x4l_urbs[i].buffer_length = (s32)X4L_BUFLEN;
        if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_x4l_urbs[i]) < 0) { ok = 0; break; }
        sub++; queued++;
    }
    while (ok && queued > 0u && got < total) {
        struct usbdevfs_urb *u = NULL;
        s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &u);
        if (rr == -11) {
            struct pollfd pfd = { fd, POLLOUT, 0 };
            struct timespec ts = { 3, 0 };
            s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
            if (pr == -4) continue;
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) { ok = 0; break; }
            continue;
        }
        if (rr < 0 || !u) { ok = 0; break; }
        if (prereq_is_urb(u)) continue;
        queued--;
        if (u->status < 0) { ok = 0; break; }
        got += (u32)u->actual_length; urbs++;
        if ((u32)u->actual_length != X4L_BUFLEN) shortp++;
        if (got < total) {
            u->status = 0; u->actual_length = 0; u->buffer_length = (s32)X4L_BUFLEN;
            if (sys_ioctl(fd, USBDEVFS_SUBMITURB, u) < 0) { ok = 0; break; }
            sub++; queued++;
        }
    }
    t1 = now_us();
    if (queued > 0u) {
        for (u32 i = 0u; i < X4L_URBS; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_x4l_urbs[i]);
        while (queued > 0u) {
            struct usbdevfs_urb *u = NULL;
            if (sys_ioctl(fd, USBDEVFS_REAPURB, &u) < 0) break;
            if (prereq_is_urb(u)) continue;
            queued--;
        }
    }
    char b[200], *bp = b;
    bp = buf_str(bp, "[x4bench] mode="); bp = buf_u64(bp, mode);
    bp = buf_str(bp, " bytes="); bp = buf_u64(bp, got);
    bp = buf_str(bp, " us="); bp = buf_u64(bp, t1 - t0);
    bp = buf_str(bp, " kB/s="); bp = buf_u64(bp, (t1 > t0) ? (u64)got * 1000u / (t1 - t0) : 0u);
    bp = buf_str(bp, " urbs="); bp = buf_u64(bp, urbs);
    bp = buf_str(bp, " short="); bp = buf_u64(bp, shortp);
    bp = buf_str(bp, ok && got >= total ? " ok\n" : " FAILED\n");
    sys_write(1, b, (size_t)(bp - b));
}

static int x4_stream_epoch(int fd, struct odji_rsp *rsp, u32 tmo)
{
    if (g_prereq_stream && prereq_flush(fd, tmo) != 0) return -1;
    if (g_x4l_reset) { x4q_drain(); fm_cvbs_x4_reset(&g_x4l); g_x4l_reset = 0; }
    g_x4q_seam = 1u;
    u32 x4_carry = 0u;          /* records dropped on a full queue, passed on as lost */
    const u32 fused = g_x4_live == 4u;
    const u32 frames = fused ? X4L_FRAMES * (X4L_N / 1024u) / (X4F_N / 1024u) : X4L_FRAMES;
    const u32 rec_b = fused ? 1u : 8u, plen = fused ? X4F_N : X4L_N * 8u;
    struct odji_req req = { ODJI_MAGIC, CMD_IQ_STREAM_X4, frames > 0xffffu * 16u ? 0xffffu * 16u : frames, 15u,
                            fused ? X4F_N : X4L_N, fused ? 9u : 1u };
    if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) != (s64)sizeof(req)) { stream_fail_log("x4 req", -1); return -1; }
    if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) { stream_fail_log("x4 hdr", -1); return -1; }
    g_stream_hdr_us = now_us();
    g_arr_bnd = 1;
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != CMD_IQ_STREAM_X4) { stream_fail_log("x4 hdrbad", (s64)rsp->cmd); return -1; }
    if (fused && rsp->status == 0u) {   /* the second core's image is not running */
        sys_write(1, "[x4] combined stream refused: second-core image not loaded, back to set-x4 2\n", 78);
        g_x4_live = 2u; g_x4l_reset = 1;
        return -1;
    }
    u32 sub = 0u, queued = 0u, seq = 0u, done = 0u, have_h = 0u, got_st = 0u, hold[4] = { 0 };
    u32 st[16];
    int ok = 1;
    u32 rs = g_x4q_head;        /* slots from here on hold a request to send out again once the front half is done */
    for (u32 i = 0u; i < X4L_URBS && sub < frames; i++) {
        mset(&g_x4l_urbs[i], 0, sizeof(g_x4l_urbs[i]));
        g_x4l_urbs[i].type          = USBDEVFS_URB_TYPE_BULK;
        g_x4l_urbs[i].endpoint      = EP_IN;
        g_x4l_urbs[i].buffer        = g_x4l_buf[i] + 16;
        g_x4l_urbs[i].buffer_length = (s32)(X4L_BUFLEN - 16u);
        if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_x4l_urbs[i]) < 0) { ok = 0; break; }
        sub++; queued++;
    }
    while (ok && (queued > 0u || rs != g_x4q_head) && !got_st) {
        {
            const u32 m = __atomic_load_n(&g_x4q_mid, __ATOMIC_ACQUIRE);
            for (; rs != m; rs++) {
                x4q_slot_t *q = &g_x4q[rs % X4Q_N];
                struct usbdevfs_urb *ru = q->urb;
                q->urb = NULL;
                if (!ru || done >= frames) continue;
                ru->status = 0; ru->actual_length = 0; ru->buffer_length = (s32)(X4L_BUFLEN - 16u);
                if (sys_ioctl(fd, USBDEVFS_SUBMITURB, ru) < 0) { ok = 0; break; }
                sub++; queued++;
            }
            if (!ok) break;
        }
        struct usbdevfs_urb *u = NULL;
        s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &u);
        if (rr == -11) {
            struct pollfd pfd = { fd, POLLOUT, 0 };
            struct timespec ts = { (s64)(tmo / 1000u), (s64)((tmo % 1000u) * 1000000u) };
            if (rs != g_x4q_head) { ts.tv_sec = 0; ts.tv_nsec = 300000; }   /* requests held: look again soon */
            if (queued == 0u) { sc6(SYS_nanosleep, (u64)&ts, 0u, 0u, 0u, 0u, 0u); continue; }
            s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
            if (pr == -4) continue;
            if (pr == 0 && rs != g_x4q_head) continue;
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) { ok = 0; break; }
            continue;
        }
        if (rr < 0 || !u) { ok = 0; break; }
        if (prereq_is_urb(u)) continue;
        queued--;
        if (u->status < 0) { ok = 0; break; }
        u32 alen = (u32)u->actual_length;
        int held = 0;
        u32 *ub = (u32 *)u->buffer, *fh = ub;
        /* Without the copy a frame comes as its header (16 bytes), its records (24 KiB) and a zero-length packet;
         * the stream's stats (64 bytes) close it. A copied frame comes whole. */
        if (alen == 64u && ub[0] == 0x53544158u) {
            for (int k = 0; k < 16; k++) st[k] = ub[k];
            got_st = 1u;
            continue;
        }
        if (alen == 0u || (alen == 16u && ub[0] == X4L_MAGIC)) {
            if (alen) { for (int k = 0; k < 4; k++) hold[k] = ub[k]; have_h = 1u; }
            if (done < frames) {
                u->status = 0; u->actual_length = 0; u->buffer_length = (s32)(X4L_BUFLEN - 16u);
                if (sys_ioctl(fd, USBDEVFS_SUBMITURB, u) < 0) { ok = 0; break; }
                sub++; queued++;
            }
            continue;
        }
        if (!have_h && alen == plen && ub[0] != X4L_MAGIC) {   /* sent without its header */
            hold[0] = X4L_MAGIC; hold[1] = seq; hold[2] = 0u; hold[3] = plen / rec_b; have_h = 1u;
        }
        if (have_h && ub[0] != X4L_MAGIC) {
            fh = ub - 4;
            for (int k = 0; k < 4; k++) fh[k] = hold[k];
            alen += 16u;
        }
        have_h = 0u;
        if (alen < 16u || fh[0] != X4L_MAGIC || fh[3] < 64u || fh[3] > (fused ? X4F_N : X4L_N) || alen < 16u + fh[3] * rec_b) {
            g_x4l_bad++; ok = 0; break;
        }
        if (fh[1] != seq) g_x4l_bad++;
        seq = fh[1] + 1u;
        g_x4l_lost += fh[2];
        {
            const u32 h = g_x4q_head, fill = h - __atomic_load_n(&g_x4q_tail, __ATOMIC_ACQUIRE);
            if (fill > g_x4q_max) g_x4q_max = fill;
            if (fill >= X4Q_N) {
                x4_carry += fh[2] + fh[3];       /* the back thread is behind: this frame is lost */
                g_x4q_drop++;
                g_x4l_lost += fh[3];
            } else {
                x4q_slot_t *q = &g_x4q[h % X4Q_N];
                q->src = (const int8_t *)(const void *)(fh + 4);
                q->urb = u; held = 1;
                q->n = fh[3];
                q->fused = fused;
                q->lost = x4_carry + fh[2];
                q->seam = g_x4q_seam;
                x4_carry = 0u; g_x4q_seam = 0u;
                __atomic_store_n(&g_x4q_head, h + 1u, __ATOMIC_RELEASE);
                if (__atomic_load_n(&g_x4q_fwait, __ATOMIC_SEQ_CST)) futex_wake(&g_x4q_head, 1u);
                g_x4l_recs += q->n;
            }
        }
        g_x4l_frames++;
        done++;
        if (!held && done < frames) {
            u->status = 0; u->actual_length = 0; u->buffer_length = (s32)(X4L_BUFLEN - 16u);
            if (sys_ioctl(fd, USBDEVFS_SUBMITURB, u) < 0) { ok = 0; break; }
            sub++; queued++;
        }
    }
    if (queued > 0u) {
        for (u32 i = 0u; i < X4L_URBS; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_x4l_urbs[i]);
        while (queued > 0u) {
            struct usbdevfs_urb *u = NULL;
            if (sys_ioctl(fd, USBDEVFS_REAPURB, &u) < 0) break;
            if (prereq_is_urb(u)) continue;
            queued--;
        }
    }
    for (u32 i = 0u; i < 20000u && __atomic_load_n(&g_x4q_mid, __ATOMIC_ACQUIRE) != g_x4q_head; i++) {
        struct timespec ts = { 0, 100000 };
        sc6(SYS_nanosleep, (u64)&ts, 0u, 0u, 0u, 0u, 0u);
    }
    for (; rs != g_x4q_head; rs++) g_x4q[rs % X4Q_N].urb = NULL;
    if (!ok) { stream_fail_log("x4 data", (s64)sub); return -1; }
    if (!got_st && bulk_read_exact(fd, (u8 *)st, sizeof(st), tmo) != 0) { stream_fail_log("x4 stats", -1); return -1; }
    {   /* the hook's view of the receivers in this stream (read only there) */
        char b[220], *bp = b;
        bp = buf_str(bp, "[x4hw] pw0..3=");
        for (int r = 0; r < 4; r++) { bp = buf_u64(bp, (u64)st[8 + r]); *bp++ = r < 3 ? '/' : ' '; }
        bp = buf_str(bp, "ticks0/2="); bp = buf_u64(bp, (u64)st[12]); *bp++ = '/'; bp = buf_u64(bp, (u64)st[13]);
        bp = buf_str(bp, " limit=0x"); bp = buf_hex16(bp, st[14] >> 16); bp = buf_hex16(bp, st[14] & 0xffffu);
        bp = buf_str(bp, " ctl=0x"); bp = buf_hex16(bp, st[15] >> 16); bp = buf_hex16(bp, st[15] & 0xffffu);
        bp = buf_str(bp, " sent="); bp = buf_u64(bp, (u64)st[1]);
        bp = buf_str(bp, " lost="); bp = buf_u64(bp, (u64)st[2]);
        bp = buf_str(bp, " cyc all/copy/usb="); bp = buf_u64(bp, (u64)st[3]); *bp++ = '/';
        bp = buf_u64(bp, (u64)st[4]); *bp++ = '/'; bp = buf_u64(bp, (u64)st[5]);
        bp = buf_str(bp, " back="); bp = buf_u64(bp, (u64)st[6]);
        bp = buf_str(bp, " buf="); bp = buf_u64(bp, (u64)st[7]);
        *bp++ = '\n';
        sys_write(1, b, (size_t)(bp - b));
    }
    rsp->status = 0u;
    g_last_in_us = now_us();
    x4l_log();
    return 0;
}

/* the stream of one epoch: four receivers when set, else the radio-side single-receiver FM stream */
/* ---- Two receivers' phases (set-x4 1) ----
 * The hook sends the best receiver and its mate as one phase byte each a sample, [a b], a pair at a time (see p2_run in
 * the hook). Here the two are weighed by their phase noise, b turned onto a by their mean difference, and summed; the
 * sum's phase is the picture's. A change of pair is joined so that the phase goes on as it did. The phase steps from
 * sample to sample are the FM bytes the decoder takes (256 a turn here, 254 there: the same within 1 %). */
#define P2_MAGIC  0x31463250u
#define P2_N      8176u
#define P2_FRAMES 9400u                     /* 5 s */
#define P2_SUM_K  0.25f
#define P2_LEVEL  40.0f
static u8 g_p2_lut[8192];
static float g_p2_cos[256], g_p2_sin[256];
static int g_p2_init;
static struct { int have, lo, hi; float cr, ci, va, vb; } g_p2c;
static struct { int ant; u8 turn, last, step; } g_p2j;
static u8 g_p2_ph[P2_N + 16];
static u8 g_p2_bb[P2_N + 16];
static u8 g_p2_prev;
static int g_p2_prev_ok;
static u32 g_p2_frames, g_p2_recs, g_p2_lost, g_p2_bad, g_p2_pairs, g_p2_single, g_p2_last_pair;
static u64 g_p2_tk;

static u32 p2_angle16(s32 y, s32 x)
{
    const u32 ax = (u32)(x < 0 ? -x : x), ay = (u32)(y < 0 ? -y : y);
    const u32 mx = ax > ay ? ax : ay, mn = ax > ay ? ay : ax;
    u32 a = 0u;
    if (mx != 0u) {
        const s32 q = (s32)((mn << 15) / mx), q2 = (q * q) >> 15;
        s32 pp = 683;
        pp = -2790 + ((pp * q2) >> 15);
        pp = 5903 + ((pp * q2) >> 15);
        pp = -10823 + ((pp * q2) >> 15);
        pp = 32764 + ((pp * q2) >> 15);
        a = ((u32)((pp * q) >> 15) * 10430u + 16384u) >> 15;
    }
    if (ay > ax) a = 16384u - a;
    if (x < 0) a = 32768u - a;
    if (y < 0) a = 65536u - a;
    return a & 0xffffu;
}

static void p2_setup(void)
{
    for (u32 idx = 0u; idx < 8192u; idx++) {
        const s32 i = (s32)((idx >> 6) ^ 64u) - 64, q = (s32)(idx & 63u);
        g_p2_lut[idx] = (u8)((p2_angle16(2 * q + 1, 2 * i + 1) + 128u) >> 8);
    }
    /* cos and sin of k/256 of a turn by rotating (1, 0) in steps of pi/128, in double */
    double cr = 1.0, ci = 0.0;
    const double dc = 0.99969881869620424, ds = 0.024541228522912288;
    for (int k = 0; k < 256; k++) {
        g_p2_cos[k] = (float)cr; g_p2_sin[k] = (float)ci;
        const double nr = cr * dc - ci * ds, ni = cr * ds + ci * dc;
        cr = nr; ci = ni;
    }
    g_p2_init = 1;
}

static inline u32 p2_phase_byte(u32 w)
{
    const u32 s = (u32)((s32)w >> 31);
    const u32 v = w ^ s;
    return g_p2_lut[((v & 127u) << 6) | ((v >> 16) & 63u)] ^ (s & 128u);
}

static inline u64 p2_frq(void) { u64 v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v ? v : 1u; }
static inline s32 p2_round(float x) { return (s32)(x + (x >= 0.0f ? 0.5f : -0.5f)); }

/* s: n samples [a b]; ph: the combined phase */
static void p2_pair(const u8 *s, int n, int lo, int hi, int pair, u8 *ph)
{
    if (!pair) {
        for (int k = 0; k < n; k++) ph[k] = s[2 * k];
        g_p2c.have = 0;
        return;
    }
    if (!g_p2c.have || lo != g_p2c.lo || hi != g_p2c.hi) { g_p2c.have = 0; g_p2c.lo = lo; g_p2c.hi = hi; }
    /* this frame's mean phase difference and each one's second-difference variance (every other sample) */
    float cr = 0, ci = 0, sa = 0, sb = 0;
    int m = 0;
    for (int k = 2; k < n; k += 2) {
        const u8 a = s[2 * k], b = s[2 * k + 1], d = (u8)(a - b);
        cr += g_p2_cos[d]; ci += g_p2_sin[d];
        const int da = (signed char)(u8)(a - 2 * s[2 * k - 2] + s[2 * k - 4]);
        const int db = (signed char)(u8)(b - 2 * s[2 * k - 1] + s[2 * k - 3]);
        sa += (float)(da * da); sb += (float)(db * db); m++;
    }
    if (m) { sa /= (float)m; sb /= (float)m; }
    if (g_p2c.have) {
        g_p2c.cr += P2_SUM_K * (cr - g_p2c.cr); g_p2c.ci += P2_SUM_K * (ci - g_p2c.ci);
        g_p2c.va += P2_SUM_K * (sa - g_p2c.va); g_p2c.vb += P2_SUM_K * (sb - g_p2c.vb);
    } else { g_p2c.cr = cr; g_p2c.ci = ci; g_p2c.va = sa; g_p2c.vb = sb; g_p2c.have = 1; }
    /* the angle of the summed differences in 1/256 turn */
    u8 rot = 0u;
    {
        const float ar = g_p2c.cr < 0 ? -g_p2c.cr : g_p2c.cr, ai = g_p2c.ci < 0 ? -g_p2c.ci : g_p2c.ci;
        const float big = ar > ai ? ar : ai;
        if (big > 0.0f) {
            const float sc = 30000.0f / big;
            rot = (u8)((p2_angle16(p2_round(g_p2c.ci * sc), p2_round(g_p2c.cr * sc)) + 128u) >> 8);
        }
    }
    float wa = 1.0f / (g_p2c.va + 0.5f), wb = 1.0f / (g_p2c.vb + 0.5f);
    const float g = P2_LEVEL / (wa + wb);
    wa *= g; wb *= g;
    for (int k = 0; k < n; k++) {
        const u8 a = s[2 * k], b = (u8)(s[2 * k + 1] + rot);
        float zi = wa * g_p2_cos[a] + wb * g_p2_cos[b], zq = wa * g_p2_sin[a] + wb * g_p2_sin[b];
        const float ai = zi < 0 ? -zi : zi, aq = zq < 0 ? -zq : zq, big = ai > aq ? ai : aq;
        if (big > 63.0f) { const float r = 63.0f / big; zi *= r; zq *= r; }
        const s32 ii = p2_round(zi), qq = p2_round(zq);
        ph[k] = (u8)p2_phase_byte(((u32)ii & 0xffffu) | ((u32)qq << 16));
    }
}

/* after a change of receivers everything is turned so that the phase goes on as before */
static void p2_join(u8 *ph, int n, int ant, int unbroken)
{
    if (n < 2) return;
    if (unbroken && ant != g_p2j.ant) g_p2j.turn = (u8)(g_p2j.last + g_p2j.step - ph[0]);
    g_p2j.ant = ant;
    if (g_p2j.turn) for (int i = 0; i < n; i++) ph[i] = (u8)(ph[i] + g_p2j.turn);
    g_p2j.last = ph[n - 1];
    g_p2j.step = (u8)(ph[n - 1] - ph[n - 2]);
}

static int p2_stream_epoch(int fd, struct odji_rsp *rsp, u32 tmo)
{
    if (g_prereq_stream && prereq_flush(fd, tmo) != 0) return -1;
    if (g_x4q_head != g_x4q_tail) x4q_drain();
    if (!g_p2_init) p2_setup();
    if (g_x4l_reset) { g_p2c.have = 0; g_p2j.ant = -1; g_p2j.turn = 0; g_p2_prev_ok = 0; g_x4l_reset = 0; }
    __atomic_store_n(&g_bb_seam_wr, __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    const u32 frames = P2_FRAMES;
    struct odji_req req = { ODJI_MAGIC, CMD_IQ_STREAM_X4, frames, 15u, P2_N, g_x4_live == 3u ? 6u : 2u };
    if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) != (s64)sizeof(req)) { stream_fail_log("p2 req", -1); return -1; }
    if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) { stream_fail_log("p2 hdr", -1); return -1; }
    g_stream_hdr_us = now_us();
    g_arr_bnd = 1;
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != CMD_IQ_STREAM_X4) { stream_fail_log("p2 hdrbad", (s64)rsp->cmd); return -1; }
    u32 queued = 0u, seq = 0u, done = 0u, got_st = 0u, e_lost = 0u, e_recs = 0u;
    u32 st[16];
    int ok = 1, first = 1;
    for (u32 i = 0u; i < X4L_URBS; i++) {
        mset(&g_x4l_urbs[i], 0, sizeof(g_x4l_urbs[i]));
        g_x4l_urbs[i].type          = USBDEVFS_URB_TYPE_BULK;
        g_x4l_urbs[i].endpoint      = EP_IN;
        g_x4l_urbs[i].buffer        = g_x4l_buf[i];
        g_x4l_urbs[i].buffer_length = (s32)X4L_BUFLEN;
        if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_x4l_urbs[i]) < 0) { ok = 0; break; }
        queued++;
    }
    while (ok && queued > 0u && !got_st) {
        struct usbdevfs_urb *u = NULL;
        s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &u);
        if (rr == -11) {
            struct pollfd pfd = { fd, POLLOUT, 0 };
            struct timespec ts = { (s64)(tmo / 1000u), (s64)((tmo % 1000u) * 1000000u) };
            s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
            if (pr == -4) continue;
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) { ok = 0; break; }
            continue;
        }
        if (rr < 0 || !u) { ok = 0; break; }
        if (prereq_is_urb(u)) continue;
        queued--;
        if (u->status < 0) { ok = 0; break; }
        const u32 alen = (u32)u->actual_length;
        const u32 *fh = (const u32 *)u->buffer;
        if (alen == 64u && fh[0] == 0x53544158u) {
            for (int k = 0; k < 16; k++) st[k] = fh[k];
            got_st = 1u;
            continue;
        }
        const u32 take = fh[3] & 0xffffu;
        const u32 comb = (fh[3] >> 25) & 1u;     /* the hook combined the pair: one phase byte a sample */
        if (alen < 16u || fh[0] != P2_MAGIC || take == 0u || take > P2_N || alen != 16u + (comb ? take : 2u * take)) {
            g_p2_bad++; ok = 0; break;
        }
        if (fh[1] != seq) g_p2_bad++;
        seq = fh[1] + 1u;
        if (first) { first = 0; g_p2_prev_ok = 0; }
        if (fh[2]) { x4l_fill(fh[2]); e_lost += fh[2]; g_p2_prev_ok = 0; }
        const int lo = (int)((fh[3] >> 16) & 3u), hi = (int)((fh[3] >> 20) & 3u), pair = (int)((fh[3] >> 24) & 1u);
        const u32 pid = (u32)lo | ((u32)hi << 2) | ((u32)pair << 4) | (((fh[3] >> 26) & 1u) << 5);
        if (pair) g_p2_pairs++; else g_p2_single++;
        g_p2_last_pair = pid;
        u64 t0, t1;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t0));
        u8 *const ph = comb ? (u8 *)(fh + 4) : g_p2_ph;   /* the URB's own buffer: turned in place */
        if (!comb) p2_pair((const u8 *)(fh + 4), (int)take, lo, hi, pair, g_p2_ph);
        p2_join(ph, (int)take, (int)pid, fh[2] == 0u && g_p2_prev_ok);
        u8 prev = g_p2_prev;
        for (u32 k = 0u; k < take; k++) {
            s32 d = (signed char)(u8)(ph[k] - prev);
            if (k == 0u && !g_p2_prev_ok) d = 0;
            if (d < -127) d = -127;
            g_p2_bb[k] = (u8)(s8)d;
            prev = ph[k];
        }
        g_p2_prev = prev; g_p2_prev_ok = 1;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t1));
        g_p2_tk += t1 - t0;
        bb_ring_push(g_p2_bb, take);
        e_recs += take;
        done++;
        if (done < frames) {
            u->status = 0; u->actual_length = 0; u->buffer_length = (s32)X4L_BUFLEN;
            if (sys_ioctl(fd, USBDEVFS_SUBMITURB, u) < 0) { ok = 0; break; }
            queued++;
        }
    }
    if (queued > 0u) {
        for (u32 i = 0u; i < X4L_URBS; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_x4l_urbs[i]);
        while (queued > 0u) {
            struct usbdevfs_urb *u = NULL;
            if (sys_ioctl(fd, USBDEVFS_REAPURB, &u) < 0) break;
            if (prereq_is_urb(u)) continue;
            queued--;
        }
    }
    if (!ok) { stream_fail_log("p2 data", (s64)done); return -1; }
    if (!got_st && bulk_read_exact(fd, (u8 *)st, sizeof(st), tmo) != 0) { stream_fail_log("p2 stats", -1); return -1; }
    g_p2_frames += done; g_p2_recs += e_recs; g_p2_lost += e_lost;
    {
        char b[260], *bp = b;
        const u64 tot = (u64)e_recs + e_lost;
        bp = buf_str(bp, "[p2] frames="); bp = buf_u64(bp, done);
        bp = buf_str(bp, " lost_pm="); bp = buf_u64(bp, tot ? (u64)e_lost * 1000u / tot : 0u);
        bp = buf_str(bp, " changes="); bp = buf_u64(bp, st[14]);
        bp = buf_str(bp, " pair="); bp = buf_u64(bp, g_p2_last_pair & 3u); *bp++ = '/'; bp = buf_u64(bp, (g_p2_last_pair >> 2) & 3u);
        bp = buf_str(bp, (g_p2_last_pair & 16u) ? " both" : " one");
        bp = buf_str(bp, " ns="); bp = buf_u64(bp, e_recs ? g_p2_tk * 1000000000ull / p2_frq() / e_recs : 0u);
        bp = buf_str(bp, " bad="); bp = buf_u64(bp, g_p2_bad);
        bp = buf_str(bp, " ms="); bp = buf_u64(bp, (now_us() - g_stream_hdr_us) / 1000u);
        bp = buf_str(bp, " tk="); bp = buf_u64(bp, st[12]);
        bp = buf_str(bp, " cyc all/pack/usb="); bp = buf_u64(bp, st[3]); *bp++ = '/'; bp = buf_u64(bp, st[4]); *bp++ = '/'; bp = buf_u64(bp, st[5]);
        bp = buf_str(bp, " back="); bp = buf_u64(bp, st[6]);
        bp = buf_str(bp, " buf="); bp = buf_u64(bp, st[7]);
        bp = buf_str(bp, " pw0..3=");
        for (int r = 0; r < 4; r++) { bp = buf_u64(bp, (u64)st[8 + r]); *bp++ = r < 3 ? '/' : '\n'; }
        sys_write(1, b, (size_t)(bp - b));
        g_p2_tk = 0u;
    }
    rsp->status = 0u;
    g_last_in_us = now_us();
    return 0;
}

#define ALT_BLK      32768u
#define ALT_BLKS     64u
#define ALT_MAGIC    0x31424b52u
static u8  g_alt_blk[ALT_BLK] __attribute__((aligned(64)));
static u8  g_alt_all[ALT_BLKS * ALT_BLK] __attribute__((aligned(64)));
static u64 g_alt_next, g_alt_lost, g_alt_samp, g_alt_log_us;
static int g_alt_have;
static u32 g_alt_refused;

/* one request of the alternative hook: ALT_BLKS blocks of FM bytes, each with a 32-byte header carrying the
 * absolute index of its first sample; a gap between blocks is lost signal and filled as such */
/* one setup command to the alternative hook, its answer read and logged */
static u32 alt_cmd(int fd, u32 cmd, u32 a0)
{
    struct odji_req req = { ODJI_MAGIC, cmd, a0, 0u, 0u, 0u };
    struct odji_rsp r = { 0u, 0u, 0xffffffffu, 0u };
    u8 pay[64];
    if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) == (s64)sizeof(req) &&
        bulk_read_exact(fd, (u8 *)&r, sizeof(r), 3000) == 0 && r.len && r.len <= sizeof(pay))
        bulk_read_exact(fd, pay, r.len, 1000);
    char b[80], *bp = b;
    bp = buf_str(bp, "[alt] cmd "); bp = buf_u64(bp, cmd); bp = buf_str(bp, " status 0x");
    bp = buf_hex16(bp, r.status >> 16); bp = buf_hex16(bp, r.status & 0xffffu); *bp++ = '\n';
    sys_write(1, b, (size_t)(bp - b));
    return r.status;
}

/* the second core's counters and memory map (as the hook's own receiver reads them), to the log */
static void alt_cp_status(int fd)
{
    {   /* the hook's own profile: cpt blocks samples overruns stalls backlog tot_lo tot_hi inv demod clean usb blkmax cache */
        struct odji_req req = { ODJI_MAGIC, 21u, 0u, 0u, 0u, 0u };
        struct odji_rsp r;
        u32 w[14];
        if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) == (s64)sizeof(req) &&
            bulk_read_exact(fd, (u8 *)&r, sizeof(r), 3000) == 0 && r.len == 56u &&
            bulk_read_exact(fd, (u8 *)w, 56u, 1000) == 0) {
            char b[260], *bp = b;
            bp = buf_str(bp, "[altprof]");
            for (u32 k = 0u; k < 14u; k++) { *bp++ = ' '; bp = buf_u64(bp, w[k]); }
            *bp++ = '\n';
            sys_write(1, b, (size_t)(bp - b));
        }
    }
    static const u32 at[5] = { 0x611ff000u, 0x611ff040u, 0x611ff100u, 0xe000ed78u, 0xe000ef90u }, nw[5] = { 14u, 24u, 36u, 4u, 4u };
    for (u32 i = 0u; i < 5u; i++) {
        struct odji_req req = { ODJI_MAGIC, 2u, at[i], nw[i], 0u, 0u };
        struct odji_rsp r;
        u32 w[40];
        if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) != (s64)sizeof(req) ||
            bulk_read_exact(fd, (u8 *)&r, sizeof(r), 3000) != 0 || r.len != nw[i] * 4u ||
            bulk_read_exact(fd, (u8 *)w, r.len, 1000) != 0) { out_str("[alt] cp-status read failed\n"); return; }
        for (u32 j = 0u; j < nw[i]; j += 4u) {
            char b[120], *bp = b;
            bp = buf_str(bp, "[altcp] "); bp = buf_hex16(bp, (at[i] + j * 4u) & 0xffffu);
            for (u32 k = j; k < j + 4u && k < nw[i]; k++) { *bp++ = ' '; bp = buf_hex16(bp, w[k] >> 16); bp = buf_hex16(bp, w[k] & 0xffffu); }
            *bp++ = '\n';
            sys_write(1, b, (size_t)(bp - b));
        }
    }
}

/* the radio main core's MPU regions (RNR selected by a write, RBAR/RASR read), while no stream runs */
static void alt_ap_mpu(int fd)
{
    for (u32 r = 0u; r < 16u; r++) {
        u32 m[6 + 2] = { ODJI_MAGIC, 8u, 1u, 0u, 0u, 0u, 0xe000ed98u, r };
        struct odji_rsp rs;
        if (bulk_xfer(fd, EP_OUT, m, sizeof(m), 2000) != (s64)sizeof(m) ||
            bulk_read_exact(fd, (u8 *)&rs, sizeof(rs), 3000) != 0) return;
        if (rs.len) { u8 t[64]; if (rs.len <= 64u) bulk_read_exact(fd, t, rs.len, 1000); }
        struct odji_req req = { ODJI_MAGIC, 2u, 0xe000ed9cu, 2u, 0u, 0u };
        u32 w[2] = {0};
        if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) != (s64)sizeof(req) ||
            bulk_read_exact(fd, (u8 *)&rs, sizeof(rs), 3000) != 0 || rs.len != 8u ||
            bulk_read_exact(fd, (u8 *)w, 8u, 1000) != 0) return;
        char b[80], *bp = b;
        bp = buf_str(bp, "[altap] region "); bp = buf_u64(bp, r); *bp++ = ' ';
        bp = buf_hex16(bp, w[0] >> 16); bp = buf_hex16(bp, w[0] & 0xffffu); *bp++ = ' ';
        bp = buf_hex16(bp, w[1] >> 16); bp = buf_hex16(bp, w[1] & 0xffffu); *bp++ = '\n';
        sys_write(1, b, (size_t)(bp - b));
    }
    u32 m[6 + 2] = { ODJI_MAGIC, 8u, 1u, 0u, 0u, 0u, 0xe000ed98u, 12u };
    struct odji_rsp rs;
    if (bulk_xfer(fd, EP_OUT, m, sizeof(m), 2000) == (s64)sizeof(m)) bulk_read_exact(fd, (u8 *)&rs, sizeof(rs), 3000);
}

static int alt_send_req(int fd)
{
    struct odji_req req = { ODJI_MAGIC, 18u, 3u, 5u, ALT_BLKS * ALT_BLK, 1u | (1u << 13) | (1u << 20) };
    return bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) == (s64)sizeof(req) ? 0 : -1;
}

/* a command for the hook while a stream request is queued: read that response away first */
static void alt_drain(int fd)
{
    struct odji_rsp r;
    g_alt_pending = 0;
    if (bulk_read_exact(fd, (u8 *)&r, sizeof(r), 3000) != 0) return;
    for (u32 left = r.len; left; ) {
        u32 n = left < ALT_BLK ? left : ALT_BLK;
        if (bulk_read_exact(fd, g_alt_blk, n, 3000) != 0) return;
        left -= n;
    }
}

static int alt_stream_epoch(int fd, struct odji_rsp *rsp, u32 tmo)
{
    if (g_alt_cfg_fd != fd) {
        g_alt_pending = 0;
        if (alt_set_cfg(fd) != 0) { stream_fail_log("alt cfg", -1); return -1; }
        g_alt_cfg_fd = fd;
    }
    {   /* after each tune, as the hook's own receiver does: tune held, slow DC cal, search held, 32 KiB USB TX */
        static u32 s_nf_setup;
        if (s_nf_setup != g_alt_tuned) {
            s_nf_setup = g_alt_tuned;
            alt_cmd(fd, 20u, 1u);
            alt_cmd(fd, 23u, 1u);
            alt_cmd(fd, 22u, 1u);
            alt_cmd(fd, 26u, 32768u);
        }
    }
    {
        static u32 s_ep;
        if (++s_ep == 30u) { if (g_alt_pending) alt_drain(fd); alt_cp_status(fd); alt_ap_mpu(fd); }
    }
    /* the next request is sent while this one still delivers (as the hook expects), so the stream never stops */
    if (!g_alt_pending && alt_send_req(fd) != 0) { stream_fail_log("alt req", -1); return -1; }
    g_alt_pending = 0;
    const u64 t_req = now_us();
    if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0 || rsp->magic != ODJI_MAGIC || rsp->cmd != 18u) {
        stream_fail_log("alt hdr", -1); g_alt_cfg_fd = -1; return -1;
    }
    g_stream_hdr_us = now_us();
    if (rsp->status != 0u || rsp->len != ALT_BLKS * ALT_BLK) {
        if (rsp->len && rsp->len <= sizeof(g_alt_blk)) bulk_read_exact(fd, g_alt_blk, rsp->len, tmo);
        if (rsp->status != g_alt_refused) {
            char b[80], *bp = b;
            bp = buf_str(bp, "[alt] stream refused, status 0x"); bp = buf_hex16(bp, rsp->status >> 16);
            bp = buf_hex16(bp, rsp->status & 0xffffu); *bp++ = '\n';
            sys_write(1, b, (size_t)(bp - b));
        }
        g_alt_refused = rsp->status;
        return -1;
    }
    g_alt_refused = 0u;
    /* the next request queued now; the whole window read in one pipelined transfer, so USB never waits on us */
    if (alt_send_req(fd) != 0) { stream_fail_log("alt prefetch", -1); return -1; }
    g_alt_pending = 1;
    if (bulk_read_exact(fd, g_alt_all, ALT_BLKS * ALT_BLK, tmo) != 0) { stream_fail_log("alt data", -1); g_alt_pending = 0; g_alt_cfg_fd = -1; return -1; }
    int lvl_done = 0;
    for (u32 k = 0u; k < ALT_BLKS; k++) {
        u8 *blk = g_alt_all + k * ALT_BLK;
        const u32 *h = (const u32 *)(const void *)blk;
        const u32 ns = h[6];
        if (h[0] != ALT_MAGIC || ns > ALT_BLK - 32u) { stream_fail_log("alt blk", (s64)h[0]); return -1; }
        if (!ns) continue;                              /* an empty block carries no position */
        const u64 abs = (u64)h[2] | ((u64)h[3] << 32);
        if (!g_alt_have || abs < g_alt_next) {          /* a new stream: the decoder starts over here */
            __atomic_store_n(&g_bb_seam_wr, __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        } else if (abs > g_alt_next) {
            const u64 gap = abs - g_alt_next;
            g_alt_lost += gap;
            x4l_fill(gap > 2000000u ? 2000000u : (u32)gap);
        }
        if (ns) { if (!lvl_done) { alt_level(blk + 32, ns); lvl_done = 1; } bb_ring_push(blk + 32, ns); }
        g_alt_next = abs + ns; g_alt_have = 1; g_alt_samp += ns;
    }
    rsp->status = 0u;
    g_last_in_us = now_us();
    const u64 now = now_us();
    if (now - g_alt_log_us >= 4000000ULL) {
        char b[220], *bp = b;
        bp = buf_str(bp, "[alt] samples="); bp = buf_u64(bp, g_alt_samp);
        bp = buf_str(bp, " hdr_ms="); bp = buf_u64(bp, (g_stream_hdr_us - t_req) / 1000ULL);
        bp = buf_str(bp, " epoch_ms="); bp = buf_u64(bp, (now - t_req) / 1000ULL);
        bp = buf_str(bp, " abs="); bp = buf_u64(bp, g_alt_next);
        bp = buf_str(bp, " lost_pm="); bp = buf_u64(bp, (g_alt_samp + g_alt_lost) ? g_alt_lost * 1000ULL / (g_alt_samp + g_alt_lost) : 0ULL);
        bp = buf_str(bp, " tip="); if (g_alt_tip_log < 0) { *bp++ = 45; bp = buf_u64(bp, (u64)(-g_alt_tip_log)); } else bp = buf_u64(bp, (u64)g_alt_tip_log);
        *bp++ = '\n';
        sys_write(1, b, (size_t)(bp - b));
        g_alt_log_us = now; g_alt_samp = g_alt_lost = 0ULL;
    }
    return 0;
}

/* ---- tg hook receiver: the reader of its packed stream (as its radio.c), the combining (as its view.c clean()) ---- */
static inline u64 cntvct_now(void);
static inline u64 cntfrq_hz(void);
#include "tghook/iq_pack.h"
#include "tghook/mrc4.h"
#include "tghook/iqlp.h"
#define TG_URBS     128u
#define TG_URB_LEN  32768u
#define TG_CHUNK    64u
#define TG_FLAGS    (IQP_F_CACHED | IQP_F_HOLD | IQP_F_BW(5) | IQP_F_STRIDE(4) | IQP_F_FOUR | IQP_F_FAST_GAIN)
static u8 g_tg_buf[TG_URBS][TG_URB_LEN] __attribute__((aligned(64)));
static struct usbdevfs_urb g_tg_in[TG_URBS], g_tg_out;
static struct odji_req g_tg_outreq, g_tg_q, g_tg_more;
static u32 g_tg_queued, g_tg_out_busy, g_tg_head, g_tg_pos, g_tg_len, g_tg_have;
static u8 g_tg_frame[TG_URB_LEN] __attribute__((aligned(16)));     /* the spare: a frame for a full ring */
#define TG_RING 128u
static u8 g_tg_ring[TG_RING][TG_URB_LEN] __attribute__((aligned(64)));
static volatile u32 g_tg_wr, g_tg_rd, g_tg_reset;
static u32 g_tg_carry;
static u8 g_tg_stack[65536u] __attribute__((aligned(16)));
static int g_tg_clean_on;
static struct iqp_stats g_tg_st;
static volatile u64 g_tg_busy_tk, g_tg_t_mrc, g_tg_t_lp;
#define TG_BLKS 64u
struct tg_blk { u32 n, lost; int gain, fresh; u8 ph[IQLP_MAX + 16]; };
static struct tg_blk g_tg_blk[TG_BLKS];
static volatile u32 g_tg_bwr, g_tg_brd;
static u32 g_tg_blost, g_tg_bdrop; static int g_tg_bfresh;
static u8 g_tg_lut[IQP_LUT_SIZE];
static mrc4_t g_tg_m;
static iqlp_t g_tg_lp;
static u64 g_tg_samp, g_tg_lost, g_tg_ringlost, g_tg_paused, g_tg_log_us;
static u32 g_tg_frames, g_tg_pk_max, g_tg_gain;
static int g_tg_fd_cur = -1;
static u64 g_tg_wait_us;

static int tg_submit(struct usbdevfs_urb *u, u32 ep, void *data, u32 len)
{
    mset(u, 0, sizeof(*u));
    u->type = USBDEVFS_URB_TYPE_BULK;
    u->endpoint = (u8)ep;
    u->buffer = data;
    u->buffer_length = (s32)len;
    return sys_ioctl(g_tg_fd_cur, USBDEVFS_SUBMITURB, u) < 0 ? -1 : 0;
}

static int tg_submit_in(u32 i)
{
    if (tg_submit(&g_tg_in[i], EP_IN, g_tg_buf[i], TG_URB_LEN) < 0) return -1;
    g_tg_queued++;
    return 0;
}

static struct usbdevfs_urb *tg_reap(u32 ms)
{
    for (;;) {
        struct usbdevfs_urb *u = NULL;
        if (sys_ioctl(g_tg_fd_cur, USBDEVFS_REAPURBNDELAY, &u) == 0) {
            if (u == &g_tg_out) g_tg_out_busy = 0; else g_tg_queued--;
            return u;
        }
        struct pollfd pfd = { g_tg_fd_cur, POLLOUT, 0 };
        struct timespec ts = { (s64)(ms / 1000u), (s64)((ms % 1000u) * 1000000u) };
        const u64 tw = now_us();
        s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
        g_tg_wait_us += now_us() - tw;
        if (pr == -4) continue;
        if (pr <= 0 || (pfd.revents & ~POLLOUT)) return NULL;
    }
}

static int tg_ask(const struct odji_req *q)
{
    if (g_tg_out_busy) return -1;
    g_tg_outreq = *q;
    if (tg_submit(&g_tg_out, EP_OUT, &g_tg_outreq, sizeof(g_tg_outreq)) < 0) return -1;
    g_tg_out_busy = 1;
    return 0;
}

static int tg_read_exact(void *dst, u32 n)
{
    u8 *o = (u8 *)dst;
    while (n) {
        if (g_tg_have && g_tg_pos < g_tg_len) {
            u32 c = g_tg_len - g_tg_pos < n ? g_tg_len - g_tg_pos : n;
            const u8 *src = g_tg_buf[(g_tg_head + TG_URBS - 1u) % TG_URBS] + g_tg_pos;
            u32 i = 0u;
            if ((((u64)o | (u64)src) & 7u) == 0u) for (; i + 8u <= c; i += 8u) *(u64 *)(void *)(o + i) = *(const u64 *)(const void *)(src + i);
            for (; i < c; i++) o[i] = src[i];
            o += c; n -= c; g_tg_pos += c;
            continue;
        }
        if (g_tg_have) { g_tg_have = 0; if (tg_submit_in((g_tg_head + TG_URBS - 1u) % TG_URBS) < 0) return -1; }
        struct usbdevfs_urb *u = tg_reap(1000u);
        if (!u || u->status != 0) return -1;
        if (u == &g_tg_out) continue;
        if (u != &g_tg_in[g_tg_head]) return -1;
        g_tg_len = (u32)u->actual_length; g_tg_pos = 0u; g_tg_have = 1;
        g_tg_head = (g_tg_head + 1u) % TG_URBS;
    }
    return 0;
}

static void tg_queue_stop(void)
{
    for (u32 i = 0u; i < TG_URBS; i++) sys_ioctl(g_tg_fd_cur, USBDEVFS_DISCARDURB, &g_tg_in[i]);
    if (g_tg_out_busy) sys_ioctl(g_tg_fd_cur, USBDEVFS_DISCARDURB, &g_tg_out);
    while ((g_tg_queued > 0u || g_tg_out_busy) && tg_reap(500u)) { }
    g_tg_queued = 0u; g_tg_out_busy = 0u;
}

/* stream off: the URBs taken back, and what the hook still sends read away (it gives up on the broken transfer) */
static void tg_stop(int fd)
{
    if (!g_tg_run) return;
    g_tg_fd_cur = fd;
    tg_queue_stop();
    g_tg_run = 0;
    sleep_us(300000u);
    u8 junk[16384];
    while (bulk_xfer(fd, EP_IN, junk, sizeof(junk), 50) > 0) { }
}

/* The O4 search's gain tables and the receivers' DC words (the hook's view/radio.c gain_msg): all three gains
 * `db`, slow DC tracking only, and the search let run so that the next window takes them */
static void tg_gain_idle(int fd, int db)
{
    static const u32 GA[5][3] = {
        { 0x71277468u, 0x0aec1900u, 0x06121e2du }, { 0x712775a4u, 0x0aec1900u, 0x06121e2du },
        { 0x712776e0u, 0x0aec1900u, 0x06121e2du }, { 0x7127781cu, 0x0aec1900u, 0x06121e28u },
        { 0x71277958u, 0x0aec1900u, 0x06121e2du } };
    static const u32 DC[8] = { 0x7120ebd4u, 0x7120ebf0u, 0x7120ec0cu, 0x7120ec28u,
                               0x7120ec44u, 0x7120ec60u, 0x7120ec7cu, 0x7120ec98u };
    struct { struct odji_req q; u32 w[2 * 5 + 8 + 1][2]; } m;
    const u32 g = (u8)(s8)db;
    u32 n = 0u;
    for (u32 i = 0u; i < 5u; i++) {
        m.w[n][0] = GA[i][0];      m.w[n++][1] = (GA[i][1] & 0xffffu) | g << 16 | g << 24;
        m.w[n][0] = GA[i][0] + 4u; m.w[n++][1] = (GA[i][2] & ~0xffu) | g;
    }
    for (u32 i = 0u; i < 8u; i++) { m.w[n][0] = DC[i]; m.w[n++][1] = 0x00000100u; }
    m.w[n][0] = 0x7302a690u; m.w[n++][1] = 0xe027e146u;
    m.q = (struct odji_req){ ODJI_MAGIC, CMD_W32_BATCH, n, 0u, 0u, 0u };
    struct odji_rsp r;
    if (bulk_xfer(fd, EP_OUT, &m, sizeof(m), 1000) != (s64)sizeof(m)) return;
    bulk_read_exact(fd, (u8 *)&r, sizeof(r), 3000);
}

/* one frame: four receivers combined (maximal ratio), 6 MHz channel filter, phase; as FM bytes into the ring */
static void tg_clean(const struct iqp_frame_hdr *h, const u8 *src)
{
    if (h->lost) {
        g_tg_lost += h->lost;
        g_tg_blost += h->lost;
        iqlp_reset(&g_tg_lp);                       /* no history across a gap */
    }
    const int n = (int)h->n;
    if (n <= 0 || n > IQLP_MAX) return;
    if ((h->fmt & IQP_FMT_MASK) != IQP_FMT_IQ8X4) return;
    if (h->peak > g_tg_pk_max) g_tg_pk_max = h->peak;
    if (h->shift >= IQP_GAIN_LEAST) g_tg_gain = h->shift;
    g_tg_samp += (u64)n;
    const u32 wr = g_tg_bwr;
    if (wr - __atomic_load_n(&g_tg_brd, __ATOMIC_ACQUIRE) >= TG_BLKS) {     /* the decoder is behind: a gap for it */
        g_tg_blost += (u32)n; g_tg_bdrop += (u32)n;
        iqlp_reset(&g_tg_lp);
        return;
    }
    struct tg_blk *b = &g_tg_blk[wr % TG_BLKS];
    g_tg_m.dc = 3;                                  /* 20 MHz: the bias of the dump's >> 4 and the averaging */
    const u64 ta = cntvct_now();
    mrc4_iq(&g_tg_m, (const int8_t *)(const void *)src, n, iqlp_i(&g_tg_lp), iqlp_q(&g_tg_lp));
    const u64 tb = cntvct_now();
    iqlp_phase(&g_tg_lp, n, g_tg_lut, b->ph);
    g_tg_t_mrc += tb - ta; g_tg_t_lp += cntvct_now() - tb;
    b->n = (u32)n; b->lost = g_tg_blost; b->fresh = g_tg_bfresh;
    b->gain = (int)g_tg_gain - IQP_GAIN_LEAST;
    g_tg_blost = 0u; g_tg_bfresh = 0;
    __atomic_store_n(&g_tg_bwr, wr + 1u, __ATOMIC_RELEASE);
    futex_wake(&g_tg_bwr, 1u);
}

/* ---- the view's decoder (tghook/tg_view.c): a thread of its own, as the view's main thread ---- */
static u64 g_tg_fields, g_tg_clear, g_tg_dec_tk;

static s32 compute_rssi_dbm(u32 pk_iq);
static volatile u32 g_tg_fseq;
static int g_tg_fclear;
static u8 g_tg_scale_stack[65536u] __attribute__((aligned(16)));

static void tg_field(int clear)
{
    g_tg_fields++; g_tg_clear += (u64)clear;
    g_tg_fclear = clear;
    __atomic_store_n(&g_tg_fseq, g_tg_fseq + 1u, __ATOMIC_RELEASE);
    futex_wake(&g_tg_fseq, 1u);
}

/* view.c scaler(): its own thread and core; then the daemon's canvas, HUD and recorder */
static void tg_scale_main(void)
{
    set_thread_nice(0, -10);
    (void)set_thread_affinity(0, 1ULL << 3);
    for (;;) {
        const u32 seq = __atomic_load_n(&g_tg_fseq, __ATOMIC_ACQUIRE);
        if (!tgv_waiting()) { futex_wait(&g_tg_fseq, seq); continue; }
        while (tgv_waiting() > 1u) tgv_scale();         /* behind: only the newest is shown */
        tgv_scale();
        const u32 band = __atomic_load_n(&g_bb_band, __ATOMIC_RELAXED);
        const u32 pk = g_tg_pk_max;
        render_live_video_band(__atomic_load_n(&g_bb_freq, __ATOMIC_RELAXED), BAND_NAMES[band < 11u ? band : 0u],
                               __atomic_load_n(&g_bb_ch, __ATOMIC_RELAXED), compute_rssi_dbm(pk > 2047u ? 2047u : pk),
                               0u, g_tg_fclear ? 100u : 0u, ++g_shm_seq_counter, 1, NULL, 0u, 0, 1);
    }
}

/* DIAG (analog.cmd dump-ph): 2 s of the phases as the decoder gets them -> ODJI_DIR/ph.bin, and where samples were
 * missing (offset, count) -> ph_lost.bin */
#define TG_PH_CAP (31u << 20)
static u8 g_tg_phd[TG_PH_CAP];
static u32 g_tg_phl[2048][2];
static volatile u32 g_tg_ph_req;
static u32 g_tg_ph_n, g_tg_ph_ln;
static void tg_ph_take(const struct tg_blk *b)
{
    if (!__atomic_load_n(&g_tg_ph_req, __ATOMIC_ACQUIRE)) return;
    if (b->lost && g_tg_ph_ln < 2048u) { g_tg_phl[g_tg_ph_ln][0] = g_tg_ph_n; g_tg_phl[g_tg_ph_ln++][1] = b->lost; }
    u32 k = b->n; if (k > TG_PH_CAP - g_tg_ph_n) k = TG_PH_CAP - g_tg_ph_n;
    for (u32 i = 0u; i < k; i++) g_tg_phd[g_tg_ph_n + i] = b->ph[i];
    g_tg_ph_n += k;
    if (g_tg_ph_n >= TG_PH_CAP) {
        write_file_atomic(ODJI_DIR "/ph.tmp", ODJI_DIR "/ph.bin", g_tg_phd, g_tg_ph_n);
        write_file_atomic(ODJI_DIR "/phl.tmp", ODJI_DIR "/ph_lost.bin", g_tg_phl, g_tg_ph_ln * 8u);
        g_tg_ph_n = g_tg_ph_ln = 0u;
        __atomic_store_n(&g_tg_ph_req, 0u, __ATOMIC_RELEASE);
    }
}

static void tg_view_main(void)
{
    /* not real-time (the decoder threads' default): the display's threads (sdr-view, nice -10) then wait on this core and
     * take 20 ms to put a picture on the panel, over its scan: torn pictures. Their nice. */
    { int param = 0; (void)sc6(SYS_sched_setscheduler, 0u, 0u, (u64)&param, 0, 0, 0); }
    set_thread_nice(0, -10);
    (void)spawn_worker_thread(tg_scale_main, g_tg_scale_stack + sizeof(g_tg_scale_stack), CLONE_THREAD_FLAGS);
    for (;;) {
        const u32 wr = __atomic_load_n(&g_tg_bwr, __ATOMIC_ACQUIRE), rd = g_tg_brd;
        if (wr == rd) { futex_wait(&g_tg_bwr, wr); continue; }
        struct tg_blk *b = &g_tg_blk[rd % TG_BLKS];
        if (b->fresh) tgv_reset();
        tg_ph_take(b);
        const u64 t0 = cntvct_now();
        tgv_block(b->ph, (int)b->n, b->lost, b->gain, tg_field);
        g_tg_dec_tk += cntvct_now() - t0;
        __atomic_store_n(&g_tg_brd, rd + 1u, __ATOMIC_RELEASE);
    }
}

static void tg_clean_main(void)
{
    u32 reset_seen = 0u;
    set_thread_nice(0, -10);            /* not SCHED_FIFO as its own (that starved the goggles here): CFS, at the display's nice */
    (void)set_thread_affinity(0, 1ULL << 2);     /* not beside the reader on cpu0 (USB and its interrupts): the decoder helpers' core, idle here */
    for (;;) {
        const u32 wr = __atomic_load_n(&g_tg_wr, __ATOMIC_ACQUIRE), rd = g_tg_rd;
        if (wr == rd) { futex_wait(&g_tg_wr, wr); continue; }
        const u32 rs = __atomic_load_n(&g_tg_reset, __ATOMIC_ACQUIRE);
        if (rs != reset_seen) {                         /* a new stream: the decoder starts over here */
            reset_seen = rs;
            mrc4_reset(&g_tg_m); iqlp_reset(&g_tg_lp);
            g_tg_bfresh = 1; g_tg_blost = 0u;
        }
        const u8 *f = g_tg_ring[rd % TG_RING];
        const u64 t0 = cntvct_now();
        tg_clean((const struct iqp_frame_hdr *)(const void *)f, f + sizeof(struct iqp_frame_hdr));
        g_tg_busy_tk += cntvct_now() - t0;
        __atomic_store_n(&g_tg_rd, rd + 1u, __ATOMIC_RELEASE);
    }
}

static u64 g_tg_exit_us, g_tg_out_us, g_tg_out_max, g_tg_win_us;
static u32 g_tg_reqs, g_tg_fresh_n;
static int tg_stream_epoch(int fd, struct odji_rsp *rsp, u32 tmo)
{
    (void)tmo;
    {
        const u64 t = now_us();
        if (g_tg_exit_us) { const u64 d = t - g_tg_exit_us; g_tg_out_us += d; if (d > g_tg_out_max) g_tg_out_max = d; }
    }
    g_tg_fd_cur = fd;
    if (!g_tg_run) {
        static int built;
        if (!built) { iqp_build_phase_lut(g_tg_lut); built = 1; }
        static int rt;
        if (!rt) { rt = 1; set_stream_rt_prio(10); }   /* as the view's reader: late by a few ms, the hook's 3 ms ring overruns */
        if (!g_tg_clean_on) g_tg_clean_on = spawn_worker_thread(tg_clean_main, g_tg_stack + sizeof(g_tg_stack), CLONE_THREAD_FLAGS) > 0;
        __atomic_store_n(&g_tg_reset, g_tg_reset + 1u, __ATOMIC_RELEASE);   /* only this thread writes it */
        g_tg_head = g_tg_pos = g_tg_len = g_tg_have = g_tg_queued = g_tg_out_busy = 0u;
        for (u32 i = 0u; i < TG_URBS; i++) if (tg_submit_in(i) < 0) { stream_fail_log("tg urb", -1); tg_queue_stop(); return -1; }
        const u32 hdr = (u32)sizeof(struct iqp_frame_hdr);
        g_tg_q = (struct odji_req){ ODJI_MAGIC, CMD_IQ_STREAM_PACKED, TG_CHUNK, 0x0fu, (TG_URB_LEN - 1024u - hdr) / 8u, TG_FLAGS | IQP_F_KEEP };
        g_tg_more = g_tg_q; g_tg_more.a3 |= IQP_F_CONTINUE;
        if (tg_ask(&g_tg_q) < 0) { stream_fail_log("tg ask", -1); tg_queue_stop(); return -1; }
        g_tg_run = 1;
    }
    /* one request's answer: a header, its frames, the hook's statistics; the next request goes out at once */
    struct odji_rsp r;
    if (tg_read_exact(&r, sizeof(r)) < 0 || r.magic != ODJI_MAGIC || r.cmd != CMD_IQ_STREAM_PACKED) goto broke;
    g_stream_hdr_us = now_us();
    const u32 f = IQP_STATUS_FMT(r.status), n = IQP_STATUS_N(r.status);
    const u32 bytes = (f == IQP_FMT_IQ8X4 ? n * 8u : n) + (u32)sizeof(struct iqp_frame_hdr);
    if (bytes > TG_URB_LEN) goto broke;
    g_tg_reqs++; if (!IQP_STATUS_RESUMED(r.status)) g_tg_fresh_n++;
    if (tg_ask(&g_tg_more) < 0) goto broke;
    for (u32 i = 0u; i < g_tg_q.a0; i++) {
        const u32 wr = g_tg_wr;
        const int full = wr - __atomic_load_n(&g_tg_rd, __ATOMIC_ACQUIRE) >= TG_RING;
        u8 *slot = full ? g_tg_frame : g_tg_ring[wr % TG_RING];
        if (tg_read_exact(slot, bytes) < 0) goto broke;
        struct iqp_frame_hdr *h = (struct iqp_frame_hdr *)(void *)slot;
        if (h->magic != IQP_MAGIC || h->n * 8u + sizeof(*h) > bytes) goto broke;
        g_tg_frames++;
        if (full) { g_tg_carry += h->n + h->lost; continue; }
        h->lost += g_tg_carry; g_tg_carry = 0u;
        __atomic_store_n(&g_tg_wr, wr + 1u, __ATOMIC_RELEASE);
        futex_wake(&g_tg_wr, 1u);
    }
    struct iqp_stats st;
    if (tg_read_exact(&st, sizeof(st)) < 0 || st.magic != IQP_STATS_MAGIC) goto broke;
    g_tg_ringlost += st.lost; g_tg_paused += st.paused;
    g_tg_st = st;
    g_tg_q = g_tg_more;
    rsp->magic = ODJI_MAGIC; rsp->cmd = CMD_IQ_STREAM_PACKED; rsp->status = 0u; rsp->len = 0u;
    g_last_in_us = now_us();
    {
        const u64 now = now_us();
        if (now - g_tg_log_us >= 4000000ULL) {
            char b[400], *bp = b;
            bp = buf_str(bp, "[tg] samples="); bp = buf_u64(bp, g_tg_samp);
            bp = buf_str(bp, " frames="); bp = buf_u64(bp, g_tg_frames);
            bp = buf_str(bp, " lost="); bp = buf_u64(bp, g_tg_lost);
            bp = buf_str(bp, " ringlost="); bp = buf_u64(bp, g_tg_ringlost);
            bp = buf_str(bp, " paused="); bp = buf_u64(bp, g_tg_paused);
            bp = buf_str(bp, " peak="); bp = buf_u64(bp, g_tg_pk_max);
            bp = buf_str(bp, " gain_db="); if (g_tg_gain >= IQP_GAIN_ZERO) bp = buf_u64(bp, g_tg_gain - IQP_GAIN_ZERO); else { *bp++ = 45; bp = buf_u64(bp, IQP_GAIN_ZERO - g_tg_gain); }
            bp = buf_str(bp, " ref="); bp = buf_u64(bp, (u64)g_tg_m.ref);
            /* each antenna's power (smoothed mean of i^2+q^2 over the combiner's samples), so a dead or unplugged one shows */
            bp = buf_str(bp, " ant_pow=");
            for (int a = 0; a < 4; a++) { if (a) *bp++ = '/'; bp = buf_u64(bp, g_tg_m.p[a] > 0.0f ? (u64)g_tg_m.p[a] : 0ULL); }
            bp = buf_str(bp, " clean_ms_per_s="); bp = buf_u64(bp, g_tg_busy_tk * 1000ULL / cntfrq_hz() / 4ULL); g_tg_busy_tk = 0ULL;
            bp = buf_str(bp, " mrc/lp/push_ms="); bp = buf_u64(bp, g_tg_t_mrc * 1000ULL / cntfrq_hz() / 4ULL); *bp++ = '/';
            bp = buf_u64(bp, g_tg_t_lp * 1000ULL / cntfrq_hz() / 4ULL); *bp++ = '/'; bp = buf_u64(bp, g_tg_dec_tk * 1000ULL / cntfrq_hz() / 4ULL);
            bp = buf_str(bp, " fields="); bp = buf_u64(bp, g_tg_fields); bp = buf_str(bp, " clear="); bp = buf_u64(bp, g_tg_clear);
            bp = buf_str(bp, " decdrop="); bp = buf_u64(bp, g_tg_bdrop);
            bp = buf_str(bp, tgv_pal() ? " PAL" : " NTSC"); bp = buf_str(bp, tgv_locked() ? " hlock" : " nolock"); bp = buf_str(bp, tgv_color() ? " color" : " bw");
            g_tg_t_mrc = g_tg_t_lp = g_tg_dec_tk = 0ULL; g_tg_fields = g_tg_clear = 0ULL; g_tg_bdrop = 0u;
            bp = buf_str(bp, " win_ms="); bp = buf_u64(bp, (now - g_tg_log_us) / 1000ULL);
            bp = buf_str(bp, " outside_ms="); bp = buf_u64(bp, g_tg_out_us / 1000ULL); bp = buf_str(bp, " max_ms="); bp = buf_u64(bp, g_tg_out_max / 1000ULL);
            bp = buf_str(bp, " ppoll_ms="); bp = buf_u64(bp, g_tg_wait_us / 1000ULL); g_tg_wait_us = 0ULL;
            { extern unsigned tgv_odd_fields, tgv_lost_events, tgv_odd_after_lost; bp = buf_str(bp, " oddfields="); bp = buf_u64(bp, tgv_odd_fields); bp = buf_str(bp, " lostev="); bp = buf_u64(bp, tgv_lost_events); bp = buf_str(bp, " odd_after_lost="); bp = buf_u64(bp, tgv_odd_after_lost); tgv_odd_fields = tgv_lost_events = tgv_odd_after_lost = 0u; }
            bp = buf_str(bp, " reqs="); bp = buf_u64(bp, g_tg_reqs); bp = buf_str(bp, " restarted="); bp = buf_u64(bp, g_tg_fresh_n); g_tg_reqs = g_tg_fresh_n = 0u;
            g_tg_out_us = g_tg_out_max = 0ULL;
            bp = buf_str(bp, " | req: samples="); bp = buf_u64(bp, g_tg_st.samples);
            bp = buf_str(bp, " ticks="); bp = buf_u64(bp, g_tg_st.ticks);
            bp = buf_str(bp, " pack_kc="); bp = buf_u64(bp, g_tg_st.pack_cycles_lo / 1000u);
            bp = buf_str(bp, " usb_kc="); bp = buf_u64(bp, g_tg_st.usb_cycles_lo / 1000u);
            bp = buf_str(bp, " cyc_tick="); bp = buf_u64(bp, g_tg_st.cycles_per_tick);
            bp = buf_str(bp, " backlog="); bp = buf_u64(bp, g_tg_st.max_backlog);
            bp = buf_str(bp, " ccr="); bp = buf_hex16(bp, g_tg_st.ccr >> 16);
            *bp++ = '\n';
            sys_write(1, b, (size_t)(bp - b));
            g_tg_log_us = now; g_tg_samp = g_tg_lost = g_tg_ringlost = g_tg_paused = 0ULL; g_tg_frames = 0u; g_tg_pk_max = 0u;
        }
    }
    g_tg_exit_us = now_us();
    return 0;
broke:
    stream_fail_log("tg stream", -1);
    tg_queue_stop();
    g_tg_run = 0;
    sleep_us(300000u);
    {
        u8 junk[16384];
        while (bulk_xfer(fd, EP_IN, junk, sizeof(junk), 50) > 0) { }
    }
    return -1;
}

static int stream_epoch(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3, struct odji_rsp *rsp, u32 tmo)
{
    if (tg_hook_on()) return tg_stream_epoch(fd, rsp, tmo);
    if (alt_hook_on()) return alt_stream_epoch(fd, rsp, tmo);
    if (g_x4_live) {
        if ((g_x4_live == 2u || g_x4_live == 4u ? x4_stream_epoch(fd, rsp, tmo) : p2_stream_epoch(fd, rsp, tmo)) == 0) { g_x4l_fail = 0u; return 0; }
        if (++g_x4l_fail >= 3u) {
            g_x4_live = 0u;
            sys_write(1, "[x4] live off: the hook does not serve the four-receiver stream\n", 64);
        }
        return -1;
    }
    if (g_x4q_head != g_x4q_tail) x4q_drain();
    return s2_cmd_stream_to_ring(fd, cmd, a0, a1, a2, a3, rsp, tmo);
}

/* How long a parfor helper keeps spinning after a slice before it sleeps on the futex. A strip runs
 * 3-4 parfor phases a few tens of us apart; 600 'yield's (~1.5 us on the A55) put the helpers to sleep
 * between every phase and each wake-up cost up to ~1 ms under the goggles' load (strip 3.2 ms live
 * vs 1.8 ms with spinning helpers). analog.cmd: set-parspin us (0..5000). */
static volatile u32 g_par_spin_us = 600u;

/* Strips per field (analog.cmd: set-strips 4|6|8). A strip is decoded once all of its lines are in, so
 * its first line waits a whole strip: 4.2 ms at 4 strips, 2.8 ms at 6, 2.1 ms at 8 (NTSC). More strips
 * cost a little fixed work per strip. Latched at a field start / at lock, never inside a field. */
static volatile int g_num_strips = 4;

/* No signal: decode (and draw the snow) at most every g_idle_ms instead of ~80x per second. Without a
 * transmitter the decoder otherwise keeps a core busy for nothing and drains the goggles' battery; a
 * returning signal is still picked up within one interval. analog.cmd: set-idle-ms N (0 = off). */
static volatile u32 g_idle_ms = 100u;

static inline u64 cntvct_now(void)
{
    u64 v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static inline u64 cntfrq_hz(void)
{
    u64 v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v ? v : 24000000ULL;
}

/* Phase timers of fm_cvbs_demod.c (built with -DFMCVBS_PROF): ns via the generic timer, no syscall */
extern u64 fmcvbs_prof_acc[8];
u64 fmcvbs_prof_now_ns(void)
{
    static u64 s_frq;
    if (!s_frq) s_frq = cntfrq_hz();
    u64 t = cntvct_now();
    return (t / s_frq) * 1000000000ULL + ((t % s_frq) * 1000000000ULL) / s_frq;
}

static void par_helper_loop(int id)
{
    u32 seen = 0u;
    const u64 tick_per_us = (cntfrq_hz() + 999999ULL) / 1000000ULL;
    g_dec_tid[1 + id] = (s32)sc6(SYS_gettid, 0, 0, 0, 0, 0, 0);
    for (;;) {
        u32 g = __atomic_load_n(&g_par_gen, __ATOMIC_ACQUIRE);
        if (g == seen) {
            /* Spin through the gaps between the parfor phases of one strip, then futex sleep */
            const u64 t_end = cntvct_now() + (u64)g_par_spin_us * tick_per_us;
            u32 spin = 0u;
            while (g == seen) {
                __asm__ volatile("yield" ::: "memory");
                g = __atomic_load_n(&g_par_gen, __ATOMIC_ACQUIRE);
                if ((++spin & 63u) == 0u && cntvct_now() >= t_end) break;
            }
            if (g == seen) {
                futex_wait(&g_par_gen, seen);
                continue;
            }
        }
        seen = g;
        int total = g_par_rows;
        fm_cvbs_slice_fn fn = g_par_fn;
        void *ctx = g_par_ctx;
        int y0 = (id == 0) ? (total / 3) : ((total * 2) / 3);
        int y1 = (id == 0) ? ((total * 2) / 3) : total;
        if (fn && y1 > y0) fn(y0, y1, id + 1, ctx);
        __atomic_store_n(&g_par_done[id], seen, __ATOMIC_RELEASE);
    }
}

static void par_helper_0(void) { par_helper_loop(0); }
static void par_helper_1(void) { par_helper_loop(1); }

static void parfor_dispatch(int total_rows, fm_cvbs_slice_fn fn, void *ctx)
{
    if (!g_par_ok || total_rows < 24) {
        fn(0, total_rows, 0, ctx);
        return;
    }
    g_par_rows = total_rows;
    g_par_fn   = fn;
    g_par_ctx  = ctx;
    u32 gen = g_par_gen + 1u;
    __atomic_store_n(&g_par_gen, gen, __ATOMIC_RELEASE);
    futex_wake(&g_par_gen, 2u);
    fn(0, total_rows / 3, 0, ctx);
    while (__atomic_load_n(&g_par_done[0], __ATOMIC_ACQUIRE) != gen ||
           __atomic_load_n(&g_par_done[1], __ATOMIC_ACQUIRE) != gen) {
        __asm__ volatile("yield" ::: "memory");
    }
}

/* Wait with < 133 us precision until g_bb_wr >= target (or pause/epoch abort) */
static int bb_wait_for_wr(u64 target, u32 expected_epoch)
{
    for (;;) {
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE) != expected_epoch) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 0;
        }
        u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
        if (wr >= target) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 1;
        }
        u32 seq = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_bb_wake_target, target, __ATOMIC_RELEASE);
        /* Re-check after arming wake_target to eliminate lost-wakeup race */
        if (__atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE) >= target) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE) != expected_epoch) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 0;
        }
        futex_wait(&g_bb_wake_seq, seq);
    }
}

static void demod_ensure_config(u32 vmode, int reset_demod, u32 ant_sel)
{
    u32 want_fs = (vmode == 1u) ? 7680000u : 15360000u;
    if (reset_demod || !g_demod_inited) {
        fm_cvbs_init(&g_demod, want_fs, vmode != 1u);
        fm_cvbs_set_video_mode(&g_demod, (cvbs_vmode_t)vmode);
        fm_cvbs_set_parfor(&g_demod, g_par_ok ? parfor_dispatch : NULL);
        g_demod.invert_fm = g_invert_fm;
        g_demod_inited = 1;
        g_last_std_applied = -1;
        g_nolock_streak = 0u;
        g_poor_streak = 0u;
        g_locked_ntsc = 0;
        if (reset_demod) {
            g_pol_locked = 0;
            g_last_good_us = 0ULL;
            for (u32 i = 0u; i < 4u; i++) g_ant_scores[i] = -1000;
            g_ant_probe_idx = 0u;
            g_ant_probe_rem = (ant_sel == 0u) ? 4u : 0u;
        }
    } else {
        if (g_demod.invert_fm != g_invert_fm) g_demod.invert_fm = g_invert_fm;
        if (g_demod.sample_rate_hz != want_fs) g_demod.sample_rate_hz = want_fs;
        if (g_demod.video_mode != (cvbs_vmode_t)vmode) {
            fm_cvbs_set_video_mode(&g_demod, (cvbs_vmode_t)vmode);
        }
    }
    if (g_last_std_applied != g_std_override) {
        cvbs_std_t st = (g_std_override == 1) ? CVBS_STD_NTSC :
                        (g_std_override == 2) ? CVBS_STD_PAL  : CVBS_STD_AUTO;
        fm_cvbs_set_standard(&g_demod, st);
        g_last_std_applied = g_std_override;
    }
}

static s32 compute_rssi_dbm(u32 pk_iq)
{
    s32 gain_atten_db = g_gain_db[g_rf_gain_idx];
    s32 dbm = -112 + approx_20log10(pk_iq * 6u + 1u) - 10 + gain_atten_db;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

static void demod_worker_main(void)
{
    g_dec_tid[0] = (s32)sc6(SYS_gettid, 0, 0, 0, 0, 0, 0);
    if (tg_hook_on()) tg_view_main();      /* four antennas: the view's decoder, never ours */
    u32    seen_epoch        = 0xffffffffu;
    u32    seen_reset_epoch  = 0u;
    u32    last_vmode        = 0xffffffffu;
    int    prev_aspect       = -1;
    int    slice_locked      = 0;
    int    next_slice        = 0;
    double stream_vsync_abs  = 0.0;
    double next_field_l      = 0.0;   /* lines from stream_vsync_abs to the next field's origin */
    int    cur_ns            = 4;     /* strips per field of the field being decoded */
    u64    last_full_end     = 0ULL;
    u32    s_novsync_streak  = 0u;
    u32    s_perf_cnt        = 0u;
    u32    s_slice_ok_cnt    = 0u;
    u32    s_resync_cnt      = 0u;
    u32    s_rs_win = 0u, s_rs_lap = 0u, s_rs_behind = 0u, s_rs_dec = 0u; /* DIAG: strip resync reasons */
    u32    s_s0_miss = 0u;                                                 /* fields in a row whose strip 0 found no V-sync */
    u32    s_s0_pred = 0u, s_pred_cnt = 0u;                                /* strip 0 on the predicted origin: run length, total */
    u32    s_fw_run = 0u, s_fw_skip = 0u;                                  /* flywheel: run length, skips */
    static u32 s_sf[10];        /* DIAG: strip decode failures by fm_cvbs strip_fail code */
    u64    s_sum_dec_us      = 0ULL;
    u64    s_sum_ren_us      = 0ULL;
    u64    s_sum_rf2shm_us   = 0ULL;
    u64    relock_pos        = 0ULL;  /* != 0: fast V-relock searching from here (NTSC) */
    u64    relock_limit      = 0ULL;
    u64    relock_wait       = 0ULL;
    u32    s_relock_ok = 0u, s_relock_fail = 0u;
    u64    s_max_dec_us = 0ULL;
    static u32 s_bh_strip[8]; u32 s_bh_max = 0u, s_bh_sum = 0u, s_bh_n = 0u;
    u64    s_last_full_us    = 0ULL;  /* last full-field decode (no-signal throttle) */

    for (;;) {
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_bb_paused, 1u, __ATOMIC_RELEASE);
            slice_locked = 0;
            relock_pos = 0ULL;
            u32 wseq = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_ACQUIRE);
            if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE)) {
                futex_wait(&g_bb_wake_seq, wseq);
            }
            continue;
        }
        __atomic_store_n(&g_bb_paused, 0u, __ATOMIC_RELEASE);
        dec_nice_update(g_last_good_us != 0ULL && now_us() - g_last_good_us < 1000000ULL);

        u32 cur_epoch = __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE);
        u32 cur_vmode = __atomic_load_n(&g_bb_vmode, __ATOMIC_ACQUIRE);
        u32 cur_ant   = __atomic_load_n(&g_bb_ant,   __ATOMIC_RELAXED);
        u32 cur_chain = __atomic_load_n(&g_bb_chain, __ATOMIC_RELAXED);
        u32 cur_freq  = __atomic_load_n(&g_bb_freq,  __ATOMIC_RELAXED);
        u32 cur_band  = __atomic_load_n(&g_bb_band,  __ATOMIC_RELAXED);
        u32 cur_ch    = __atomic_load_n(&g_bb_ch,    __ATOMIC_RELAXED);
        u32 cur_pk    = __atomic_load_n(&g_bb_pk_iq, __ATOMIC_RELAXED);
        u32 cur_reset_ep = __atomic_load_n(&g_bb_reset_epoch, __ATOMIC_ACQUIRE);
        int do_reset     = (cur_reset_ep != seen_reset_epoch) ? 1 : 0;
        if (do_reset) seen_reset_epoch = cur_reset_ep;

        if (cur_epoch != seen_epoch || cur_vmode != last_vmode || do_reset) {
            seen_epoch   = cur_epoch;
            last_vmode   = cur_vmode;
            slice_locked = 0;
            relock_pos   = 0ULL;
            last_full_end = __atomic_load_n(&g_bb_epoch_start_wr, __ATOMIC_ACQUIRE);
            demod_ensure_config(cur_vmode, do_reset, cur_ant);
        } else {
            demod_ensure_config(cur_vmode, 0, cur_ant);
        }

        /* Aspect switch while locked -> force 1 full-frame blit to cleanly clear/fill pillarboxes */
        int cur_aspect = g_aspect_16_9;
        if (prev_aspect != cur_aspect) {
            prev_aspect = cur_aspect;
            slice_locked = 0;
        }

        /* ---- FAST PATH: 4-Strip Quarter-Field Beam-Racing (~5.0 ms PAL / ~4.17 ms NTSC!) ---- */
        if (slice_locked && g_demod.tbc_L_exact > 200.0) {
            if (next_slice == 0) cur_ns = g_num_strips;
            const int num_strips = cur_ns;
            const int is_pal     = (g_demod.detected_std == CVBS_STD_PAL) ? 1 : 0;
            const int first_act  = is_pal ? 23  : 20;
            const int active_h   = is_pal ? 288 : 240;
            const int strip_h    = active_h / num_strips; /* 72 PAL / 60 NTSC */
            const int y0         = next_slice * strip_h;
            const int is_last_st = (next_slice == num_strips - 1) ? 1 : 0;
            const int y1         = is_last_st ? active_h : ((next_slice + 1) * strip_h);
            const double L       = g_demod.tbc_L_exact;

            double ws_d, we_d;
            if (next_slice == 0) {
                ws_d = stream_vsync_abs - 6.0 * L;
                we_d = stream_vsync_abs + (double)(first_act + y1 + 5) * L;
            } else if (!is_last_st) {
                ws_d = stream_vsync_abs + (double)(first_act + y0 - 3) * L;
                we_d = stream_vsync_abs + (double)(first_act + y1 + 5) * L;
            } else {
                ws_d = stream_vsync_abs + (double)(first_act + y0 - 3) * L;
                we_d = stream_vsync_abs + (double)(first_act + active_h + 3) * L;
            }
            if (ws_d < 0.0 || we_d <= ws_d || (we_d - ws_d) > (double)FM_FIELD_PAL_B) {
                slice_locked = 0;
                s_rs_win++;
                continue;
            }
            u64 win_start = (u64)ws_d;
            u64 win_end   = (u64)we_d;
            u32 win_len   = (u32)(win_end - win_start);

            if (!bb_wait_for_wr(win_end, seen_epoch)) {
                continue;
            }
            u64 wr_now = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
            /* The ring grows in USB read chunks (16 KiB = ~17 lines with the 24 KiB TX requests), so a
             * window can be 'late' by up to one chunk the moment it becomes complete: allow that slack. */
            if (wr_now > win_start + (u64)(BB_RING_SZ - 32768u) ||
                wr_now > win_end + (u64)(10.0 * L) + (u64)g_strip_slack) {
                const int lapped = (wr_now > win_start + (u64)(BB_RING_SZ - 32768u)) ? 1 : 0;
                s_bh_strip[next_slice & 7]++;
                { u32 lg = (u32)((double)(wr_now - win_end) / L); if (lg > s_bh_max) s_bh_max = lg; s_bh_sum += lg; s_bh_n++; }
                if (!lapped && next_field_l > 250.0) {
                    /* Too far behind to catch up: stay locked and skip ahead to the field at the live
                     * edge. The field origins are known (NTSC 263/262 alternating, PAL 312.5), so no
                     * V-sync search is needed; strip 0 re-checks the V-sync position anyway. */
                    do {
                        stream_vsync_abs += next_field_l * L;
                        next_field_l = (is_pal ? 625.0 : 525.0) - next_field_l;
                    } while (stream_vsync_abs + 85.0 * L < (double)wr_now);
                    next_slice = 0;
                    s_rs_behind++;
                    s_resync_cnt++;
                    continue;
                }
                /* Ring lapped -> jump straight to live edge (ZERO stale lag!) */
                slice_locked = 0;
                s_resync_cnt++;
                relock_pos   = wr_now - (u64)(24.0 * L);
                relock_limit = relock_pos + (u64)((is_pal ? 390.0 : 330.0) * L);
                relock_wait  = 0ULL;
                if (lapped) s_rs_lap++; else s_rs_behind++;
                continue;
            }

            u64 wake_ts = __atomic_load_n(&g_bb_wake_ts_us, __ATOMIC_RELAXED);
            {   /* latency cap: write-time of the freshest shown sample (win_end).
                 * g_bb_last_write_us is the live-edge (g_bb_wr) write time; subtract the
                 * small edge->win_end gap (samples @ 15.36 MSPS) to land on win_end. */
                u64 lw  = __atomic_load_n(&g_bb_last_write_us, __ATOMIC_RELAXED);
                u64 wrn = __atomic_load_n(&g_bb_wr, __ATOMIC_RELAXED);
                u64 lag_us = (wrn > win_end) ? ((wrn - win_end) * 1000ULL / 15360ULL) : 0ULL;
                g_cap_wake_us = (lw > lag_us) ? (lw - lag_us) : lw;
            }
            u64 t_dec0 = now_us();
            /* Pre-wake the parfor helpers: they slept while this thread waited for the strip's samples
             * and now spin (g_par_spin_us) through the serial head of the strip, so the render parfor
             * starts without their wake-up latency (300-900 us under the goggles' load). */
            if (g_par_ok) futex_wake(&g_par_gen, 2u);
            bb_ring_copy_out(win_start, g_slice_buf, win_len);

            u32 h_before = g_demod.hsync_count;
            u32 c_before = g_demod.color_lines_count;
            int win_hole = 0;
            {   /* holes inside this window (sample index in g_slice_buf) */
                u64 hs = ~0ULL, he = 0ULL;
                const u32 hn = __atomic_load_n(&g_bb_hole_n, __ATOMIC_ACQUIRE);
                for (u32 k = 0u; k < BB_HOLES && k < hn; k++) {
                    const u64 a = g_bb_holes[(hn - 1u - k) % BB_HOLES].s, b = g_bb_holes[(hn - 1u - k) % BB_HOLES].e;
                    if (b <= win_start) break;                 /* older holes lie further back */
                    if (a >= win_end) continue;
                    if (a < hs) hs = a;
                    if (b > he) he = b;
                }
                const u64 op = __atomic_load_n(&g_bb_hole_open, __ATOMIC_ACQUIRE);
                if (op && op - 1ULL < win_end) { if (op - 1ULL < hs) hs = op - 1ULL; he = win_end; }
                if (he > hs) {
                    win_hole = 1;
                    g_demod.hole_s = (hs > win_start) ? (int)(hs - win_start) : 0;
                    g_demod.hole_e = (he < win_end) ? (int)(he - win_start) : (int)win_len;
                } else {
                    g_demod.hole_s = 0; g_demod.hole_e = 0;
                }
            }
            double v_rel = stream_vsync_abs - (double)win_start;
            /* strip 0 may run on the predicted origin when a gap hides the V-sync, but not for more
             * than 6 fields in a row without a measurement. -1 = "forecasting, but no prediction
             * now" (0 would read as "caller never forecasts" and let the decoder use its own). */
            g_demod.tbc_pred_field_lines = (next_slice == 0 && g_gapfill && s_s0_pred < 6u &&
                                            next_field_l > 250.0) ? next_field_l : -1.0;
            g_demod.strip_pred = 0;
            int seam_skip = 0;
            if (g_seam_guard) {
                const u64 seam = __atomic_load_n(&g_bb_seam_wr, __ATOMIC_ACQUIRE);
                if ((double)seam > stream_vsync_abs && seam < win_end) {
                    g_demod.hole_since_vs = 1;
                    if (next_slice != 0) seam_skip = 1;
                }
            }
            int sl_ok = seam_skip ? 0 : fm_cvbs_decode_strip_tbc_i8(&g_demod, (const s8 *)g_slice_buf, win_len,
                                                                    next_slice, num_strips, &v_rel);
            if (seam_skip) { g_demod.strip_fail = 12; g_demod.strip_fail_arg = 0; }
            g_demod.hole_s = 0; g_demod.hole_e = 0;   /* the full-field paths must not see a stale range */
            const int sl_pred = (sl_ok && next_slice == 0 && g_demod.strip_pred) ? 1 : 0;
            if (next_slice == 0) {
                if (sl_pred) { s_s0_pred++; s_pred_cnt++; }
                else if (sl_ok) s_s0_pred = 0u;
            }
            u64 t_dec1 = now_us();

            /* A wrong field origin (false V-relock) fails strip 0 in every field while the other strips
             * decode fine and keep the flywheel alive: the picture stayed rolled, with a frozen top
             * band, until the next stream seam (~0.5 s). Strips with a DMA gap do not count: the gap
             * may just hide the V-sync. */
            if (next_slice == 0) {
                if (sl_ok) { if (!sl_pred) s_s0_miss = 0u; }   /* a predicted strip proves nothing about the origin */
                else if (!win_hole) s_s0_miss++;
            }
            if (!sl_ok && g_gapfill && s_fw_run < (u32)num_strips &&
                !(next_slice == 0 && (s_s0_miss >= 3u || g_demod.hole_since_vs))) {
                /* (after a hole the predicted origin may be off by whole lines: relock at once) */
                /* Flywheel: the hook keeps the sample timeline across its DMA gaps, so the next strip
                 * is where the prediction says. Keep the old picture in this band and go on; strip 0
                 * re-measures the V-sync once it decodes again. A real signal loss runs out of the
                 * flywheel after one field and relocks below. */
                s_fw_run++;
                s_fw_skip++;
                if (g_demod.strip_fail >= 0 && g_demod.strip_fail < 10) s_sf[g_demod.strip_fail]++;
                if (is_last_st) {
                    /* publish the field anyway (old content in the failed bands) so the display
                     * cadence and the DVR/live output stay at the field rate */
                    g_demod.blit_vsoft = g_vsoft;
                    g_demod.blit_yoff_q8 = is_pal ? ((next_field_l > 312.5) ? -(g_bob_q8 * 3) / 2 : (g_bob_q8 * 3) / 2)
                                          : ((next_field_l > 262.5) ? -g_bob_q8 : g_bob_q8);
                    render_live_video_band(cur_freq, BAND_NAMES[cur_band], cur_ch, g_pipe_dbm, cur_ant,
                                           g_pipe_hsync, ++g_shm_seq_counter, 1, (const s8 *)g_slice_buf,
                                           win_len, next_slice, num_strips);
                    ++g_pipe_frames;
                    if (next_field_l < 250.0) next_field_l = is_pal ? 312.5 : 262.5;
                    stream_vsync_abs += next_field_l * L;
                    next_field_l = (is_pal ? 625.0 : 525.0) - next_field_l;
                    next_slice = 0;
                } else {
                    next_slice++;
                }
                continue;
            }
            if (!sl_ok) {
                /* Sample gap (stream boundary) or signal fade: relock on the next field's V-sync,
                 * else 1-field full TBC recovery */
                slice_locked = 0;
                s_s0_miss = 0u;
                s_s0_pred = 0u;
                s_resync_cnt++;
                s_rs_dec++;
                {
                    /* Search past this field's own V-sync: from a failed strip 0 the finder would
                     * return the same origin again and the same strip would fail in a loop */
                    relock_pos   = win_start;
                    if (stream_vsync_abs + 24.0 * L > (double)relock_pos) relock_pos = (u64)(stream_vsync_abs + 24.0 * L);
                    relock_limit = relock_pos + (u64)((is_pal ? 390.0 : 330.0) * L);
                    relock_wait  = 0ULL;
                }
                if (g_demod.strip_fail >= 0 && g_demod.strip_fail < 10) s_sf[g_demod.strip_fail]++;
                {   /* DIAG: where in the stream do strips fail? */
                    static u32 s_fl_n;
                    if ((s_fl_n++ & 7u) == 0u) {
                        u64 ep = __atomic_load_n(&g_bb_epoch_start_wr, __ATOMIC_ACQUIRE);
                        u64 wrn = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
                        char fb_[160], *fp = fb_;
                        fp = buf_str(fp, "[sfail] strip="); fp = buf_u64(fp, (u64)next_slice);
                        fp = buf_str(fp, " code="); fp = buf_u64(fp, (u64)g_demod.strip_fail);
                        fp = buf_str(fp, " arg="); fp = buf_u64(fp, (u64)(u32)g_demod.strip_fail_arg);
                        fp = buf_str(fp, " epL="); fp = buf_u64(fp, (u64)((double)(win_start > ep ? win_start - ep : 0ULL) / L));
                        fp = buf_str(fp, " lagL="); fp = buf_u64(fp, (u64)((double)(wrn - win_end) / L));
                        fp = buf_str(fp, " dec_us="); fp = buf_u64(fp, t_dec1 - t_dec0);
                        *fp++ = '\n';
                        sys_write(1, fb_, (size_t)(fp - fb_));
                    }
                }
                continue;
            }

            u32 h_gain   = g_demod.hsync_count - h_before;
            u32 clr_gain = g_demod.color_lines_count - c_before;
            s_fw_run = 0u;
            {   /* blank level for the hook's gap fill, in raw FM-S8 units */
                float bl = g_demod.tbc_frame_blank;
                int fb = (int)(bl >= 0.0f ? bl + 0.5f : bl - 0.5f);
                if (g_demod.invert_fm) fb = -fb;
                if (fb < -127) fb = -127; else if (fb > 127) fb = 127;
                g_fill_byte = 0x100u | ((u32)fb & 0xffu);
            }
            g_last_pk_iq = cur_pk;
            g_nolock_streak = 0u;
            g_pol_locked = 1;
            g_last_good_us = t_dec1;
            s_novsync_streak = 0u;
            g_locked_ntsc = (g_demod.detected_std == CVBS_STD_NTSC && g_std_override != 2) ? 1 : 0;

            s32 dbm = compute_rssi_dbm(cur_pk);
            u32 hs = (h_gain * (u32)num_strips) > 100u ? 100u : (h_gain * (u32)num_strips);
            g_pipe_dbm = dbm;
            g_pipe_hsync = hs;

            /* Score active chain for auto-diversity health */
            s32 qscore = (s32)h_gain * 16 + 180 + (s32)clr_gain * 8 - (s32)(g_demod.click_rate * 500.0f);
            if (cur_chain < 4u) g_ant_scores[cur_chain] = qscore;
            if (cur_ant == 0u && g_ant_probe_rem == 0u) {
                if (qscore < 600 && cur_pk >= 110u && cur_pk < 850u) {
                    if (++g_poor_streak >= 180u) {
                        g_poor_streak = 0u;
                        for (u32 i = 0u; i < 4u; i++) g_ant_scores[i] = -1000;
                        g_ant_probe_idx = 0u;
                        g_ant_probe_rem = 4u;
                    }
                } else {
                    g_poor_streak = 0u;
                }
            }

            u32 seq_now = ++g_shm_seq_counter;
            u64 t_r0 = now_us();
            if (next_slice == 0) {
                stream_vsync_abs = (double)win_start + v_rel;
            }
            if (next_slice == 0) next_field_l = g_demod.tbc_field_lines;
            g_demod.blit_vsoft = g_vsoft;
            g_demod.blit_yoff_q8 = is_pal ? ((next_field_l > 312.5) ? -(g_bob_q8 * 3) / 2 : (g_bob_q8 * 3) / 2)
                                          : ((next_field_l > 262.5) ? -g_bob_q8 : g_bob_q8);
            render_live_video_band(cur_freq, BAND_NAMES[cur_band], cur_ch, dbm, cur_ant,
                                   hs, seq_now, 1, (const s8 *)g_slice_buf, win_len,
                                   next_slice, num_strips);
            if (is_last_st) {
                u32 fnum = ++g_pipe_frames;
                /* NTSC field origins alternate 263 / 262 lines apart; a 262.5 step put every other
                 * field's H-sync grid half a line off and forced a full-TBC recovery each time. */
                if (next_field_l < 250.0) next_field_l = is_pal ? 312.5 : 262.5;
                stream_vsync_abs += next_field_l * g_demod.tbc_L_exact;
                next_field_l = (is_pal ? 625.0 : 525.0) - next_field_l;
                next_slice = 0;
                if (fnum == 1u || (fnum & 15u) == 0u) {
                    write_analog_status(1, dbm, fnum, (u32)((t_dec1 - g_pipe_t_start) / 1000000ULL));
                }
            } else {
                next_slice++;
            }
            u64 t_r1 = now_us();
            s_sum_dec_us += (t_dec1 - t_dec0);
            if (t_dec1 - t_dec0 > s_max_dec_us) s_max_dec_us = t_dec1 - t_dec0;
            s_sum_ren_us += (t_r1 - t_r0);
            if (wake_ts > 0ULL && t_r1 >= wake_ts && (t_r1 - wake_ts) < 500000ULL) {
                s_sum_rf2shm_us += (t_r1 - wake_ts);
            }
            s_slice_ok_cnt++;
            if ((++s_perf_cnt & 255u) == 0u) {
                char pb[640], *pp = pb;
                pp = buf_str(pp, "[perf] mode=STRIP4 vm="); pp = buf_u64(pp, (u64)cur_vmode);
                pp = buf_str(pp, " fps="); pp = buf_u64(pp, (u64)g_live_fps);
                pp = buf_str(pp, " dec_us="); pp = buf_u64(pp, s_sum_dec_us / 256ULL);
                pp = buf_str(pp, " ren_us="); pp = buf_u64(pp, s_sum_ren_us / 256ULL);
                pp = buf_str(pp, " rf2shm_us="); pp = buf_u64(pp, s_sum_rf2shm_us / 256ULL);
                pp = buf_str(pp, " resync="); pp = buf_u64(pp, (u64)s_resync_cnt);
                pp = buf_str(pp, " relock="); pp = buf_u64(pp, (u64)s_relock_ok);
                pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)s_relock_fail);
                pp = buf_str(pp, " rs lap/behind/dec="); pp = buf_u64(pp, (u64)s_rs_lap);
                pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)s_rs_behind);
                pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)s_rs_dec);
                pp = buf_str(pp, " fw="); pp = buf_u64(pp, (u64)s_fw_skip);
                pp = buf_str(pp, " sf4/8/9="); pp = buf_u64(pp, (u64)s_sf[4]);
                pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)s_sf[8]);
                pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)s_sf[9]);
                pp = buf_str(pp, " pred="); pp = buf_u64(pp, (u64)s_pred_cnt);
                pp = buf_str(pp, " gaps="); pp = buf_u64(pp, (u64)perf_gaps());
                pp = buf_str(pp, " pk="); pp = buf_u64(pp, (u64)g_hdr_pk);
                pp = buf_str(pp, " gi="); pp = buf_u64(pp, (u64)(u32)g_rf_gain_idx);
                pp = buf_str(pp, " dec_max="); pp = buf_u64(pp, s_max_dec_us);
                s_max_dec_us = 0ULL;
                {   /* arrival jitter: longest gap inside a stream / at a stream boundary (us), gaps > 4 / > 8 ms */
                    u64 frq_; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq_));
                    if (!frq_) frq_ = 1ULL;
                    pp = buf_str(pp, " arr in/bnd_us="); pp = buf_u64(pp, (u64)g_arr_gap_max_tk * 1000000ULL / frq_);
                    *pp++ = '/'; pp = buf_u64(pp, (u64)g_arr_bnd_max_tk * 1000000ULL / frq_);
                    pp = buf_str(pp, " n4/n8="); pp = buf_u64(pp, (u64)g_arr_gap_n4);
                    *pp++ = '/'; pp = buf_u64(pp, (u64)g_arr_gap_n8);
                    g_arr_gap_max_tk = g_arr_bnd_max_tk = g_arr_gap_n4 = g_arr_gap_n8 = 0u;
                }
                pp = buf_str(pp, " ns="); pp = buf_u64(pp, (u64)cur_ns);
                pp = buf_str(pp, " bh s0..=");
                for (int q = 0; q < cur_ns; q++) { if (q) *pp++ = '/'; pp = buf_u64(pp, (u64)s_bh_strip[q]); s_bh_strip[q] = 0u; }
                pp = buf_str(pp, " lagL avg/max="); pp = buf_u64(pp, (u64)(s_bh_n ? s_bh_sum / s_bh_n : 0u));
                *pp++ = '/'; pp = buf_u64(pp, (u64)s_bh_max); s_bh_max = s_bh_sum = s_bh_n = 0u;
                /* us per strip: hist/vscan/analyze/burst/render/postproc */
                pp = buf_str(pp, " ph=");
                for (int ph = 0; ph < 6; ph++) {
                    if (ph) *pp++ = '/';
                    pp = buf_u64(pp, fmcvbs_prof_acc[ph] / 256000ULL);
                    fmcvbs_prof_acc[ph] = 0ULL;
                }
                pp = buf_str(pp, " ovr="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_overruns, __ATOMIC_RELAXED));
                *pp++ = '\n';
                sys_write(1, pb, (size_t)(pp - pb));
                s_sum_dec_us = s_sum_ren_us = s_sum_rf2shm_us = 0ULL;
            }
            last_full_end = win_end;
            continue;
        }

        /* ---- FAST V-RELOCK: after a failed or late strip, find the next field's V-sync in the
         * incoming samples (cheap) and go on with its strip 0, instead of waiting for a fresh field and
         * decoding it fully (10-19 ms), which cost 2-3 fields per failure. Gives up after ~1.25 fields. ---- */
        if (!slice_locked && relock_pos != 0ULL && g_demod.tbc_L_exact > 200.0) {
            const double L = g_demod.tbc_L_exact;
            u64 ep0 = __atomic_load_n(&g_bb_epoch_start_wr, __ATOMIC_ACQUIRE);
            if (relock_pos < ep0) relock_pos = ep0;
            u64 target = relock_pos + (u64)(32.0 * L);
            if (relock_wait > target) target = relock_wait;
            if (!bb_wait_for_wr(target, seen_epoch)) {
                relock_pos = 0ULL;
                continue;
            }
            u64 wr_now  = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
            u64 max_len = (u64)(300.0 * L);
            if (wr_now - relock_pos > max_len) relock_pos = wr_now - max_len; /* never search stale data */
            u32 rl_len = (u32)(wr_now - relock_pos);
            bb_ring_copy_out(relock_pos, g_slice_buf, rl_len);
            double rv = 0.0, rnl = 0.0;
            u32 resume = 0u;
            int rr = fm_cvbs_find_field_origin_i8(&g_demod, (const s8 *)g_slice_buf, rl_len, &rv, &rnl, &resume);
            if (rr == 1) {
                stream_vsync_abs = (double)relock_pos + rv;
                next_field_l     = rnl;
                next_slice       = 0;
                slice_locked     = 1;
                relock_pos       = 0ULL;
                s_relock_ok++;
                continue;
            }
            if (rr == 0 && wr_now < relock_limit) {
                relock_pos += (u64)resume;
                relock_wait = wr_now + (u64)(16.0 * L);       /* search again once new samples are in */
            } else {
                relock_pos = 0ULL;                             /* -> full-field TBC below */
                s_relock_fail++;
            }
            continue;
        }

        /* ---- FULL-FIELD TBC PATH: Initial Acquisition, Snow, or 6 ms DMA Pause Recovery ---- */
        {
            const u64 tnow = now_us();
            const u64 idle_us = (u64)g_idle_ms * 1000ULL;
            const int no_sig = idle_us != 0ULL && g_pipe_dbm < -72 &&
                               (g_last_good_us == 0ULL || tnow - g_last_good_us > 3000000ULL);
            if (no_sig && s_last_full_us != 0ULL && tnow - s_last_full_us < idle_us) {
                u64 rem_ms = (idle_us - (tnow - s_last_full_us)) / 1000ULL + 1ULL;
                sleep_ms((u32)(rem_ms > 20ULL ? 20ULL : rem_ms));   /* short naps: stay responsive to pause/epoch */
                continue;
            }
        }
        u32 field_b = g_locked_ntsc ? FM_FIELD_NTSC_B : FM_FIELD_PAL_B;
        if (cur_vmode == 1u) field_b >>= 1;
        u64 ep_start = __atomic_load_n(&g_bb_epoch_start_wr, __ATOMIC_ACQUIRE);
        u64 need_wr  = ep_start + (u64)field_b;
        u64 next_min = last_full_end + (u64)(field_b >> 1);
        if (next_min > need_wr) need_wr = next_min;

        if (!bb_wait_for_wr(need_wr, seen_epoch)) {
            continue;
        }
        u64 wr_now = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
        if (wr_now < (u64)field_b) continue;
        /* Always snap to the LATEST live field_b bytes -> ZERO queueing backlog! */
        u64 win_start = wr_now - (u64)field_b;
        last_full_end = wr_now;
        s_last_full_us = now_us();

        u64 t_dec0 = now_us();
        bb_ring_copy_out(win_start, g_slice_buf, field_b);

        u32 h_before = g_demod.hsync_count;
        u32 v_before = g_demod.vsync_count;
        u32 c_before = g_demod.color_lines_count;
        int tbc_ok   = fm_cvbs_decode_field_tbc_i8(&g_demod, (const s8 *)g_slice_buf, field_b);
        u64 t_dec1   = now_us();
        u64 dec_us   = t_dec1 - t_dec0;
        u64 ren_us   = 0ULL;
        u32 h_gain   = g_demod.hsync_count - h_before;
        u32 v_gain   = g_demod.vsync_count - v_before;
        u32 clr_gain = g_demod.color_lines_count - c_before;

        int vsync_ok = 1;
        if (g_last_good_us != 0ULL) {
            if (v_gain > 0u) {
                s_novsync_streak = 0u;
            } else {
                s_novsync_streak++;
                if (s_novsync_streak < 4u) vsync_ok = 0;
            }
        }
        int cvbs_ok = (tbc_ok && h_gain >= 45u && vsync_ok) ? 1 : 0;
        g_locked_ntsc = (cvbs_ok && g_demod.detected_std == CVBS_STD_NTSC && g_std_override != 2) ? 1 : 0;
        g_last_pk_iq  = cur_pk;

        s32 click_pen = (s32)(g_demod.click_rate * 500.0f);
        s32 clip_pen  = (cur_pk >= 850u && h_gain < 200u) ? 200 : 0;
        s32 qscore    = (s32)h_gain * 4 + (s32)v_gain * 180 + (s32)clr_gain * 2 - click_pen - clip_pen;
        if (cur_chain < 4u) g_ant_scores[cur_chain] = qscore;

        if (cvbs_ok) {
            g_nolock_streak = 0u;
            g_pol_locked = 1;
            g_last_good_us = t_dec1;
            /* Transition immediately into 4-Strip Quarter-Field Beam-Racing on clean broad V-sync lock! */
            if (g_demod.tbc_has_vsync && g_demod.tbc_L_exact > 200.0) {
                cur_ns = g_num_strips;
                const int num_strips = cur_ns;
                const int is_pal     = (g_demod.detected_std == CVBS_STD_PAL) ? 1 : 0;
                const int first_act  = is_pal ? 23  : 20;
                const int active_h   = is_pal ? 288 : 240;
                const int strip_h    = active_h / num_strips;
                const double L       = g_demod.tbc_L_exact;
                const double frame_l = is_pal ? 625.0 : 525.0;
                double next_l        = (g_demod.tbc_field_lines > 250.0) ? g_demod.tbc_field_lines : frame_l * 0.5;
                double v_abs         = (double)win_start + g_demod.tbc_vsync_off;
                u64 cur_wr           = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);

                int picked = -1;
                for (int k = 1; k < num_strips; k++) {
                    double ks = v_abs + (double)(first_act + k * strip_h - 3) * L;
                    double ke = (k == num_strips - 1)
                                    ? (v_abs + (double)(first_act + active_h + 3) * L)
                                    : (v_abs + (double)(first_act + (k + 1) * strip_h + 5) * L);
                    if (ke >= (double)cur_wr - 4.0 * L && ks >= (double)ep_start) {
                        picked = k;
                        break;
                    }
                }
                if (picked >= 0) {
                    stream_vsync_abs = v_abs;
                    next_field_l = next_l;
                    next_slice = picked;
                    slice_locked = 1;
                } else {
                    v_abs += next_l * L;
                    next_l = frame_l - next_l;
                    while (v_abs + (double)(first_act + strip_h + 5) * L < (double)cur_wr - 4.0 * L) {
                        v_abs += next_l * L;
                        next_l = frame_l - next_l;
                    }
                    stream_vsync_abs = v_abs;
                    next_field_l = next_l;
                    next_slice = 0;
                    slice_locked = 1;
                }
            }
        } else if (cur_pk >= 110u && cur_pk < 850u) {
            g_nolock_streak++;
            if (cur_ant == 0u && g_ant_probe_rem == 0u && (g_nolock_streak % 24u) == 0u) {
                for (u32 i = 0u; i < 4u; i++) g_ant_scores[i] = -1000;
                g_ant_probe_idx = 0u;
                g_ant_probe_rem = 4u;
            }
        }

        s32 dbm = compute_rssi_dbm(cur_pk);
        u32 hs  = h_gain > 100u ? 100u : h_gain;
        g_pipe_dbm   = dbm;
        g_pipe_hsync = hs;

        int hold_good = (!cvbs_ok && g_last_good_us != 0ULL &&
                         (t_dec1 - g_last_good_us) < 600000ULL);
        if (!hold_good) {
            u32 fnum    = ++g_pipe_frames;
            u32 seq_now = ++g_shm_seq_counter;
            u64 t_r0    = now_us();
            render_live_video_band(cur_freq, BAND_NAMES[cur_band], cur_ch, dbm, cur_ant,
                                   hs, seq_now, cvbs_ok, (const s8 *)g_slice_buf, field_b, 0, 1);
            ren_us = now_us() - t_r0;
            if (fnum == 1u || (fnum & 15u) == 0u) {
                write_analog_status(cvbs_ok || dbm > -80 ? 1 : 0, dbm, fnum,
                                    (u32)((t_dec1 - g_pipe_t_start) / 1000000ULL));
            }
        }
        if ((++s_perf_cnt & 63u) == 0u) {
            char pb[260], *pp = pb;
            pp = buf_str(pp, "[perf] mode=TBC vm="); pp = buf_u64(pp, (u64)cur_vmode);
            pp = buf_str(pp, " gaps="); pp = buf_u64(pp, (u64)perf_gaps());
            pp = buf_str(pp, " pk="); pp = buf_u64(pp, (u64)g_hdr_pk);
            pp = buf_str(pp, " gi="); pp = buf_u64(pp, (u64)(u32)g_rf_gain_idx);
            pp = buf_str(pp, " fps="); pp = buf_u64(pp, (u64)g_live_fps);
            pp = buf_str(pp, " dec_us="); pp = buf_u64(pp, dec_us);
            pp = buf_str(pp, " ren_us="); pp = buf_u64(pp, ren_us);
            pp = buf_str(pp, " sl_ok="); pp = buf_u64(pp, (u64)s_slice_ok_cnt);
            pp = buf_str(pp, " rs win/lap/behind/dec="); pp = buf_u64(pp, (u64)s_rs_win);
            pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)s_rs_lap);
            pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)s_rs_behind);
            pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)s_rs_dec);
            pp = buf_str(pp, " sf3..9=");
            for (int c = 3; c < 10; c++) {
                if (c > 3) *pp++ = '/';
                pp = buf_u64(pp, (u64)s_sf[c]);
            }
            pp = buf_str(pp, " ok="); pp = buf_u64(pp, (u64)tbc_ok);
            pp = buf_str(pp, " ovr="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_ovr_total, __ATOMIC_RELAXED));
            pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_ovr_streams, __ATOMIC_RELAXED));
            pp = buf_str(pp, g_bw20_on ? " bw=20" : " bw=10");
            *pp++ = '\n';
            sys_write(1, pb, (size_t)(pp - pb));
        }
    }
}

static void pipe_drain(void)
{
    bb_pause_worker();
}

static void dvr_write_all(int fd, const void *buf, size_t len)
{
    const u8 *p = (const u8 *)buf;
    size_t rem = len;
    while (rem > 0u) {
        s64 n = sys_write(fd, p, rem);
        if (n <= 0) break;
        p += (size_t)n;
        rem -= (size_t)n;
    }
}

/* Free bytes on the filesystem holding path, 0 if there is none (asm-generic struct statfs: 64-bit words,
 * f_bsize at [1], f_bavail at [4]). */
static u64 fs_free_bytes(const char *path)
{
    u64 st[16];
    if (sc6(SYS_statfs, (u64)path, (u64)st, 0, 0, 0, 0) != 0) return 0ULL;
    return st[1] * st[4];
}

/* Clip roots in order of preference. /sdcard on the goggles is a dangling link (/storage/self/primary does
 * not exist), the card is mounted at /mnt/media_rw/sdcard0. Internal /data (~490 MB, shared with DJI's own
 * logs) is a last resort with a large reserve, so a recording can never fill it. */
#define DVR_MB(x) ((u64)(x) * 1048576ULL)
static const struct { const char *base, *dcim, *dir; u64 reserve; } DVR_ROOTS[3] = {
    { "/mnt/media_rw/sdcard0", "/mnt/media_rw/sdcard0/DCIM", "/mnt/media_rw/sdcard0/DCIM/djAI", DVR_MB(256) },
    { "/sdcard",               "/sdcard/DCIM",               "/sdcard/DCIM/djAI",               DVR_MB(256) },
    { ODJI_DIR,                (const char *)0,               ODJI_DIR "/dvr",                       DVR_MB(200) },
};
static int g_dvr_root = -1;   /* DVR thread only: root of the open clip */

static int dvr_open_clip(char path_out[128])
{
    for (int ri = 0; ri < 3; ri++) {
        u64 fr = fs_free_bytes(DVR_ROOTS[ri].base);
        if (fr < DVR_ROOTS[ri].reserve + DVR_MB(32)) continue; /* no card, or nearly full */
        if (DVR_ROOTS[ri].dcim) sys_mkdir(DVR_ROOTS[ri].dcim, 0775);
        sys_mkdir(DVR_ROOTS[ri].dir, 0775);
        for (u32 num = 1u; num <= 9999u; num++) {
            char *p = path_out;
            p = buf_str(p, DVR_ROOTS[ri].dir);
            p = buf_str(p, "/djAI_");
            *p++ = (char)('0' + ((num / 1000u) % 10u));
            *p++ = (char)('0' + ((num / 100u)  % 10u));
            *p++ = (char)('0' + ((num / 10u)   % 10u));
            *p++ = (char)('0' + (num % 10u));
            p = buf_str(p, ".avi");
            *p = 0;
            s64 fd = sys_open(path_out, O_WRONLY | O_CREAT | O_EXCL, 0664);
            if (fd >= 0) {
                dvr_u8 hdr[DVR_AVI_HDR_SIZE];
                dvr_build_avi_header(hdr, CANVAS_W, CANVAS_H, 38u, 0u, 0u, 0u);
                dvr_write_all((int)fd, hdr, sizeof(hdr));
                g_dvr_root = ri;
                return (int)fd;
            }
            /* If root itself is missing/unwritable (ENOENT=-2, EROFS=-30, EACCES=-13), try fallback */
            if (fd == -2 || fd == -13 || fd == -30) break;
        }
    }
    return -1;
}

static void dvr_flush_clip(int fd, u32 nframes, u32 movi_bytes, u64 start_us, int write_idx1)
{
    if (fd < 0) return;
    u64 dt_us = (now_us() > start_us) ? (now_us() - start_us) : 1000000ULL;
    u32 fps = (nframes > 4u && dt_us > 250000ULL)
                  ? (u32)(((u64)nframes * 1000000ULL + (dt_us >> 1)) / dt_us)
                  : 38u;
    if (fps < 10u) fps = 10u;
    if (fps > 60u) fps = 60u;

    u32 idx1_total = 0u;
    if (write_idx1 && nframes > 0u) {
        u32 idx_payload = nframes * 16u;
        dvr_u8 ih[8];
        dvr_fourcc(ih, 'i','d','x','1');
        dvr_le32(ih + 4, idx_payload);
        sys_lseek(fd, 0, SEEK_END);
        dvr_write_all(fd, ih, 8u);
        for (u32 i = 0u; i < nframes; i++) {
            dvr_u8 e[16];
            dvr_fourcc(e, '0','0','d','c');
            dvr_le32(e + 4, 0x10u); /* AVIIF_KEYFRAME */
            dvr_le32(e + 8, g_dvr_idx[i].offset);
            dvr_le32(e + 12, g_dvr_idx[i].size);
            dvr_write_all(fd, e, 16u);
        }
        idx1_total = 8u + idx_payload;
    }

    dvr_u8 hdr[DVR_AVI_HDR_SIZE];
    dvr_build_avi_header(hdr, CANVAS_W, CANVAS_H, fps, nframes, movi_bytes, idx1_total);
    sys_lseek(fd, 0, SEEK_SET);
    dvr_write_all(fd, hdr, sizeof(hdr));
    sys_lseek(fd, 0, SEEK_END);
}

#define PATH_LIVE_FIFO  ODJI_DIR "/live.mjpg"

/* Opens the FIFO once a reader is there (non-blocking open fails with ENXIO until then) */
static int live_open(void)
{
    sc6(33 /* mknodat */, (u64)AT_FDCWD, (u64)PATH_LIVE_FIFO, 0010666u /* S_IFIFO */, 0, 0, 0);
    int fd = (int)sys_open(PATH_LIVE_FIFO, O_WRONLY | 04000 /* O_NONBLOCK */, 0);
    if (fd < 0) return -1;
    sc6(25 /* fcntl */, (u64)fd, 4 /* F_SETFL */, 0, 0, 0, 0);               /* blocking writes */
    sc6(25 /* fcntl */, (u64)fd, 1031 /* F_SETPIPE_SZ */, 1048576u, 0, 0, 0);
    return fd;
}

/* DVR thread priority while it encodes (analog.cmd: set-rt-dvr N, 0 = CFS nice only).
 * One picture costs ~9 ms of JPEG encoding on a free core, but as a CFS thread the encoder loses
 * the CPU to the live pipeline and drops pictures (measured: 40 fps recorded of 52 fps live at
 * nice -10, 51 fps at SCHED_FIFO 5). FIFO below the decoder threads (prio 10) keeps the live
 * picture first; cpu0 is left to the USB stream thread (pinned there, the recorder cost live fps). */
static volatile s32 g_rt_dvr = 5;
static s64 dvr_thread_prio(int on)
{
    int param = (on && g_rt_dvr > 0) ? (int)g_rt_dvr : 0;
    sc6(SYS_sched_setscheduler, 0u, (u64)(param > 0 ? 1 : 0), (u64)&param, 0, 0, 0);
    set_thread_affinity(0, (on && param > 0) ? (CPU_MASK_ALL & ~1ull) : CPU_MASK_ALL);
    return set_thread_nice(0, on ? g_nice_dvr : 0);
}

static void dvr_worker_main(void)
{
    /* A reader that goes away must end the live output, not the daemon */
    {
        struct { void *handler; u64 flags; void *restorer; u64 mask; } sa = { (void *)1 /* SIG_IGN */, 0, 0, 0 };
        sc6(134 /* rt_sigaction */, 13 /* SIGPIPE */, (u64)&sa, 0, 8, 0, 0);
    }
    int lfd = -1;
    u32 live_retry = 0u;
    int dfd = -1;
    u32 nframes = 0u;
    u32 movi_bytes = 0u;
    u64 clip_start = 0ULL;
    char clip_path[128];
    clip_path[0] = 0;

    for (;;) {
        int want = __atomic_load_n(&g_dvr_want, __ATOMIC_ACQUIRE);
        if (want && dfd < 0) {
            dfd = dvr_open_clip(clip_path);
            if (dfd >= 0) {
                nframes = 0u;
                movi_bytes = 0u;
                clip_start = now_us();
                g_dvr_start_us = clip_start;
                g_dvr_frames = 0u;
                __atomic_store_n(&g_dvr_rd, __atomic_load_n(&g_dvr_wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
                __atomic_store_n(&g_dvr_recording, 1, __ATOMIC_RELEASE);
                log_nice("dvr thread", g_nice_dvr, dvr_thread_prio(1));
                char m[180], *mp = m;
                mp = buf_str(mp, "[dvr] recording started: ");
                mp = buf_str(mp, clip_path); *mp++ = '\n';
                sys_write(1, m, (size_t)(mp - m));
            } else {
                __atomic_store_n(&g_dvr_want, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_dvr_recording, 0, __ATOMIC_RELEASE);
                err_str("[dvr] failed to open recording clip\n");
            }
        } else if (!want && dfd >= 0) {
            __atomic_store_n(&g_dvr_recording, 0, __ATOMIC_RELEASE);
            dvr_thread_prio(0);
            dvr_flush_clip(dfd, nframes, movi_bytes, clip_start, 1);
            sys_close(dfd);
            dfd = -1;
            char m[180], *mp = m;
            mp = buf_str(mp, "[dvr] recording saved: ");
            mp = buf_str(mp, clip_path);
            mp = buf_str(mp, " frames="); mp = buf_u64(mp, nframes); *mp++ = '\n';
            sys_write(1, m, (size_t)(mp - m));
        }

        int lwant = __atomic_load_n(&g_live_want, __ATOMIC_ACQUIRE);
        if (lwant && lfd < 0 && (live_retry++ % 5u) == 0u) {
            lfd = live_open();
            if (lfd >= 0) {
                if (dfd < 0) {
                    __atomic_store_n(&g_dvr_rd, __atomic_load_n(&g_dvr_wr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
                    dvr_thread_prio(1);
                }
                __atomic_store_n(&g_live_on, 1, __ATOMIC_RELEASE);
                err_str("[dvr] live output: reader connected\n");
            }
        } else if (!lwant && lfd >= 0) {
            __atomic_store_n(&g_live_on, 0, __ATOMIC_RELEASE);
            sys_close(lfd);
            lfd = -1;
            if (dfd < 0) dvr_thread_prio(0);
        }

        if (dfd < 0 && lfd < 0) {
            sleep_ms(50);
            continue;
        }

        u32 rd = __atomic_load_n(&g_dvr_rd, __ATOMIC_RELAXED);
        u32 wr = __atomic_load_n(&g_dvr_wr, __ATOMIC_ACQUIRE);
        if (rd == wr) {
            sleep_ms(5);
            continue;
        }

        dvr_u32 jsz = dvr_encode_jpeg_argb(g_dvr_ring[rd & 1u], CANVAS_W, CANVAS_H,
                                           g_dvr_jpg, DVR_JPEG_CAP);
        __atomic_store_n(&g_dvr_rd, rd + 1u, __ATOMIC_RELEASE);
        if (jsz > 0u && lfd >= 0) {
            dvr_u32 off = 0u;
            while (off < jsz) {
                s64 w = sys_write(lfd, g_dvr_jpg + off, (size_t)(jsz - off));
                if (w <= 0) break;
                off += (dvr_u32)w;
            }
            if (off < jsz) {   /* reader gone (EPIPE) */
                __atomic_store_n(&g_live_on, 0, __ATOMIC_RELEASE);
                sys_close(lfd);
                lfd = -1;
                if (dfd < 0) dvr_thread_prio(0);
                err_str("[dvr] live output: reader gone\n");
            }
        }
        if (jsz > 0u && dfd >= 0) {
            dvr_u8 chdr[8];
            dvr_fourcc(chdr, '0','0','d','c');
            dvr_le32(chdr + 4, jsz);
            if (nframes < DVR_MAX_FRAMES) {
                g_dvr_idx[nframes].offset = 4u + movi_bytes;
                g_dvr_idx[nframes].size   = jsz;
            }
            dvr_write_all(dfd, chdr, 8u);
            dvr_write_all(dfd, g_dvr_jpg, jsz);
            if (jsz & 1u) {
                dvr_u8 z = 0u;
                dvr_write_all(dfd, &z, 1u);
            }
            movi_bytes += 8u + ((jsz + 1u) & ~1u);
            nframes++;
            g_dvr_frames = nframes;

            if ((nframes % 60u) == 0u) {
                dvr_flush_clip(dfd, nframes, movi_bytes, clip_start, 0);
                if (g_dvr_root >= 0 &&
                    fs_free_bytes(DVR_ROOTS[g_dvr_root].base) < DVR_ROOTS[g_dvr_root].reserve) {
                    /* Storage reserve reached: close the clip cleanly and stop recording */
                    __atomic_store_n(&g_dvr_want, 0, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_dvr_recording, 0, __ATOMIC_RELEASE);
                    dvr_thread_prio(0);
                    dvr_flush_clip(dfd, nframes, movi_bytes, clip_start, 1);
                    sys_close(dfd);
                    dfd = -1;
                    char m[180], *mp = m;
                    mp = buf_str(mp, "[dvr] recording stopped, storage reserve reached: ");
                    mp = buf_str(mp, clip_path);
                    mp = buf_str(mp, " frames="); mp = buf_u64(mp, nframes); *mp++ = '\n';
                    sys_write(1, m, (size_t)(mp - m));
                    continue;
                }
            }
            /* RIFF sizes are 32-bit: rotate well before 4 GiB as well */
            if (nframes >= DVR_MAX_FRAMES || movi_bytes > 0x78000000u) {
                /* Auto-rotate cleanly to next clip at ~15 min */
                dvr_flush_clip(dfd, nframes, movi_bytes, clip_start, 1);
                sys_close(dfd);
                dfd = -1;
            }
        }
    }
}

/* ================= Clip playback ===============================================
 * Decode a recorded MJPEG-in-AVI clip from the SD card back onto the goggles
 * display, through the same shm the live analog path publishes to. The decoder
 * (dvr_mjdec.h) is the inverse of the DVR encoder. Driven from analog.cmd:
 *   play [n|/path]   play-stop   play-pause   play-next   play-prev
 *   play-seek <sec>  play-list
 * The display shows the frame exactly as recorded (OSD is burned in). */
static mjd_u8  g_play_jpg[DVR_JPEG_CAP];
static u32     g_play_off[DVR_MAX_FRAMES];
static u32     g_play_siz[DVR_MAX_FRAMES];
static u8      g_play_stack[131072] __attribute__((aligned(16)));
static char    g_play_path[160];
static volatile u32 g_play_gen;
/* g_play_paused / g_play_seek_f / g_play_nframes / g_play_uspf / g_play_num / g_play_cur_f
 * are declared above play_draw_transport so the transport bar can read them. */

static const char *play_dir(void)
{
    for (int i = 0; i < 3; i++) {
        s64 d = sys_open(DVR_ROOTS[i].dir, O_RDONLY | O_DIRECTORY, 0);
        if (d >= 0) { sys_close((int)d); return DVR_ROOTS[i].dir; }
    }
    return DVR_ROOTS[0].dir;
}

static void play_build_path(char out[160], u32 num)
{
    char *q = out;
    const char *d = play_dir();
    while (*d) *q++ = *d++;
    const char *s2 = "/djAI_";
    while (*s2) *q++ = *s2++;
    q[0] = (char)('0' + (num / 1000u) % 10u); q[1] = (char)('0' + (num / 100u) % 10u);
    q[2] = (char)('0' + (num / 10u) % 10u);   q[3] = (char)('0' + num % 10u);
    q += 4;
    const char *e = ".avi";
    while (*e) *q++ = *e++;
    *q = 0;
}

/* Build the frame offset/size index by walking the movi chunks. 0 on success. */
static int play_index(const char *path, u32 *uspf_out)
{
    s64 fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    mjd_u8 h[240];
    if (sys_read((int)fd, h, 240) != 240 || h[0] != 'R' || h[1] != 'I' || h[2] != 'F' || h[3] != 'F') {
        sys_close((int)fd); return -1;
    }
    u32 uspf = (u32)h[32] | ((u32)h[33] << 8) | ((u32)h[34] << 16) | ((u32)h[35] << 24);
    if (uspf < 4000u || uspf > 200000u) uspf = 33333u;
    *uspf_out = uspf;
    u64 off = 240u;
    u32 n = 0u;
    mjd_u8 ch[8];
    for (;;) {
        if (sys_lseek((int)fd, (s64)off, SEEK_SET) < 0) break;
        if (sys_read((int)fd, ch, 8) != 8) break;
        if (!(ch[0] == '0' && ch[1] == '0' && ch[2] == 'd' && ch[3] == 'c')) break;
        u32 sz = (u32)ch[4] | ((u32)ch[5] << 8) | ((u32)ch[6] << 16) | ((u32)ch[7] << 24);
        if (sz == 0u || sz > DVR_JPEG_CAP) break;
        if (n < DVR_MAX_FRAMES) { g_play_off[n] = (u32)(off + 8u); g_play_siz[n] = sz; n++; }
        off += 8u + sz + (sz & 1u);
    }
    sys_close((int)fd);
    g_play_nframes = n;
    return n > 0u ? 0 : -1;
}

/* List the djAI_NNNN.avi clip numbers to ODJI_DIR/playlist.txt (one per line). The file
 * is replaced in one step, and written even when empty, so the menu never reads half a list. */
static void play_write_list(void)
{
    static u8 dbuf[8192];
    static char list[256 * 5];
    size_t len = 0;
    s64 dfd = sys_open(play_dir(), O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 0) { write_file_atomic(ODJI_DIR "/playlist.tmp", ODJI_DIR "/playlist.txt", list, 0); return; }
    for (;;) {
        s64 n = sys_getdents64((int)dfd, dbuf, sizeof(dbuf));
        if (n <= 0) break;
        s64 pos = 0;
        while (pos < n) {
            struct linux_dirent64 *de = (struct linux_dirent64 *)(dbuf + pos);
            pos += de->d_reclen;
            const char *nm = de->d_name;
            if (!(nm[0]=='d'&&nm[1]=='j'&&nm[2]=='A'&&nm[3]=='I'&&nm[4]=='_')) continue;
            int k = 5;
            while (k < 9 && nm[k] >= '0' && nm[k] <= '9') k++;
            if (k != 9 || nm[9] != '.' || len + 5 > sizeof(list)) continue;
            for (int i = 5; i < 9; i++) list[len++] = nm[i];
            list[len++] = '\n';
        }
    }
    sys_close((int)dfd);
    write_file_atomic(ODJI_DIR "/playlist.tmp", ODJI_DIR "/playlist.txt", list, len);
}

/* ---- Clip thumbnails for the recordings gallery (file format: dvr_thumb.h) ---- */
static volatile int g_thumb_req;               /* analog.cmd play-list: build the missing thumbnails */
static u32 g_thumb_full[CANVAS_W * CANVAS_H];  /* playback thread only */
static u8  g_thumb_out[THM_BYTES];

/* Decode frame `want` of an open clip (or the last frame before it) into g_thumb_full. */
static int play_thumb_decode(int fd, u32 want)
{
    u64 off = 240u, best_off = 0u;
    u32 best_sz = 0u;
    mjd_u8 ch[8];
    for (u32 k = 0u; k <= want; k++) {
        if (sys_lseek(fd, (s64)off, SEEK_SET) < 0) break;
        if (sys_read(fd, ch, 8) != 8) break;
        if (!(ch[0] == '0' && ch[1] == '0' && ch[2] == 'd' && ch[3] == 'c')) break;
        u32 sz = (u32)ch[4] | ((u32)ch[5] << 8) | ((u32)ch[6] << 16) | ((u32)ch[7] << 24);
        if (sz == 0u || sz > DVR_JPEG_CAP) break;
        best_off = off + 8u; best_sz = sz;
        off += 8u + sz + (sz & 1u);
    }
    if (best_sz == 0u) return -1;
    if (sys_lseek(fd, (s64)best_off, SEEK_SET) < 0) return -1;
    u32 got = 0u;
    while (got < best_sz) {
        s64 r = sys_read(fd, g_play_jpg + got, best_sz - got);
        if (r <= 0) return -1;
        got += (u32)r;
    }
    return mjd_decode(g_play_jpg, best_sz, g_thumb_full, CANVAS_W, CANVAS_H) == 0 ? 0 : -1;
}

/* Build the thumbnail of clip `num` unless an up-to-date one is already there. */
static void play_thumb_one(u32 num)
{
    char cpath[160], tpath[96];
    play_build_path(cpath, num);
    char *p = buf_str(tpath, ODJI_DIR "/thumbs/");
    *p++ = (char)('0' + (num / 1000u) % 10u); *p++ = (char)('0' + (num / 100u) % 10u);
    *p++ = (char)('0' + (num / 10u) % 10u);   *p++ = (char)('0' + num % 10u);
    p = buf_str(p, ".thm");
    *p = 0;
    s64 fd = sys_open(cpath, O_RDONLY, 0);
    if (fd < 0) return;
    s64 end = sys_lseek((int)fd, 0, SEEK_END);
    u32 clip_bytes = end > 0 ? (u32)end : 0u;
    mjd_u8 h[64];
    s64 tfd = sys_open(tpath, O_RDONLY, 0);
    if (tfd >= 0) {
        int fresh = sys_read((int)tfd, h, THM_HDR) == THM_HDR && thm_header_matches(h, clip_bytes);
        sys_close((int)tfd);
        if (fresh) { sys_close((int)fd); return; }
    }
    u32 dur_ms = 0u;                        /* stays 0 while the clip is still being recorded */
    if (sys_lseek((int)fd, 0, SEEK_SET) >= 0 && sys_read((int)fd, h, 64) == 64) {
        u32 uspf = thm_rd32(h + 32), frames = thm_rd32(h + 48);
        if (uspf >= 4000u && uspf <= 200000u) dur_ms = (u32)(((u64)frames * uspf) / 1000u);
    }
    /* A few frames into the clip: the very first ones are often still locking. */
    if (play_thumb_decode((int)fd, 20u) == 0 || play_thumb_decode((int)fd, 0u) == 0) {
        thm_pack(g_thumb_out, g_thumb_full, (int)CANVAS_W, (int)CANVAS_H, clip_bytes, dur_ms);
        write_file_atomic(ODJI_DIR "/thumbs/tmp.thm", tpath, g_thumb_out, THM_BYTES);
    }
    sys_close((int)fd);
}

static void play_make_thumbs(void)
{
    sys_mkdir(ODJI_DIR "/thumbs", 0777);
    s64 dfd = sys_open(play_dir(), O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 0) return;
    static u8 dbuf[8192];
    for (;;) {
        s64 n = sys_getdents64((int)dfd, dbuf, sizeof(dbuf));
        if (n <= 0) break;
        s64 pos = 0;
        while (pos < n) {
            struct linux_dirent64 *de = (struct linux_dirent64 *)(dbuf + pos);
            pos += de->d_reclen;
            const char *nm = de->d_name;
            /* djAI_NNNN.avi, the names the recorder writes and the clip list shows */
            if (!(nm[0]=='d'&&nm[1]=='j'&&nm[2]=='A'&&nm[3]=='I'&&nm[4]=='_')) continue;
            u32 num = 0u;
            int k = 5;
            while (k < 9 && nm[k] >= '0' && nm[k] <= '9') { num = num * 10u + (u32)(nm[k] - '0'); k++; }
            if (k != 9 || nm[9] != '.') continue;
            play_thumb_one(num);
        }
    }
    sys_close((int)dfd);
}

static void play_worker_main(void)
{
    u32 seen_gen = 0u;
    for (;;) {
        while (!(g_play_want && g_play_gen != seen_gen)) {
            /* Idle: the decoder and its buffers are free, so thumbnails are built here. */
            if (__atomic_load_n(&g_thumb_req, __ATOMIC_SEQ_CST)) {
                __atomic_store_n(&g_thumb_req, 0, __ATOMIC_SEQ_CST); /* cleared first: a new request is kept */
                play_make_thumbs();
            }
            sleep_ms(20);
        }
        seen_gen = g_play_gen;
        u32 uspf = 33333u;
        if (play_index(g_play_path, &uspf) != 0) { g_play_want = 0; continue; }
        g_play_uspf = uspf;
        s64 fd = sys_open(g_play_path, O_RDONLY, 0);
        if (fd < 0) { g_play_want = 0; continue; }
        u32 i = 0u;
        u64 next_us = now_us();
        while (g_play_want && g_play_gen == seen_gen) {
            if (g_play_seek_f >= 0) {
                i = (u32)g_play_seek_f; g_play_seek_f = -1;
                if (i >= g_play_nframes) i = g_play_nframes - 1u;
                next_us = now_us();
            }
            if (g_play_paused) {
                __atomic_store_n(&g_play_busy, 1, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&g_play_want, __ATOMIC_SEQ_CST)) {
                    g_play_committing = 1;
                    shm_commit_draw_buf_band(g_shm_slot, 1u, 0u, 0, 0u, 0u,
                                             ++g_shm_seq_counter, 0u, CANVAS_H, 0u);
                    g_play_last_commit_us = now_us();
                    g_play_committing = 0;
                }
                __atomic_store_n(&g_play_busy, 0, __ATOMIC_SEQ_CST);
                sleep_ms(150); next_us = now_us(); continue;
            }
            if (i >= g_play_nframes) i = 0u;              /* loop the clip */
            g_play_cur_f = i;                             /* timeline position for the transport bar */
            if (sys_lseek((int)fd, (s64)g_play_off[i], SEEK_SET) >= 0) {
                u32 sz = g_play_siz[i], got = 0u;
                while (got < sz) {
                    s64 r = sys_read((int)fd, g_play_jpg + got, sz - got);
                    if (r <= 0) break;
                    got += (u32)r;
                }
                if (got == sz) {
                    /* busy first, then re-check want: shm_close_digital() clears want and
                     * waits for busy, so the mapping cannot vanish under the decode. */
                    __atomic_store_n(&g_play_busy, 1, __ATOMIC_SEQ_CST);
                    if (__atomic_load_n(&g_play_want, __ATOMIC_SEQ_CST)) {
                        u32 slot; u32 *buf = shm_acquire_draw_buf(&slot);
                        if (mjd_decode(g_play_jpg, sz, buf, CANVAS_W, CANVAS_H) == 0) {
                            play_draw_transport(buf);
                            g_play_committing = 1;
                            shm_commit_draw_buf_band(slot, 1u, 0u, 0, 0u, 0u,
                                                     ++g_shm_seq_counter, 0u, CANVAS_H, 0u);
                            g_play_last_commit_us = now_us();
                            g_play_committing = 0;
                        }
                    }
                    __atomic_store_n(&g_play_busy, 0, __ATOMIC_SEQ_CST);
                }
            }
            i++;
            next_us += uspf;
            u64 tn = now_us();
            if (next_us > tn) {
                u64 dus = next_us - tn;
                if (dus > 1000000ull) { dus = uspf; next_us = tn + uspf; }
                sleep_ms((u32)(dus / 1000u));
            } else {
                next_us = tn;
            }
        }
        sys_close((int)fd);
    }
}

/* ---- Main entry point ---- */
int c_main(int argc, char **argv)
{
    sys_mkdir(ODJI_DIR, 0777);
    sys_unlink(PATH_PLAYING);   /* stale marker of an earlier run */
    load_saved_scan_results();

    int mode_scan_once = 0;
    int scan_all = 0;
    int mode_analog_test = 0;
    u32 test_freq = 5806u;
    u32 test_nf   = 0u;
    u32 test_ant  = 0u;
    u32 test_frames = 8u;
    const char *ppm_out = NULL;

    for (int i = 1; i < argc; i++) {
        if (streq(argv[i], "--scan-once")) {
            mode_scan_once = 1;
            if (i + 1 < argc && streq(argv[i + 1], "all")) { scan_all = 1; i++; }
            else if (i + 1 < argc && streq(argv[i + 1], "common")) { scan_all = 0; i++; }
        } else if (streq(argv[i], "--analog") && i + 1 < argc) {
            mode_analog_test = 1;
            test_freq = (u32)parse_dec(argv[++i]);
        } else if (streq(argv[i], "--nf") && i + 1 < argc) {
            mode_analog_test = 1;
            test_nf = parse_hex(argv[++i]);
        } else if (streq(argv[i], "--ant") && i + 1 < argc) {
            test_ant = (u32)parse_dec(argv[++i]);
        } else if (streq(argv[i], "--invert") && i + 1 < argc) {
            g_invert_fm = parse_dec(argv[++i]) ? 1 : 0;
        } else if (streq(argv[i], "--aspect") && i + 1 < argc) {
            const char *a = argv[++i];
            g_aspect_16_9 = (starts_with(a, "16")) ? 1 : 0;
        } else if (streq(argv[i], "--frames") && i + 1 < argc) {
            test_frames = (u32)parse_dec(argv[++i]);
        } else if (streq(argv[i], "--ppm") && i + 1 < argc) {
            ppm_out = argv[++i];
        } else if (streq(argv[i], "--help") || streq(argv[i], "-h")) {
            out_str("Usage: s2_sdr_daemon [--daemon | --scan-once [common|all] | --analog <MHz> | --nf <hex>] [--ant 0|1] [--aspect 4:3|16:9] [--invert 0|1] [--frames N] [--ppm file]\n");
            return 0;
        }
    }

    /* Snapshot current analog.cmd EOF BEFORE any USB probe so commands arriving during startup are never lost */
    size_t cmd_pos = 0u;
    {
        static char tmpc[16384];
        s64 cfd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
        if (cfd >= 0) {
            s64 n = sys_read((int)cfd, tmpc, sizeof(tmpc));
            if (n > 0) cmd_pos = (size_t)n;
            sys_close((int)cfd);
        }
    }

    int fd = -1;
    struct odji_rsp rsp;
    if (mode_scan_once || mode_analog_test) {
        if (ensure_analog_rf(&fd) != 0) {
            err_str("ERROR: Sparrow2 volatile Analog RF not available\n");
            return 1;
        }
    } else {
        /* Daemon mode starts cleanly in DIGITAL standby even on stock unhooked Sparrow2! */
        probe_hook_live(&fd);
    }

    u64 t_start = now_us();

    /* Mode 1: One-shot live 5 GHz hardware channel scan + canvas snapshot */
    if (mode_scan_once) {
        u32 bb = 4, bc = 4; s32 bdb = -100;
        int stopped1 = 0, to_dji1 = 0;
        run_live_scan(fd, scan_all, &bb, &bc, &bdb, &stopped1, &to_dji1);
        (void)stopped1; (void)to_dji1;
        /* Tune to best channel and capture 1 live spectrum frame */
        u32 nf = mhz_to_nf(BAND_FREQ[bb][bc]);
        u32 tres[2] = {0};
        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
        u32 hsync = 0;
        int cvbs_ok = 0;
        if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x0003c000u, 0x0cu, 0xffffu,
                   &rsp, g_iq_buf, sizeof(g_iq_buf), 4000) == 0) {
            bdb = process_iq_frame(g_iq_buf, rsp.len, 0u, 0, &hsync, &cvbs_ok);
        }
        render_canvas(1u, BAND_FREQ[bb][bc], BAND_NAMES[bb], bc + 1u, bdb, 0u, hsync, 1u, cvbs_ok);
        if (ppm_out) save_canvas_ppm(ppm_out);
        write_analog_status(bdb > -80 ? 1 : 0, bdb, 1u, (u32)((now_us() - t_start) / 1000000ULL));
        close_sparrow2_bulk10(fd);
        return 0;
    }

    /* Mode 2: Live full-field analog RX test (N full 21.3 ms PAL/NTSC fields via CMD_IQ_FIELD_FM) */
    if (mode_analog_test) {
        u32 nf = test_nf ? test_nf : mhz_to_nf(test_freq);
        if (!nf) { err_str("ERROR: freq out of calibrated 5 GHz range\n"); close_sparrow2_bulk10(fd); return 2; }
        u32 rb = 0, tres[2] = {0};
        s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, &rsp, &rb, 4u, 3000);
        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
        s32 dbm = -105; u32 hsync = 0; int cvbs_ok = 0;
        u64 t_loop0 = now_us();
        for (u32 f = 1u; f <= test_frames; f++) {
            u64 tf0 = now_us();
            if (s2_cmd(fd, CMD_IQ_STREAM_I8, test_ant, 1u, RAW_IQ8_FIELD_BYTES, 0xffu,
                       &rsp, g_iq_buf, sizeof(g_iq_buf), 4000) == 0 && rsp.len > 0) {
                u64 tf1 = now_us();
                u32 pk_iq = (rsp.status >> 16) & 0xffffu;
                u32 sh    = (rsp.status >> 8)  & 0xffu;
                u32 h0 = g_demod.hsync_count, v0 = g_demod.vsync_count, c0 = g_demod.color_lines_count;
                dbm = process_raw_iq_field_i8((const s8 *)g_iq_buf, rsp.len, pk_iq,
                                              test_ant + 1u, test_ant & 3u, &hsync, &cvbs_ok);
                u64 tf2 = now_us();
                render_live_video_canvas(test_freq, "R", 1u, dbm, test_ant + 1u, hsync, f,
                                         cvbs_ok, (const s8 *)g_iq_buf, rsp.len);
                u64 tf3 = now_us();
                char fl[180], *fp = fl;
                fp = buf_str(fp, "  f="); fp = buf_u64(fp, f);
                fp = buf_str(fp, " usb_ms="); fp = buf_u64(fp, (tf1 - tf0) / 1000ULL);
                fp = buf_str(fp, " demod_ms="); fp = buf_u64(fp, (tf2 - tf1) / 1000ULL);
                fp = buf_str(fp, " ren_ms="); fp = buf_u64(fp, (tf3 - tf2) / 1000ULL);
                fp = buf_str(fp, " pk="); fp = buf_u64(fp, pk_iq);
                fp = buf_str(fp, " sh="); fp = buf_u64(fp, sh);
                fp = buf_str(fp, " h="); fp = buf_u64(fp, g_demod.hsync_count - h0);
                fp = buf_str(fp, " v="); fp = buf_u64(fp, g_demod.vsync_count - v0);
                fp = buf_str(fp, " clr="); fp = buf_u64(fp, g_demod.color_lines_count - c0);
                fp = buf_str(fp, " std="); fp = buf_str(fp, g_demod.detected_std == CVBS_STD_PAL ? "PAL" : "NTSC");
                fp = buf_str(fp, "\n");
                out_str(fl);
            }
        }
        u64 dt_ms = (now_us() - t_loop0) / 1000ULL;
        if (ppm_out) save_canvas_ppm(ppm_out);
        write_analog_status(cvbs_ok || dbm > -80 ? 1 : 0, dbm, test_frames, (u32)((now_us() - t_start) / 1000000ULL));
        char msg[200], *mp = msg;
        mp = buf_str(mp, "ANALOG LIVE OK freq="); mp = buf_u64(mp, test_freq);
        mp = buf_str(mp, "MHz nf=0x"); mp = buf_hex16(mp, nf);
        mp = buf_str(mp, " frames="); mp = buf_u64(mp, test_frames);
        mp = buf_str(mp, " dt_ms="); mp = buf_u64(mp, dt_ms);
        mp = buf_str(mp, " std="); mp = buf_str(mp, g_demod.detected_std == CVBS_STD_PAL ? "PAL" : "NTSC");
        mp = buf_str(mp, " aspect="); mp = buf_str(mp, g_aspect_16_9 ? "16:9" : "4:3");
        mp = buf_str(mp, " hsync="); mp = buf_u64(mp, g_demod.hsync_count);
        mp = buf_str(mp, " vsync="); mp = buf_u64(mp, g_demod.vsync_count);
        mp = buf_str(mp, " clr="); mp = buf_u64(mp, g_demod.color_lines_count);
        mp = buf_str(mp, " cvbs="); mp = buf_u64(mp, (u64)cvbs_ok);
        mp = buf_str(mp, "\n");
        out_str(msg);
        close_sparrow2_bulk10(fd);
        return 0;
    }

    /* Mode 3: Full continuous background daemon bridging menu.cmd + analog.cmd <-> Sparrow2 */
    out_str("s2_sdr_daemon online (standalone Analog Source <-> stock DJI O4 Digital)\n");
    int cur_mode = 0;      /* 0=digital, 1=analog */
    u32 cur_freq = 5806u;
    u32 cur_band = 4u;
    u32 cur_ch   = 5u;
    u32 cur_ant  = 0u;
    u32 last_tuned_nf = 0u;
    s32 cur_dbm  = -105;
    u32 frames   = 0u;
    u32 hsync    = 0u;
    load_analog_conf(&cur_band, &cur_ch, &cur_freq, &cur_ant);
    write_analog_status(0, cur_dbm, 0u, 0u);
    g_pipe_t_start = t_start;
    int pipe_pending_reset = 0;
    int p0_ok = (spawn_worker_thread(par_helper_0, g_par_stack[0] + sizeof(g_par_stack[0]), CLONE_THREAD_FLAGS) > 0);
    int p1_ok = (spawn_worker_thread(par_helper_1, g_par_stack[1] + sizeof(g_par_stack[1]), CLONE_THREAD_FLAGS) > 0);
    (void)spawn_worker_thread(x4_back_main, g_x4b_stack + sizeof(g_x4b_stack), CLONE_THREAD_FLAGS);
    (void)spawn_worker_thread(x4_front_main, g_x4f_stack + sizeof(g_x4f_stack), CLONE_THREAD_FLAGS);
    g_par_ok = (p0_ok && p1_ok) ? 1 : 0;
    int worker_ok = (spawn_worker_thread(demod_worker_main, g_worker_stack + sizeof(g_worker_stack), CLONE_THREAD_FLAGS) > 0);
    g_dvr_thread_ok = (spawn_worker_thread(dvr_worker_main, g_dvr_stack + sizeof(g_dvr_stack), CLONE_THREAD_FLAGS) > 0);
    spawn_worker_thread(play_worker_main, g_play_stack + sizeof(g_play_stack), CLONE_THREAD_FLAGS);
    /* The USB stream thread (this one) must answer each epoch boundary within ~1 ms: the hook's DMA ring
     * holds only 2.1 ms (20 MHz) / 4.3 ms (10 MHz) of samples. Under the goggles' normal load (~17) a
     * SCHED_OTHER thread is regularly preempted for several ms -> samples lost -> TBC loses lock.
     * It mostly sleeps in USB I/O, so SCHED_FIFO costs the decoder threads almost nothing.
     * Set after the workers are spawned so they keep SCHED_OTHER (they spin-wait). */
    /* SCHED_FIFO for this thread is opt-in (set-rt N): it removes the boundary sample loss, but in 4 of 4
     * runs the hook then died within 2.5-4 min (EPROTO/ESHUTDOWN mid-stream); 11.5 min clean without.
     * A raised CFS nice keeps it ahead of the goggles' UI; its own core keeps it clear of the decoders. */
    log_nice("stream thread", g_nice_usb, set_thread_nice(0, g_nice_usb));
    for (int w = 0; w < 200 && (g_dec_tid[0] <= 0 || g_dec_tid[1] <= 0 || g_dec_tid[2] <= 0); w++) sleep_ms(5);
    apply_affinity();
    if (g_rt_dec) apply_rt_dec();

    for (;;) {
        g_pub_band = cur_band; g_pub_ch = cur_ch > 0u ? cur_ch - 1u : 0u;
        /* 1. Check /data/local/tmp/odji/menu.cmd (from native "ODJI" sidebar entry via mod_menu_inject) */
        {
            char mbuf[64];
            s64 mfd = sys_open(PATH_MENU_CMD, O_RDONLY, 0);
            if (mfd >= 0) {
                s64 mn = sys_read((int)mfd, mbuf, sizeof(mbuf) - 1);
                sys_close((int)mfd);
                sys_unlink(PATH_MENU_CMD);
                if (mn > 0) {
                    mbuf[mn] = 0;
                    if (starts_with(mbuf, "analog") || starts_with(mbuf, "open")) {
                        s64 tfd = sys_open(PATH_ANALOG_ON, O_WRONLY | O_CREAT | O_TRUNC, 0666);
                        if (tfd >= 0) sys_close((int)tfd);
                    } else if (starts_with(mbuf, "close")) {
                        sys_unlink(PATH_ANALOG_ON);
                    } else if (starts_with(mbuf, "status")) {
                        write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                            (u32)((now_us() - t_start) / 1000000ULL));
                    }
                }
            }
        }

        /* 2. Check /data/local/tmp/odji/analog.cmd for new lines */
        {
            static char cbuf[16384];
            s64 cfd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
            if (cfd >= 0) {
                s64 cn = sys_read((int)cfd, cbuf, sizeof(cbuf) - 1);
                sys_close((int)cfd);
                if (cn > 0) {
                    cbuf[cn] = 0;
                    if ((size_t)cn < cmd_pos) cmd_pos = 0u; /* truncated */
                    char *line = cbuf + cmd_pos;
                    while (*line) {
                        char *nl = line;
                        while (*nl && *nl != '\n' && *nl != '\r') nl++;
                        char saved = *nl;
                        *nl = 0;
                        if (starts_with(line, "set-mode analog")) {
                            /* Parse "set-mode analog [band X ch N freq FFFF] [nf 0xXXXX]" */
                            g_bw20_fail = 0u;
                            int had_freq = 0;
                            const char *fp = line;
                            while (*fp && !starts_with(fp, "freq ")) fp++;
                            if (starts_with(fp, "freq ")) { cur_freq = (u32)parse_dec(fp + 5); had_freq = 1; }
                            const char *bp = line;
                            while (*bp && !starts_with(bp, "band ")) bp++;
                            if (starts_with(bp, "band ")) {
                                for (u32 bi = 0; bi < 11u; bi++)
                                    if (BAND_NAMES[bi][0] == bp[5]) cur_band = bi;
                            }
                            const char *cp = line;
                            while (*cp && !starts_with(cp, "ch ")) cp++;
                            if (starts_with(cp, "ch ")) cur_ch = (u32)parse_dec(cp + 3);
                            const char *np = line;
                            while (*np && !starts_with(np, "nf ")) np++;
                            g_nf_override = starts_with(np, "nf ") ? parse_hex(np + 3) : 0u;
                            if (!had_freq && !g_nf_override) {
                                /* Reload saved band/channel/aspect/antenna from analog.conf (e.g. Switch Aircraft) */
                                load_analog_conf(&cur_band, &cur_ch, &cur_freq, &cur_ant);
                            }

                            int was_analog = (cur_mode == 1);
                            /* the radio was reset under us (or never switched): tune it even on the same channel */
                            if (fd < 0 || !g_rf_hooked) last_tuned_nf = 0u;
                            g_radio_lost_us = 0u;
                            g_radio_tries = 0u;
                            if (ensure_analog_rf(&fd) == 0) {
                                u32 rb = 0, tres[2] = {0};
                                s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, &rsp, &rb, 4u, 3000);
                                /* On fresh Switch-Aircraft / Analog entry without explicit freq,
                                 * check if current channel has carrier; if empty, auto-lock R1-R8 (~0.35s)! */
                                if (!was_analog && !had_freq && !g_nf_override) {
                                    u32 cur_nf = mhz_to_nf(cur_freq);
                                    u32 sres[8] = {0};
                                    u32 cur_rms = 0;
                                    if (cur_nf && s2_cmd(fd, CMD_SCAN_CH, cur_nf, 0x0003c000u, 0, 0,
                                                         &rsp, sres, sizeof(sres), 2500) == 0) {
                                        cur_rms = sres[4] > sres[6] ? sres[4] : sres[6];
                                    }
                                    if (cur_rms < 1000u) {
                                        quick_scan_raceband(fd, &cur_band, &cur_ch, &cur_freq);
                                    }
                                }
                                u32 nf = g_nf_override ? g_nf_override : mhz_to_nf(cur_freq);
                                if (nf && !g_nf_override && g_finetune_nf != 0) {
                                    u32 fnf = (u32)((s32)nf + g_finetune_nf);
                                    if (fnf >= 0x08ecu && fnf <= 0x0adfu) nf = fnf;
                                }
                                if (nf) {
                                    if (!was_analog || nf != last_tuned_nf) {
                                        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                        last_tuned_nf = nf;
                                        pipe_pending_reset = 1;
                                        g_ant_probe_idx = 0u;
                                        g_ant_probe_rem = (cur_ant == 0u) ? 4u : 0u;
                                        mset(g_psd_peak, 0, sizeof(g_psd_peak));
                                    }
                                    cur_mode = 1;
                                    /* Only auto-close menu on fresh Digital -> Analog transition; keep open when tuning! */
                                    if (!was_analog) {
                                        sys_unlink(PATH_ANALOG_ON);
                                    }
                                    write_analog_status(0, cur_dbm, frames, (u32)((now_us() - t_start) / 1000000ULL));
                                    char smsg[96], *sp = smsg;
                                    sp = buf_str(sp, "s2_sdr_daemon: analog RX streaming active on ");
                                    sp = buf_str(sp, BAND_NAMES[cur_band]); sp = buf_u64(sp, cur_ch);
                                    sp = buf_str(sp, " "); sp = buf_u64(sp, cur_freq);
                                    sp = buf_str(sp, "MHz (nf=0x"); sp = buf_hex16(sp, nf);
                                    sp = buf_str(sp, ")\n");
                                    out_str(smsg);
                                }
                            } else {
                                cur_mode = 0;
                                write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                            }
                        } else if (starts_with(line, "set-mode digital") || starts_with(line, "set-mode standby")) {
                            /* digital: the radio goes back to DJI O4.
                             * standby: only the picture stops; the radio stays analog, so the
                             * next start or scan needs no switching (the djAI menu wants that). */
                            int standby = starts_with(line, "set-mode standby");
                            __atomic_store_n(&g_dvr_want, 0, __ATOMIC_RELEASE);
                            for (int dw = 0; dw < 30 && __atomic_load_n(&g_dvr_recording, __ATOMIC_ACQUIRE); dw++)
                                sleep_ms(20);
                            int was_active = (cur_mode != 0 || g_rf_hooked != 0);
                            cur_mode = 0;
                            last_tuned_nf = 0u;
                            pipe_drain();
                            g_demod_inited = 0;
                            g_nf_override = 0u;
                            g_rf_gain_idx = GAIN_STOCK;
                            g_agc_hi_streak = 0u;
                            g_agc_low_streak = 0u;
                            if (was_active && !standby) {
                                revert_to_stock_digital(&fd);
                            } else {
                                shm_close_digital();
                            }
                            write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "prepare-analog")) {
                            /* The djAI menu was opened over the DJI home: switch the radio to
                             * analog now, while the user chooses, and keep the menu open. */
                            if (cur_mode == 0 && ensure_analog_rf_ex(&fd, 1) == 0) {
                                out_str("prepare-analog: radio ready, waiting for the menu\n");
                                write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                            }
                        } else if (starts_with(line, "search ")) {
                            if (ensure_analog_rf(&fd) == 0) {
                                pipe_drain();
                                if (g_rf_gain_mode == 0 && g_rf_gain_idx != GAIN_STOCK) {
                                    apply_rf_gain_idx(fd, GAIN_STOCK); /* full sensitivity during band scan */
                                }
                                sys_unlink(PATH_ANALOG_ON);
                                int do_all = starts_with(line + 7, "all");
                                u32 bb = cur_band, bc = cur_ch > 0 ? cur_ch - 1u : 0u;
                                int stopped = 0, to_dji = 0;
                                run_live_scan(fd, do_all, &bb, &bc, &cur_dbm, &stopped, &to_dji);
                                cur_band = bb; cur_ch = bc + 1u; cur_freq = BAND_FREQ[bb][bc];
                                g_pub_band = cur_band; g_pub_ch = bc;
                                if (!stopped) {
                                    g_scans_done++;
                                    g_nf_override = 0u;
                                    g_finetune_nf = 0;
                                }
                                u32 nf = mhz_to_nf(cur_freq);
                                if (nf) {
                                    u32 tres[2] = {0};
                                    s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                    last_tuned_nf = nf;
                                    pipe_pending_reset = 1;
                                    g_ant_probe_idx = 0u;
                                    g_ant_probe_rem = (cur_ant == 0u) ? 4u : 0u;
                                }
                                cur_mode = 1;
                                if (stopped && to_dji) {
                                    /* called off, and it was started from the DJI home: no
                                     * picture, the radio stays analog, the menu comes back */
                                    cur_mode = 0;
                                    last_tuned_nf = 0u;
                                    pipe_drain();
                                    g_demod_inited = 0;
                                    shm_close_digital();
                                    write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                                }
                                if (stopped) {         /* the djAI menu opens again where you were */
                                    s64 of = sys_open(PATH_ANALOG_ON, O_WRONLY | O_CREAT | O_TRUNC, 0666);
                                    if (of >= 0) sys_close((int)of);
                                }
                                /* Flush any stale stick presses queued during the scan so video resumes cleanly */
                                s64 ffd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
                                if (ffd >= 0) {
                                    static char drainb[16384];
                                    s64 dn = sys_read((int)ffd, drainb, sizeof(drainb));
                                    sys_close((int)ffd);
                                    if (dn > 0) cn = dn;
                                }
                                break;
                            }
                        } else if (starts_with(line, "set-antenna ")) {
                            const char *av = line + 12;
                            if (starts_with(av, "auto"))      cur_ant = 0u;
                            else if (starts_with(av, "ant2")) cur_ant = 1u;
                            else if (starts_with(av, "ant3")) cur_ant = 2u;
                            else if (starts_with(av, "rx0"))  cur_ant = 3u;
                            else if (starts_with(av, "rx1"))  cur_ant = 4u;
                            else if (starts_with(av, "dual") || starts_with(av, "mrc")) cur_ant = 5u;
                            else {
                                s32 v = parse_dec(av);
                                if (v >= 0 && v <= 8) cur_ant = (v >= 5) ? 5u : (u32)v;
                            }
                            if (cur_ant == 0u) {
                                g_ant_probe_idx = 0u;
                                g_ant_probe_rem = 4u;
                            }
                        } else if (starts_with(line, "set-picture") || starts_with(line, "picture")) {
                            /* "set-picture auto|sharp|rescue": smoothing and colour by the measured
                             * signal quality (auto, the default), never (sharp), always the strongest
                             * (rescue). "picture" alone logs the measurement. */
                            const char *pa = line + (starts_with(line, "set-picture") ? 11 : 7);
                            while (*pa == ' ') pa++;
                            int pm = -1;
                            if (starts_with(pa, "auto")) pm = CVBS_PQ_AUTO;
                            else if (starts_with(pa, "sharp")) pm = CVBS_PQ_SHARP;
                            else if (starts_with(pa, "rescue")) pm = CVBS_PQ_RESCUE;
                            if (pm >= 0) {
                                fm_cvbs_set_picture_default((cvbs_picture_t)pm);
                                fm_cvbs_set_picture(&g_demod, (cvbs_picture_t)pm);
                            }
                            static const char *const pq_names[4] = { "auto", "sharp", "rescue", "fixed" };
                            char pb[200], *pp = pb;
                            pp = buf_str(pp, "[picture] mode=");
                            pp = buf_str(pp, pq_names[g_demod.pq_mode & 3]);
                            pp = buf_str(pp, " snr_cdb=");
                            pp = buf_u64(pp, g_demod.pq_have && g_demod.pq_snr_db > 0.0f ? (u64)(g_demod.pq_snr_db * 100.0f) : 0ULL);
                            pp = buf_str(pp, " last_cdb=");
                            pp = buf_u64(pp, g_demod.pq_snr_last > 0.0f ? (u64)(g_demod.pq_snr_last * 100.0f) : 0ULL);
                            pp = buf_str(pp, " ly="); pp = buf_u64(pp, (u64)g_demod.pq_ly);
                            pp = buf_str(pp, " lc="); pp = buf_u64(pp, (u64)g_demod.pq_lc);
                            pp = buf_str(pp, " fc="); pp = buf_u64(pp, (u64)g_demod.pq_fc);
                            pp = buf_str(pp, "\n");
                            sys_write(1, pb, (size_t)(pp - pb));
                        } else if (starts_with(line, "set-gain ")) {
                            const char *gv = line + 9;
                            if (starts_with(gv, "auto")) {
                                g_rf_gain_mode = 0;
                                g_agc_hi_streak = 0u;
                                g_agc_low_streak = 0u;
                            } else if (starts_with(gv, "low")) {
                                g_rf_gain_mode = 1;
                                apply_rf_gain_idx(fd, 4); /* r25=0x08 (-25 dB, ultra-clean!) */
                            } else if (starts_with(gv, "med")) {
                                g_rf_gain_mode = 2;
                                apply_rf_gain_idx(fd, 10); /* r25=0x0f (-10 dB, 1 m sweet spot!) */
                            } else if (starts_with(gv, "high")) {
                                g_rf_gain_mode = 3;
                                apply_rf_gain_idx(fd, GAIN_STOCK); /* stock 0 dB */
                            } else if (starts_with(gv, "max") || starts_with(gv, "boost")) {
                                g_rf_gain_mode = 4;
                                apply_rf_gain_idx(fd, GAIN_N - 1); /* +4.9 dB boost */
                            } else {
                                s32 idx = parse_dec(gv);
                                if (idx >= 0 && idx <= GAIN_N - 1) {
                                    g_rf_gain_mode = 100 + idx;
                                    apply_rf_gain_idx(fd, idx);
                                }
                            }
                        } else if (starts_with(line, "set-finetune ")) {
                            s32 ft = parse_dec(line + 13);
                            if (ft < -2) ft = -2;
                            if (ft >  2) ft =  2;
                            g_finetune_nf = ft;
                            if (cur_mode == 1 && fd >= 0 && !g_nf_override) {
                                u32 nf = mhz_to_nf(cur_freq);
                                u32 fnf = (u32)((s32)nf + g_finetune_nf);
                                if (fnf >= 0x08ecu && fnf <= 0x0adfu && fnf != last_tuned_nf) {
                                    u32 tres[2] = {0};
                                    s2_cmd(fd, CMD_TUNE_5G, fnf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                    last_tuned_nf = fnf;
                                    pipe_pending_reset = 1;
                                }
                            }
                        } else if (starts_with(line, "set-aspect ")) {
                            const char *av = line + 11;
                            if (starts_with(av, "16")) g_aspect_16_9 = 1;
                            else if (starts_with(av, "4")) g_aspect_16_9 = 0;
                            else {
                                int v = parse_dec(av);
                                g_aspect_16_9 = (v == 1 || v == 2) ? 1 : 0;
                            }
                        } else if (starts_with(line, "set-banner ")) {
                            const char *bv = line + 11;
                            int on;
                            if (starts_with(bv, "off") || starts_with(bv, "hide")) on = 0;
                            else if (starts_with(bv, "on") || starts_with(bv, "show")) on = 1;
                            else on = parse_dec(bv) ? 1 : 0;
                            __atomic_store_n(&g_show_banner, on, __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-osd-rec ")) {
                            __atomic_store_n(&g_osd_rec, parse_dec(line + 12) ? 1 : 0, __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-ant-hud ")) {
                            const char *hv = line + 12;
                            int h = 1;
                            if (starts_with(hv, "off")) h = 0;
                            else if (starts_with(hv, "left")) h = 1;
                            else if (starts_with(hv, "right")) h = 2;
                            else {
                                h = parse_dec(hv);
                                if (h < 0) h = 0;
                                if (h > 2) h = 2;
                            }
                            __atomic_store_n(&g_ant_hud, h, __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-standard ")) {
                            g_std_override = parse_dec(line + 13);
                        } else if (starts_with(line, "dump-ph")) {
                            __atomic_store_n(&g_tg_ph_req, 1u, __ATOMIC_RELEASE);
                        } else if (starts_with(line, "dump-fm")) {
                            /* DIAG: last ~3 NTSC fields of raw 15.36 MSPS FM-S8 (incl. blanking/VBI) -> fmdump.s8 */
                            static u8 s_fm_dump[786432];
                            u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
                            u32 n = (u32)sizeof(s_fm_dump);
                            if (wr < (u64)n) n = (u32)wr;
                            if (n > 0u) {
                                bb_ring_copy_out(wr - n, s_fm_dump, n);
                                write_file_atomic(ODJI_DIR "/fmdump.tmp", ODJI_DIR "/fmdump.s8", (const char *)s_fm_dump, n);
                            }
                            char mb[64], *mp = mb;
                            mp = buf_str(mp, "[dump-fm] bytes="); mp = buf_u64(mp, (u64)n);
                            *mp++ = '\n';
                            sys_write(1, mb, (size_t)(mp - mb));
                        } else if (starts_with(line, "dump-mem ") && fd >= 0) {
                            /* DIAG: "dump-mem <hexaddr> <hexlen>" -> ODJI_DIR/memdump.bin via CMD_READ_MEM */
                            static u8 s_dump_buf[65536];
                            const char *ap = line + 9;
                            u32 addr = parse_hex(ap);
                            while (*ap && *ap != ' ') ap++;
                            while (*ap == ' ') ap++;
                            u32 len = parse_hex(ap);
                            s64 df = sys_open(ODJI_DIR "/memdump.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                            if (df >= 0) {
                                u32 done = 0u;
                                while (done < len) {
                                    struct odji_rsp mrsp;
                                    u32 n = len - done;
                                    if (n > sizeof(s_dump_buf)) n = sizeof(s_dump_buf);
                                    if (n > 2048u) n = 2048u; /* CPU-side CMD_R32 (DMA READ_MEM cannot see ITCM) */
                                    if (s2_cmd(fd, CMD_R32, addr + done, n >> 2, 0, 0, &mrsp, s_dump_buf,
                                               sizeof(s_dump_buf), 2000) != 0 || mrsp.len != n) break;
                                    sys_write((int)df, s_dump_buf, n);
                                    done += n;
                                }
                                sys_close((int)df);
                                char mb[80], *mp = mb;
                                mp = buf_str(mp, "[dump-mem] bytes="); mp = buf_u64(mp, (u64)done);
                                *mp++ = '\n';
                                sys_write(1, mb, (size_t)(mp - mb));
                            }
                        } else if (starts_with(line, "set-fmflags-on ")) {
                            g_fmflags_on = (u32)parse_dec(line + 15);
                        } else if (starts_with(line, "set-fmflags-off ")) {
                            g_fmflags_off = (u32)parse_dec(line + 16);
                        } else if (starts_with(line, "set-epoch ")) {
                            s32 v = parse_dec(line + 10);
                            g_epoch_mul = (v < 1) ? 1u : (v > 16 ? 16u : (u32)v);
                        } else if (starts_with(line, "set-slack ")) {
                            s32 v = parse_dec(line + 10);
                            g_strip_slack = (v < 0) ? 0u : (v > 262144 ? 262144u : (u32)v);
                        } else if (starts_with(line, "set-outgap ")) {
                            s32 v = parse_dec(line + 11);
                            g_out_gap_us = (v < 0) ? 0u : (v > 20000 ? 20000u : (u32)v);
                        } else if (starts_with(line, "set-seam ")) {
                            g_seam_guard = parse_dec(line + 9) ? 1 : 0;
                        } else if (starts_with(line, "x4-bench ")) {
                            if (fd >= 0) x4_bench(fd, parse_dec(line + 9));
                            pipe_pending_reset = 1;
                        } else if (starts_with(line, "x4-zdump")) {
                            /* "x4-zdump": 48 frames as the live stream gets them (header, records straight from the
                             * hook's ring, zero-length packet), records only into x4dump_z.bin, with each frame's
                             * read sizes checked */
                            struct odji_req zq = { ODJI_MAGIC, CMD_IQ_STREAM_X4, 48u, 15u, X4L_N, 1u };
                            u32 zgot = 0u, zbad = 0u, zlost = 0u, zsz = 0u;
                            int zok = (fd >= 0) && (!g_prereq_stream || prereq_flush(fd, 3000u) == 0) &&
                                      bulk_xfer(fd, EP_OUT, &zq, sizeof(zq), 2000) == (s64)sizeof(zq) &&
                                      bulk_read_exact(fd, (u8 *)&rsp, sizeof(rsp), 3000) == 0 && rsp.magic == ODJI_MAGIC;
                            for (u32 fi = 0u; zok && fi < 48u; fi++) {
                                u8 *zb = g_x4l_buf[0];
                                s64 a = bulk_xfer(fd, EP_IN, zb, X4L_BUFLEN, 3000);
                                const u32 *zh = (const u32 *)(const void *)zb;
                                if (a != 16 || zh[0] != X4L_MAGIC) { zbad++; zsz = (u32)a; zok = 0; break; }
                                zlost += zh[2];
                                s64 b = bulk_xfer(fd, EP_IN, g_iq_buf + zgot, X4L_N * 8u, 3000);
                                if (b != (s64)(X4L_N * 8u)) { zbad++; zsz = (u32)b; zok = 0; break; }
                                zgot += X4L_N * 8u;
                                s64 z = bulk_xfer(fd, EP_IN, zb, X4L_BUFLEN, 3000);
                                if (z != 0) { zbad++; zsz = 0x80000000u | (u32)z; }
                                if (z == 64) break;
                            }
                            u32 zst[16];
                            if (zok) bulk_read_exact(fd, (u8 *)zst, sizeof(zst), 3000);
                            if (zgot) write_file_atomic(ODJI_DIR "/x4dump.tmp", ODJI_DIR "/x4dump_z.bin", g_iq_buf, zgot);
                            char zb2[160], *zq2 = zb2;
                            zq2 = buf_str(zq2, "[x4zdump] bytes="); zq2 = buf_u64(zq2, zgot);
                            zq2 = buf_str(zq2, " bad="); zq2 = buf_u64(zq2, zbad);
                            zq2 = buf_str(zq2, " size="); zq2 = buf_u64(zq2, zsz);
                            zq2 = buf_str(zq2, " lost="); zq2 = buf_u64(zq2, zlost);
                            zq2 = buf_str(zq2, zok ? " ok\n" : " FAILED\n");
                            sys_write(1, zb2, (size_t)(zq2 - zb2));
                            pipe_pending_reset = 1;
                        } else if (starts_with(line, "x4-dump")) {
                            /* "x4-dump [tag]": 48 frames of the hook's four-receiver stream, records only, into
                             * x4dump_<tag>.bin (1.15 MB), and the hook's receiver stats into the log */
                            const char *ta = line + 7;
                            while (*ta == ' ') ta++;
                            char dp[96], *pp = dp;
                            pp = buf_str(pp, ODJI_DIR "/x4dump_");
                            for (int q = 0; q < 16 && ((*ta >= 'a' && *ta <= 'z') || (*ta >= '0' && *ta <= '9')); q++) *pp++ = *ta++;
                            pp = buf_str(pp, ".bin");
                            *pp = 0;
                            while (*ta == ' ') ta++;
                            u32 dmask = (*ta >= '1' && *ta <= '9') ? (u32)parse_dec(ta) : 15u;
                            if (dmask == 0u || dmask > 15u) dmask = 15u;
                            const u32 dfr = 48u, dfb = 16u + 3000u * 8u;
                            struct odji_req dreq = { ODJI_MAGIC, CMD_IQ_STREAM_X4, dfr, dmask, 3000u, 0u };
                            u32 dgot = 0u, dbad = 0u, dlost = 0u, dst[16] = { 0 };
                            int dok = (fd >= 0) &&
                                      (!g_prereq_stream || prereq_flush(fd, 3000u) == 0) &&
                                      bulk_xfer(fd, EP_OUT, &dreq, sizeof(dreq), 2000) == (s64)sizeof(dreq) &&
                                      bulk_read_exact(fd, (u8 *)&rsp, sizeof(rsp), 3000) == 0 &&
                                      rsp.magic == ODJI_MAGIC && rsp.cmd == CMD_IQ_STREAM_X4;
                            for (u32 fi = 0u; dok && fi < dfr; fi++) {
                                if (bulk_read_exact(fd, g_x4l_buf[0], dfb, 3000) != 0) { dok = 0; break; }
                                const u32 *dh = (const u32 *)(const void *)g_x4l_buf[0];
                                if (dh[0] != X4L_MAGIC || dh[3] != 3000u) dbad++;
                                dlost += dh[2];
                                const u8 *src = g_x4l_buf[0] + 16;
                                for (u32 b = 0u; b < 3000u * 8u; b++) g_iq_buf[dgot + b] = src[b];
                                dgot += 3000u * 8u;
                            }
                            if (dok && bulk_read_exact(fd, (u8 *)dst, sizeof(dst), 3000) != 0) dok = 0;
                            if (dgot) write_file_atomic(ODJI_DIR "/x4dump.tmp", dp, g_iq_buf, dgot);
                            char db[260], *bq = db;
                            bq = buf_str(bq, "[x4dump] "); bq = buf_str(bq, dp);
                            bq = buf_str(bq, " bytes="); bq = buf_u64(bq, dgot);
                            bq = buf_str(bq, " bad="); bq = buf_u64(bq, dbad);
                            bq = buf_str(bq, " lost="); bq = buf_u64(bq, dlost);
                            bq = buf_str(bq, " pw0..3=");
                            for (int r = 0; r < 4; r++) { bq = buf_u64(bq, (u64)dst[8 + r]); *bq++ = r < 3 ? '/' : ' '; }
                            bq = buf_str(bq, "ctl=0x"); bq = buf_hex16(bq, dst[15] >> 16); bq = buf_hex16(bq, dst[15] & 0xffffu);
                            bq = buf_str(bq, dok ? " ok\n" : " FAILED\n");
                            sys_write(1, db, (size_t)(bq - db));
                            pipe_pending_reset = 1;
                        } else if (starts_with(line, "set-x4 ")) {
                            const u32 xv = parse_dec(line + 7), xon = xv > 4u ? 1u : xv;   /* 1: two receivers' phases, 2: all four raw, 3: the best one alone, 4: combined on the radio */
                            if (xon != g_x4_live) { g_x4_live = xon; g_x4l_reset = 1; g_x4l_fail = 0u; pipe_pending_reset = 1; }
                        } else if (starts_with(line, "set-prereq ")) {
                            g_prereq_on = parse_dec(line + 11) ? 1 : 0;
                        } else if (starts_with(line, "set-nice-dec ")) {
                            g_nice_dec = clamp_nice(parse_dec(line + 13));
                        } else if (starts_with(line, "set-affinity ")) {
                            g_affinity_on = parse_dec(line + 13) ? 1 : 0;
                            apply_affinity();
                        } else if (starts_with(line, "set-idle-ms ")) {
                            s32 v = parse_dec(line + 12);
                            g_idle_ms = (v < 0) ? 0u : (v > 1000 ? 1000u : (u32)v);
                        } else if (starts_with(line, "set-vsoft ")) {
                            g_vsoft = parse_dec(line + 10) ? 1 : 0;
                        } else if (starts_with(line, "set-bob ")) {
                            s32 v = parse_dec(line + 8);
                            g_bob_q8 = (v < -128) ? -128 : (v > 128 ? 128 : v);
                        } else if (starts_with(line, "set-div ")) {
                            s32 v = parse_dec(line + 8);
                            g_ant_div = (v >= 0 && v <= 3) ? (u32)v : 0u;
                        } else if (starts_with(line, "set-gapfill ")) {
                            g_gapfill = (parse_dec(line + 12) != 0) ? 1u : 0u;
                        } else if (starts_with(line, "set-strips ")) {
                            s32 v = parse_dec(line + 11);
                            g_num_strips = (v == 6 || v == 8) ? (int)v : 4;
                        } else if (starts_with(line, "set-parspin ")) {
                            s32 v = parse_dec(line + 12);
                            g_par_spin_us = (v < 0) ? 0u : (v > 5000 ? 5000u : (u32)v);
                        } else if (starts_with(line, "set-rt-dvr ")) {
                            s32 v = parse_dec(line + 11);
                            g_rt_dvr = (v < 0) ? 0 : (v > 9 ? 9 : v);   /* next recording; stays below the decoders */
                        } else if (starts_with(line, "set-nice-dvr ")) {
                            g_nice_dvr = clamp_nice(parse_dec(line + 13));   /* next recording */
                        } else if (starts_with(line, "set-nice-usb ")) {
                            g_nice_usb = clamp_nice(parse_dec(line + 13));
                            log_nice("stream thread", g_nice_usb, set_thread_nice(0, g_nice_usb));
                        } else if (starts_with(line, "set-rt-dec ")) {
                            s32 v = parse_dec(line + 11);
                            g_rt_dec = (v < 0) ? 0u : (v > 80 ? 80u : (u32)v);
                            apply_rt_dec();
                        } else if (starts_with(line, "set-par-analyze ")) {
                            fmcvbs_par_analyze = parse_dec(line + 16) ? 1 : 0;
                        } else if (starts_with(line, "set-rt ")) {
                            s32 v = parse_dec(line + 7);
                            set_stream_rt_prio((v < 0) ? 0 : (v > 90 ? 90 : (int)v));
                        } else if (starts_with(line, "set-rxbw ")) {
                            s32 v = parse_dec(line + 9);
                            g_rx_bw20 = (v == 10) ? 0 : 1;
                            g_bw20_fail = 0u;
                            if (g_rx_bw20) sys_unlink(PATH_RXBW10);
                            else write_file_atomic(ODJI_DIR "/rxbw10.tmp", PATH_RXBW10, "10\n", 3);
                        } else if (starts_with(line, "set-vmode ")) {
                            const char *vv = line + 10;
                            if (starts_with(vv, "fast") || starts_with(vv, "bw")) g_video_mode = 1;
                            else if (starts_with(vv, "raw")) g_video_mode = 2;
                            else if (starts_with(vv, "quality")) g_video_mode = 0;
                            else {
                                s32 vm = parse_dec(vv);
                                if (vm >= 0 && vm <= 2) g_video_mode = vm;
                            }
                        } else if (starts_with(line, "set-nf ")) {
                            g_nf_override = parse_hex(line + 7);
                            if (cur_mode == 1 && fd >= 0 && g_nf_override) {
                                u32 tres[2] = {0};
                                s2_cmd(fd, CMD_TUNE_5G, g_nf_override, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
                                g_demod_inited = 0;
                            }
                        } else if (starts_with(line, "set-invert ")) {
                            g_invert_fm = parse_dec(line + 11) ? 1 : 0;
                        } else if (starts_with(line, "live-start")) {
                            __atomic_store_n(&g_live_want, 1, __ATOMIC_RELEASE);
                        } else if (starts_with(line, "live-stop")) {
                            __atomic_store_n(&g_live_want, 0, __ATOMIC_RELEASE);
                        } else if (starts_with(line, "record-toggle")) {
                            int nw = __atomic_load_n(&g_dvr_want, __ATOMIC_ACQUIRE) ? 0 : 1;
                            if (nw && cur_mode != 1) nw = 0; /* only record active analog feed */
                            __atomic_store_n(&g_dvr_want, nw, __ATOMIC_RELEASE);
                            write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                                (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "record-start")) {
                            if (cur_mode == 1) __atomic_store_n(&g_dvr_want, 1, __ATOMIC_RELEASE);
                        } else if (starts_with(line, "record-stop")) {
                            __atomic_store_n(&g_dvr_want, 0, __ATOMIC_RELEASE);
                        } else if (starts_with(line, "play-stop")) {
                            __atomic_store_n(&g_play_want, 0, __ATOMIC_RELEASE);
                            sys_unlink(PATH_PLAYING);
                        } else if (starts_with(line, "play-pause")) {
                            g_play_paused = !g_play_paused;
                        } else if (starts_with(line, "play-next") || starts_with(line, "play-prev")) {
                            s32 nn = (s32)g_play_num + (starts_with(line, "play-next") ? 1 : -1);
                            if (nn < 1) nn = 1;
                            g_play_num = (u32)nn;
                            play_build_path(g_play_path, g_play_num);
                            g_play_paused = 0; __atomic_store_n(&g_play_want, 1, __ATOMIC_RELEASE);
                            { s64 pf = sys_open(PATH_PLAYING, O_WRONLY | O_CREAT | O_TRUNC, 0666); if (pf >= 0) sys_close((int)pf); }
                            g_play_gen++;
                        } else if (starts_with(line, "play-seek ")) {
                            s32 sec = parse_dec(line + 10);
                            u32 fps = (g_play_uspf ? 1000000u / g_play_uspf : 30u);
                            g_play_seek_f = (s32)((u32)(sec < 0 ? 0 : sec) * (fps ? fps : 30u));
                        } else if (starts_with(line, "play-seek-rel ")) {
                            s32 ds = parse_dec(line + 14);
                            u32 fps = (g_play_uspf ? 1000000u / g_play_uspf : 30u);
                            if (!fps) fps = 30u;
                            s64 tgt = (s64)g_play_cur_f + (s64)ds * (s64)fps;
                            if (tgt < 0) tgt = 0;
                            if (g_play_nframes && tgt >= (s64)g_play_nframes) tgt = (s64)g_play_nframes - 1;
                            g_play_seek_f = (s32)tgt;
                        } else if (starts_with(line, "play-del ")) {
                            u32 dn = (u32)parse_dec(line + 9);
                            if (dn > 0u) {
                                __atomic_store_n(&g_play_want, 0, __ATOMIC_RELEASE);
                                sys_unlink(PATH_PLAYING);
                                char dp[160]; play_build_path(dp, dn); sys_unlink(dp);
                                char tp[96]; char *tq = buf_str(tp, ODJI_DIR "/thumbs/");
                                *tq++ = (char)('0' + (dn / 1000u) % 10u); *tq++ = (char)('0' + (dn / 100u) % 10u);
                                *tq++ = (char)('0' + (dn / 10u) % 10u);   *tq++ = (char)('0' + dn % 10u);
                                tq = buf_str(tq, ".thm"); *tq = 0; sys_unlink(tp);
                                play_write_list();
                                __atomic_store_n(&g_thumb_req, 1, __ATOMIC_SEQ_CST);
                            }
                        } else if (starts_with(line, "play-list")) {
                            play_write_list();
                            __atomic_store_n(&g_thumb_req, 1, __ATOMIC_SEQ_CST);
                        } else if (starts_with(line, "play")) {
                            const char *a = line + 4;
                            while (*a == ' ') a++;
                            if (*a >= '0' && *a <= '9') {
                                g_play_num = (u32)parse_dec(a);
                                play_build_path(g_play_path, g_play_num);
                            } else if (*a == '/') {
                                char *q = g_play_path;
                                while (*a && *a != '\n' && *a != '\r' && (q - g_play_path) < 159) *q++ = *a++;
                                *q = 0;
                            } else {
                                play_build_path(g_play_path, g_play_num);
                            }
                            g_play_paused = 0; __atomic_store_n(&g_play_want, 1, __ATOMIC_RELEASE);
                            { s64 pf = sys_open(PATH_PLAYING, O_WRONLY | O_CREAT | O_TRUNC, 0666); if (pf >= 0) sys_close((int)pf); }
                            g_play_gen++;
                        } else if (starts_with(line, "capture")) {
                            if (fd >= 0 && s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x000f0000u, 0x0cu, 0xffffu,
                                       &rsp, g_iq_buf, sizeof(g_iq_buf), 5000) == 0) {
                                char cpath[96], *cp = cpath;
                                cp = buf_str(cp, ODJI_DIR "/capture_");
                                cp = buf_u64(cp, cur_freq);
                                cp = buf_str(cp, "MHz.iq");
                                write_file_atomic(ODJI_DIR "/capture.tmp", cpath, g_iq_buf, rsp.len);
                            }
                        }
                        if (!saved) break;
                        line = nl + 1;
                        while (*line == '\n' || *line == '\r') line++;
                    }
                    cmd_pos = (size_t)cn;
                }
            }
        }

        /* 3. If in ANALOG mode, stream continuous 8 KiB (0.53 ms!) FM-S8 chunks via CMD_IQ_FIELD_FM
         * directly into our 1 MiB lock-free circular ring (g_bb_ring) with ZERO blocking FIFO!
         * Demod worker beam-races half-fields live (~10 ms PAL / ~8.3 ms NTSC) with <133 us wake! */
        if (cur_mode == 1 && fd >= 0) {
            if (g_radio_tries && now_us() - g_radio_back_us > 90000000ULL) {
                out_str("[radio] analog has lasted 90 s since the switch-back: picture is back\n");
                g_radio_tries = 0u;
            }
            int is_probe = 0;
            u32 asel;
            if (cur_ant >= 1u && cur_ant <= 4u) {
                asel = cur_ant - 1u; /* 1=ANT2(0), 2=ANT3(1), 3=RX0(2), 4=RX1(3) */
            } else if (cur_ant >= 5u) {
                asel = 0u;           /* diversity: the hook picks the best of the four chains (FM_FLAG_ANT_DIV) */
            } else if (g_ant_probe_rem > 0u &&
                       !(g_rf_gain_mode == 0 && g_last_pk_iq >= 750u && g_rf_gain_idx > 0)) {
                asel = g_ant_probe_idx & 3u;
                g_ant_probe_idx = (g_ant_probe_idx + 1u) & 3u;
                is_probe = 1;
            } else {
                asel = g_auto_ant_idx & 3u;
            }
            if (alt_hook_on() || tg_hook_on()) { is_probe = 0; asel = 0u; }   /* the alternative hook always combines all four */
            int cur_vmode = g_video_mode;
            {
                /* 20 MHz needs the full 15.36 MSPS colour path (not FAST B/W) */
                int want20 = g_rx_bw20 && cur_vmode != 1 && g_bw20_fail < 3u;
                if (want20 && !g_bw20_on) {
                    if (bw20_apply(fd) == 0) { g_bw20_fail = 0u; pipe_pending_reset = 1; }
                    else g_bw20_fail++;
                } else if (!want20 && g_bw20_on) {
                    struct odji_rsp brsp;
                    u32 brb = 0u;
                    s2_cmd(fd, CMD_SET_BW, 4u, 0, 0, 0, &brsp, &brb, 4u, 3000);
                    pipe_pending_reset = 1;
                }
                if (g_bw20_on) asel = g_bw20_base + (asel & 1u);
            }
            u32 probe_bytes = g_locked_ntsc ? FM_FIELD_NTSC_B : FM_FIELD_PAL_B;
            u32 epoch_bytes = g_locked_ntsc ? FM_EPOCH_NTSC_B : FM_EPOCH_PAL_B;
            u32 fm_flags = is_probe ? 0u : (4u | 8u); /* v9.0 8 KiB async TX ring + warm DMA! */
            if (cur_vmode == 1) {
                probe_bytes >>= 1;
                epoch_bytes = g_locked_ntsc ? 262144u : 311296u; /* exact 8192 B multiple @ 7.68M */
                fm_flags |= 2u;   /* Sparrow2 M7 4-tap anti-aliased 2:1 decimator @ 7.68 MSPS */
            }
            if (g_bw20_on && cur_vmode != 1) fm_flags |= FM_FLAG_WIDE_LAG2;
            /* G3 hook (ignored on N3): fast LK-SRAM DMA ring + 24 KiB USB requests. Without them the
             * M7 needs ~52 cycles/byte (> 37.5 real-time budget) and drops ~25% of the signal. */
            if (!is_probe) fm_flags |= FM_FLAG_RING_LK | FM_FLAG_USB_BIGREQ;
            if (!is_probe && g_gapfill) fm_flags |= FM_FLAG_GAP_FILL;
            if (!is_probe && !g_bw20_on && (cur_ant >= 5u || g_ant_div)) {
                fm_flags |= FM_FLAG_ANT_DIV;
                if (g_ant_div == 2u) fm_flags |= FM_FLAG_ANT_DIVTEST;
                if (g_ant_div == 3u) fm_flags |= FM_FLAG_ANT_DIVSCAN;
            }
            fm_flags &= ~g_fmflags_off;
            if (!is_probe) fm_flags |= g_fmflags_on;
            if (worker_ok && is_probe) {
                /* Isolated 4-chain antenna diversity probe (never pollutes live g_bb_ring!) */
                bb_pause_worker();
                if (s2_cmd(fd, CMD_IQ_FIELD_FM, probe_bytes, asel, 0u, fm_flags,
                           &rsp, g_probe_buf, FM_FIELD_PAL_B, 3000) == 0 && rsp.len > 0u) {
                    u32 p_pk = (rsp.status >> 16) & 0xffffu;
                    u32 want_fs = (cur_vmode == 1) ? 7680000u : 15360000u;
                    fm_cvbs_init(&g_probe_demod, want_fs, cur_vmode != 1);
                    fm_cvbs_set_video_mode(&g_probe_demod, (cvbs_vmode_t)cur_vmode);
                    fm_cvbs_set_parfor(&g_probe_demod, g_par_ok ? parfor_dispatch : NULL);
                    g_probe_demod.invert_fm = g_invert_fm;
                    if (g_std_override == 1) fm_cvbs_set_standard(&g_probe_demod, CVBS_STD_NTSC);
                    else if (g_std_override == 2) fm_cvbs_set_standard(&g_probe_demod, CVBS_STD_PAL);
                    u32 h0 = g_probe_demod.hsync_count, v0 = g_probe_demod.vsync_count, c0 = g_probe_demod.color_lines_count;
                    int ok = fm_cvbs_decode_field_tbc_i8(&g_probe_demod, (const s8 *)g_probe_buf, rsp.len);
                    u32 hg = g_probe_demod.hsync_count - h0;
                    u32 vg = g_probe_demod.vsync_count - v0;
                    u32 cg = g_probe_demod.color_lines_count - c0;
                    /* With a strong signal every chain decodes the probe field cleanly and the picture
                     * score alone picked one of them at random, often a weak one with no fade margin:
                     * the level decides between chains of equal picture quality (93 points at most,
                     * about 23 lines of H-sync). */
                    static u32 s_probe_pk[4];
                    s32 qscore = (s32)hg * 4 + (s32)vg * 180 + (s32)cg * 2
                                 - (s32)(g_probe_demod.click_rate * 500.0f)
                                 - ((p_pk >= 850u && hg < 200u) ? 200 : 0)
                                 + (s32)((p_pk > 750u ? 750u : p_pk) >> 3);
                    if (asel < 4u) { g_ant_scores[asel] = qscore; s_probe_pk[asel] = p_pk; }
                    if (g_ant_probe_rem > 0u) {
                        u32 rem = g_ant_probe_rem - 1u;
                        g_ant_probe_rem = rem;
                        if (rem == 0u) {
                            u32 best_i = g_auto_ant_idx & 3u;
                            s32 best_s = g_ant_scores[best_i];
                            for (u32 i = 0u; i < 4u; i++) {
                                if (g_ant_scores[i] > best_s) { best_s = g_ant_scores[i]; best_i = i; }
                            }
                            g_auto_ant_idx = best_i;
                            g_poor_streak = 0u;
                            {
                                static const char *const an[4] = { "ANT2", "ANT3", "RX0", "RX1" };
                                char ab[200], *ap = ab;
                                ap = buf_str(ap, "[ant] auto sweep score/pk");
                                for (u32 i = 0u; i < 4u; i++) {
                                    *ap++ = ' '; ap = buf_str(ap, an[i]); *ap++ = '=';
                                    if (g_ant_scores[i] < 0) { *ap++ = '-'; ap = buf_u64(ap, (u64)(u32)(-g_ant_scores[i])); }
                                    else ap = buf_u64(ap, (u64)(u32)g_ant_scores[i]);
                                    *ap++ = '/'; ap = buf_u64(ap, (u64)s_probe_pk[i]);
                                }
                                ap = buf_str(ap, " -> "); ap = buf_str(ap, an[best_i]);
                                *ap++ = '\n';
                                sys_write(1, ab, (size_t)(ap - ab));
                            }
                        }
                    }
                    (void)ok;
                    bb_signal_epoch(pipe_pending_reset);
                    pipe_pending_reset = 0;
                } else {
                    close_sparrow2_bulk10(fd);
                    fd = -1;
                    sleep_ms(250);
                    probe_hook_live(&fd);
                }
            } else if (worker_ok) {
                /* Continuous zero-queue streaming epoch into g_bb_ring (41 ms PAL / 34 ms NTSC) */
                static u32 s_last_stream_asel  = 0xffffffffu;
                static int s_last_stream_vmode = -1;
                if (pipe_pending_reset || asel != s_last_stream_asel || cur_vmode != s_last_stream_vmode) {
                    /* the queued request still carries the old parameters: consume it before the new epoch */
                    if (g_prereq_stream) (void)prereq_flush(fd, 3000);
                    s_last_stream_asel  = asel;
                    s_last_stream_vmode = cur_vmode;
                    bb_signal_epoch(pipe_pending_reset);
                    pipe_pending_reset = 0;
                }
                __atomic_store_n(&g_bb_freq,  cur_freq,        __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_band,  cur_band,        __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_ch,    cur_ch,          __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_ant,   cur_ant,         __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_chain, asel,            __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_vmode, (u32)cur_vmode,  __ATOMIC_RELEASE);
                bb_resume_worker();

                u64 t_u0 = now_us();
                if (stream_epoch(fd, CMD_IQ_FIELD_FM, epoch_bytes * g_epoch_mul, asel, 0u, fm_flags,
                                          &rsp, 3000) == 0) {
                    u64 usb_dt_ms = (now_us() - t_u0) / 1000ULL;
                    __atomic_store_n(&g_bb_usb_ms, (u32)usb_dt_ms, __ATOMIC_RELAXED);
                    {
                        /* DIAG: hook stats of the stream that just ended (loop/drain ms, max ring backlog, overruns) */
                        static u32 s_diag_n;
                        static u64 s_gap_t0, s_gap_max, s_hdr_max;
                        u64 gap_us = s_gap_t0 ? (t_u0 - s_gap_t0) : 0ULL;
                        u64 hdr_us = g_stream_hdr_us - t_u0;
                        if (gap_us > s_gap_max) s_gap_max = gap_us;
                        if (hdr_us > s_hdr_max) s_hdr_max = hdr_us;
                        s_gap_t0 = now_us();
                        if ((++s_diag_n & 63u) == 0u && !tg_hook_on()) {   /* a command would stop the tg stream */
                            struct odji_rsp prsp;
                            u32 info[8] = { 0 };
                            if (s2_cmd(fd, CMD_PING, 0, 0, 0, 0, &prsp, info, sizeof(info), 1000) == 0) {
                                char db[320], *dp = db;
                                u32 v = info[7];
                                dp = buf_str(dp, "[hookdiag] loop_ms="); dp = buf_u64(dp, (u64)(v >> 24));
                                dp = buf_str(dp, " drain_ms="); dp = buf_u64(dp, (u64)((v >> 16) & 0xffu));
                                dp = buf_str(dp, " max_backlog_k="); dp = buf_u64(dp, (u64)(((v >> 6) & 0x3ffu) * 4u));
                                dp = buf_str(dp, " ovr="); dp = buf_u64(dp, (u64)(v & 0x3fu));
                                dp = buf_str(dp, " usb_ms="); dp = buf_u64(dp, usb_dt_ms);
                                dp = buf_str(dp, " prev_gap_us="); dp = buf_u64(dp, gap_us);
                                dp = buf_str(dp, " gap_max_us="); dp = buf_u64(dp, s_gap_max);
                                dp = buf_str(dp, " hdr_us="); dp = buf_u64(dp, hdr_us);
                                dp = buf_str(dp, " hdr_max_us="); dp = buf_u64(dp, s_hdr_max);
                                s_gap_max = 0ULL; s_hdr_max = 0ULL;
                                dp = buf_str(dp, " mul="); dp = buf_u64(dp, (u64)g_epoch_mul);
                                dp = buf_str(dp, g_bw20_on ? " bw=20\n" : " bw=10\n");
                                sys_write(1, db, (size_t)(dp - db));
                            }
                            u32 st[32] = { 0 };
                            if (s2_cmd(fd, 18u /* CMD_STREAM_STATS */, 0, 0, 0, 0, &prsp, st, sizeof(st), 1000) == 0) {
                                char db[900], *dp = db;
                                dp = buf_str(dp, "[m7stat] loop_us="); dp = buf_u64(dp, (u64)st[0] / 576ULL);
                                dp = buf_str(dp, " pack_us="); dp = buf_u64(dp, (u64)st[1] / 576ULL);
                                dp = buf_str(dp, " tx_us="); dp = buf_u64(dp, (u64)st[2] / 576ULL);
                                dp = buf_str(dp, " tx_calls="); dp = buf_u64(dp, (u64)st[3]);
                                dp = buf_str(dp, " out="); dp = buf_u64(dp, (u64)st[4]);
                                dp = buf_str(dp, " pack_cyc_per_B_x100=");
                                dp = buf_u64(dp, st[4] ? ((u64)st[1] * 100ULL / (u64)st[4]) : 0ULL);
                                dp = buf_str(dp, " spin="); dp = buf_u64(dp, (u64)st[5]);
                                dp = buf_str(dp, " txfull="); dp = buf_u64(dp, (u64)(st[6] & 0xffffu));
                                dp = buf_str(dp, " bigreq="); dp = buf_u64(dp, (u64)(st[6] >> 24));
                                dp = buf_str(dp, " scan="); dp = buf_u64(dp, (u64)((st[6] >> 16) & 0xffu));
                                dp = buf_str(dp, " ovr="); dp = buf_u64(dp, (u64)st[7]);
                                dp = buf_str(dp, " cont="); dp = buf_u64(dp, (u64)st[8]);
                                dp = buf_str(dp, " snap="); dp = buf_u64(dp, (u64)st[9]);
                                dp = buf_str(dp, " by_lag="); dp = buf_u64(dp, (u64)st[10]);
                                dp = buf_str(dp, " by_time="); dp = buf_u64(dp, (u64)st[11]);
                                dp = buf_str(dp, " last_lag_k="); dp = buf_u64(dp, (u64)(st[12] >> 10));
                                dp = buf_str(dp, " last_us="); dp = buf_u64(dp, (u64)st[13]);
                                dp = buf_str(dp, " last_ms="); dp = buf_u64(dp, (u64)st[14]);
                                dp = buf_str(dp, " cont_max_k="); dp = buf_u64(dp, (u64)(st[15] >> 10));
                                dp = buf_str(dp, " gap_drain_us="); dp = buf_u64(dp, (u64)st[16]);
                                dp = buf_str(dp, " gap_cmd_us="); dp = buf_u64(dp, (u64)st[17]);
                                dp = buf_str(dp, " max_drain_us="); dp = buf_u64(dp, (u64)st[18]);
                                dp = buf_str(dp, " max_cmd_us="); dp = buf_u64(dp, (u64)st[19]);
                                dp = buf_str(dp, " gain_us="); dp = buf_u64(dp, (u64)st[20]);
                                dp = buf_str(dp, " mstall_us="); dp = buf_u64(dp, (u64)st[21] / 624ULL);
                                dp = buf_str(dp, " dstill_us="); dp = buf_u64(dp, (u64)st[22] / 624ULL);
                                dp = buf_str(dp, " n_stall/still/lap="); dp = buf_u64(dp, (u64)(st[23] & 0x3ffu));
                                *dp++ = '/'; dp = buf_u64(dp, (u64)((st[23] >> 10) & 0x3ffu));
                                *dp++ = '/'; dp = buf_u64(dp, (u64)(st[23] >> 20));
                                dp = buf_str(dp, " ctlfix="); dp = buf_u64(dp, (u64)(st[24] & 0xffffu));
                                dp = buf_str(dp, " antsw="); dp = buf_u64(dp, (u64)((st[24] >> 16) & 0xfffu));
                                dp = buf_str(dp, " chain="); dp = buf_u64(dp, (u64)((st[24] >> 28) & 0x0fu));
                                g_div_switches = (st[24] >> 16) & 0xfffu;
                                g_div_mask     = (st[24] >> 28) & 0x0fu;
                                if (fm_flags & FM_FLAG_ANT_DIV) {
                                    dp = buf_str(dp, " env rx0/rx1/ant2/ant3=");
                                    dp = buf_u64(dp, (u64)((st[25] & 0xffu) << 3)); dp = buf_str(dp, "/");
                                    dp = buf_u64(dp, (u64)(((st[25] >> 8) & 0xffu) << 3)); dp = buf_str(dp, "/");
                                    dp = buf_u64(dp, (u64)(((st[25] >> 16) & 0xffu) << 3)); dp = buf_str(dp, "/");
                                    dp = buf_u64(dp, (u64)(((st[25] >> 24) & 0xffu) << 3));
                                }
                                dp = buf_str(dp, " ctl_seen=0x"); dp = buf_hex16(dp, st[25] >> 16); dp = buf_hex16(dp, st[25] & 0xffffu);
                                dp = buf_str(dp, " holes="); dp = buf_u64(dp, (u64)g_bb_hole_total);
                                dp = buf_str(dp, " fills="); dp = buf_u64(dp, (u64)st[26]);
                                dp = buf_str(dp, " fill_max="); dp = buf_u64(dp, (u64)st[27]);
                                dp = buf_str(dp, " miss_min="); dp = buf_u64(dp, (u64)st[28]);
                                dp = buf_str(dp, " gap_per_max_ms="); dp = buf_u64(dp, (u64)st[29] / 624000ULL);
                                dp = buf_str(dp, " rate_q20="); dp = buf_u64(dp, (u64)st[30]);
                                *dp++ = '/'; dp = buf_u64(dp, (u64)st[31]);
                                dp = buf_str(dp, " flushes="); dp = buf_u64(dp, (u64)g_prereq_flushes);
                                dp = buf_str(dp, g_prereq_on ? " prereq=1" : " prereq=0");
                                *dp++ = '\n';
                                sys_write(1, db, (size_t)(dp - db));
                            }
                        }
                    }
                    u32 cur_pk_iq = (rsp.status >> 16) & 0xffffu;

                    (void)cur_pk_iq; /* AGC runs on the stream header (agc_on_header) */
                    frames  = g_pipe_frames;
                    cur_dbm = g_pipe_dbm;
                    hsync   = g_pipe_hsync;
                } else {
                    bb_pause_worker();
                    bb_signal_epoch(0);
                    close_sparrow2_bulk10(fd);
                    fd = -1;
                    g_usb_2k_framing = 0;
                    sleep_ms(250);
                    probe_hook_live(&fd);
                }
            } else if (s2_cmd(fd, CMD_IQ_FIELD_FM, probe_bytes, asel, 0u, 0u,
                              &rsp, g_iq_buf, FM_FIELD_PAL_B, 3000) == 0 && rsp.len > 0u) {
                if (!g_demod_inited) { fm_cvbs_init(&g_demod, 15360000u, 1); g_demod_inited = 1; }
                u32 h0 = g_demod.hsync_count;
                int tbc_ok = fm_cvbs_decode_field_tbc_i8(&g_demod, (const s8 *)g_iq_buf, rsp.len);
                u32 h_gain = g_demod.hsync_count - h0;
                int cvbs_ok = (tbc_ok && h_gain >= 45u);
                u32 pk_iq = (rsp.status >> 16) & 0xffffu;
                cur_dbm = compute_rssi_dbm(pk_iq);
                hsync = h_gain > 100u ? 100u : h_gain;
                frames++;
                render_live_video_canvas(cur_freq, BAND_NAMES[cur_band], cur_ch, cur_dbm, cur_ant,
                                         hsync, frames, cvbs_ok, (const s8 *)g_iq_buf, rsp.len);
                if (frames == 1u || (frames & 15u) == 0u) {
                    write_analog_status(cvbs_ok || cur_dbm > -80 ? 1 : 0, cur_dbm, frames,
                                        (u32)((now_us() - t_start) / 1000000ULL));
                }
            } else {
                close_sparrow2_bulk10(fd);
                fd = -1;
                g_usb_2k_framing = 0;
                sleep_ms(250);
                probe_hook_live(&fd);
            }
        } else {
            /* Digital mode: keep demod worker paused + lightweight idle poll */
            if (__atomic_load_n(&g_bb_active, __ATOMIC_RELAXED)) bb_pause_worker();
            static u32 idle_ticks;
            if ((++idle_ticks % 20u) == 0u) {
                write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
            }
            /* Analog wanted, but the radio is gone (reset by the DJI radio service, see
             * g_radio_tries): switch it back to analog and tune it again, at growing intervals. */
            if (cur_mode == 1 && fd < 0) {
                u64 tnow = now_us();
                if (!g_radio_lost_us) {
                    g_radio_lost_us = tnow;
                    char m[128], *mp = m;
                    mp = buf_str(mp, "[radio] analog radio lost (reset by the DJI radio service: no transmitter?), switching back in ");
                    mp = buf_u64(mp, radio_retry_s()); mp = buf_str(mp, " s\n");
                    out_str(m);
                    write_analog_status(0, -110, frames, (u32)((tnow - t_start) / 1000000ULL));
                    render_radio_lost(cur_freq, radio_retry_s());
                } else if (tnow - g_radio_lost_us < (u64)radio_retry_s() * 1000000ULL) {
                    static u32 s_lost_shown;              /* the countdown, once a second */
                    u32 left = radio_retry_s() - (u32)((tnow - g_radio_lost_us) / 1000000ULL);
                    if (left != s_lost_shown) { s_lost_shown = left; render_radio_lost(cur_freq, left); }
                } else {
                    render_radio_lost(cur_freq, 0u);
                    char m[96], *mp = m;
                    mp = buf_str(mp, "[radio] switching the radio back to analog, try ");
                    mp = buf_u64(mp, g_radio_tries + 1u); mp = buf_str(mp, "\n");
                    out_str(m);
                    g_radio_tries++;
                    if (ensure_analog_rf_ex(&fd, 1) == 0) {
                        u32 nf = analog_tune_fresh(fd, cur_freq, &rsp);
                        last_tuned_nf = nf;
                        pipe_pending_reset = 1;
                        g_ant_probe_idx = 0u;
                        g_ant_probe_rem = (cur_ant == 0u) ? 4u : 0u;
                        mset(g_psd_peak, 0, sizeof(g_psd_peak));
                        g_radio_back_us = now_us();
                        g_radio_lost_us = 0u;
                        out_str("[radio] analog radio back, tuned again\n");
                    } else {
                        g_radio_lost_us = now_us();      /* the next try after the next interval */
                        char e[96], *ep = e;
                        ep = buf_str(ep, "[radio] switch-back failed, next try in ");
                        ep = buf_u64(ep, radio_retry_s()); ep = buf_str(ep, " s\n");
                        out_str(e);
                    }
                    write_analog_status(0, cur_dbm, frames, (u32)((now_us() - t_start) / 1000000ULL));
                }
            } else if (cur_mode != 1 && g_radio_lost_us) {
                g_radio_lost_us = 0u;                     /* digital or standby: nothing to bring back */
                g_radio_tries = 0u;
            }
            /* Radio switched to analog but no picture (standby, or ready while the djAI menu
             * is open): every 4 s fetch one short field of picture data. A plain ping is not
             * enough: after some idle minutes the hook still answered it but the picture
             * stream broke, and the next start had to switch the radio all over again. The
             * fetch keeps the capture path busy, and if it breaks anyway the status says so
             * at once, so the menu switches the radio again quietly the next time it opens. */
            if (g_rf_hooked && fd >= 0 && (idle_ticks % 80u) == 0u) {
                static u32 s_keep_n;
                struct odji_rsp krsp;
                int ok = s2_cmd(fd, CMD_IQ_STREAM_I8, 0u, 1u, RAW_IQ8_FIELD_BYTES, 0xffu,
                                &krsp, g_iq_buf, sizeof(g_iq_buf), 1500) == 0 && krsp.len > 0;
                if (!ok) {                       /* a second try after a breath */
                    sleep_ms(200);
                    ok = s2_cmd(fd, CMD_IQ_STREAM_I8, 0u, 1u, RAW_IQ8_FIELD_BYTES, 0xffu,
                                &krsp, g_iq_buf, sizeof(g_iq_buf), 2000) == 0 && krsp.len > 0;
                }
                if (ok) {
                    if ((s_keep_n++ % 15u) == 0u) out_str("[sdr] keepalive: picture path ok\n");
                } else {
                    out_str("[sdr] keepalive: picture path broke in standby, radio needs switching\n");
                    s_keep_n = 0u;
                    close_sparrow2_bulk10(fd);
                    fd = -1;
                    g_rf_hooked = 0;
                    write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                }
            }
            sleep_ms(50);
        }
    }
}

__attribute__((naked)) void _start(void)
{
    __asm__ volatile(
        "ldr x0, [sp]\n"
        "add x1, sp, #8\n"
        "bl c_main\n"
        "mov x8, #94\n"
        "svc #0\n"
    );
}
