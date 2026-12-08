/*
 * mod_sounds — granular buzzer & alert audio policy, hardware PWM volume
 * control, and multi-sound selector for AnalG3N (DJI Goggles 3 / N3).
 *
 * Verified on Goggles 3 fw 01.00.1600 (libapp_util.so):
 *   - buzzer_play(type, name, loop, vol) -> BuzzerManager::play -> async worker
 *     -> SoundWithBuzzerPolicy::playBack -> gs_buzzer_playback@plt
 *   - gs_buzzer_playback(ctx, freq_hz, duty_pct, duration_ms):
 *       period_ns = 1e9 / freq_hz
 *       duty_ns   = (period_ns * duty_pct) / 100
 *     Stock tones drive duty_pct=50 (peak square-wave loudness); scaling
 *     duty_pct smoothly from 1..50 scales physical buzzer loudness cleanly!
 *
 * Config (/data/local/tmp/odji/sounds.mode):
 *   Supports legacy keywords (off / ui / all / 0 / 1 / 2) and granular keys:
 *     menu=0|1      DJI menu & navigation beeps
 *     warn=0|1      DJI system/warning tones
 *     odji=0|1      AnalG3N menu navigation sounds
 *     vol=0..100    Hardware PWM volume percentage (0=mute, 100=stock)
 *     pack=0..5     AnalG3N sound profile (0=stock, 1=tick, 2=chime,
 *                   3=retro, 4=stealth, 5=chirp)
 *
 * License: MIT. Original code for AnalG3N (based on OpenDJI); no vendor code copied.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <time.h>

#include "../../api.h"

#define SND_DIR  "/data/local/tmp/odji"
#define SND_MODE SND_DIR "/sounds.mode"
#define SND_LOG  SND_DIR "/sounds.log"

/* Legacy mode enum kept for compatibility */
enum { SND_OFF = 0, SND_UI = 1, SND_ALL = 2 };

/* AnalG3N sound profiles */
enum {
    SND_PACK_STOCK   = 0,
    SND_PACK_TICK    = 1,
    SND_PACK_CHIME   = 2,
    SND_PACK_RETRO   = 3,
    SND_PACK_STEALTH = 4,
    SND_PACK_CHIRP   = 5,
    SND_PACK_COUNT   = 6
};

typedef struct {
    int menu_on;  /* 1 = DJI menu beeps audible, 0 = muted */
    int warn_on;  /* 1 = DJI warning/system tones audible, 0 = muted */
    int odji_on;  /* 1 = AnalG3N menu ticks audible, 0 = muted */
    int vol_pct;  /* 0..100 hardware PWM volume */
    int pack;     /* 0..5 AnalG3N sound profile */
} snd_policy_t;

/* ------------------------------------------------------------ pure logic */

static int snd_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static int snd_starts(const char *s, const char *prefix)
{
    while (*prefix) {
        if (snd_lower((unsigned char)*s) != *prefix) return 0;
        s++, prefix++;
    }
    return 1;
}

static int snd_parse_uint(const char *s, int *out)
{
    if (!s || !out) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s < '0' || *s > '9') return 0;
    int v = 0;
    while (*s >= '0' && *s <= '9') {
        if (v < 10000) v = v * 10 + (*s - '0');
        s++;
    }
    *out = v;
    return 1;
}

static const char *snd_find_kv_raw(const char *text, const char *key)
{
    if (!text || !key) return NULL;
    size_t klen = strlen(key);
    const char *p = text;
    while (*p) {
        const char *ls = p;
        while (*ls == ' ' || *ls == '\t') ls++;
        if (snd_starts(ls, key) && ls[klen] == '=') {
            const char *v = ls + klen + 1;
            while (*v == ' ' || *v == '\t') v++;
            return v;
        }
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return NULL;
}

static int snd_find_kv_bool(const char *text, const char *key, int *out)
{
    const char *v = snd_find_kv_raw(text, key);
    if (!v || !out) return 0;
    if (*v == '0' || snd_starts(v, "off") || snd_starts(v, "mute") || snd_starts(v, "no")) {
        *out = 0;
        return 1;
    }
    if (*v == '1' || snd_starts(v, "on") || snd_starts(v, "yes")) {
        *out = 1;
        return 1;
    }
    return 0;
}

static int snd_parse_pack_val(const char *v)
{
    if (!v) return 0;
    int n = 0;
    if (snd_parse_uint(v, &n)) {
        if (n < 0) n = 0;
        if (n >= SND_PACK_COUNT) n = SND_PACK_COUNT - 1;
        return n;
    }
    if (snd_starts(v, "tick"))    return SND_PACK_TICK;
    if (snd_starts(v, "chime"))   return SND_PACK_CHIME;
    if (snd_starts(v, "retro"))   return SND_PACK_RETRO;
    if (snd_starts(v, "stealth")) return SND_PACK_STEALTH;
    if (snd_starts(v, "chirp"))   return SND_PACK_CHIRP;
    return SND_PACK_STOCK;
}

/* Parse granular policy with full backward compatibility for off/ui/all/0/1/2. */
void snd_parse_policy(const char *text, snd_policy_t *out)
{
    if (!out) return;
    out->menu_on = 1;
    out->warn_on = 1;
    out->odji_on = 0;
    out->vol_pct = 100;
    out->pack    = SND_PACK_STOCK;
    if (!text) return;

    int has_kv = 0;
    int v = 0;
    if (snd_find_kv_bool(text, "menu", &v)) { out->menu_on = v; has_kv = 1; }
    if (snd_find_kv_bool(text, "warn", &v)) { out->warn_on = v; has_kv = 1; }
    if (snd_find_kv_bool(text, "odji", &v)) { out->odji_on = v; has_kv = 1; }
    const char *vv = snd_find_kv_raw(text, "vol");
    if (vv && snd_parse_uint(vv, &v)) {
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        out->vol_pct = v;
        has_kv = 1;
    }
    const char *pv = snd_find_kv_raw(text, "pack");
    if (pv) {
        out->pack = snd_parse_pack_val(pv);
        has_kv = 1;
    }
    if (has_kv) return;

    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
        text++;
    if (snd_starts(text, "all") || *text == '2') {
        out->menu_on = 0;
        out->warn_on = 0;
        out->odji_on = 0;
    } else if (snd_starts(text, "ui") || *text == '1') {
        out->menu_on = 0;
        out->warn_on = 1;
        out->odji_on = 0;
    }
}

/* Legacy 3-state parser kept for host unit tests & existing callers. */
int snd_parse_mode(const char *text)
{
    snd_policy_t p;
    snd_parse_policy(text, &p);
    if (!p.menu_on && !p.warn_on) return SND_ALL;
    if (!p.menu_on &&  p.warn_on) return SND_UI;
    return SND_OFF;
}

/* Scale PWM duty cycle (1..50%) proportionally to vol_pct (0..100%).
 * Returns 0 when vol_pct == 0 (silent). */
unsigned long snd_scale_duty(unsigned long duty, int vol_pct)
{
    if (vol_pct <= 0 || duty == 0UL) return 0UL;
    if (vol_pct >= 100) return duty > 100UL ? 100UL : duty;
    /* Cap effective base duty at 50% (max square-wave amplitude) before scaling
     * so loudness drops monotonically from 100% down to 10%. */
    unsigned long base = (duty > 50UL) ? 50UL : duty;
    unsigned long scaled = (base * (unsigned long)vol_pct + 50UL) / 100UL;
    if (scaled < 1UL) scaled = 1UL;
    return scaled;
}

/* Stock WAV name for each AnalG3N sound profile and action kind (0=move, 1=ok, 2=back).
 * All five stock UI WAVs map to Effect::B_DI in BuzzerManager; using standard UI WAV
 * names routes AnalG3N ticks/previews through the exact same BuzzerManager worker path. */
const char *snd_profile_wav(int pack, int kind)
{
    (void)pack;
    if (kind == 1) return "2-ButtonAndSelectBox.wav";
    if (kind == 2) return "4-Back.wav";
    return "15-MoveFocus.wav";
}

/* Multi-note PWM profile specification (up to 3 notes).
 * count == 0 means pass through stock DJI PWM tones untouched (volume-scaled only). */
typedef struct {
    int count;
    unsigned long duty_base;
    unsigned long freq[3];
    unsigned long ms[3];
    unsigned long gap_ms;
} snd_profile_spec_t;

void snd_profile_spec(int pack, int kind, snd_profile_spec_t *out)
{
    if (!out) return;
    out->count = 0;
    out->duty_base = 50UL;
    out->freq[0] = out->freq[1] = out->freq[2] = 0UL;
    out->ms[0]   = out->ms[1]   = out->ms[2]   = 0UL;
    out->gap_ms  = 0UL;

    if (kind < 0 || kind > 2) kind = 0;

    switch (pack) {
    case SND_PACK_TICK:
        /* Ultra-short high-pitch mechanical micro-tick */
        out->count = 1;
        out->duty_base = 50UL;
        if (kind == 1)      { out->freq[0] = 5400UL; out->ms[0] = 13UL; }
        else if (kind == 2) { out->freq[0] = 3100UL; out->ms[0] = 11UL; }
        else                { out->freq[0] = 4600UL; out->ms[0] = 9UL;  }
        break;
    case SND_PACK_CHIME:
        /* Warm musical chime (softer base duty) */
        out->duty_base = 30UL;
        out->gap_ms = 8UL;
        if (kind == 1) {
            out->count = 2;
            out->freq[0] = 2093UL; out->ms[0] = 20UL;
            out->freq[1] = 2637UL; out->ms[1] = 32UL;
        } else if (kind == 2) {
            out->count = 2;
            out->freq[0] = 1568UL; out->ms[0] = 18UL;
            out->freq[1] = 1319UL; out->ms[1] = 26UL;
        } else {
            out->count = 1;
            out->freq[0] = 1760UL; out->ms[0] = 18UL;
        }
        break;
    case SND_PACK_RETRO:
        /* Classic 8-bit arcade blips & coin/cancel arpeggios */
        out->duty_base = 50UL;
        out->gap_ms = 10UL;
        if (kind == 1) {
            out->count = 3;
            out->freq[0] = 1047UL; out->ms[0] = 18UL;
            out->freq[1] = 1568UL; out->ms[1] = 18UL;
            out->freq[2] = 2093UL; out->ms[2] = 32UL;
        } else if (kind == 2) {
            out->count = 2;
            out->freq[0] = 1319UL; out->ms[0] = 20UL;
            out->freq[1] = 784UL;  out->ms[1] = 30UL;
        } else {
            out->count = 1;
            out->freq[0] = 880UL;  out->ms[0] = 18UL;
        }
        break;
    case SND_PACK_STEALTH:
        /* Deep, quiet low-pitch pulse */
        out->count = 1;
        out->duty_base = 16UL;
        if (kind == 1)      { out->freq[0] = 780UL;  out->ms[0] = 14UL; }
        else if (kind == 2) { out->freq[0] = 480UL;  out->ms[0] = 14UL; }
        else                { out->freq[0] = 620UL;  out->ms[0] = 10UL; }
        break;
    case SND_PACK_CHIRP:
        /* Fast sci-fi / telemetry rising & falling chirps */
        out->duty_base = 44UL;
        out->gap_ms = 6UL;
        if (kind == 1) {
            out->count = 3;
            out->freq[0] = 2200UL; out->ms[0] = 12UL;
            out->freq[1] = 3300UL; out->ms[1] = 12UL;
            out->freq[2] = 4400UL; out->ms[2] = 20UL;
        } else if (kind == 2) {
            out->count = 2;
            out->freq[0] = 3600UL; out->ms[0] = 12UL;
            out->freq[1] = 2100UL; out->ms[1] = 18UL;
        } else {
            out->count = 2;
            out->freq[0] = 2600UL; out->ms[0] = 10UL;
            out->freq[1] = 3500UL; out->ms[1] = 12UL;
        }
        break;
    default:
        /* SND_PACK_STOCK: pass through stock DJI PWM unmodified */
        out->count = 0;
        break;
    }
}

/* Legacy 2-note query helper kept for host unit tests. */
int snd_profile_tone(int pack, int kind,
                     unsigned long *f1, unsigned long *ms1,
                     unsigned long *f2, unsigned long *ms2)
{
    snd_profile_spec_t sp;
    snd_profile_spec(pack, kind, &sp);
    if (f1)  *f1  = sp.freq[0];
    if (ms1) *ms1 = sp.ms[0];
    if (f2)  *f2  = sp.freq[1];
    if (ms2) *ms2 = sp.ms[1];
    return sp.count;
}

static const char *snd_basename(const char *path)
{
    const char *base = path;
    for (const char *p = path; p && *p; p++)
        if (*p == '/') base = p + 1;
    return base;
}

/* Classify stock DJI UI WAV name into action kind:
 *   0 = move/scroll, 1 = confirm/enter, 2 = back/exit, -1 = system/warning tone. */
int snd_ui_sound_kind(const char *name)
{
    if (!name || !*name) return -1;
    const char *base = snd_basename(name);
    if (!strcmp(base, "15-MoveFocus.wav") ||
        !strcmp(base, "3-Selector.wav") ||
        !strcmp(base, "14-SwitchGear.wav"))
        return 0;
    if (!strcmp(base, "2-ButtonAndSelectBox.wav") ||
        !strcmp(base, "5-SwitchSelectedBox.wav") ||
        !strcmp(base, "6-EnterMenu.wav") ||
        !strcmp(base, "17-SubMenu.wav"))
        return 1;
    if (!strcmp(base, "4-Back.wav") ||
        !strcmp(base, "7-ExitMenu.wav") ||
        !strcmp(base, "16-ParentMenu.wav"))
        return 2;
    return -1;
}

/* Stock navigation / UI click sounds (fw 0900 audio.conf + G3 fw 1600 BuzzerManager).
 * Any sound outside this set is treated as a system/warning tone. */
int snd_is_ui_sound(const char *name)
{
    return snd_ui_sound_kind(name) >= 0;
}

/* BuzzerManager::playEffect(const char *) effect-name classification.
 * Verified in G3 fw 01.00.1600 libapp_util.so: all UI WAVs map to "B_DI",
 * whereas warnings/battery/overheat/pairing/record use dedicated names. */
int snd_is_ui_effect(const char *effect)
{
    return (effect && !strcmp(effect, "B_DI")) ? 1 : 0;
}

/* Granular sink decision: system=1 for warning/pairing paths, 0 for UI/menu. */
int snd_mute_sink_policy(const snd_policy_t *p, int system)
{
    if (!p) return 0;
    if (p->vol_pct <= 0) return 1;
    return system ? !p->warn_on : !p->menu_on;
}

/* Granular named buzzer_play decision. */
int snd_mute_named_policy(const snd_policy_t *p, const char *name)
{
    if (!p) return 0;
    if (p->vol_pct <= 0) return 1;
    return snd_is_ui_sound(name) ? !p->menu_on : !p->warn_on;
}

/* Legacy helpers kept for backward compatibility. */
int snd_mute_sink(int mode, int system)
{
    snd_policy_t p = {
        .menu_on = (mode == SND_OFF) ? 1 : 0,
        .warn_on = (mode == SND_ALL) ? 0 : 1,
        .odji_on = 0,
        .vol_pct = 100,
        .pack    = 0
    };
    return snd_mute_sink_policy(&p, system);
}

int snd_mute_named(int mode, const char *name)
{
    snd_policy_t p = {
        .menu_on = (mode == SND_OFF) ? 1 : 0,
        .warn_on = (mode == SND_ALL) ? 0 : 1,
        .odji_on = 0,
        .vol_pct = 100,
        .pack    = 0
    };
    return snd_mute_named_policy(&p, name);
}

/* --------------------------------------------------------------- runtime */

#ifndef ODJI_SOUNDS_TEST

#define AT_FDCWD_ (-100)

static volatile int g_system_depth;
static volatile int g_odji_bypass_depth;
static volatile long g_sys_allow_until_ms;
static volatile long g_odji_allow_until_ms;
static volatile long g_direct_eat_until_ms;

/* Lock-free SPSC rings pairing producer (UI / AnalG3N thread) with BuzzerManager's
 * single play-task consumer thread — zero pthread, zero malloc, zero races. */
#define SND_Q_CAP 16u
#define SND_Q_MSK (SND_Q_CAP - 1u)

typedef struct {
    unsigned tag;
    long     ts_ms;
} snd_q_item_t;

static snd_q_item_t g_odji_q[SND_Q_CAP];
static volatile unsigned g_odji_q_head;
static volatile unsigned g_odji_q_tail;

static snd_q_item_t g_dji_q[SND_Q_CAP];
static volatile unsigned g_dji_q_head;
static volatile unsigned g_dji_q_tail;

/* Per-playEffect active override state (set by BuzzerManager::playEffect wrapper
 * on BuzzerManager's worker thread, consumed by gs_buzzer_playback):
 *   0             = inactive (normal / direct path)
 *   bit 24 (PLAY) = next gs_buzzer_playback plays custom pack & transitions to EAT
 *   bit 25 (EAT)  = swallow remaining stock notes/rests of this effect cleanly
 *   bit 26 (PASS) = pass stock DJI PWM notes through scaled to bits 16..23 vol_pct
 *   bits 16..23   = vol_pct (0..100)
 *   bits 8..15    = pack (0..5)
 *   bits 0..7     = kind (0..2) */
#define SND_OV_PLAY (1u << 24)
#define SND_OV_EAT  (1u << 25)
#define SND_OV_PASS (1u << 26)
static volatile unsigned g_effect_override;

static volatile unsigned long g_muted;
static volatile unsigned long g_forwarded;
static volatile int g_policy_sig = -1;
static volatile int g_logs;

static long snd_now_ms(void)
{
    struct timespec ts;
    if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long)ts.tv_sec * 1000L + (long)(ts.tv_nsec / 1000000L);
}

static void snd_sleep_ms(unsigned long ms)
{
    if (ms == 0UL) return;
    struct timespec ts;
    ts.tv_sec  = (time_t)(ms / 1000UL);
    ts.tv_nsec = (long)((ms % 1000UL) * 1000000UL);
    syscall(SYS_nanosleep, &ts, NULL);
}

static void snd_q_push(snd_q_item_t *q, volatile unsigned *head,
                       volatile unsigned *tail, unsigned tag, long now)
{
    unsigned t = __atomic_load_n(tail, __ATOMIC_RELAXED);
    unsigned h = __atomic_load_n(head, __ATOMIC_ACQUIRE);
    if ((t - h) >= SND_Q_CAP) {
        /* Overwrite newest slot when queue is saturated rather than dropping latest */
        unsigned prev = (t - 1u) & SND_Q_MSK;
        q[prev].tag   = tag;
        q[prev].ts_ms = now;
        return;
    }
    q[t & SND_Q_MSK].tag   = tag;
    q[t & SND_Q_MSK].ts_ms = now;
    __atomic_store_n(tail, t + 1u, __ATOMIC_RELEASE);
}

static int snd_q_pop(snd_q_item_t *q, volatile unsigned *head,
                     volatile unsigned *tail, long now, long max_age_ms,
                     unsigned *out_tag)
{
    for (;;) {
        unsigned h = __atomic_load_n(head, __ATOMIC_RELAXED);
        unsigned t = __atomic_load_n(tail, __ATOMIC_ACQUIRE);
        if (h == t) return 0;
        snd_q_item_t it = q[h & SND_Q_MSK];
        __atomic_store_n(head, h + 1u, __ATOMIC_RELEASE);
        if (now > 0 && it.ts_ms > 0 && (now - it.ts_ms) > max_age_ms)
            continue;
        if (out_tag) *out_tag = it.tag;
        return 1;
    }
}

typedef int  (*bp_fn)(unsigned, const char *, int, unsigned);
typedef int  (*bs_fn)(unsigned);
typedef int  (*pe_fn)(void *, const char *);
typedef long (*sink_fn)(void *, unsigned long, unsigned long, unsigned long);

static bp_fn   g_buzzer_play;
static bs_fn   g_buzzer_stop;
static pe_fn   g_play_effect;
static sink_fn g_playback;
static sink_fn g_play_note;
static sink_fn g_warning;
static sink_fn g_bat_warning;
static sink_fn g_pairing;
static sink_fn g_pairing_done;
static sink_fn g_enable_bat;

static void snd_put(int fd, const char *s)
{
    while (s && *s) {
        long n = syscall(SYS_write, fd, s, strlen(s));
        if (n <= 0) break;
        s += n;
    }
}

static void snd_put_ul(int fd, unsigned long v)
{
    char buf[24];
    int i = (int)sizeof buf;
    buf[--i] = 0;
    if (!v) buf[--i] = '0';
    while (v && i > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; }
    snd_put(fd, buf + i);
}

static void snd_log(const char *a, const char *b, unsigned long n)
{
    int fd = (int)syscall(SYS_openat, AT_FDCWD_, SND_LOG,
                          O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return;
    snd_put(fd, a);
    if (b) { snd_put(fd, " "); snd_put(fd, b); }
    if (n != (unsigned long)-1) { snd_put(fd, " n="); snd_put_ul(fd, n); }
    snd_put(fd, "\n");
    close(fd);
}

static snd_policy_t snd_read_policy(void)
{
    snd_policy_t p = {1, 1, 0, 100, 0};
    char buf[160];
    int fd = (int)syscall(SYS_openat, AT_FDCWD_, SND_MODE, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return p;
    long n = syscall(SYS_read, fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return p;
    buf[n] = 0;
    snd_parse_policy(buf, &p);
    int sig = (p.menu_on << 12) | (p.warn_on << 11) | (p.odji_on << 10) |
              ((p.pack & 7) << 7) | (p.vol_pct & 127);
    if (sig != g_policy_sig && g_logs < 80) {
        g_policy_sig = sig;
        snd_log("policy", NULL, (unsigned long)sig);
    }
    return p;
}

static void snd_resolve(void)
{
    if (!g_buzzer_play) *(void **)&g_buzzer_play = dlsym(RTLD_NEXT, "buzzer_play");
    if (!g_buzzer_stop) *(void **)&g_buzzer_stop = dlsym(RTLD_NEXT, "buzzer_stop");
    if (!g_play_effect) *(void **)&g_play_effect = dlsym(RTLD_NEXT, "_ZN13BuzzerManager10playEffectEPKc");
    if (!g_playback)    *(void **)&g_playback    = dlsym(RTLD_NEXT, "gs_buzzer_playback");
    if (!g_play_note)   *(void **)&g_play_note   = dlsym(RTLD_NEXT, "gs_buzzer_play_note");
    if (!g_warning)     *(void **)&g_warning     = dlsym(RTLD_NEXT, "gs_buzzer_warning");
    if (!g_bat_warning) *(void **)&g_bat_warning = dlsym(RTLD_NEXT, "gs_buzzer_BatWarning");
    if (!g_pairing)     *(void **)&g_pairing     = dlsym(RTLD_NEXT, "gs_buzzer_pairing");
    if (!g_pairing_done)*(void **)&g_pairing_done = dlsym(RTLD_NEXT, "gs_buzzer_pairing_done");
    if (!g_enable_bat)  *(void **)&g_enable_bat  = dlsym(RTLD_NEXT, "gs_buzzer_enable_bat");
}

static void snd_system_begin(void)
{
    __atomic_fetch_add(&g_system_depth, 1, __ATOMIC_ACQ_REL);
}

static void snd_system_end(void)
{
    __atomic_fetch_sub(&g_system_depth, 1, __ATOMIC_ACQ_REL);
}

static long snd_play_custom_pack(void *ctx, int pack, int vol_pct, int kind)
{
    snd_profile_spec_t sp;
    snd_profile_spec(pack, kind, &sp);
    if (sp.count <= 0 || !g_playback) return 0;
    unsigned long eff_duty = snd_scale_duty(sp.duty_base, vol_pct);
    if (eff_duty == 0UL) return 0;
    long rc = 0;
    for (int i = 0; i < sp.count; i++) {
        if (i > 0 && sp.gap_ms > 0UL) snd_sleep_ms(sp.gap_ms);
        if (sp.freq[i] > 0UL && sp.ms[i] > 0UL) {
            g_forwarded++;
            rc = g_playback(ctx, sp.freq[i], eff_duty, sp.ms[i]);
        }
    }
    return rc;
}

static int snd_dispatch_odji_tone(int pack, int vol_pct, int kind)
{
    if (vol_pct <= 0 || !g_buzzer_play) return 0;
    if (pack < 0 || pack >= SND_PACK_COUNT) pack = SND_PACK_STOCK;
    if (kind < 0 || kind > 2) kind = 0;
    if (vol_pct > 100) vol_pct = 100;

    long now = snd_now_ms();
    unsigned tag = 0x10000u |
                   ((unsigned)vol_pct << 8) |
                   ((unsigned)pack << 4) |
                   (unsigned)(kind + 1);
    snd_q_push(g_odji_q, &g_odji_q_head, &g_odji_q_tail, tag, now);
    __atomic_store_n(&g_odji_allow_until_ms, now + 450L, __ATOMIC_RELEASE);
    __atomic_store_n(&g_direct_eat_until_ms, 0L, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_odji_bypass_depth, 1, __ATOMIC_ACQ_REL);
    const char *wav = snd_profile_wav(pack, kind);
    int rc = g_buzzer_play(0u, wav, 0, (unsigned)vol_pct);
    __atomic_fetch_sub(&g_odji_bypass_depth, 1, __ATOMIC_ACQ_REL);
    return rc;
}

/* Exported hook for AnalG3N menus: plays the selected sound profile ONLY when
 * odji=1 and vol > 0 in sounds.mode, even if DJI menu beeps are muted.
 * kind: 0 = move focus, 1 = confirm/select, 2 = back */
__attribute__((visibility("default")))
int odji_sounds_menu_tick(int kind)
{
    snd_resolve();
    snd_policy_t p = snd_read_policy();
    if (!p.odji_on || p.vol_pct <= 0) return 0;
    return snd_dispatch_odji_tone(p.pack, p.vol_pct, kind);
}

/* Exported live preview hook: plays an immediate sample of (pack, vol_pct, kind)
 * when adjusting the Volume Slider or scrolling Sound Pack in the UI. */
__attribute__((visibility("default")))
int odji_sounds_preview(int pack, int vol_pct, int kind)
{
    snd_resolve();
    if (vol_pct <= 0) return 0;
    return snd_dispatch_odji_tone(pack, vol_pct, kind);
}

__attribute__((visibility("default")))
int buzzer_play(unsigned type, const char *name, int loop, unsigned vol)
{
    snd_resolve();
    int bypass = __atomic_load_n(&g_odji_bypass_depth, __ATOMIC_ACQUIRE) > 0;
    int ui_kind = snd_ui_sound_kind(name);
    if (!bypass) {
        snd_policy_t p = snd_read_policy();
        if (snd_mute_named_policy(&p, name)) {
            g_muted++;
            if (g_logs++ < 25) snd_log("mute buzzer_play", name ? name : "(null)", type);
            return 1;
        }
        long now = snd_now_ms();
        if (ui_kind >= 0) {
            /* Record exact DJI UI action kind (move/ok/back) for BuzzerManager worker */
            snd_q_push(g_dji_q, &g_dji_q_head, &g_dji_q_tail, (unsigned)ui_kind, now);
            __atomic_store_n(&g_direct_eat_until_ms, 0L, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&g_sys_allow_until_ms, now + 350L, __ATOMIC_RELEASE);
        }
    }
    if (!g_buzzer_play) return 0;
    g_forwarded++;
    int is_sys = (ui_kind < 0);
    if (is_sys) snd_system_begin();
    int rc = g_buzzer_play(type, name, loop, vol);
    if (is_sys) snd_system_end();
    return rc;
}

/* Interpose BuzzerManager::playEffect(const char *effect) via PLT (verified in
 * G3 fw 01.00.1600 libapp_util.so: both doBuzzerPlayTask and playAudioEffectSync
 * invoke it via PLT). Allows clean per-effect sound-pack replacement without any
 * trailing stock notes leaking from multi-note buzzer.json entries. */
__attribute__((visibility("default")))
int _ZN13BuzzerManager10playEffectEPKc(void *mgr, const char *effect)
{
    snd_resolve();
    if (!g_play_effect) return 0;

    if (!snd_is_ui_effect(effect)) {
        snd_policy_t p = snd_read_policy();
        if (!p.warn_on || p.vol_pct <= 0) {
            g_muted++;
            return 0;
        }
        snd_system_begin();
        int rc = g_play_effect(mgr, effect);
        snd_system_end();
        return rc;
    }

    long now = snd_now_ms();
    int is_odji = 0, pack = SND_PACK_STOCK, vol_pct = 100, kind = 0;
    unsigned tag = 0;
    if (snd_q_pop(g_odji_q, &g_odji_q_head, &g_odji_q_tail, now, 1500L, &tag) &&
        (tag & 0x10000u)) {
        is_odji = 1;
        kind    = (int)((tag & 0xFu) - 1u);
        pack    = (int)((tag >> 4) & 0xFu);
        vol_pct = (int)((tag >> 8) & 0xFFu);
    } else {
        snd_policy_t p = snd_read_policy();
        if (!p.menu_on || p.vol_pct <= 0) {
            g_muted++;
            return 0;
        }
        pack    = p.pack;
        vol_pct = p.vol_pct;
        unsigned dk = 0;
        if (snd_q_pop(g_dji_q, &g_dji_q_head, &g_dji_q_tail, now, 1500L, &dk))
            kind = (int)(dk & 3u);
    }

    if (vol_pct <= 0) {
        g_muted++;
        return 0;
    }

    unsigned ov = 0u;
    if (pack != SND_PACK_STOCK) {
        ov = SND_OV_PLAY |
             (((unsigned)vol_pct & 0xFFu) << 16) |
             (((unsigned)pack & 0xFFu) << 8) |
             ((unsigned)kind & 0xFFu);
        if (g_logs < 40) {
            g_logs++;
            snd_log("pack_effect", is_odji ? "odji" : "dji",
                    ((unsigned long)pack << 8) | (unsigned long)kind);
        }
    } else if (is_odji) {
        ov = SND_OV_PASS | (((unsigned)vol_pct & 0xFFu) << 16);
    }

    __atomic_store_n(&g_effect_override, ov, __ATOMIC_RELEASE);
    int rc = g_play_effect(mgr, effect);
    __atomic_store_n(&g_effect_override, 0u, __ATOMIC_RELEASE);
    return rc;
}

__attribute__((visibility("default")))
int buzzer_stop(unsigned type)
{
    snd_resolve();
    snd_policy_t p = snd_read_policy();
    if ((!p.menu_on && !p.warn_on && !p.odji_on) || p.vol_pct <= 0) {
        g_muted++;
        return 0;
    }
    if (!g_buzzer_stop) return 0;
    g_forwarded++;
    return g_buzzer_stop(type);
}

__attribute__((visibility("default")))
long gs_buzzer_playback(void *ctx, unsigned long freq, unsigned long duty,
                        unsigned long ms)
{
    snd_resolve();

    /* 1. Active BuzzerManager::playEffect override (handles BOTH stock DJI UI
     *    and AnalG3N ticks/previews, eating all trailing notes of multi-note effects). */
    unsigned ov = __atomic_load_n(&g_effect_override, __ATOMIC_ACQUIRE);
    if (ov & SND_OV_EAT) {
        return 0;
    }
    if (ov & SND_OV_PLAY) {
        __atomic_store_n(&g_effect_override, SND_OV_EAT, __ATOMIC_RELEASE);
        int vol_pct = (int)((ov >> 16) & 0xFFu);
        int pack    = (int)((ov >> 8) & 0xFFu);
        int kind    = (int)(ov & 0xFFu);
        return snd_play_custom_pack(ctx, pack, vol_pct, kind);
    }
    if (ov & SND_OV_PASS) {
        int vol_pct = (int)((ov >> 16) & 0xFFu);
        duty = snd_scale_duty(duty, vol_pct);
        if (duty == 0UL) return 0;
        g_forwarded++;
        return g_playback ? g_playback(ctx, freq, duty, ms) : 0;
    }

    /* 2. Direct / fallback path (widgets or firmwares that bypass playEffect). */
    long now = snd_now_ms();
    int bypass = __atomic_load_n(&g_odji_bypass_depth, __ATOMIC_ACQUIRE) > 0;
    int odji_win = (now > 0 && now <= __atomic_load_n(&g_odji_allow_until_ms, __ATOMIC_ACQUIRE));

    if (bypass || odji_win) {
        unsigned tag = 0;
        if (snd_q_pop(g_odji_q, &g_odji_q_head, &g_odji_q_tail, now, 1500L, &tag) &&
            (tag & 0x10000u)) {
            int kind    = (int)((tag & 0xFu) - 1u);
            int pack    = (int)((tag >> 4) & 0xFu);
            int vol_pct = (int)((tag >> 8) & 0xFFu);
            if (pack != SND_PACK_STOCK) {
                __atomic_store_n(&g_direct_eat_until_ms, snd_now_ms() + 140L, __ATOMIC_RELEASE);
                return snd_play_custom_pack(ctx, pack, vol_pct, kind);
            }
            duty = snd_scale_duty(duty, vol_pct);
            if (duty == 0UL) return 0;
            g_forwarded++;
            return g_playback ? g_playback(ctx, freq, duty, ms) : 0;
        }
        if (now > 0 && now <= __atomic_load_n(&g_direct_eat_until_ms, __ATOMIC_ACQUIRE))
            return 0;
        snd_policy_t p_odji = snd_read_policy();
        duty = snd_scale_duty(duty, p_odji.vol_pct);
        if (duty == 0UL) return 0;
        g_forwarded++;
        return g_playback ? g_playback(ctx, freq, duty, ms) : 0;
    }

    snd_policy_t p = snd_read_policy();
    int is_sys = (__atomic_load_n(&g_system_depth, __ATOMIC_ACQUIRE) > 0) ||
                 (now > 0 && now <= __atomic_load_n(&g_sys_allow_until_ms, __ATOMIC_ACQUIRE));
    if (snd_mute_sink_policy(&p, is_sys)) {
        g_muted++;
        if (g_logs++ < 25) snd_log("mute playback", NULL, freq);
        return 0;
    }
    if (!is_sys && p.pack != SND_PACK_STOCK) {
        if (duty == 0UL) return 0;
        if (now > 0 && now <= __atomic_load_n(&g_direct_eat_until_ms, __ATOMIC_ACQUIRE))
            return 0;
        unsigned dk = 0;
        int kind = snd_q_pop(g_dji_q, &g_dji_q_head, &g_dji_q_tail, now, 1500L, &dk)
                 ? (int)(dk & 3u) : 0;
        long rc = snd_play_custom_pack(ctx, p.pack, p.vol_pct, kind);
        __atomic_store_n(&g_direct_eat_until_ms, snd_now_ms() + 140L, __ATOMIC_RELEASE);
        return rc;
    }
    duty = snd_scale_duty(duty, p.vol_pct);
    if (duty == 0UL) {
        g_muted++;
        return 0;
    }
    g_forwarded++;
    return g_playback ? g_playback(ctx, freq, duty, ms) : 0;
}

__attribute__((visibility("default")))
long gs_buzzer_play_note(void *ctx, unsigned long note, unsigned long extra,
                         unsigned long unused)
{
    snd_resolve();
    long now = snd_now_ms();
    int bypass = __atomic_load_n(&g_odji_bypass_depth, __ATOMIC_ACQUIRE) > 0;
    int odji_win = (now > 0 && now <= __atomic_load_n(&g_odji_allow_until_ms, __ATOMIC_ACQUIRE));
    if (!bypass && !odji_win) {
        snd_policy_t p = snd_read_policy();
        int is_sys = (__atomic_load_n(&g_system_depth, __ATOMIC_ACQUIRE) > 0) ||
                     (now > 0 && now <= __atomic_load_n(&g_sys_allow_until_ms, __ATOMIC_ACQUIRE));
        if (snd_mute_sink_policy(&p, is_sys)) {
            g_muted++;
            return 0;
        }
    }
    g_forwarded++;
    return g_play_note ? g_play_note(ctx, note, extra, unused) : 0;
}

/* System & warning tones: controlled strictly by warn_on + vol_pct. */
#define SND_SYSTEM_WRAP(real)                                            \
    do {                                                                 \
        snd_resolve();                                                   \
        snd_policy_t p_ = snd_read_policy();                             \
        if (!p_.warn_on || p_.vol_pct <= 0) {                            \
            g_muted++;                                                   \
            return 0;                                                    \
        }                                                                \
        snd_system_begin();                                              \
        long rc_ = (real) ? (real)(a, b, c, d) : 0;                      \
        snd_system_end();                                                \
        g_forwarded++;                                                   \
        return rc_;                                                      \
    } while (0)

__attribute__((visibility("default")))
long gs_buzzer_warning(void *a, unsigned long b, unsigned long c, unsigned long d)
{
    SND_SYSTEM_WRAP(g_warning);
}

__attribute__((visibility("default")))
long gs_buzzer_BatWarning(void *a, unsigned long b, unsigned long c, unsigned long d)
{
    SND_SYSTEM_WRAP(g_bat_warning);
}

__attribute__((visibility("default")))
long gs_buzzer_pairing(void *a, unsigned long b, unsigned long c, unsigned long d)
{
    SND_SYSTEM_WRAP(g_pairing);
}

__attribute__((visibility("default")))
long gs_buzzer_pairing_done(void *a, unsigned long b, unsigned long c,
                            unsigned long d)
{
    SND_SYSTEM_WRAP(g_pairing_done);
}

/* Battery-warning enable is state, not sound: always forward. */
__attribute__((visibility("default")))
long gs_buzzer_enable_bat(void *a, unsigned long b, unsigned long c,
                          unsigned long d)
{
    snd_resolve();
    g_forwarded++;
    return g_enable_bat ? g_enable_bat(a, b, c, d) : 0;
}

static int snd_init(void)
{
    snd_resolve();
    snd_log("init", g_playback ? "sink resolved" : "sink missing",
            (unsigned long)-1);
    return 0;
}

static void snd_exit(void)
{
    int fd = (int)syscall(SYS_openat, AT_FDCWD_, SND_DIR "/sounds.state",
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    snd_put(fd, "muted=");
    snd_put_ul(fd, g_muted);
    snd_put(fd, " forwarded=");
    snd_put_ul(fd, g_forwarded);
    snd_put(fd, "\n");
    close(fd);
}

static int mod_register_menu(const char *label, odji_menu_cb cb, void *ud)
{
    (void)cb; (void)ud; (void)label;
    return 0;
}

static const odji_mod_t MOD = {
    .name = "sounds",
    .version = "0.4.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = snd_init,
    .exit = snd_exit,
    .register_menu = mod_register_menu,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}

__attribute__((constructor)) static void snd_ctor(void)
{
    snd_resolve();
}

ODJI_MOD_API_EXPORT int natartos_mod_init(void *(*loader_dlsym)(void *,
                                                               const char *))
{
    (void)loader_dlsym;
    return snd_init();
}

#endif /* !ODJI_SOUNDS_TEST */
