/*
 * s2_ap_hook.c — Volatile Sparrow2 AP Cortex-M7 SDR hook for DJI Goggles N3 (fw 01.00.0900).
 *
 * Installed strictly in volatile AP ITCM at 0x00051000 (MPU R0 RX) by patching 1 word
 * in AP's do_system_init table (0x00000890: omc_init 0x00028781 -> 0x00051001).
 * Writable .bss lives at 0x61180000 (former LK SRAM, already RW in stock AP MPU R4).
 *
 * Programs unused MPU region R12 to map 0x73000000..0x733fffff (4 MiB SHARERAM/HARQRAM)
 * full RW so AP can directly read the 0x731d8000 Hardware I/Q DMA buffer and 0x731b6850 shminfo.
 *
 * Incorporates adv25 static verification findings F1-F6:
 *  - F1: reads live dump engine base pointer from L1C DTCM *(0x71201ddc) (fallback 0x50020000)
 *  - F2/F3: uses verified stock clock/reset sequence (base+0x34=1, 0x4000504c..0xb4=0x40060)
 *           and stock Mode A default cfg=0x00130001 (bit8=0)
 *  - F4: bounds CMD_BENCH_TX reads strictly within 0x1e8000 (no OOB past I/Q buffer)
 *  - F5: opens usb0bulk10 cleanly with stock pool settings (zero unverified struct pokes)
 *  - F6: receive-only write guard blocks TXDFE (0x52080000..0x5209ffff) and CP/TX release regs
 */

#include <stdint.h>
#include <stddef.h>

typedef int      (*omc_init_fn)(void);
typedef void     (*ap_log_fn)(int level, const char *fmt, ...);
typedef int      (*kal_task_create_fn)(void **handle, const void *attr);
typedef void     (*vtask_delay_fn)(uint32_t ticks);
typedef uint32_t (*xtask_tick_fn)(void);
typedef void    *(*dev_find_name_fn)(const char *name);
typedef void    *(*dev_open_id_fn)(uint32_t dev_id, uint16_t flags);
typedef int      (*dev_read_fn)(void *dev, uint32_t off, void *buf, uint32_t len);
typedef int      (*dev_write_fn)(void *dev, uint32_t off, const void *buf, uint32_t len);

#ifdef TARGET_G3_1400
/* ---- Verified G3 (e3t_zv902, fw 01.00.1400) AP Thumb-2 symbols (bit0 = 1) ---- */
#define STOCK_OMC_INIT   ((omc_init_fn)0x0000a625u)
#define AP_LOG           ((ap_log_fn)0x00006409u)
#define KAL_TASK_CREATE  ((kal_task_create_fn)0x0001e3d1u)
#define VTASK_DELAY      ((vtask_delay_fn)0x00031809u)
#define XTASK_GET_TICK   ((xtask_tick_fn)0x000350edu)
#define DEV_FIND_NAME    ((dev_find_name_fn)0x0000e311u)
#define DEV_OPEN_ID      ((dev_open_id_fn)0x0000e36du)
#define DEV_READ         ((dev_read_fn)0x0000e399u)
#define DEV_WRITE        ((dev_write_fn)0x0000e425u)
#else
/* ---- Verified N3 01.00.0900 AP Thumb-2 symbols (bit0 = 1) ---- */
#define STOCK_OMC_INIT   ((omc_init_fn)0x00028781u)
#define AP_LOG           ((ap_log_fn)0x0000587du)
#define KAL_TASK_CREATE  ((kal_task_create_fn)0x00023391u)
#define VTASK_DELAY      ((vtask_delay_fn)0x0003a7d9u)
#define XTASK_GET_TICK   ((xtask_tick_fn)0x0003f6e9u)
#define DEV_FIND_NAME    ((dev_find_name_fn)0x0000e4cdu)
#define DEV_OPEN_ID      ((dev_open_id_fn)0x0000e529u)
#define DEV_READ         ((dev_read_fn)0x0000e555u)
#define DEV_WRITE        ((dev_write_fn)0x0000e5e1u)
#endif

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

/* Cortex-M7 MPU registers */
#define MPU_RNR   0xe000ed98u
#define MPU_RBAR  0xe000ed9cu
#define MPU_RASR  0xe000eda0u

#ifdef TARGET_G3_1400
/* Live L1C dump base pointer (AP view of L1C DTCM 0x20002780), RXDFE_DUMP_CTRL & I/Q DMA buffer */
#define L1C_DUMP_BASE_PTR  0x71202780u
#define L1C_RXDFE_DUMP_CTL 0x71203634u
/* Hardware-verified uncontested G3 SHARERAM (0x731d8000..0x731effff is live L1C RAM,
 * 0x73200000..0x73277fff is live stock RXDFE buffer, 0x733c0000+ is live DMA Ch0). */
#define IQ_DUMP_DST        0x73278000u
#define IQ_DUMP_MAX        0x00140000u  /* 1,310,720 B (1,280 KiB; 32 KiB margin below Ch0 @ 0x733c0000) */
#else
/* Live L1C dump base pointer (AP view of L1C DTCM 0x20001ddc), RXDFE_DUMP_CTRL & I/Q DMA buffer */
#define L1C_DUMP_BASE_PTR  0x71201ddcu
#define L1C_RXDFE_DUMP_CTL 0x71202e64u
#define IQ_DUMP_DST        0x731d8000u
#define IQ_DUMP_MAX        0x001e8000u  /* ~1.95 MiB (verified via shminfo @ 0x731b6850) */
#endif
#define IQ_DUMP_FALLBACK   0x50020000u

/* Binary USB 3.0 protocol */
#define ODJI_MAGIC        0x494a444fu  /* "ODJI" little-endian */
/* Free AP LK-SRAM (former radio LK image, dead after hand-off; hook .bss starts at 0x61180000) */
#define LK_SRAM_RING_BASE 0x61100000u
#define LK_SRAM_RING_LEN  0x00080000u

#define CMD_PING          1u
#define CMD_R32           2u
#define CMD_W32           3u
#define CMD_READ_MEM      4u
#define CMD_IQ_CAPTURE    5u
#define CMD_BENCH_TX      6u
#define CMD_IQ_ARM_ONLY   7u
#define CMD_W32_BATCH     8u
#define CMD_TUNE_5G       9u
#define CMD_SET_BW        10u
#define CMD_SCAN_CH       11u
#define CMD_IQ_STREAM_I8     12u
#define CMD_IQ_STREAM_RAW    13u  /* a0=bytes, a1=ant_mask(4/8/0xc), a2=bw(0=keep,4=15.36M,5=30.72M), a3=tap */
#define CMD_RESTORE_DIGITAL  14u
#define CMD_IQ_FIELD_FM      15u  /* a0=fm_bytes(<=327680), a1=ant(0/1), a2=bw(0/4/5) | 0x80000000|(gain_idx<<16), a3=flags */
#define CMD_SET_RX_GAIN      16u  /* a0=idx(0..11, 10=stock, 0xff=restore) or 0x80000000|(r21<<8)|r25, a1=rfic_mask(0=both) */
#define CMD_MEMBENCH         17u  /* a0=addr, a1=bytes, a2=mode(0=LDM8,1=2xLDM4,2=LDR stride16) -> {cycles, ms, sum, mode} */
#define CMD_IQ_STREAM_X4     19u  /* a0=frames, a1=ant_mask (0 = all four), a2=samples a frame (0 = 3000, at most what fits one USB pool buffer) -> framed 4-receiver stream, see run_iq_stream_x4 */
#define CMD_STREAM_STATS     18u  /* -> 16 words: loop_cyc, pack_cyc, tx_cyc, tx_calls, produced, spin, txfull(+bigreq), overruns,
                                     *    warm_cont, warm_snap, snap_by_lag, snap_by_time, last_snap_lag, last_snap_us, last_snap_ms, cont_max_lag */

#ifdef TARGET_G3_1400
#define G3_SCAN_SLOT0_A      0x71286ab0u  /* bw0 << 16 | nf0 (stock 0x00040a00) */
#define G3_SCAN_SLOT1_A      0x71286ab8u  /* nf1 << 16 | flag (stock 0x08560001) */
#define G3_SCAN_SLOT1_BW     0x71286abcu  /* bw1 (stock 0x00000005) */
#define G3_SCAN_SLOT0_B      0x71286ac4u  /* bw0 << 16 | nf0 mirror (stock 0x00040a00) */
#define G3_SCAN_SLOT1_B      0x71286ac8u  /* bw1 << 16 | nf1 mirror (stock 0x00050856) */
#define L1C_SCAN_BW          G3_SCAN_SLOT0_A
#define L1C_RF_CUR_NF        0x71248f7cu  /* cur_bw << 16 | cur_nf */
#define L1C_RF_DWELL_MS      0x71248f48u  /* low16 = elapsed ms in 160 ms dwell window */
#define L1C_RF_RX_STATE      0x71248f4cu  /* byte2 (bits 23:16): 0=deaf/muted (-30 dB), 1/2=live 5.8 GHz RX */
#else
#define L1C_SCAN_BW          0x7125331cu
#define L1C_SCAN_SLOT0       0x71253324u
#define L1C_SCAN_SLOT1       0x71253328u
#define L1C_RF_CUR_NF        0x71238dacu
#endif

struct __attribute__((packed)) odji_req {
    uint32_t magic;
    uint32_t cmd;
    uint32_t a0;
    uint32_t a1;
    uint32_t a2;
    uint32_t a3;
};

struct __attribute__((packed)) odji_rsp {
    uint32_t magic;
    uint32_t cmd;
    uint32_t status;
    uint32_t len;
};

/* kal_task_attr_t (40 bytes, verified at 0x00048790 & kal_task_create 0x23390) */
struct kal_task_attr {
    const char *name;
    void       *stack_buf;
    uint32_t    stack_size;
    uint32_t    priority;
    uint32_t    flags;
    void      (*entry)(void *);
    void       *arg;
    uint32_t    rsv[3];
};

static void    *g_task_handle;
static void    *g_tx_task_handle;
static uint32_t g_mmio_buf[512];   /* 2 KiB scratch for safe 32-bit MMIO reads */
static uint8_t  g_rx_buf[2048];
static uint8_t  g_stream_buf[65536]; /* 64 KiB TX packing buffer in former LK SRAM 0x61180000 */
#define FM_FIELD_MAX_BYTES 327680u   /* 320 KiB = 21.33 ms @ 15.36 MSPS = full 288-line PAL / 240-line NTSC field */
static uint8_t  g_fm_field[FM_FIELD_MAX_BYTES];

/* Async ping-pong USB 3.0 TX ring (32 x 8 KiB = 256 KiB aliased inside g_fm_field -> ZERO extra BSS!).
 * 8 KiB slots (0.533 ms @ 15.36 MSPS, exact 4 x 2048 B CherryUSB packets) align cleanly with the
 * 1.000 ms FreeRTOS tick so odji_usb_tx_task NEVER misses a tick waiting for 32 KiB, batches up to
 * 32 KiB contiguous ready slots in one DWC3 DMA call, and slashes tail drain from ~3 ms to ~0.3 ms! */
#define TX_RING_SLOTS 32u
#define TX_RING_MASK  (TX_RING_SLOTS - 1u)
#define TX_SLOT_BYTES 8192u
static uint32_t          g_tx_len[TX_RING_SLOTS];
static volatile uint32_t g_tx_wr = 0u;
static volatile uint32_t g_tx_rd = 0u;
static volatile int      g_tx_err = 0;
static volatile void    *g_tx_dev = NULL;
static volatile uint32_t g_last_stream_overruns = 0u;
/* DWT cycle statistics of the last FM stream (diagnostics, CMD_STREAM_STATS) */
#define DWT_CYCCNT_REG (*(volatile uint32_t *)0xE0001004u)
static volatile uint32_t g_st_tx_cyc = 0u;
static volatile uint32_t g_st_tx_calls = 0u;
/* TX batching (flags bits 8..11 = min ready 8 KiB slots per DWC3 call; 0 = send at once).
 * All zero-initialised: this image has no .data (initialised statics would land in read-only ITCM). */
static volatile uint32_t g_tx_min_batch;  /* 0/1 = send as soon as one slot is ready */
static volatile uint32_t g_tx_max_batch;  /* 0 = 4 slots (32 KiB) */
static volatile int      g_tx_hold;       /* 1 while the producer runs (batching active) */

#ifdef TARGET_G3_1400
/* usb0bulk10 TX request pool upgrade (G3 AP, live-verified layout):
 * The stock bulk write op (ops->write @0xae00) memcpys into pooled 2 KiB requests and queues each
 * one separately. That per-request path (refcount, pool semaphore, heap wrapper, DWC3 TRB, IRQ,
 * completion) costs ~40k M7 cycles per 2 KiB = ~20 cycles/byte and caps USB at ~27 MB/s.
 * Re-pointing the pooled requests to 24 KiB buffers cuts the request count 12x.
 *   pool  = *(dev + 0x98) + 4;  pool_get(pool, tmo_ms) @0x21bd8 -> req (NULL if empty)
 *   req[0] = buf, req[2] = capacity (stock 0x800), req[3] = len;  pool_put(req) @0x21ca8 */
typedef void *(*usb_pool_get_fn)(void *pool, uint32_t tmo_ms);
typedef void  (*usb_pool_put_fn)(void *req);
#define USB_POOL_GET     ((usb_pool_get_fn)0x00021bd9u)
#define USB_POOL_PUT     ((usb_pool_put_fn)0x00021ca9u)
#define USB_REQ_STOCK_SZ 0x800u
#define USB_REQ_BIG_N    5u
#define USB_REQ_BIG_SZ   24576u        /* 3 x 8 KiB TX slots, multiple of the 1024 B SS packet */
static uint8_t  g_usb_req_big[USB_REQ_BIG_N][USB_REQ_BIG_SZ] __attribute__((aligned(32)));
static uint32_t g_usb_req_big_used;    /* big buffers handed out (0..USB_REQ_BIG_N) */
static uint32_t g_usb_req_seen;        /* last pool scan: (items << 8) | upgraded_now */

static void usb_tx_pool_upgrade(void *dev)
{
    if (dev == NULL || g_usb_req_big_used >= USB_REQ_BIG_N) return;
    uint32_t pbase = REG32((uintptr_t)dev + 0x98u);
    if (pbase < 0x20000000u || pbase >= 0x62000000u || (pbase & 3u) != 0u) return;
    void *pool = (void *)(uintptr_t)(pbase + 4u);
    uint32_t *got[8];
    uint32_t n = 0u, up = 0u;
    while (n < 8u) {
        uint32_t *r = (uint32_t *)USB_POOL_GET(pool, 0u);
        if (r == NULL) break;
        got[n++] = r;
    }
    for (uint32_t i = 0u; i < n; i++) {
        uint32_t *r = got[i];
        if (g_usb_req_big_used < USB_REQ_BIG_N && r[2] == USB_REQ_STOCK_SZ) {
            r[0] = (uint32_t)(uintptr_t)g_usb_req_big[g_usb_req_big_used++];
            r[2] = USB_REQ_BIG_SZ;
            up++;
        }
        USB_POOL_PUT(r);
    }
    g_usb_req_seen = (n << 8) | up;
}

/* Bulk write without the copy. The stock write op (0xae00) takes the write lock (dev+0x2c, 0xd0e6 /
 * 0xd10c), gets a pooled request, memcpys the data into req[0], sets req[3] = length and queues it on the
 * IN endpoint *(dev+0x7c) (0x123d8; the controller DMAs from req[0] + req[1], no address translation),
 * putting it back on failure. Doing the same with req[0] pointed at the data itself lets the USB
 * controller read the RX ring directly. The request's own buffer is kept here and put back by
 * usb_zc_restore() once the request is home again, before any copying writer can get it. */
typedef int  (*usb_lock_fn)(void *lk);
typedef void (*usb_unlock_fn)(void *lk);
typedef int  (*usb_ep_queue_fn)(void *ep, void *req, uint32_t flag);
#define USB_WR_LOCK    ((usb_lock_fn)0x0000d0e7u)
#define USB_WR_UNLOCK  ((usb_unlock_fn)0x0000d10du)
#define USB_EP_QUEUE   ((usb_ep_queue_fn)0x000123d9u)
#define USB_ZC_TRACK   8u
static uint32_t *g_zc_req[USB_ZC_TRACK];
static uint32_t  g_zc_buf[USB_ZC_TRACK], g_zc_cap[USB_ZC_TRACK];
static uint32_t  g_zc_n;

static int usb_zc_write(void *dev, const uint8_t *src, uint32_t len, uint32_t max_chunk)
{
    uint8_t *d = (uint8_t *)dev;
    if (*(volatile uint8_t *)(d + 0x8cu) == 0u) return -1;
    void *lk = d + 0x2cu;
    if (USB_WR_LOCK(lk) != 0) return -1;
    uint32_t *r = (uint32_t *)USB_POOL_GET((void *)(uintptr_t)(REG32((uintptr_t)d + 0x98u) + 4u), 10u);
    if (r == NULL) { USB_WR_UNLOCK(lk); return 0; }
    uint32_t i = 0u;
    while (i < g_zc_n && g_zc_req[i] != r) i++;
    if (i == g_zc_n) {
        if (g_zc_n >= USB_ZC_TRACK) { USB_POOL_PUT(r); USB_WR_UNLOCK(lk); return -1; }
        g_zc_req[i] = r; g_zc_buf[i] = r[0]; g_zc_cap[i] = r[2]; g_zc_n++;
    }
    uint32_t n = (len > max_chunk) ? max_chunk : len;
    r[0] = (uint32_t)(uintptr_t)src - r[1];
    r[3] = n;
    int rc = USB_EP_QUEUE((void *)(uintptr_t)REG32((uintptr_t)d + 0x7cu), r, 1u);
    if (rc != 0) { r[0] = g_zc_buf[i]; USB_POOL_PUT(r); }
    USB_WR_UNLOCK(lk);
    return (rc != 0) ? -1 : (int)n;
}

/* Give every tracked request its own buffer back. Requests still out on the bus stay tracked for the
 * next call (usb_send_all calls this before each copying write). */
static void usb_zc_restore(void *dev)
{
    if (g_zc_n == 0u || dev == NULL) return;
    void *pool = (void *)(uintptr_t)(REG32((uintptr_t)dev + 0x98u) + 4u);
    uint32_t *got[USB_ZC_TRACK * 2u];
    uint32_t n = 0u;
    for (uint32_t w = 0u; w < 20u && n < USB_ZC_TRACK * 2u; ) {
        uint32_t *r = (uint32_t *)USB_POOL_GET(pool, 2u);
        if (r == NULL) { w++; continue; }
        got[n++] = r;
        for (uint32_t i = 0u; i < g_zc_n; i++) {
            if (g_zc_req[i] == r) {
                r[0] = g_zc_buf[i]; r[2] = g_zc_cap[i];
                g_zc_n--; g_zc_req[i] = g_zc_req[g_zc_n]; g_zc_buf[i] = g_zc_buf[g_zc_n]; g_zc_cap[i] = g_zc_cap[g_zc_n];
                break;
            }
        }
        if (g_zc_n == 0u) break;
    }
    for (uint32_t i = 0u; i < n; i++) USB_POOL_PUT(got[i]);
}
#endif
static uint32_t g_stream_stats[32];
static uint32_t g_warm_cont;   /* streams that continued sample-exact from the previous one */
static uint32_t g_warm_snap;   /* streams that had to snap to the live DMA edge (samples lost) */
static uint32_t g_warm_cyc;    /* DWT CYCCNT when the previous warm stream ended */
static uint32_t g_warm_tick;   /* XTASK tick (ms) when the previous warm stream ended */
static uint32_t g_snap_by_lag;   /* DIAG: snaps because the ring backlog was too large */
static uint32_t g_snap_by_time;  /* DIAG: snaps because the elapsed-time bound tripped */
static uint32_t g_snap_last_lag; /* DIAG: ring backlog (bytes) at the last snap */
static uint32_t g_snap_last_us;  /* DIAG: DWT-elapsed us at the last snap */
static uint32_t g_snap_last_ms;  /* DIAG: tick-elapsed ms at the last snap */
static uint32_t g_cont_max_lag;  /* DIAG: largest backlog (bytes) that still continued seamlessly */
/* DIAG (cumulative): inside a stream, the FM loop did not poll the DMA pointer for > 3 ms (loop stall),
 * the DMA pointer stood still for > 3 ms while being polled (DMA pause), or a poll gap exceeded one ring
 * lap, which hides the overrun from the modulo arithmetic (silent sample loss). */
static uint32_t g_n_loopstall;
static uint32_t g_n_dmastill;
static uint32_t g_n_lap;
static uint32_t g_n_ctlfix;     /* DIAG (cumulative): DUMP_CTL found changed by someone else inside a stream */
static uint32_t g_ctl_seen;     /* DIAG: last foreign DUMP_CTL value */
/* Antenna switch diversity (flag 32768): state survives stream boundaries */
static uint32_t g_n_antsw;      /* chain switches (cumulative) */
static uint32_t g_div_t_c;      /* DWT CYCCNT of the last switch */
static uint32_t g_div_hold_c;   /* rest time after the last switch before the next one */
static uint32_t g_div_ready;    /* rest time elapsed (latched: CYCCNT wraps every 6.9 s) */
static uint32_t g_div_exam;     /* 1 = just switched, new chain not judged yet */
static uint32_t g_div_prev;     /* chain index we came from */
static uint32_t g_div_env[4];   /* last known envelope per chain RX0, RX1, ANT2, ANT3 (0 = unknown) */
static uint32_t g_div_slow;     /* slow envelope average of the active chain, Q6 (0 = reseed) */
static uint32_t g_div_scan_ms;  /* XTASK tick of the last periodic look at another chain */
static uint32_t g_div_scan_int; /* periodic look interval in ms (backs off while the others are weak) */
static uint32_t g_div_scan_idx; /* round robin position */
/* Gap filler: measured ring bytes per 2^20 DWT cycles (EMA over streams, 0 = not yet measured) */
static uint32_t g_rate_q20;
static uint32_t g_n_fill;       /* DIAG (cumulative): gaps filled */
static uint32_t g_fill_last;    /* DIAG: output bytes of the last fill */
static uint32_t g_t_drained;     /* DIAG: DWT when the previous stream's TX ring was drained */
static uint32_t g_t_cmd_rx;      /* DIAG: DWT when the last USB command arrived */
static uint32_t g_gap_last[2];   /* DIAG: last boundary gap split (us): [0] end->drained, [1] drained->next cmd */
static uint32_t g_gap_max[2];    /* DIAG: max of the above since the last CMD_STREAM_STATS */
static uint32_t g_gain_idx_applied; /* RFIC gain idx + 1 last applied (0 = unknown / custom) */
static uint32_t g_gain_set_us;      /* DIAG: duration of the last in-stream gain change (us) */
static uint32_t g_warm_ctl;
static uint32_t g_warm_rd_off;
static uint32_t g_warm_prev_s;
static int32_t  g_warm_prev_sum;
static int32_t  g_warm_dc_i;
static int32_t  g_warm_dc_q;
static uint32_t g_warm_mean_abs;
static uint32_t g_warm_ring_base;

static uint32_t get_live_dump_base(void);

static void stop_warm_dma_if_active(void)
{
    if (g_warm_ctl != 0u) {
        uint32_t base = get_live_dump_base();
        REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
        REG32(base + 0x38u) = 1u;
        __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
        g_warm_ctl = 0u;
    }
}

static int usb_send_all(void *dev, const uint8_t *src, uint32_t len);

static void odji_usb_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t rd = g_tx_rd;
        uint32_t wr = g_tx_wr;
        if (rd == wr || ((wr - rd) < g_tx_min_batch && g_tx_hold)) {
            VTASK_DELAY(1);
            continue;
        }
        __asm__ volatile("dmb sy\n\t" ::: "memory");
        uint32_t slot = rd & TX_RING_MASK;
        void *dev = (void *)g_tx_dev;
        /* Coalesce up to 4 contiguous full 8 KiB slots (<= 32 KiB) into one DWC3 burst
         * without crossing the ring wrap boundary or merging a short final slot. */
        uint32_t batch_slots = 1u;
        uint32_t len = g_tx_len[slot];
        if (len == TX_SLOT_BYTES) {
            uint32_t avail = wr - rd;
            uint32_t max_b = TX_RING_SLOTS - slot;
            if (avail < max_b) max_b = avail;
            uint32_t cap = g_tx_max_batch ? g_tx_max_batch : 4u;
#ifdef TARGET_G3_1400
            if (g_usb_req_big_used != 0u && cap > 3u) cap = 3u; /* one 24 KiB request per DEV_WRITE */
#endif
            if (max_b > cap) max_b = cap;
            while (batch_slots < max_b && g_tx_len[slot + batch_slots] == TX_SLOT_BYTES) {
                len += TX_SLOT_BYTES;
                batch_slots++;
            }
        }
        if (dev && len > 0u && !g_tx_err) {
            uint32_t c0 = DWT_CYCCNT_REG;
            if (usb_send_all(dev, g_fm_field + (slot * TX_SLOT_BYTES), len) < 0) {
                g_tx_err = 1;
            }
            g_st_tx_cyc += DWT_CYCCNT_REG - c0;
            g_st_tx_calls++;
        }
        __asm__ volatile("dmb sy\n\t" ::: "memory");
        g_tx_rd = rd + batch_slots;
    }
}

/* Map 0x73000000..0x733fffff (4 MiB SHARERAM/HARQRAM) RW Normal Non-Cacheable via MPU R12
 * (Normal memory enables AXI INCR8 bursts via LDMIA even with Cortex-M7 D-cache off). */
static void map_shareram_mpu_r12(void)
{
    REG32(MPU_RNR)  = 12u;
    REG32(MPU_RBAR) = 0x73000000u | 0x10u | 12u;
    /* XN=1, AP=3 full RW, TEX=1 C=0 B=0 S=0 (Normal Non-Cacheable), SIZE=21 (4 MiB), EN=1 */
    REG32(MPU_RASR) = 0x1308002bu;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
}

/* Receive-only address write guard (adv25 F6): forbid TXDFE and CP/TX reset/release regs */
static int is_write_forbidden(uint32_t addr)
{
    if (addr >= 0x52080000u && addr < 0x520a0000u) return 1; /* TXDFETOP/TXDFE/TXSRP/TXBRP */
    if (addr >= 0x50013150u && addr < 0x50013160u) return 1; /* CP/TX core release regs */
    return 0;
}

static uint32_t get_live_dump_base(void)
{
    uint32_t base = REG32(L1C_DUMP_BASE_PTR);
    if (base < 0x50000000u || base > 0x53000000u || (base & 0xfffu) != 0u) {
        base = IQ_DUMP_FALLBACK;
    }
    return base;
}

/* Receive-only 5 GHz NF band validator (5.13-5.249 GHz & expanded Band 4: 5.4705-5.9695 GHz) */
static int is_valid_n3_5g_nf(uint32_t nf)
{
    if (nf >= 0x0810u && nf <= 0x0887u) return 1; /* 5130.0 .. 5249.0 MHz */
    if (nf >= 0x08ecu && nf <= 0x0adfu) return 1; /* 5470.5 .. 5969.5 MHz (all 48 analog FPV ch) */
    return 0;
}

#ifdef TARGET_G3_1400
/* G3 (01.00.1400) Hardware RFIC RX Gain Control (strictly RX-only, Bank 0 regs 0x21/0x25/0x29/0x2d).
 * Dual RFIC chips: CH0 @ 0x52008800 (RX0/RX1), CH1 @ 0x52009000 (ANT2/ANT3).
 * Also updates the 54 pre-compiled L1C DTCM SPI sequencer templates (0x7125d000..0x7126c800)
 * so L1C's ~160 ms hardware SPI refresh maintains our exact gain with zero revert glitches. */
#define G3_RFIC_TPL_MAX 64u
#define G3_RFIC_LUT_LEN 17u
static uint32_t g_rfic_full_addr[G3_RFIC_TPL_MAX];
static uint32_t g_rfic_full_orig25[G3_RFIC_TPL_MAX];
static uint32_t g_rfic_full_orig2d[G3_RFIC_TPL_MAX];
static uint32_t g_rfic_full_cnt = 0u;
static uint32_t g_rfic_short_addr[G3_RFIC_TPL_MAX];
static uint32_t g_rfic_short_cnt = 0u;
static int      g_rfic_tpl_scanned = 0;
static uint32_t g_rfic_lut_addr = 0u;              /* L1C SHARERAM 5.8GHz RX gain LUT (0x73002e34) */
static uint32_t g_rfic_lut_orig[G3_RFIC_LUT_LEN];  /* Factory stock 0x16..0x06 saved for restore */
static int      g_rfic_lut_saved = 0;
static uint32_t g_rfic_cur_r21 = 0u; /* zero-init -> RW .bss (HOOK_RAM), never RO ITCM! */
static uint32_t g_rfic_cur_r25 = 0u;
static int      g_rfic_gain_custom = 0;

/* Hardware-calibrated 14-step monotonic 5.8 GHz RX gain table (~44 dB span: -39 dB .. +4.9 dB).
 * CRITICAL: r21 MUST stay 0x7c (bit 6 keeps 5.8 GHz I/Q quadrature mixer linear; clearing it
 * to 0x3c/0x2c/0x0c corrupts quadrature). r25 skips the non-monotonic 0x0a..0x0d band.
 * Index 12 = (0x7c, 0x16) is stock DJI 5.8 GHz search gain (0 dB ref). */
static const uint8_t g_g3_gain_r21[14] = {
    0x7cu, 0x7cu, 0x7cu, 0x7cu, 0x7cu, 0x7cu, 0x7cu,
    0x7cu, 0x7cu, 0x7cu, 0x7cu, 0x7cu, 0x7cu, 0x7cu
};
static const uint8_t g_g3_gain_r25[14] = {
    0x00u, 0x02u, 0x04u, 0x06u, 0x08u, 0x0eu, 0x0fu,
    0x10u, 0x11u, 0x12u, 0x13u, 0x14u, 0x16u, 0x17u
};

static void g3_rfic_spi_write(uint32_t ch, uint32_t reg, uint32_t val)
{
    uint32_t base = (ch == 0u) ? 0x52008800u : 0x52009000u;
    uint32_t trg  = (ch == 0u) ? 0x00a42001u : 0x00a42021u;
    REG32(base + 0x10u) = 0x00000780u;
    REG32(base + 0x14u) = ((reg & 0x7fffu) << 8) | (val & 0xffu);
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    REG32(base + 0x1cu) = trg;
    for (uint32_t t = 0u; t < 4000u; t++) {
        if (REG32(base + 0x44u) & 2u) break;
    }
    REG32(base + 0x50u) = 2u;
}

static uint32_t g3_rfic_spi_read(uint32_t ch, uint32_t reg)
{
    uint32_t base = (ch == 0u) ? 0x52008800u : 0x52009000u;
    uint32_t trg  = (ch == 0u) ? 0x00a42001u : 0x00a42021u;
    REG32(base + 0x10u) = 0x00c00781u;
    REG32(base + 0x14u) = 0x8000u | ((reg & 0x7fu) << 8);
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    REG32(base + 0x1cu) = trg;
    for (uint32_t t = 0u; t < 4000u; t++) {
        if (REG32(base + 0x44u) & 4u) break;
    }
    uint32_t v = REG32(base + 0x18u) & 0xffffu;
    REG32(base + 0x50u) = 4u;
    REG32(base + 0x10u) = 0x00000780u;
    return v;
}

static void g3_rfic_scan_templates_once(void)
{
    if (g_rfic_tpl_scanned) return;
    g_rfic_tpl_scanned = 1;
    g_rfic_full_cnt = 0u;
    g_rfic_short_cnt = 0u;
    /* Scan L1C DTCM pre-compiled RFIC SPI sequencer command region (0x7125d000..0x7126c800) */
    for (uint32_t a = 0x7125d000u; a <= 0x7126c7c0u; a += 4u) {
        uint32_t w6 = REG32(a);
        if (w6 != 0x217cu) continue;
        if (a >= 0x7125d018u &&
            REG32(a - 16u) == 0x0780u &&
            REG32(a - 12u) == 0x7c00u &&
            REG32(a - 8u)  == 0x2001u &&
            REG32(a - 4u)  == 0x217du &&
            REG32(a + 4u)  == 0x2801u &&
            REG32(a + 8u)  == 0x297du &&
            REG32(a + 12u) == 0x297cu &&
            REG32(a + 16u) == 0x0780u) {
            if (g_rfic_full_cnt < G3_RFIC_TPL_MAX) {
                uint32_t idx = g_rfic_full_cnt++;
                g_rfic_full_addr[idx]   = a - 24u;
                g_rfic_full_orig25[idx] = REG32(a - 24u);
                g_rfic_full_orig2d[idx] = REG32(a - 20u);
            }
        } else if (REG32(a + 4u)  == 0x2801u &&
                   REG32(a + 8u)  == 0x297du &&
                   REG32(a + 12u) == 0x297cu &&
                   REG32(a + 16u) == 0x0780u) {
            if (g_rfic_short_cnt < G3_RFIC_TPL_MAX) {
                g_rfic_short_addr[g_rfic_short_cnt++] = a;
            }
        }
    }
}

static void g3_rfic_apply_live_spi(uint32_t r21, uint32_t r25, uint32_t rfic_mask)
{
    uint32_t r21_lo = r21 & 0xfeu;
    uint32_t r21_hi = r21_lo | 1u;
    uint32_t mask = (rfic_mask == 0u) ? 3u : (rfic_mask & 3u);
    for (uint32_t ch = 0u; ch < 2u; ch++) {
        if ((mask & (1u << ch)) == 0u) continue;
        g3_rfic_spi_write(ch, 0x7cu, 0x00u);
        g3_rfic_spi_write(ch, 0x25u, r25 & 0x7fu);
        g3_rfic_spi_write(ch, 0x2du, r25 & 0x7fu);
        g3_rfic_spi_write(ch, 0x21u, r21_hi);
        g3_rfic_spi_write(ch, 0x21u, r21_lo);
        g3_rfic_spi_write(ch, 0x29u, r21_hi);
        g3_rfic_spi_write(ch, 0x29u, r21_lo);
    }
}

static void g3_rfic_save_lut_once(void)
{
    if (g_rfic_lut_saved) return;
    /* L1C DTCM pointer at 0x7126c0e0 points to DJI's 17-word 5.8 GHz RX gain LUT in SHARERAM
     * (0x73002e34: 0x16, 0x15, 0x14, ..., 0x06). Patching this LUT makes L1C's own periodic
     * SPI sequencer drive our exact r25 gain across CH0 (RX0/RX1) & CH1 (ANT2/ANT3) with ZERO reverts! */
    uint32_t lut = REG32(0x7126c0e0u);
    if (lut < 0x73000000u || lut > 0x73017f00u || (lut & 3u) != 0u) {
        lut = 0x73002e34u;
    }
    if (REG32(lut + 0u) == 0x16u && REG32(lut + 4u) == 0x15u && REG32(lut + 8u) == 0x14u) {
        g_rfic_lut_addr = lut;
        for (uint32_t i = 0u; i < G3_RFIC_LUT_LEN; i++) {
            g_rfic_lut_orig[i] = REG32(lut + i * 4u);
        }
        g_rfic_lut_saved = 1;
    }
}

static uint32_t g3_set_rx_gain(uint32_t arg, uint32_t rfic_mask, uint32_t out_res[4])
{
    g3_rfic_save_lut_once();
    g3_rfic_scan_templates_once();
    int restore = (arg == 0xffu) ? 1 : 0;
    uint32_t r21, r25;
    if (restore) {
        r21 = 0x7cu;
        r25 = 0x16u;
        g_rfic_gain_custom = 0;
    } else if (arg & 0x80000000u) {
        r21 = (arg >> 8) & 0xfeu;
        r25 = arg & 0x7fu;
        g_rfic_gain_custom = 1;
    } else {
        uint32_t idx = (arg > 13u) ? 12u : arg;
        r21 = g_g3_gain_r21[idx];
        r25 = g_g3_gain_r25[idx];
        g_rfic_gain_custom = (idx != 12u) ? 1 : 0;
    }
    g_rfic_cur_r21 = r21;
    g_rfic_cur_r25 = r25;

    /* 1. Update DJI's SHARERAM 5.8 GHz RX gain LUT so L1C never reverts r25/r2d! */
    if (g_rfic_lut_saved && g_rfic_lut_addr != 0u) {
        for (uint32_t i = 0u; i < G3_RFIC_LUT_LEN; i++) {
            REG32(g_rfic_lut_addr + i * 4u) = restore ? g_rfic_lut_orig[i] : r25;
        }
    }
    /* Also update L1C DTCM live current-gain shadow words if valid */
    if (!restore) {
        uint32_t cur0 = REG32(0x7126c17cu);
        uint32_t cur1 = REG32(0x7126c180u);
        if (cur0 <= 0x1fu && cur1 <= 0x1fu) {
            REG32(0x7126c17cu) = r25;
            REG32(0x7126c180u) = r25;
        }
    } else {
        REG32(0x7126c17cu) = 0x15u;
        REG32(0x7126c180u) = 0x16u;
    }

    uint32_t r21_lo = r21 & 0xfeu;
    uint32_t r21_hi = r21_lo | 1u;
    for (uint32_t i = 0u; i < g_rfic_full_cnt; i++) {
        uint32_t a = g_rfic_full_addr[i];
        if (restore) {
            REG32(a + 0u)  = g_rfic_full_orig25[i];
            REG32(a + 4u)  = g_rfic_full_orig2d[i];
        } else {
            /* Only overwrite the standard RX gain blocks (0x2515/0x2516), leave calibration 0x2548 intact */
            if ((g_rfic_full_orig25[i] & 0xfff0u) == 0x2510u) {
                REG32(a + 0u) = 0x2500u | r25;
                REG32(a + 4u) = 0x2d00u | r25;
            }
        }
        REG32(a + 20u) = 0x2100u | r21_hi;
        REG32(a + 24u) = 0x2100u | r21_lo;
        REG32(a + 32u) = 0x2900u | r21_hi;
        REG32(a + 36u) = 0x2900u | r21_lo;
    }
    for (uint32_t i = 0u; i < g_rfic_short_cnt; i++) {
        uint32_t a = g_rfic_short_addr[i];
        REG32(a + 0u)  = 0x2100u | r21_lo;
        REG32(a + 8u)  = 0x2900u | r21_hi;
        REG32(a + 12u) = 0x2900u | r21_lo;
    }
    __asm__ volatile("dsb sy\n\t" ::: "memory");

    g3_rfic_apply_live_spi(r21_lo, r25, rfic_mask);
    uint32_t rb0 = g3_rfic_spi_read(0u, 0x25u) & 0xffu;
    uint32_t rb1 = g3_rfic_spi_read(1u, 0x25u) & 0xffu;
    if (out_res) {
        out_res[0] = r21_lo;
        out_res[1] = r25;
        out_res[2] = g_rfic_full_cnt + g_rfic_short_cnt + (g_rfic_lut_saved ? 0x1000u : 0u);
        out_res[3] = (rb0 << 8) | rb1;
    }
    return 0u;
}

static void g3_set_rx_gain_restore(void)
{
    if (g_rfic_tpl_scanned || g_rfic_lut_saved) {
        (void)g3_set_rx_gain(0xffu, 0u, NULL);
    }
}
#else
static void __attribute__((unused)) g3_set_rx_gain_restore(void) {}
#endif

static uint32_t tune_5g_sync(uint32_t nf, uint32_t *out_ms);

/* G3 (01.00.1400) L1C2 continuous-RX SHARERAM patch (0x73018000, MPU R12 RW).
 * Forces rx_state=2 (live 5.8 GHz RX, eliminates the 320 ms / 480 ms idle mute).
 * hold_slot=1 holds the locked channel slot indefinitely (eliminates even the 5 ms
 * 480 ms re-sync glitch); hold_slot=0 briefly unlocks slot switching during CMD_TUNE_5G.
 * enable=0 restores all 6 stock L1C2 instructions cleanly for digital O4 mode. */
static void __attribute__((unused)) g3_set_continuous_rx(int enable, int hold_slot)
{
#ifdef TARGET_G3_1400
    if (enable) {
        REG32(0x7302a710u) = 0x0a02f04fu; /* mov.w sl, #2 (main unlinked path) */
        REG32(0x7302a798u) = 0xf04f1012u; /* mov.w sl, #2 part1 (mode==12 path) */
        REG32(0x7302a79cu) = 0x98260a02u; /* mov.w sl, #2 part2 */
        REG32(0x7302a860u) = 0x0a02f04fu; /* mov.w sl, #2 (udiv path) */
        REG32(0x7302a890u) = 0xd10fa00eu; /* strb.w sl(=2), [r4, #14] */
        REG32(0x7302a87cu) = hold_slot ? 0x9819e00fu : 0x9819d00fu; /* b.n vs beq.n */
    } else {
        REG32(0x7302a710u) = 0x1a12ea4fu;
        REG32(0x7302a798u) = 0xea4f1012u;
        REG32(0x7302a79cu) = 0x98261a10u;
        REG32(0x7302a860u) = 0xfaf1fbb2u;
        REG32(0x7302a890u) = 0xd10fb00eu;
        REG32(0x7302a87cu) = 0x9819d00fu;
    }
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
#else
    (void)enable;
    (void)hold_slot;
#endif
}

static int __attribute__((unused)) g3_continuous_rx_locked(void)
{
#ifdef TARGET_G3_1400
    return (REG32(0x7302a710u) == 0x0a02f04fu &&
            REG32(0x7302a87cu) == 0x9819e00fu);
#else
    return 0;
#endif
}

/* On G3 (01.00.1400), wait for live 5.8 GHz RX (rx_state == 2).
 * When g3_continuous_rx_locked() is active, rx_state stays 2 indefinitely regardless
 * of dwell_ms (instant 0 ms return). Otherwise require dwell <= 140 ms. */
static void wait_g3_rx_active(uint32_t max_ms)
{
#ifdef TARGET_G3_1400
    int locked = g3_continuous_rx_locked();
    for (uint32_t ms = 0u; ms < max_ms; ms += 2u) {
        uint32_t rxst  = (REG32(L1C_RF_RX_STATE) >> 16) & 0xffu;
        uint32_t dwell = REG32(L1C_RF_DWELL_MS) & 0xffffu;
        if (rxst == 2u && (locked || dwell <= 140u)) break;
        VTASK_DELAY(2);
    }
#else
    (void)max_ms;
#endif
}

static uint32_t set_bw_code(uint32_t bw)
{
    stop_warm_dma_if_active();
#ifdef TARGET_G3_1400
    /* G3 (01.00.1400) L1C only supports bw=4 (10 MHz / 15.36 MSPS) and bw=5 (20 MHz / 30.72 MSPS).
     * bw=3 halts L1C completely. Also L1C only applies a new bw on an actual NF transition. */
    if (bw != 4u && bw != 5u) return REG32(L1C_RF_CUR_NF);
    uint32_t w_ab0 = (REG32(G3_SCAN_SLOT0_A) & 0x0000ffffu) | (bw << 16);
    uint32_t w_ac4 = (REG32(G3_SCAN_SLOT0_B) & 0x0000ffffu) | (bw << 16);
    uint32_t w_ac8 = (REG32(G3_SCAN_SLOT1_B) & 0x0000ffffu) | (bw << 16);
    REG32(G3_SCAN_SLOT0_A)  = w_ab0;
    REG32(G3_SCAN_SLOT1_BW) = bw;
    REG32(G3_SCAN_SLOT0_B)  = w_ac4;
    REG32(G3_SCAN_SLOT1_B)  = w_ac8;
    __asm__ volatile("dsb sy\n\t" ::: "memory");

    uint32_t cur_word = REG32(L1C_RF_CUR_NF);
    uint32_t cur_bw   = (cur_word >> 16) & 0xffffu;
    uint32_t cur_nf   = cur_word & 0xffffu;
    if (cur_bw != bw && is_valid_n3_5g_nf(cur_nf)) {
        uint32_t tmp_nf = is_valid_n3_5g_nf(cur_nf + 1u) ? (cur_nf + 1u) : (cur_nf - 1u);
        (void)tune_5g_sync(tmp_nf, NULL);
        (void)tune_5g_sync(cur_nf, NULL);
    }
    return REG32(L1C_RF_CUR_NF);
#else
    uint32_t cur = REG32(L1C_SCAN_BW);
    REG32(L1C_SCAN_BW) = (cur & 0x0000ffffu) | (bw << 16);
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    return REG32(L1C_SCAN_BW);
#endif
}

#ifdef TARGET_G3_1400
/* The radio's search keeps running in analog mode and stops the receiver for 6 ms some 20 times a second.
 * One branch of it is sent to its "keep listening" exit while we stream (held); back before any retune.
 * The radio's fast DC estimate takes the mean of the FM signal for an offset: per receiver the word goes from
 * fast + slow to slow tracking only; back for digital. Each word is written only if it holds the value we know. */
#define LIVE_SEARCH_BR     0x7302a690u
#define LIVE_SEARCH_STOCK  0xe027e146u
#define LIVE_SEARCH_HOLD   0xe11ae11bu
#define LIVE_DC(i)         (0x7120ebd4u + 0x1cu * (i))
#define LIVE_DC_FAST       0x01000100u
#define LIVE_DC_SLOW       0x00000100u
static uint32_t g_live_req;    /* stream requests since the last retune */
static uint32_t g_live_dc;     /* DC words we changed, one bit each */

static void live_search_release(void)
{
    if (REG32(LIVE_SEARCH_BR) == LIVE_SEARCH_HOLD) REG32(LIVE_SEARCH_BR) = LIVE_SEARCH_STOCK;
    __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
    g_live_req = 0u;
}

/* returns status for the diag word: bit 0 search held, bit 1 search word unknown, bits 8..15 DC words slow */
static uint32_t live_settle(void)
{
    for (uint32_t i = 0u; i < 8u; i++) {
        if (REG32(LIVE_DC(i)) == LIVE_DC_FAST) { REG32(LIVE_DC(i)) = LIVE_DC_SLOW; g_live_dc |= 1u << i; }
    }
    const uint32_t br = REG32(LIVE_SEARCH_BR);
    /* the radio takes settings with the next window but one: hold only from the third request on, on channel */
    if (br == LIVE_SEARCH_STOCK && ++g_live_req > 2u &&
        ((REG32(L1C_RF_CUR_NF) ^ REG32(G3_SCAN_SLOT0_A)) & 0x00ffffffu) == 0u)
        REG32(LIVE_SEARCH_BR) = LIVE_SEARCH_HOLD;
    __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
    return (REG32(LIVE_SEARCH_BR) == LIVE_SEARCH_HOLD ? 1u : 0u) |
           ((br != LIVE_SEARCH_STOCK && br != LIVE_SEARCH_HOLD) ? 2u : 0u) | (g_live_dc << 8);
}

static void live_restore(void)
{
    live_search_release();
    for (uint32_t i = 0u; i < 8u; i++)
        if ((g_live_dc >> i & 1u) && REG32(LIVE_DC(i)) == LIVE_DC_SLOW) REG32(LIVE_DC(i)) = LIVE_DC_FAST;
    g_live_dc = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

static void restore_digital_stock(void)
{
    stop_warm_dma_if_active();
#ifdef TARGET_G3_1400
    g3_set_rx_gain_restore();
    live_restore();
    g3_set_continuous_rx(0, 0);
    REG32(G3_SCAN_SLOT0_A)  = 0x00040a00u;
    REG32(G3_SCAN_SLOT1_A)  = 0x08560001u;
    REG32(G3_SCAN_SLOT1_BW) = 0x00000005u;
    REG32(G3_SCAN_SLOT0_B)  = 0x00040a00u;
    REG32(G3_SCAN_SLOT1_B)  = 0x00050856u;
#else
    set_bw_code(5u);
    REG32(L1C_SCAN_SLOT0) = 0x0a000200u;
    REG32(L1C_SCAN_SLOT1) = 0x00010856u;
#endif
    __asm__ volatile("dsb sy\n\t" ::: "memory");
}

static uint32_t tune_5g_sync(uint32_t nf, uint32_t *out_ms)
{
    stop_warm_dma_if_active();
#ifdef TARGET_G3_1400
    uint32_t cur_word = REG32(L1C_RF_CUR_NF);
    uint32_t cur_nf   = cur_word & 0xffffu;
    uint32_t cur_bw   = (cur_word >> 16) & 0xffffu;
    uint32_t want_bw  = (REG32(G3_SCAN_SLOT0_A) >> 16) & 0xffffu;
    uint32_t rxst     = (REG32(L1C_RF_RX_STATE) >> 16) & 0xffu;
    if (cur_nf == nf && cur_bw == want_bw && rxst == 2u) {
        g3_set_continuous_rx(1, 1);
        if (out_ms) *out_ms = 0u;
        return cur_nf;
    }
    live_search_release();
    /* Keep rx_state==2 continuous while briefly allowing L1C to switch to the new slot */
    g3_set_continuous_rx(1, 0);
    uint32_t bw0 = REG32(G3_SCAN_SLOT0_A) & 0xffff0000u;
    uint32_t bw1 = REG32(G3_SCAN_SLOT1_B) & 0xffff0000u;
    uint32_t flg = REG32(G3_SCAN_SLOT1_A) & 0x0000ffffu;
    REG32(G3_SCAN_SLOT0_A) = bw0 | nf;
    REG32(G3_SCAN_SLOT1_A) = flg | (nf << 16);
    REG32(G3_SCAN_SLOT0_B) = bw0 | nf;
    REG32(G3_SCAN_SLOT1_B) = bw1 | nf;
#else
    uint32_t w0 = (REG32(L1C_SCAN_SLOT0) & 0x0000ffffu) | (nf << 16);
    uint32_t w1 = (REG32(L1C_SCAN_SLOT1) & 0xffff0000u) | nf;
    REG32(L1C_SCAN_SLOT0) = w0;
    REG32(L1C_SCAN_SLOT1) = w1;
#endif
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    uint32_t cur = 0u;
    uint32_t ms = 0u;
    for (; ms < 800u; ms++) {
#ifdef TARGET_G3_1400
        cur = REG32(L1C_RF_CUR_NF) & 0xffffu;
#else
        cur = (REG32(L1C_RF_CUR_NF) >> 16) & 0xffffu;
#endif
        if (cur == nf) break;
        VTASK_DELAY(1);
    }
    if (cur == nf && ms > 0u) {
        VTASK_DELAY(35); /* RFIC PLL/AGC stays muted ~15-30 ms after CUR_NF updates */
    }
#ifdef TARGET_G3_1400
    if (cur == nf) {
        g3_set_continuous_rx(1, 1); /* Hold locked slot indefinitely (zero 480 ms re-sync glitch) */
        if (g_rfic_gain_custom) {
            g3_rfic_apply_live_spi(g_rfic_cur_r21, g_rfic_cur_r25, 0u);
        }
    }
#endif
    if (out_ms) *out_ms = ms;
    return cur;
}

/* Fast 32-bit integer sqrt (no libgcc 64-bit helpers needed in -nostdlib Cortex-M7) */
static uint32_t isqrt32(uint32_t x)
{
    uint32_t r = 0u;
    uint32_t bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

/* Cortex-M7 D-cache maintenance (ARMv7E-M SCB), for invalidating DMA-filled SHARERAM. */
#define SCB_CCR_ADDR   0xE000ED14u   /* bit16 = DC (D-cache enable) */
#define SCB_DCIMVAC    0xE000EF5Cu   /* D-cache invalidate by MVA to PoC */
#define DCACHE_LINE_SZ 32u

static uint32_t popcount4(uint32_t m)
{
    uint32_t c = 0u;
    for (uint32_t i = 0u; i < 4u; i++) if (m & (1u << i)) c++;
    return c;
}

/* Invalidate D-cache lines over a DMA-filled buffer before CPU/USB reads it.
 * No-op (just a barrier) when the D-cache is disabled. */
static void dcache_invalidate_range(uint32_t addr, uint32_t len)
{
    if (len == 0u) return;
    if ((REG32(SCB_CCR_ADDR) & (1u << 16)) == 0u) {
        __asm__ volatile("dsb sy\n\t" ::: "memory");
        return;
    }
    uint32_t start = addr & ~(DCACHE_LINE_SZ - 1u);
    uint32_t end   = (addr + len + DCACHE_LINE_SZ - 1u) & ~(DCACHE_LINE_SZ - 1u);
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    for (uint32_t p = start; p < end; p += DCACHE_LINE_SZ) REG32(SCB_DCIMVAC) = p;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
}

static void dcache_invalidate_ring(uint32_t ring_base, uint32_t ring_len,
                                   uint32_t off, uint32_t len)
{
    if (len >= ring_len) {
        dcache_invalidate_range(ring_base, ring_len);
        return;
    }
    uint32_t contig = ring_len - off;
    if (len <= contig) {
        dcache_invalidate_range(ring_base + off, len);
    } else {
        dcache_invalidate_range(ring_base + off, contig);
        dcache_invalidate_range(ring_base, len - contig);
    }
}

static inline int32_t ssat8(int32_t v)
{
    int32_t r;
    __asm__("ssat %0, #8, %1" : "=r"(r) : "r"(v));
    return r;
}

#include "atan2_6x6_itcm.h"

/* Zero-spill hand-scheduled ARMv7E-M Cortex-M7 Thumb-2 FM discriminator inner loop.
 * Keeps src(r0), dst(r1), end(r2), lut(r11), dc(r12), ps(r14) in registers across the
 * full AXI INCR8 LDMIA {r3..r10} burst with BFI LUT indexing -> ZERO stack spills! */
static __attribute__((naked, noinline)) uint32_t m7_fm_loop4_asm(
    const uint32_t *src, uint32_t *dst32, uint32_t n_groups4,
    uint32_t ps, uint32_t dc_pack, const int8_t *lut)
{
    (void)src; (void)dst32; (void)n_groups4; (void)ps; (void)dc_pack; (void)lut;
    __asm__ volatile(
        "push    {r4-r11, lr}\n\t"
        "cmp     r2, #0\n\t"
        "beq     2f\n\t"
        "ldr     r12, [sp, #36]\n\t"
        "ldr     r11, [sp, #40]\n\t"
        "mov     r14, r3\n\t"
        "add     r2, r1, r2, lsl #2\n\t"
        "1:\n\t"
        "ldmia   r0!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t"
        "shsub16 r3, r3, r12\n\t"
        "shsub16 r5, r5, r12\n\t"
        "shsub16 r7, r7, r12\n\t"
        "shsub16 r9, r9, r12\n\t"
        /* Sample 0: (ps=r14, s0=r3) -> r4 */
        "smuad   r6, r3, r14\n\t"
        "smusdx  r8, r14, r3\n\t"
        "eor     r10, r6, r6, asr #31\n\t"
        "eor     r14, r8, r8, asr #31\n\t"
        "orr     r10, r10, r14\n\t"
        "orr     r10, r10, #16\n\t"
        "clz     r10, r10\n\t"
        "rsb     r10, r10, #27\n\t"
        "asr     r6, r6, r10\n\t"
        "asr     r8, r8, r10\n\t"
        "and     r6, r6, #63\n\t"
        "bfi     r6, r8, #6, #6\n\t"
        "ldrb    r4, [r11, r6]\n\t"
        /* Sample 1: (s0=r3, s1=r5) -> r4 |= b1 << 8 */
        "smuad   r6, r5, r3\n\t"
        "smusdx  r8, r3, r5\n\t"
        "eor     r10, r6, r6, asr #31\n\t"
        "eor     r14, r8, r8, asr #31\n\t"
        "orr     r10, r10, r14\n\t"
        "orr     r10, r10, #16\n\t"
        "clz     r10, r10\n\t"
        "rsb     r10, r10, #27\n\t"
        "asr     r6, r6, r10\n\t"
        "asr     r8, r8, r10\n\t"
        "and     r6, r6, #63\n\t"
        "bfi     r6, r8, #6, #6\n\t"
        "ldrb    r3, [r11, r6]\n\t"
        "orr     r4, r4, r3, lsl #8\n\t"
        /* Sample 2: (s1=r5, s2=r7) -> r4 |= b2 << 16 */
        "smuad   r6, r7, r5\n\t"
        "smusdx  r8, r5, r7\n\t"
        "eor     r10, r6, r6, asr #31\n\t"
        "eor     r14, r8, r8, asr #31\n\t"
        "orr     r10, r10, r14\n\t"
        "orr     r10, r10, #16\n\t"
        "clz     r10, r10\n\t"
        "rsb     r10, r10, #27\n\t"
        "asr     r6, r6, r10\n\t"
        "asr     r8, r8, r10\n\t"
        "and     r6, r6, #63\n\t"
        "bfi     r6, r8, #6, #6\n\t"
        "ldrb    r5, [r11, r6]\n\t"
        "orr     r4, r4, r5, lsl #16\n\t"
        /* Sample 3: (s2=r7, s3=r9) -> r4 |= b3 << 24, store, ps = r9 */
        "smuad   r6, r9, r7\n\t"
        "smusdx  r8, r7, r9\n\t"
        "eor     r10, r6, r6, asr #31\n\t"
        "eor     r14, r8, r8, asr #31\n\t"
        "orr     r10, r10, r14\n\t"
        "orr     r10, r10, #16\n\t"
        "clz     r10, r10\n\t"
        "rsb     r10, r10, #27\n\t"
        "asr     r6, r6, r10\n\t"
        "asr     r8, r8, r10\n\t"
        "and     r6, r6, #63\n\t"
        "bfi     r6, r8, #6, #6\n\t"
        "ldrb    r7, [r11, r6]\n\t"
        "mov     r14, r9\n\t"
        "orr     r4, r4, r7, lsl #24\n\t"
        "str     r4, [r1], #4\n\t"
        "cmp     r1, r2\n\t"
        "bne     1b\n\t"
        "mov     r0, r14\n\t"
        "pop     {r4-r11, pc}\n\t"
        "2:\n\t"
        "mov     r0, r3\n\t"
        "pop     {r4-r11, pc}\n\t"
    );
}

/* 20 MHz (bw=5, 30.72 MSPS) lag-2 FM discriminator: identical math to m7_fm_loop4_asm, but it reads
 * every SECOND ring sample (16 B stride) and measures the phase step across two input samples.
 * Because angle(x[n]*conj(x[n-1])) + angle(x[n-1]*conj(x[n-2])) == angle(x[n]*conj(x[n-2])) (mod 2pi),
 * this is exactly the sum of two 30.72 MSPS phase steps = a [1,1] FM-domain decimator to 15.36 MSPS,
 * at the cost of ONE per-sample-normalised atan per output byte (same cost and LUT precision as the
 * 10 MHz path). The phase comes from the full 20 MHz-wide signal, so the FM chroma sidebands that the
 * 10 MHz RX filter cuts are kept. Output scale is identical to the 15.36 MSPS path. */
static __attribute__((naked, noinline)) uint32_t m7_fm_loop4_lag2_asm(
    const uint32_t *src, uint32_t *dst32, uint32_t n_groups4,
    uint32_t ps, uint32_t dc_pack, const int8_t *lut)
{
    /* One AXI INCR8 LDMIA burst (4 ring samples: s0,0,s1,0,s2,0,s3,0) per iteration -> 2 output bytes:
     *   A = angle(s0 * conj(prev)), B = angle(s2 * conj(s0)), prev = s2   (lag 2 = every 2nd sample).
     * Single-word strided LDRs are bus-latency bound on the SHARERAM ring, so whole bursts are read
     * and s1/s3 are ignored (they cancel out of the lag-2 sum anyway). */
    (void)src; (void)dst32; (void)n_groups4; (void)ps; (void)dc_pack; (void)lut;
    __asm__ volatile(
        "push    {r4-r11, lr}\n\t"
        "cmp     r2, #0\n\t"
        "beq     2f\n\t"
        "ldr     r12, [sp, #36]\n\t"
        "ldr     r11, [sp, #40]\n\t"
        "mov     r14, r3\n\t"
        "add     r2, r1, r2, lsl #2\n\t"
        "1:\n\t"
        "ldmia   r0!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t"
        "shsub16 r3, r3, r12\n\t"
        "shsub16 r7, r7, r12\n\t"
        /* A: (prev=r14, s0=r3) -> r4 */
        "smuad   r6, r3, r14\n\t"
        "smusdx  r8, r14, r3\n\t"
        "eor     r10, r6, r6, asr #31\n\t"
        "eor     r9, r8, r8, asr #31\n\t"
        "orr     r10, r10, r9\n\t"
        "orr     r10, r10, #16\n\t"
        "clz     r10, r10\n\t"
        "rsb     r10, r10, #27\n\t"
        "asr     r6, r6, r10\n\t"
        "asr     r8, r8, r10\n\t"
        "and     r6, r6, #63\n\t"
        "bfi     r6, r8, #6, #6\n\t"
        "ldrb    r4, [r11, r6]\n\t"
        /* B: (s0=r3, s2=r7) -> r4 |= b << 8 */
        "smuad   r6, r7, r3\n\t"
        "smusdx  r8, r3, r7\n\t"
        "eor     r10, r6, r6, asr #31\n\t"
        "eor     r9, r8, r8, asr #31\n\t"
        "orr     r10, r10, r9\n\t"
        "orr     r10, r10, #16\n\t"
        "clz     r10, r10\n\t"
        "rsb     r10, r10, #27\n\t"
        "asr     r6, r6, r10\n\t"
        "asr     r8, r8, r10\n\t"
        "and     r6, r6, #63\n\t"
        "bfi     r6, r8, #6, #6\n\t"
        "ldrb    r5, [r11, r6]\n\t"
        "orr     r4, r4, r5, lsl #8\n\t"
        "strh    r4, [r1], #2\n\t"
        "mov     r14, r7\n\t"
        "cmp     r1, r2\n\t"
        "bne     1b\n\t"
        "mov     r0, r14\n\t"
        "pop     {r4-r11, pc}\n\t"
        "2:\n\t"
        "mov     r0, r3\n\t"
        "pop     {r4-r11, pc}\n\t"
    );
}

/* DCF-BEGIN */
/* Complex DC (LO leakage) tracker by circle fit.
 *
 * The receiver's DC offset is not constant: the radio firmware re-programs its DC compensation at every
 * 1 ms subframe (4 ms cycle), each time stepping the offset by up to a few hundred LSB, followed by
 * ~0.2 ms of settling. A mean of the samples cannot follow that (an FM carrier's mean is not the DC
 * unless the phase is spread evenly), and every residual acts as a carrier at the RX centre: a weave
 * pattern in the picture all the time and a dashed line plus a wavy band after each step.
 *
 * An FM carrier is a circle around the DC point, so the centre is fitted instead. For two samples on the
 * same circle 2*(z1 - z2).c = |z1|^2 - |z2|^2, which is linear in the centre c: probes every ~32
 * samples of the chunk about to be demodulated feed the 2x2 normal equations (27 / 37 samples in turn,
 * so that no carrier frequency puts all probes on one phase). Probes whose distance from the running
 * DC is off the tracked radius are left out: the channel filter turns fast video edges into amplitude
 * dips that would pull the fit. Several probes off, or the last ones of a chunk, mean the DC has
 * stepped: the chunk is cut at the first probe that left the old circle, so the samples before it
 * keep the old DC, and the chunk behind it starts with an ungated fit and a new radius. */
#define DCF_BLOCK  10u   /* chords needed for a fit */
#define DCF_JUMP   20    /* |dI| + |dQ| between a fit and the running DC that is taken over at once */
#define DCF_STEPD  30    /* same, for an ungated fit to count as a step */
#define DCF_HOT    6u    /* fits after a step that are taken over directly (settling) */
#define DCF_TAKE   512u  /* chunk length: one fit per half line */
/* Tracker state. It lives on the stream function's stack (zero-wait DTCM): as statics in the hook's
 * RAM the ~50 loads and stores per chunk would cost more than the fit itself. */
typedef struct {
    int64_t  l[5];               /* chord sums: dx*dx, dx*dy, dy*dy, dx*dp, dy*dp */
    int32_t  px, py, sx, sy;     /* last probe; sums of the probes in the fit */
    uint32_t pp, have, n, nbad, carry, es, en, sp, ng;
    uint32_t r2;                 /* tracked radius^2, 0 = unknown */
    uint32_t hot, raw;           /* fits left that follow directly / chunks left with the gate open */
} dcf_t;

static void dcf_reset(dcf_t *st)
{
    volatile uint32_t *z = (volatile uint32_t *)(void *)st;
    for (uint32_t i = 0u; i < sizeof(*st) / 4u; i++) z[i] = 0u;
}

/* 64-bit helpers on 32-bit halves: no libgcc shift calls in the hook */
static uint32_t dcf_bits(int64_t v)
{
    uint32_t hi = (uint32_t)((uint64_t)v >> 32), lo = (uint32_t)v;
    if (hi) return 64u - (uint32_t)__builtin_clz(hi);
    return lo ? 32u - (uint32_t)__builtin_clz(lo) : 0u;
}

static int64_t dcf_asr(int64_t v, uint32_t s)
{
    uint32_t lo = (uint32_t)v;
    int32_t  hi = (int32_t)((uint64_t)v >> 32);
    if (s == 0u) return v;
    if (s >= 32u) {
        s -= 32u;
        lo = (uint32_t)(hi >> (s > 31u ? 31u : s));
        hi >>= 31;
    } else {
        lo = (lo >> s) | ((uint32_t)hi << (32u - s));
        hi >>= s;
    }
    return (int64_t)(((uint64_t)(uint32_t)hi << 32) | lo);
}

static int32_t dcf_div(int64_t n, int64_t det, int32_t e, uint32_t *ok)
{
    /* n * 2^e / det with 32-bit division: shift both down until they fit */
    uint32_t nb = dcf_bits(n < 0 ? -n : n);
    int32_t rn = (nb > 30u) ? (int32_t)(nb - 30u) : 0;
    if (rn < -e) rn = -e;
    int32_t rd = rn + e;
    uint32_t db = dcf_bits(det);
    if ((int32_t)db - rd > 30) { int32_t x = (int32_t)db - rd - 30; rn += x; rd += x; }
    int32_t N = (int32_t)dcf_asr(n, (uint32_t)rn);
    int32_t D = (int32_t)dcf_asr(det, (uint32_t)rd);
    if (D < 256) { *ok = 0u; return 0; }
    int32_t q = (N + (N < 0 ? -(D >> 1) : (D >> 1))) / D;
    if (q > 16383 || q < -16383) *ok = 0u;
    return q;
}

/* Centre of the circle from the chord sums; 0 = not solvable (too little arc or no signal) */
static __attribute__((noinline)) uint32_t dcf_solve(const int64_t *s, int32_t *ocx, int32_t *ocy)
{
    int64_t m = s[0] > s[2] ? s[0] : s[2];
    uint32_t sh = dcf_bits(m);
    sh = (sh > 30u) ? sh - 30u : 0u;
    int32_t a = (int32_t)dcf_asr(s[0], sh), b = (int32_t)dcf_asr(s[1], sh), c = (int32_t)dcf_asr(s[2], sh);
    int64_t ac  = (int64_t)a * c;
    int64_t det = ac - (int64_t)b * b;
    if (det <= 0 || det < (int64_t)((uint64_t)ac >> 3)) return 0u;
    int64_t mb = s[3] < 0 ? -s[3] : s[3];
    int64_t t  = s[4] < 0 ? -s[4] : s[4];
    if (t > mb) mb = t;
    uint32_t shb = dcf_bits(mb);
    shb = (shb > 30u) ? shb - 30u : 0u;
    int32_t u = (int32_t)dcf_asr(s[3], shb), v = (int32_t)dcf_asr(s[4], shb);
    /* c = N / det / 2, with |z|^2 kept >> 4 and the sums scaled by sh / shb */
    int32_t e = (int32_t)shb - (int32_t)sh + 3;
    uint32_t ok = 1u;
    *ocx = dcf_div((int64_t)u * c - (int64_t)v * b, det, e, &ok);
    *ocy = dcf_div((int64_t)a * v - (int64_t)b * u, det, e, &ok);
    return ok;
}

/* 1 = the sample is not on the circle (cx, cy, r2) */
static uint32_t dcf_off(uint32_t w, int32_t cx, int32_t cy, uint32_t r2)
{
    int32_t di = (int16_t)(w & 0xffffu) - cx;
    int32_t dq = (int16_t)(w >> 16) - cy;
    uint32_t d2 = (uint32_t)(di * di) + (uint32_t)(dq * dq);
    uint32_t e = (d2 > r2) ? d2 - r2 : r2 - d2;
    return (e > (r2 >> 3) + 64u) ? 1u : 0u;
}

/* First sample of the chunk that is no longer on the circle (cx, cy, r2): the first probe off the
 * circle with three of the next four off as well. n_samps = none. */
static __attribute__((noinline)) uint32_t dcf_find_step(const uint32_t *src, uint32_t n_samps,
                                                        int32_t cx, int32_t cy, uint32_t r2)
{
    for (uint32_t k = 0u; k < n_samps; k += 16u) {
        if (!dcf_off(src[k << 1], cx, cy, r2)) continue;
        uint32_t more = 0u, seen = 0u;
        for (uint32_t j = k + 16u; j < n_samps && seen < 4u; j += 16u, seen++)
            more += dcf_off(src[j << 1], cx, cy, r2);
        if (more >= 3u || (seen < 4u && more == seen)) return (k >= 8u) ? k - 8u : 0u;
    }
    return n_samps;
}

/* Chord sums over all probes of a chunk, no radius gate (after a step or without a known radius) */
static __attribute__((noinline)) uint32_t dcf_fit_raw(const uint32_t *src, uint32_t n_samps,
                                                      int32_t *ocx, int32_t *ocy)
{
    int64_t l[5] = { 0, 0, 0, 0, 0 };
    int32_t px = 0, py = 0;
    uint32_t pp = 0u, n = 0u;
    for (uint32_t k = 0u; k < n_samps; k += (k & 1u) ? 37u : 27u) {
        uint32_t w = src[k << 1];
        int32_t x = (int16_t)(w & 0xffffu), y = (int16_t)(w >> 16);
        uint32_t p = ((uint32_t)(x * x) + (uint32_t)(y * y)) >> 4;
        if (k) {
            int32_t dx = x - px, dy = y - py, dp = (int32_t)(p - pp);
            l[0] += (int64_t)dx * dx; l[1] += (int64_t)dx * dy; l[2] += (int64_t)dy * dy;
            l[3] += (int64_t)dx * dp; l[4] += (int64_t)dy * dp;
            n++;
        }
        px = x; py = y; pp = p;
    }
    return (n >= DCF_BLOCK) ? dcf_solve(l, ocx, ocy) : 0u;
}

/* Probes the chunk about to be demodulated (n_samps samples of 2 words each), updates the DC estimate
 * and the envelope mean_abs, returns the DC as packed int16 I | Q << 16 for the FM loop.
 * *o_cut (optional): != 0 -> demodulate only this many samples with the returned DC, a DC step follows. */
static __attribute__((noinline)) uint32_t fm_update_dc_pack(
    const uint32_t *src, uint32_t n_samps, dcf_t *st,
    int32_t *io_dc_i_q10, int32_t *io_dc_q_q10, uint32_t *io_mean_abs, uint32_t *o_cut)
{
    int32_t dci = *io_dc_i_q10 >> 10, dcq = *io_dc_q_q10 >> 10;
    uint32_t k = st->carry, n = st->n, nbad = st->nbad, have = st->have, pp = st->pp;
    int32_t px = st->px, py = st->py, sx = st->sx, sy = st->sy;
    uint32_t es = st->es, en = st->en, sp = st->sp, ng = st->ng;
    uint32_t hot = st->hot, raw = st->raw, r2 = st->r2, tail = 0u;
    /* radius gate: 6 % (12 % while the offset settles), open without a known radius */
    const uint32_t gate = (raw == 0u && r2 != 0u) ? (r2 >> (hot ? 2 : 3)) + 64u : 0xffffffffu;
    int64_t l0 = st->l[0], l1 = st->l[1], l2 = st->l[2], l3 = st->l[3], l4 = st->l[4];
    for (; k < n_samps; k += (k & 1u) ? 37u : 27u) {
        uint32_t w = src[k << 1];
        int32_t x = (int16_t)(w & 0xffffu);
        int32_t y = (int16_t)(w >> 16);
        int32_t di = x - dci, dq = y - dcq;
        uint32_t d2 = (uint32_t)(di * di) + (uint32_t)(dq * dq);
        if (((d2 > r2) ? d2 - r2 : r2 - d2) <= gate) {
            uint32_t p = ((uint32_t)(x * x) + (uint32_t)(y * y)) >> 4;
            if (have) {
                int32_t dx = x - px, dy = y - py, dp = (int32_t)(p - pp);
                l0 += (int64_t)dx * dx;
                l1 += (int64_t)dx * dy;
                l2 += (int64_t)dy * dy;
                l3 += (int64_t)dx * dp;
                l4 += (int64_t)dy * dp;
                n++;
            }
            have = 1u; px = x; py = y; pp = p;
            sx += x; sy += y; sp += p >> 4; ng++;
            tail = 0u;
        } else {
            nbad++;
            tail++;
        }
        if (io_mean_abs) {
            if (di < 0) di = -di;
            if (dq < 0) dq = -dq;
            es += (uint32_t)(di + dq);
            if (++en >= 8u) {
                uint32_t ma = es >> 4;
                uint32_t cur = *io_mean_abs;
                *io_mean_abs = cur ? ((cur * 7u + ma) >> 3) : ma;
                es = 0u; en = 0u;
            }
        }
    }
    uint32_t carry = k - n_samps, cut = 0u;
    if (n + nbad >= DCF_BLOCK) {
        int32_t lx = 0, ly = 0;
        uint32_t fitted = 0u, stepped = 0u;
        if (nbad >= 4u || tail >= 2u) {
            /* probes off the circle: the DC stepped (or the level changed, or there is no carrier) */
            uint32_t c = (o_cut && n_samps >= 128u) ? (dcf_find_step(src, n_samps, dci, dcq, r2) & ~7u) : 0u;
            if (c >= 64u && c < n_samps) {
                cut = c;                                  /* old DC up to the step, restart behind it */
                carry = 0u; have = 0u;
                stepped = 1u;
            } else if (dcf_fit_raw(src, n_samps, &lx, &ly)) {
                int32_t jx = lx - dci; if (jx < 0) jx = -jx;
                int32_t jy = ly - dcq; if (jy < 0) jy = -jy;
                if (jx + jy > DCF_STEPD) {
                    *io_dc_i_q10 = lx << 10;
                    *io_dc_q_q10 = ly << 10;
                    stepped = 1u;
                }
            }
        }
        if (stepped) {
            /* a second step right behind one: no clean carrier, leave the gate open for a while */
            if (hot >= DCF_HOT - 1u) raw = 32u;
            hot = DCF_HOT;
            r2 = 0u;                                      /* next chunk: ungated fit, then its radius */
        } else {
            if (n >= DCF_BLOCK) {
                int64_t l[5];
                l[0] = l0; l[1] = l1; l[2] = l2; l[3] = l3; l[4] = l4;
                if (dcf_solve(l, &lx, &ly)) {
                    int32_t jx = lx - dci; if (jx < 0) jx = -jx;
                    int32_t jy = ly - dcq; if (jy < 0) jy = -jy;
                    uint32_t sh = 2u;
                    if (hot) { hot--; sh = 0u; }
                    else if (jx + jy > DCF_JUMP) { sh = 0u; }
                    *io_dc_i_q10 += ((lx << 10) - *io_dc_i_q10) >> sh;
                    *io_dc_q_q10 += ((ly << 10) - *io_dc_q_q10) >> sh;
                    fitted = 1u;
                }
            }
            if (raw) raw--;
        }
        if (!cut) { dci = *io_dc_i_q10 >> 10; dcq = *io_dc_q_q10 >> 10; }
        if (fitted && ng) {
            /* mean |z - c|^2 of the fitted probes around the DC in use */
            int32_t mx = sx / (int32_t)ng, my = sy / (int32_t)ng;
            int32_t rr = (int32_t)((sp / ng) << 8) - 2 * (dci * mx + dcq * my) + dci * dci + dcq * dcq;
            if (rr > 0) r2 = (r2 && !hot) ? r2 - (r2 >> 2) + ((uint32_t)rr >> 2) : (uint32_t)rr;
        }
        l0 = l1 = l2 = l3 = l4 = 0;
        n = 0u; nbad = 0u;
        sx = 0; sy = 0; sp = 0u; ng = 0u;
    }
    if (o_cut) *o_cut = cut;
    st->l[0] = l0; st->l[1] = l1; st->l[2] = l2; st->l[3] = l3; st->l[4] = l4;
    st->carry = carry; st->n = n; st->nbad = nbad; st->have = have;
    st->px = px; st->py = py; st->pp = pp;
    st->sx = sx; st->sy = sy; st->sp = sp; st->ng = ng;
    st->es = es; st->en = en; st->r2 = r2;
    st->hot = hot; st->raw = raw;
    return ((uint32_t)(uint16_t)(int16_t)dci) | ((uint32_t)(uint16_t)(int16_t)dcq << 16);
}
/* DCF-END */

/* Direct AXI INCR8 burst SIMD FM-S8 packer; dc_pack = DC of this chunk from fm_update_dc_pack(). */
static __attribute__((noinline)) void burst_pack_fm_i8_dc(
    const uint32_t *src, uint32_t *dst32, uint32_t n_groups4, uint32_t *io_prev_s, uint32_t dc_pack)
{
    *io_prev_s = m7_fm_loop4_asm(src, dst32, n_groups4, *io_prev_s, dc_pack, g_atan2_6x6);
}

/* Zero-spill 4-tap [1,1,1,1]/4 anti-aliased 2:1 decimating FM-S8 packer for 7.68 MSPS FAST B/W.
 * Runs the zero-spill Thumb-2 m7_fm_loop4_asm into a 64-byte DTCM stack tile (saving ~1 KiB ITCM!)
 * then decimates 8 FM samples -> 4 anti-aliased output bytes (-16.6 dB @ 4.43 MHz, -23.4 dB @ 3.58 MHz,
 * exact null @ 3.84 MHz Nyquist). */
static __attribute__((noinline)) void burst_pack_fm_i8_decim2_aa(
    const uint32_t *src, uint32_t *dst32, uint32_t n_groups8,
    uint32_t *io_prev_s, int32_t *io_prev_sum, uint32_t dc_pack)
{
    uint32_t ps       = *io_prev_s;
    int32_t  prev_sum = *io_prev_sum;
    uint32_t tile[16]; /* 64 FM samples (8 groups of 8) in 0-wait-state DTCM stack */
    while (n_groups8 > 0u) {
        uint32_t blk = (n_groups8 > 8u) ? 8u : n_groups8;
        ps = m7_fm_loop4_asm(src, tile, blk << 1, ps, dc_pack, g_atan2_6x6);
        src += blk << 4; /* 16 uint32 words = 8 IQ samples per group8 */
        const int8_t *f = (const int8_t *)tile;
        for (uint32_t g = 0u; g < blk; g++) {
            int32_t s01 = (int32_t)f[0] + (int32_t)f[1];
            int32_t s23 = (int32_t)f[2] + (int32_t)f[3];
            int32_t s45 = (int32_t)f[4] + (int32_t)f[5];
            int32_t s67 = (int32_t)f[6] + (int32_t)f[7];
            uint32_t y0 = (uint32_t)(uint8_t)((prev_sum + s01 + 2) >> 2);
            uint32_t y1 = (uint32_t)(uint8_t)((s01 + s23 + 2) >> 2);
            uint32_t y2 = (uint32_t)(uint8_t)((s23 + s45 + 2) >> 2);
            uint32_t y3 = (uint32_t)(uint8_t)((s45 + s67 + 2) >> 2);
            prev_sum = s67;
            *dst32++ = y0 | (y1 << 8) | (y2 << 16) | (y3 << 24);
            f += 8;
        }
        n_groups8 -= blk;
    }
    *io_prev_s   = ps;
    *io_prev_sum = prev_sum;
}

/* 20 MHz lag-2 FM-S8 packer: n_groups4 output words = 4 bytes each, consuming 8 ring samples
 * (16 words) per word. */
static __attribute__((noinline)) void burst_pack_fm_i8_lag2(
    const uint32_t *src, uint32_t *dst32, uint32_t n_groups4, uint32_t *io_prev_s, uint32_t dc_pack)
{
    *io_prev_s = m7_fm_loop4_lag2_asm(src, dst32, n_groups4, *io_prev_s, dc_pack, g_atan2_6x6);
}

/* Direct AXI INCR8 burst raw int8 I/Q packer (ZERO FM math on M7 — 100% E3T demod!).
 * Reads 4 complex 16-bit I/Q samples (8 words) via LDMIA directly into registers,
 * shifts by sh, saturates to int8, and writes 2 packed uint32_t words (>40 MSPS!). */
static __attribute__((noinline, optimize("O3"))) int32_t burst_pack_iq_i8(const uint32_t *src, uint32_t *dst32,
                                                          uint32_t n_groups4, uint32_t sh,
                                                          int track_pk)
{
    int32_t pk = 0;
    for (uint32_t k = 0u; k < n_groups4; k++) {
        uint32_t w0, w1, w2, w3;
        __asm__ volatile(
            "ldmia %[p]!, {r3, r4, r5, r6, r7, r8, r9, r10}\n\t"
            "mov %[w0], r3\n\t"
            "mov %[w1], r5\n\t"
            "mov %[w2], r7\n\t"
            "mov %[w3], r9\n\t"
            : [p] "+r"(src), [w0] "=r"(w0), [w1] "=r"(w1), [w2] "=r"(w2), [w3] "=r"(w3)
            :
            : "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "memory"
        );
        int32_t i0 = (int16_t)(w0 & 0xffffu), q0 = (int16_t)(w0 >> 16);
        int32_t i1 = (int16_t)(w1 & 0xffffu), q1 = (int16_t)(w1 >> 16);
        int32_t i2 = (int16_t)(w2 & 0xffffu), q2 = (int16_t)(w2 >> 16);
        int32_t i3 = (int16_t)(w3 & 0xffffu), q3 = (int16_t)(w3 >> 16);
        if (track_pk && ((k & 15u) == 0u)) {
            int32_t ai = i0 < 0 ? -i0 : i0;
            int32_t aq = q0 < 0 ? -q0 : q0;
            if (ai > pk) pk = ai;
            if (aq > pk) pk = aq;
        }
        uint32_t o0 = ((uint32_t)(uint8_t)ssat8(i0 >> sh)) |
                      ((uint32_t)(uint8_t)ssat8(q0 >> sh) << 8) |
                      ((uint32_t)(uint8_t)ssat8(i1 >> sh) << 16) |
                      ((uint32_t)(uint8_t)ssat8(q1 >> sh) << 24);
        uint32_t o1 = ((uint32_t)(uint8_t)ssat8(i2 >> sh)) |
                      ((uint32_t)(uint8_t)ssat8(q2 >> sh) << 8) |
                      ((uint32_t)(uint8_t)ssat8(i3 >> sh) << 16) |
                      ((uint32_t)(uint8_t)ssat8(q3 >> sh) << 24);
        *dst32++ = o0;
        *dst32++ = o1;
    }
    return pk;
}

/* Continuous gapless real-time int8 streamer from SHARERAM ring using AXI INCR8 LDMIA bursts.
 * - decim=0: ON-M7 FM DISCRIMINATOR! Full 15.36 MSPS real int8 CVBS baseband = 15.36 MB/s
 *            (preserves full 4.43 MHz PAL + 3.58 MHz NTSC color at half the USB bandwidth!)
 * - decim=1: full 15.36 MSPS int8 I/Q = 30.72 MB/s
 * - decim=2: 7.68 MSPS int8 I/Q = 15.36 MB/s
 * - shift=0..8: fixed right-shift; shift=0xff: per-burst dynamic auto-shift
 * - total_out_bytes=0xffffffff: stream continuously forever until USB host disconnects
 */
static void run_iq_stream_i8(void *dev, uint32_t ant_sel, uint32_t decim,
                             uint32_t total_out_bytes, uint32_t shift)
{
    stop_warm_dma_if_active();
    uint32_t base = get_live_dump_base();
    const uint32_t ring_base = IQ_DUMP_DST;
    const uint32_t ring_len  = (IQ_DUMP_MAX < 0x001e0000u) ? IQ_DUMP_MAX : 0x001e0000u;
    const int fm_mode = (decim == 0u) ? 1 : 0;
    if (decim > 4u) decim = 4u;
    if (total_out_bytes == 0u) total_out_bytes = 0x00400000u; /* 4 MiB default */
    const int infinite = (total_out_bytes == 0xffffffffu) ? 1 : 0;
    uint32_t ant_mask;
    if (ant_sel == 0u)      ant_mask = 0x04u; /* ANT2 (RXDFE2) */
    else if (ant_sel == 1u) ant_mask = 0x08u; /* ANT3 (RXDFE3) */
    else if (ant_sel == 2u) ant_mask = 0x01u; /* RX0  (RXDFE0, G3) */
    else if (ant_sel == 3u) ant_mask = 0x02u; /* RX1  (RXDFE1, G3) */
    else                    ant_mask = ant_sel & 0x0fu;
    const int auto_shift = (shift == 0xffu) ? 1 : 0;
    uint32_t cur_shift = auto_shift ? 3u : (shift > 8u ? 8u : shift);

    wait_g3_rx_active(1500u);

    uint32_t old_wr = REG32(base + 0x5cu);

    /* Arm continuous circular DMA ring (post-filter tap=1) */
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
    VTASK_DELAY(1);
    REG32(base + 0x38u) = 0u;
    REG32(base + 0x20u) = 0x55aau;
    REG32(base + 0x24u) = 0x00103100u;
    REG32(base + 0x28u) = ring_len;
    REG32(base + 0x2cu) = ring_base;
    (void)REG32(base + 0x5cu);
    REG32(base + 0x5cu) = 0u;
    REG32(base + 0x30u) = 1u;
    __asm__ volatile("isb sy\n\tdsb sy\n\t" ::: "memory");
    REG32(base + 0x30u) = 0u;

    const uint32_t expected_ctl = 1u | (1u << 8) | (ant_mask << 16);
    REG32(L1C_RXDFE_DUMP_CTL + 0x04u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x08u) = 0xffffu;
    REG32(L1C_RXDFE_DUMP_CTL + 0x0cu) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x10u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x14u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x20u) = 0u;
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;

    /* Wait for DMA to actually start writing at ring_base + 0..256 KiB */
    uint32_t start_wr = ring_base;
    int dma_started = 0;
    for (uint32_t w = 0u; w < 200u; w++) {
        uint32_t cur = REG32(base + 0x5cu);
        uint32_t dsf = (REG32(L1C_RXDFE_DUMP_CTL + 0x10u) >> 16) & 0xffffu;
        if (cur > ring_base && cur < ring_base + 0x00040000u && (cur != old_wr || dsf > 0u)) {
            start_wr = cur;
            dma_started = 1;
            break;
        }
        VTASK_DELAY(1);
    }
    if (!dma_started) {
        struct odji_rsp err_hdr = { ODJI_MAGIC, CMD_IQ_STREAM_I8, 0xe0000005u, 0u };
        usb_send_all(dev, (const uint8_t *)&err_hdr, sizeof(err_hdr));
        goto stop;
    }

    /* Probe initial 1024-sample peak amplitude + complex DC mean BEFORE streaming so
     * auto-shift / DC-blocker are locked from sample 0 and hdr.status carries init_pk! */
    int32_t init_pk = 0;
    int32_t fm_dc_i_q10 = 0, fm_dc_q_q10 = 0;
    dcf_t dcf;
    dcf_reset(&dcf);
    {
        for (uint32_t w = 0u; w < 20u; w++) {
            uint32_t cur = REG32(base + 0x5cu);
            if (cur >= ring_base + 8192u && cur < ring_base + ring_len) break;
            VTASK_DELAY(1);
        }
        dcache_invalidate_range(ring_base, 8192u);
        const uint32_t *p0 = (const uint32_t *)(uintptr_t)ring_base;
        int32_t sum_i = 0, sum_q = 0;
        for (uint32_t k = 0u; k < 1024u; k += 4u) {
            uint32_t w0 = p0[k * 2u];
            int32_t vi = (int16_t)(w0 & 0xffffu);
            int32_t vq = (int16_t)(w0 >> 16);
            sum_i += vi;
            sum_q += vq;
            int32_t ai = vi < 0 ? -vi : vi;
            int32_t aq = vq < 0 ? -vq : vq;
            if (ai > init_pk) init_pk = ai;
            if (aq > init_pk) init_pk = aq;
        }
        fm_dc_i_q10 = (sum_i / 256) << 10;
        fm_dc_q_q10 = (sum_q / 256) << 10;
        if (!fm_mode && auto_shift) {
            uint32_t want = 0u;
            while (want < 7u && (init_pk >> want) > 110) want++;
            cur_shift = want;
        }
    }

    /* In fm_mode, a3 selects low-latency USB burst size in KiB (8/16/32/64; default 8 KiB = 0.53 ms) */
    uint32_t fm_chunk_bytes = TX_SLOT_BYTES;
    if (fm_mode) {
        if (shift == 8u)       fm_chunk_bytes = 8192u;
        else if (shift == 16u) fm_chunk_bytes = 16384u;
        else if (shift == 32u) fm_chunk_bytes = 32768u;
        else if (shift == 64u) fm_chunk_bytes = 65536u;
    }

    uint32_t status_word = fm_mode ? ((((uint32_t)init_pk & 0xffffu) << 16) | (fm_chunk_bytes >> 10))
                                   : ((((uint32_t)init_pk & 0xffffu) << 16) | ((cur_shift & 0xffu) << 8));
    struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_STREAM_I8, status_word, total_out_bytes };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) goto stop;

    uint32_t rd_off = 0u;
    uint32_t prev_wr = (start_wr - ring_base) & ~31u;
    uint32_t dma_total_samps = prev_wr >> 3;
    uint32_t out_sent = 0u;
    uint32_t out_bytes_per_samp = fm_mode ? 1u : 2u;
    uint32_t in_stride_bytes = fm_mode ? 8u : (8u * decim);
    uint32_t need_dma_samps = infinite ? 0xffffffffu
                                       : ((total_out_bytes / out_bytes_per_samp) * (fm_mode ? 1u : decim));
    int dma_frozen = 0;
    uint32_t stalls = 0u;
    uint32_t overruns = 0u;
    uint32_t fm_prev_s = 0x00000001u;
    const int use_async_tx = (fm_mode && g_tx_task_handle != NULL && fm_chunk_bytes <= TX_SLOT_BYTES) ? 1 : 0;
    if (use_async_tx) {
        while (g_tx_rd != g_tx_wr) VTASK_DELAY(1);
        g_tx_err = 0;
        g_tx_dev = dev;
        __asm__ volatile("dmb sy\n\t" ::: "memory");
    }

    while (infinite || out_sent < total_out_bytes) {
        if (!dma_frozen) {
            if (REG32(L1C_RXDFE_DUMP_CTL + 0x00u) != expected_ctl)
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;
            uint32_t wr = REG32(base + 0x5cu);
            if (wr < ring_base || wr >= ring_base + ring_len) {
                VTASK_DELAY(1);
                if (++stalls > 500u) break;
                continue;
            }
            uint32_t wr_off = (wr - ring_base) & ~31u;
            uint32_t delta = (wr_off >= prev_wr) ? (wr_off - prev_wr)
                                                 : (ring_len - prev_wr + wr_off);
            prev_wr = wr_off;
            dma_total_samps += delta >> 3;
            if (!fm_mode && !infinite && dma_total_samps >= need_dma_samps + 512u) {
                /* Raw I/Q single-field capture: freeze DMA so tail drains drop-free!
                 * In continuous fm_mode, keep DMA live until out_sent == total_out_bytes
                 * so every USB3 transfer is an exact 32 KiB packet (ZERO short-packet splits!). */
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
                REG32(base + 0x38u) = 1u;
                __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
                dma_frozen = 1;
            }
        }
        uint32_t avail = (prev_wr >= rd_off) ? (prev_wr - rd_off) : (ring_len - rd_off + prev_wr);
        /* If producer lapped > 85% of ring, jump forward to avoid stale overwrite */
        if (!dma_frozen && avail > (ring_len - 65536u)) {
            overruns++;
            rd_off = (prev_wr + ring_len - (ring_len / 4u)) % ring_len;
            rd_off &= ~31u;
            avail = ring_len / 4u;
        }
        /* Low-latency USB3 burst sizing: 16/32 KiB in continuous FM mode, 64 KiB in raw IQ */
        uint32_t max_burst_samps = (fm_mode ? fm_chunk_bytes : 65536u) / out_bytes_per_samp;
        uint32_t rem_samps = infinite ? max_burst_samps
                                      : ((total_out_bytes - out_sent) / out_bytes_per_samp);
        uint32_t target_samps = rem_samps < max_burst_samps ? rem_samps : max_burst_samps;
        uint32_t avail_samps = avail / in_stride_bytes;
        if (dma_frozen) {
            if (avail_samps < 4u) break;
            if (target_samps > avail_samps) target_samps = avail_samps;
        } else if (avail_samps < target_samps) {
            if (avail_samps < target_samps / 2u && avail_samps < 8192u) VTASK_DELAY(1);
            if (++stalls > 40000u) break;
            continue;
        }
        stalls = 0u;

        uint32_t n_samps = target_samps & ~3u;
        if (n_samps == 0u) n_samps = target_samps;
        uint32_t dma_bytes = n_samps * in_stride_bytes;
        dcache_invalidate_ring(ring_base, ring_len, rd_off, dma_bytes);

        uint8_t *out_ptr = g_stream_buf;
        uint32_t tx_slot = 0u;
        if (use_async_tx) {
            if (g_tx_err) break;
            uint32_t tw_wait = 0u;
            while ((g_tx_wr - g_tx_rd) >= TX_RING_SLOTS) {
                if (g_tx_err || ++tw_wait > 500u) break;
                VTASK_DELAY(1);
            }
            if (g_tx_err || tw_wait > 500u) break;
            tx_slot = g_tx_wr & TX_RING_MASK;
            out_ptr = g_fm_field + (tx_slot * TX_SLOT_BYTES);
        }

        int8_t *dst = (int8_t *)out_ptr;
        uint32_t sh = cur_shift;
        int32_t pk = 0;

        if (fm_mode) {
            /* Full 15.36 MSPS DC-blocked SIMD int8 FM CVBS baseband (15.36 MB/s) via AXI LDMIA */
            uint32_t done = 0u;
            uint32_t *dst32 = (uint32_t *)out_ptr;
            while (done < n_samps) {
                uint32_t contig_samps = (ring_len - rd_off) >> 3;
                uint32_t take = n_samps - done;
                if (take > contig_samps) take = contig_samps;
                take &= ~3u;
                if (take == 0u) { rd_off = 0u; continue; }
                const uint32_t *csrc = (const uint32_t *)(uintptr_t)(ring_base + rd_off);
                burst_pack_fm_i8_dc(csrc, dst32 + (done >> 2), take >> 2, &fm_prev_s,
                                    fm_update_dc_pack(csrc, take, &dcf, &fm_dc_i_q10, &fm_dc_q_q10, NULL, NULL));
                rd_off += take << 3;
                if (rd_off >= ring_len) rd_off -= ring_len;
                done += take;
            }
        } else if (decim == 1u) {
            /* Full 15.36 MSPS raw int8 I/Q via direct AXI INCR8 LDMIA (ZERO FM math on M7!) */
            uint32_t done = 0u;
            uint32_t *dst32 = (uint32_t *)g_stream_buf;
            while (done < n_samps) {
                uint32_t contig_samps = (ring_len - rd_off) >> 3;
                uint32_t take = n_samps - done;
                if (take > contig_samps) take = contig_samps;
                take &= ~3u;
                if (take == 0u) { rd_off = 0u; continue; }
                int32_t p = burst_pack_iq_i8((const uint32_t *)(uintptr_t)(ring_base + rd_off),
                                             dst32 + (done >> 1), take >> 2, sh, 0);
                if (p > pk) pk = p;
                rd_off += take << 3;
                if (rd_off >= ring_len) rd_off -= ring_len;
                done += take;
            }
        } else if (decim == 2u) {
            for (uint32_t k = 0u; k < n_samps; k++) {
                uint32_t w0 = *(const uint32_t *)(uintptr_t)(ring_base + rd_off);
                rd_off += 8u; if (rd_off >= ring_len) rd_off = 0u;
                uint32_t w1 = *(const uint32_t *)(uintptr_t)(ring_base + rd_off);
                rd_off += 8u; if (rd_off >= ring_len) rd_off = 0u;
                int32_t ai = ((int32_t)(int16_t)(w0 & 0xffffu) + (int32_t)(int16_t)(w1 & 0xffffu)) >> 1;
                int32_t aq = ((int32_t)(int16_t)(w0 >> 16)     + (int32_t)(int16_t)(w1 >> 16))     >> 1;
                if (auto_shift && ((k & 31u) == 0u)) {
                    int32_t ti = ai < 0 ? -ai : ai;
                    int32_t tq = aq < 0 ? -aq : aq;
                    if (ti > pk) pk = ti;
                    if (tq > pk) pk = tq;
                }
                dst[2u * k]      = (int8_t)ssat8(ai >> sh);
                dst[2u * k + 1u] = (int8_t)ssat8(aq >> sh);
            }
        } else {
            for (uint32_t k = 0u; k < n_samps; k++) {
                int32_t acc_i = 0, acc_q = 0;
                for (uint32_t d = 0u; d < decim; d++) {
                    uint32_t w = *(const uint32_t *)(uintptr_t)(ring_base + rd_off);
                    acc_i += (int16_t)(w & 0xffffu);
                    acc_q += (int16_t)(w >> 16);
                    rd_off += 8u; if (rd_off >= ring_len) rd_off = 0u;
                }
                if (decim == 4u) { acc_i >>= 2; acc_q >>= 2; }
                dst[2u * k]      = (int8_t)ssat8(acc_i >> sh);
                dst[2u * k + 1u] = (int8_t)ssat8(acc_q >> sh);
            }
        }

        if (!fm_mode && decim != 1u && auto_shift && pk > 0) {
            uint32_t want = 0u;
            while (want < 7u && (pk >> want) > 105) want++;
            cur_shift = want;
        }

        uint32_t nbytes = n_samps * out_bytes_per_samp;
        if (use_async_tx) {
            g_tx_len[tx_slot] = nbytes;
            __asm__ volatile("dmb sy\n\t" ::: "memory");
            g_tx_wr++;
        } else {
            if (usb_send_all(dev, out_ptr, nbytes) < 0) break;
        }
        out_sent += nbytes;
    }
    if (use_async_tx) {
        uint32_t dw = 0u;
        while (g_tx_rd != g_tx_wr && dw < 2000u) {
            VTASK_DELAY(1);
            dw++;
        }
        g_tx_dev = NULL;
    }
    g_last_stream_overruns = overruns;
    /* Guarantee exact hdr.len bytes on USB even on unexpected early break */
    if (!infinite && out_sent < total_out_bytes && !(use_async_tx && g_tx_err)) {
        for (uint32_t k = 0u; k < 1024u; k++) ((uint32_t *)g_stream_buf)[k] = 0u;
        while (out_sent < total_out_bytes) {
            uint32_t rem = total_out_bytes - out_sent;
            if (rem > 4096u) rem = 4096u;
            if (usb_send_all(dev, g_stream_buf, rem) < 0) break;
            out_sent += rem;
        }
    }

stop:
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
}

/* Drop-free full-field 15.36 MSPS / 7.68 MSPS int8 FM-CVBS capture into HOOK_RAM (g_fm_field).
 * flags:
 *   bit 0 (1): wait_win       - wait for active RX dwell window
 *   bit 1 (2): decim2_bw      - 4-tap [1,1,1,1]/4 anti-aliased 2:1 decimator (7.68 MSPS FAST B/W)
 *   bit 2 (4): async_tx       - overlap M7 FM-demod with odji_usb_tx_task 16 KiB USB3 DMA (~45-50 FPS!)
 *   bit 3 (8): keep_dma_warm  - keep RXDFE DMA continuously running across fields (0 ms re-arm gap!)
 *   bit 4 (16): wide_lag2     - 20 MHz mode: ring runs at 30.72 MSPS (bw=5), lag-2 FM discriminator
 *                               emits 15.36 MSPS FM-S8 with full-width chroma (same output scale as bw=4)
 *   bit 5 (32): ring_lk       - G3: place the RXDFE DMA ring in free AP LK-SRAM (0x61100000, 512 KiB) instead of
 *                               SHARERAM (~38 vs ~70 M7 cycles per 32 B burst). Ignored on N3.
 *   bits 8..11: tx_batch      - min ready 8 KiB TX slots per DEV_WRITE (0 = send at once; diagnostics)
 *   bit 12 (4096): usb_bigreq - G3: re-point the usb0bulk10 TX request pool to 5 x 24 KiB buffers (once),
 *                               cutting the stock per-2-KiB-request USB cost (~20 -> ~3 M7 cycles/byte)
 *   bit 13 (8192): gap_fill  - when the RXDFE DMA stands still (6.0 ms, only seen with a signal on air), emit
 *                               FILL_WORD marker bytes for the samples that never arrived, so the stream
 *                               keeps its sample timeline (the daemon flywheels across instead of losing
 *                               sync).
 * hdr.status packs (mean_abs << 16) | (max_avail_4k << 6) | (overruns & 0x3f).
 */
#define FILL_WORD 0x807f807fu
static void run_iq_field_fm(void *dev, uint32_t total_out_bytes, uint32_t ant_sel,
                            uint32_t bw_code, uint32_t flags)
{
    uint32_t base = get_live_dump_base();
#ifdef TARGET_G3_1400
    /* In-stream AGC: a2 bit 31 carries the wanted RFIC gain idx (bits 16..23). Applying it here instead
     * of a separate CMD_SET_RX_GAIN keeps the stream request pipelined (no extra USB round trip at an
     * epoch boundary). The DMA ring keeps running meanwhile; only a real change touches the RFIC. */
    if (bw_code & 0x80000000u) {
        uint32_t gi = (bw_code >> 16) & 0xffu;   /* table idx 0..13, or 0x80 | r25 */
        if ((gi <= 13u || (gi & 0x80u)) && g_gain_idx_applied != gi + 1u) {
            uint32_t c0 = DWT_CYCCNT_REG;
            (void)g3_set_rx_gain((gi & 0x80u) ? (0x80000000u | (0x7cu << 8) | (gi & 0x7fu)) : gi, 0u, NULL);
            g_gain_idx_applied = gi + 1u;
            g_gain_set_us = (DWT_CYCCNT_REG - c0) / 576u;
        }
    }
#endif
    /* gap-fill marker: +127 / -128 alternating. The daemon finds the run, replaces it by the blank level
     * and tells the decoder which lines to keep from the previous field. */
    const uint32_t fill_word = FILL_WORD;
    bw_code &= 0xffu;
    const int wait_win      = (flags & 1u) ? 1 : 0;
    const int wide_lag2     = (flags & 16u) ? 1 : 0;
    /* wide_lag2 consumes 2 ring samples per output byte, exactly like the 2:1 decimator */
    const int decim2_bw     = ((flags & 2u) || wide_lag2) ? 1 : 0;
    const int use_async_tx  = ((flags & 4u) && g_tx_task_handle != NULL) ? 1 : 0;
    const int keep_dma_warm = (flags & 8u) ? 1 : 0;
#ifdef TARGET_G3_1400
    const int ring_lk       = (flags & 32u) ? 1 : 0;
#else
    const int ring_lk       = 0; /* LK-SRAM ring layout only verified on the G3 AP */
#endif
    if (total_out_bytes == 0u) {
        total_out_bytes = decim2_bw ? (FM_FIELD_MAX_BYTES >> 1) : FM_FIELD_MAX_BYTES;
    } else if (!use_async_tx && total_out_bytes > FM_FIELD_MAX_BYTES) {
        total_out_bytes = FM_FIELD_MAX_BYTES;
    } else if (use_async_tx && total_out_bytes > 0x00800000u) {
        /* Async streaming mode streams through the 256 KiB TX ring -> supports multi-field epochs up to 8 MiB! */
        total_out_bytes = 0x00800000u;
    }
    total_out_bytes &= ~31u;
    if (total_out_bytes < 1024u) total_out_bytes = 1024u;

#ifdef TARGET_G3_1400
    if (bw_code == 4u || bw_code == 5u) (void)set_bw_code(bw_code);
    if (wait_win) {
        wait_g3_rx_active(550u);
    }
    g_stream_stats[20] = live_settle() << 16;   /* DIAG: the daemon shows it as gain_us */
#else
    (void)wait_win;
    if (bw_code >= 1u && bw_code <= 6u) (void)set_bw_code(bw_code);
#endif

    const uint32_t ring_base = ring_lk ? LK_SRAM_RING_BASE : IQ_DUMP_DST;
    const uint32_t ring_len  = ring_lk ? LK_SRAM_RING_LEN
                                       : ((IQ_DUMP_MAX < 0x00140000u) ? IQ_DUMP_MAX : 0x00140000u);
    uint32_t ant_mask;
    if (ant_sel == 0u)      ant_mask = 0x04u; /* ANT2 (RXDFE2) */
    else if (ant_sel == 1u) ant_mask = 0x08u; /* ANT3 (RXDFE3) */
    else if (ant_sel == 2u) ant_mask = 0x01u; /* RX0  (RXDFE0, G3) */
    else if (ant_sel == 3u) ant_mask = 0x02u; /* RX1  (RXDFE1, G3) */
    else                    ant_mask = ant_sel & 0x0fu;
    uint32_t expected_ctl         = 1u | (1u << 8) | (ant_mask << 16);
    /* Switch diversity over the four receive chains: only one chain fits the M7 budget (two enabled
     * chains double the ring rate), so the hook watches the envelope of the active chain, looks at the
     * others now and then and rewrites the chain mask. The DMA keeps running: the sample timeline is not
     * broken, a switch costs one phase step. */
    const int div_on   = ((flags & 32768u) && keep_dma_warm && popcount4(ant_mask) == 1u) ? 1 : 0;
    const int div_test = (flags & 65536u) ? 1 : 0;   /* DIAG: next chain every 100 ms regardless of level */
    /* Periodic looks at the other chains cost 4 ms on a possibly much weaker chain (a visible noise band),
     * so they are optional. Without them a chain is only left when it fades or another is known better. */
    const int div_scan = (flags & 131072u) ? 1 : 0;
    if (div_on && ((g_warm_ctl ^ expected_ctl) & 0xfff0ffffu) == 0u && popcount4((g_warm_ctl >> 16) & 0x0fu) == 1u)
        expected_ctl = g_warm_ctl;                   /* stay on the chain diversity chose */
    const uint32_t need_dma_bytes = decim2_bw ? (total_out_bytes * 16u) : (total_out_bytes * 8u);

    uint32_t rd_off      = 0u;
    uint32_t prev_wr     = 0u;
    uint32_t dma_total   = 0u;
    uint32_t fm_prev_s   = 0x00000001u;
    int32_t  fm_prev_sum = 0;
    int32_t  fm_dc_i_q10 = 0, fm_dc_q_q10 = 0;
    dcf_t dcf;
    dcf_reset(&dcf);
    int      dc_seeded   = 0;
    int      warm_ok     = 0;

    if (keep_dma_warm && g_warm_ctl == expected_ctl && g_warm_ring_base == ring_base &&
        REG32(L1C_RXDFE_DUMP_CTL + 0x00u) == expected_ctl) {
        uint32_t wr = REG32(base + 0x5cu);
        if (wr >= ring_base && wr < ring_base + ring_len) {
            uint32_t wr_off = (wr - ring_base) & ~31u;
            uint32_t lag = (wr_off >= g_warm_rd_off) ? (wr_off - g_warm_rd_off)
                                                     : (ring_len - g_warm_rd_off + wr_off);
            prev_wr = wr_off;
            /* Seamless as long as the backlog stays clear of the overrun guard (ring - 64 KiB): the
             * M7 now runs faster than real time and works it off. ring/2 was too tight for the 512 KiB
             * LK ring (1.07 ms at 20 MHz) and dropped samples at every stream boundary. */
            /* The modulo lag aliases once the host pause exceeds one full ring lap (2.1 ms for the LK ring
             * at 20 MHz), so also bound it by the elapsed time (DWT cycles, ~576 MHz -> conservative). */
            uint32_t el_us = (DWT_CYCCNT_REG - g_warm_cyc) / 576u;
            {
                uint32_t g0 = (g_t_drained - g_warm_cyc) / 576u;
                uint32_t g1 = (g_t_cmd_rx - g_t_drained) / 576u;
                g_gap_last[0] = g0; g_gap_last[1] = g1;
                if (g0 > g_gap_max[0]) g_gap_max[0] = g0;
                if (g1 > g_gap_max[1]) g_gap_max[1] = g1;
            }
            uint32_t est   = el_us * (wide_lag2 ? 246u : 123u); /* DMA ring bytes per us */
            if (el_us > 100000u) est = 0xffffffffu;
            if (lag <= ring_len - 0x20000u && est <= ring_len - 0x10000u) {
                g_warm_cont++;
                if (lag > g_cont_max_lag) g_cont_max_lag = lag;
                /* Seamless sample-exact continuation from previous field (0 dropped samples, 0 ms gap!) */
                rd_off      = g_warm_rd_off;
                dma_total   = lag;
                fm_prev_s   = g_warm_prev_s;
                fm_prev_sum = g_warm_prev_sum;
                fm_dc_i_q10 = g_warm_dc_i;
                fm_dc_q_q10 = g_warm_dc_q;
                dc_seeded   = 1;
            } else {
                /* Host paused too long: snap cleanly to live DMA edge without re-arm delay */
                g_warm_snap++;
                if (lag > ring_len - 0x20000u) g_snap_by_lag++;
                if (est > ring_len - 0x10000u) g_snap_by_time++;
                g_snap_last_lag = lag;
                g_snap_last_us  = el_us;
                g_snap_last_ms  = XTASK_GET_TICK() - g_warm_tick;
                rd_off    = wr_off;
                dma_total = 0u;
            }
            warm_ok = 1;
        }
    }

    if (!warm_ok) {
        g_warm_ctl = 0u;
        uint32_t old_wr = REG32(base + 0x5cu);
        REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
        REG32(base + 0x38u) = 1u;
        __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
        VTASK_DELAY(1);
        REG32(base + 0x38u) = 0u;
        REG32(base + 0x20u) = 0x55aau;
        REG32(base + 0x24u) = 0x00103100u;
        REG32(base + 0x28u) = ring_len;
        REG32(base + 0x2cu) = ring_base;
        (void)REG32(base + 0x5cu);
        REG32(base + 0x5cu) = 0u;
        REG32(base + 0x30u) = 1u;
        __asm__ volatile("isb sy\n\tdsb sy\n\t" ::: "memory");
        REG32(base + 0x30u) = 0u;

        REG32(L1C_RXDFE_DUMP_CTL + 0x04u) = 0u;
        REG32(L1C_RXDFE_DUMP_CTL + 0x08u) = 0xffffu;
        REG32(L1C_RXDFE_DUMP_CTL + 0x0cu) = 0u;
        REG32(L1C_RXDFE_DUMP_CTL + 0x10u) = 0u;
        REG32(L1C_RXDFE_DUMP_CTL + 0x14u) = 0u;
        REG32(L1C_RXDFE_DUMP_CTL + 0x20u) = 0u;
        __asm__ volatile("dsb sy\n\t" ::: "memory");
        REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;

        uint32_t start_wr = 0u;
        int dma_started = 0;
        for (uint32_t w = 0u; w < 200u; w++) {
            uint32_t cur = REG32(base + 0x5cu);
            uint32_t dsf = (REG32(L1C_RXDFE_DUMP_CTL + 0x10u) >> 16) & 0xffffu;
            if (cur > ring_base && cur < ring_base + 0x00040000u && (cur != old_wr || dsf > 0u)) {
                start_wr = cur;
                dma_started = 1;
                break;
            }
            VTASK_DELAY(1);
        }
        if (!dma_started) {
            REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
            REG32(base + 0x38u) = 1u;
            struct odji_rsp err_hdr = { ODJI_MAGIC, CMD_IQ_FIELD_FM, 0xe0000005u, 0u };
            usb_send_all(dev, (const uint8_t *)&err_hdr, sizeof(err_hdr));
            return;
        }
        rd_off    = 0u;
        prev_wr   = (start_wr - ring_base) & ~31u;
        dma_total = prev_wr;
    }

    uint32_t produced   = 0u;
    uint32_t overruns   = 0u;
    uint32_t max_avail  = (prev_wr >= rd_off) ? (prev_wr - rd_off) : (ring_len - rd_off + prev_wr);
    uint32_t stalls     = 0u;
    int      dma_frozen = 0;
    uint32_t fm_env_sum = 0u, fm_env_cnt = 0u;
    uint32_t *dst32     = (uint32_t *)g_fm_field;

    /* For overlapped async USB3 TX (flags & 4), transmit 16-byte odji_rsp immediately and stream
     * 8 KiB slots (0.533 ms @ 15.36 MSPS / 1.067 ms @ 7.68 MSPS, exact 4 x 2048 B packets) via
     * odji_usb_tx_task! When warm_ok && dc_seeded, emit header with ZERO wait using live g_warm_mean_abs! */
    const uint32_t tx_chunk_max = TX_SLOT_BYTES;
    uint32_t tx_slot_seq = 0u;
    uint32_t tx_fill     = 0u;
    uint32_t tx_target   = (total_out_bytes >= tx_chunk_max) ? tx_chunk_max : total_out_bytes;
    uint32_t live_mean_abs = (warm_ok && dc_seeded) ? g_warm_mean_abs : 0u;

    if (use_async_tx) {
#ifdef TARGET_G3_1400
        if (flags & 4096u) usb_tx_pool_upgrade(dev);
#endif
        uint32_t init_mean_abs = live_mean_abs;
        if (!warm_ok || !dc_seeded || init_mean_abs == 0u) {
            /* Cold start: wait briefly until >= 256 IQ samples (2048 B) are in SHARERAM for AGC & DC seed */
            uint32_t init_avail = max_avail;
            for (uint32_t w = 0u; w < 200u && init_avail < 2048u; w++) {
                uint32_t wr = REG32(base + 0x5cu);
                if (wr >= ring_base && wr < ring_base + ring_len) {
                    uint32_t wr_off = (wr - ring_base) & ~31u;
                    uint32_t delta = (wr_off >= prev_wr) ? (wr_off - prev_wr) : (ring_len - prev_wr + wr_off);
                    prev_wr = wr_off;
                    dma_total += delta;
                    init_avail = (prev_wr >= rd_off) ? (prev_wr - rd_off) : (ring_len - rd_off + prev_wr);
                }
                if (init_avail < 2048u) VTASK_DELAY(1);
            }
            if (init_avail >= 2048u) {
                uint32_t probe_off = (rd_off + 2048u <= ring_len) ? rd_off : 0u;
                const uint32_t *psrc = (const uint32_t *)(uintptr_t)(ring_base + probe_off);
                int32_t si = 0, sq = 0;
                for (uint32_t k = 0u; k < 256u; k++) {
                    uint32_t w = psrc[k << 1];
                    si += (int16_t)(w & 0xffffu);
                    sq += (int16_t)(w >> 16);
                }
                int32_t dci = si >> 8, dcq = sq >> 8;
                if (!dc_seeded) {
                    fm_dc_i_q10 = dci << 10;
                    fm_dc_q_q10 = dcq << 10;
                    dc_seeded = 1;
                }
                uint32_t es = 0u;
                for (uint32_t k = 0u; k < 256u; k++) {
                    uint32_t w = psrc[k << 1];
                    int32_t di = (int16_t)(w & 0xffffu) - dci; if (di < 0) di = -di;
                    int32_t dq = (int16_t)(w >> 16)     - dcq; if (dq < 0) dq = -dq;
                    es += (uint32_t)(di + dq);
                }
                init_mean_abs = es >> 9; /* / 512 */
                if (init_mean_abs > 0xffffu) init_mean_abs = 0xffffu;
                live_mean_abs = init_mean_abs;
            }
        }
        struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_FIELD_FM,
                                ((init_mean_abs & 0xffffu) << 16) | (g_last_stream_overruns & 0x3fu),
                                total_out_bytes };
        if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) {
            stop_warm_dma_if_active();
            REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
            REG32(base + 0x38u) = 1u;
            return;
        }
        while (g_tx_rd != g_tx_wr) VTASK_DELAY(1);
        tx_slot_seq = g_tx_wr;
        g_tx_err = 0;
        {
            uint32_t mb = (flags >> 8) & 0xfu;
            g_tx_min_batch = mb ? mb : 1u;
            g_tx_max_batch = (mb > 4u) ? 8u : 4u;
        }
        g_tx_hold = 1;
        g_tx_dev = dev;
        __asm__ volatile("dmb sy\n\t" ::: "memory");
    }

    uint32_t t_field0 = XTASK_GET_TICK();
    REG32(0xE000EDFCu) |= (1u << 24); /* DEMCR.TRCENA */
    REG32(0xE0001000u) |= 1u;         /* DWT_CTRL.CYCCNTENA */
    const uint32_t st_cyc0 = DWT_CYCCNT_REG;
    const uint32_t st_tx0 = g_st_tx_cyc, st_txn0 = g_st_tx_calls;
    uint32_t st_pack = 0u, st_spin = 0u, st_txfull = 0u;
    uint32_t st_poll_c = st_cyc0, st_still_c = 0u, st_maxgap_c = 0u, st_maxstill_c = 0u;
    const uint32_t diag_3ms_c = 3000u * 576u;
    const uint32_t lap_c = ((ring_len - 65536u) / (wide_lag2 ? 246u : 123u)) * 576u;
    /* Gap filler state. off_q = dma_total - rate * (now - st_cyc0), in bytes, kept as signed 64-bit;
     * env = highest off_q since the last gap (the DMA pointer can only lag, never lead). */
    const int gap_fill = ((flags & 8192u) && keep_dma_warm) ? 1 : 0;
    const uint32_t rate_nom_q20 = wide_lag2 ? 412977u : 206488u;  /* 245.76 / 122.88 MB/s, DWT 624 MHz (measured) */
    const uint32_t rate_q20 = g_rate_q20 ? g_rate_q20 : rate_nom_q20;
    const uint32_t gap_min_c = 1000u * 624u;                       /* advance-to-advance > 1 ms = gap */
    uint32_t fill_pending = 0u;                                    /* output bytes still to emit */
    uint32_t fill_at_total = 0u;                                   /* dma_total value where the gap starts */
    uint32_t last_adv_c = st_cyc0;
    uint32_t flow_bytes = 0u, flow_cyc = 0u;
    int32_t off_env = 0;
    int off_env_ok = 0;
    uint32_t st_fill_max = 0u, st_gap_per_min = 0xffffffffu, st_gap_per_max = 0u, st_gap_t0 = 0u;
    uint32_t st_miss_min = 0xffffffffu;
    while (produced < total_out_bytes) {
        if (!dma_frozen) {
            {
                const uint32_t cv = REG32(L1C_RXDFE_DUMP_CTL + 0x00u);
                if (cv != expected_ctl) {
                    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;
                    g_n_ctlfix++;
                    g_ctl_seen = cv;
                }
            }
            uint32_t wr = REG32(base + 0x5cu);
            if (wr >= ring_base && wr < ring_base + ring_len) {
                uint32_t wr_off = (wr - ring_base) & ~31u;
                uint32_t delta = (wr_off >= prev_wr) ? (wr_off - prev_wr)
                                                     : (ring_len - prev_wr + wr_off);
                prev_wr = wr_off;
                dma_total += delta;
                if (delta != 0u) {   /* gap detection + flow-rate measurement */
                    const uint32_t now_c = DWT_CYCCNT_REG;
                    const uint32_t adv_c = now_c - last_adv_c;
                    const int32_t off = (int32_t)(dma_total
                                      - (uint32_t)(((uint64_t)(now_c - st_cyc0) * rate_q20) >> 20));
                    if (adv_c > gap_min_c) {
                        if (st_gap_t0) {
                            const uint32_t per = last_adv_c - st_gap_t0;
                            if (per < st_gap_per_min) st_gap_per_min = per;
                            if (per > st_gap_per_max) st_gap_per_max = per;
                        }
                        st_gap_t0 = last_adv_c;
                        if (off_env_ok && off_env > off) {
                            uint32_t miss_in = (uint32_t)(off_env - off);       /* ring bytes never written */
                            uint32_t miss_out = decim2_bw ? (miss_in >> 4) : (miss_in >> 3);
                            if (miss_out < st_miss_min) st_miss_min = miss_out;
                            {   /* The pause is a fixed 6.000 ms of the sample clock (measured: 92096..92140
                                 * output bytes at 15.36 MSPS, limited by the pointer poll): snap to it, the
                                 * decoder needs the line grid to continue within a few samples. */
                                const uint32_t nom = (decim2_bw && !wide_lag2) ? 46080u : 92160u;
                                if (!(flags & 16384u) && miss_out > nom - 3000u && miss_out < nom + 3000u) miss_out = nom;
                            }
                            if (gap_fill && miss_out >= 256u && miss_out < (total_out_bytes >> 1)) {
                                if (!fill_pending) fill_at_total = dma_total - delta;
                                fill_pending += miss_out;
                                g_n_fill++;
                                g_fill_last = miss_out;
                                if (miss_out > st_fill_max) st_fill_max = miss_out;
                            }
                        }
                        off_env = off;
                        off_env_ok = 1;
                    } else {
                        flow_bytes += delta;
                        flow_cyc += adv_c;
                        if (!off_env_ok || off > off_env) { off_env = off; off_env_ok = 1; }
                    }
                    last_adv_c = now_c;
                }
                {   /* DIAG: loop stall vs DMA pause */
                    const uint32_t now_c = DWT_CYCCNT_REG;
                    const uint32_t dt_c = now_c - st_poll_c;
                    st_poll_c = now_c;
                    if (dt_c > st_maxgap_c) st_maxgap_c = dt_c;
                    if (dt_c > diag_3ms_c) g_n_loopstall++;
                    if (dt_c > lap_c) g_n_lap++;
                    if (delta == 0u) {
                        st_still_c += dt_c;
                    } else {
                        if (st_still_c > st_maxstill_c) st_maxstill_c = st_still_c;
                        if (st_still_c > diag_3ms_c) g_n_dmastill++;
                        st_still_c = 0u;
                    }
                }
                if (!keep_dma_warm && dma_total >= need_dma_bytes) {
                    /* Exact field captured in one-shot mode — freeze DMA so remaining tail is static! */
                    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
                    REG32(base + 0x38u) = 1u;
                    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
                    dma_frozen = 1;
                }
            }
        }

        uint32_t avail = (prev_wr >= rd_off) ? (prev_wr - rd_off)
                                             : (ring_len - rd_off + prev_wr);
        if (avail > max_avail) max_avail = avail;
        if (!dma_frozen && avail > (ring_len - 65536u)) {
            overruns++;
            rd_off = (prev_wr + ring_len - (ring_len / 4u)) % ring_len;
            rd_off &= ~31u;
            avail = ring_len / 4u;
        }
        /* Gap filler: read the ring up to the gap start, then emit the missing samples as FILL_BYTE. */
        uint32_t fill_n = 0u;
        int capped = 0;
        if (fill_pending) {
            const uint32_t until = fill_at_total - (dma_total - avail);   /* ring bytes left before the gap */
            if ((int32_t)until < (decim2_bw ? 64 : 32)) {
                fill_n = fill_pending;
                if (fill_n > total_out_bytes - produced) fill_n = total_out_bytes - produced;
                if (fill_n > 4096u) fill_n = 4096u;
                if (use_async_tx && fill_n > tx_target - tx_fill) fill_n = tx_target - tx_fill;
                fill_n &= ~3u;
                if (fill_n == 0u) { fill_pending = 0u; continue; }
            } else if (until < avail) {
                avail = until;
                capped = 1;
            }
        }
        uint32_t take = 0u;
        if (!fill_n) {
        uint32_t rem_samps = decim2_bw ? ((total_out_bytes - produced) << 1) : (total_out_bytes - produced);
        uint32_t avail_samps = avail >> 3;
        if (dma_frozen) {
            if (avail_samps < (decim2_bw ? 8u : 4u)) break;
        } else if (!capped && avail_samps < 512u && avail_samps < rem_samps) {
            st_spin++;
            if (++stalls > 100000u) break;
            continue;
        }
        stalls = 0u;
        take = avail_samps;
        if (take > rem_samps) take = rem_samps;
        if (take > DCF_TAKE) take = DCF_TAKE;   /* one DC fit per chunk */
        if (use_async_tx) {
            uint32_t slot_rem_out = tx_target - tx_fill;
            uint32_t slot_rem_in  = decim2_bw ? (slot_rem_out << 1) : slot_rem_out;
            if (take > slot_rem_in) take = slot_rem_in;
        }
        uint32_t contig_samps = (ring_len - rd_off) >> 3;
        if (take > contig_samps) take = contig_samps;
        take &= decim2_bw ? ~7u : ~3u;
        if (take == 0u) { rd_off = 0u; continue; }
        }

        const uint32_t *chunk_src = (const uint32_t *)(uintptr_t)(ring_base + rd_off);
        if (fill_n) {
            /* no ring read this pass */
        } else if (!dc_seeded && take >= 256u) {
            int32_t si = 0, sq = 0;
            for (uint32_t k = 0u; k < 256u; k++) {
                uint32_t w = chunk_src[k << 1];
                si += (int16_t)(w & 0xffffu);
                sq += (int16_t)(w >> 16);
            }
            int32_t dci = si >> 8, dcq = sq >> 8;
            fm_dc_i_q10 = dci << 10;
            fm_dc_q_q10 = dcq << 10;
            for (uint32_t k = 0u; k < 256u; k++) {
                uint32_t w = chunk_src[k << 1];
                int32_t di = (int16_t)(w & 0xffffu) - dci; if (di < 0) di = -di;
                int32_t dq = (int16_t)(w >> 16)     - dcq; if (dq < 0) dq = -dq;
                fm_env_sum += (uint32_t)(di + dq);
            }
            fm_env_cnt += 512u;
            dc_seeded = 1;
        } else if (!use_async_tx) {
            int32_t dci = fm_dc_i_q10 >> 10;
            int32_t dcq = fm_dc_q_q10 >> 10;
            uint32_t w = chunk_src[0];
            int32_t di = (int16_t)(w & 0xffffu) - dci; if (di < 0) di = -di;
            int32_t dq = (int16_t)(w >> 16)     - dcq; if (dq < 0) dq = -dq;
            fm_env_sum += (uint32_t)(di + dq);
            fm_env_cnt += 2u;
        }

        uint32_t *out_ptr32;
        if (use_async_tx) {
            if (g_tx_err) break;
            if (tx_fill == 0u) {
                uint32_t tw = 0u;
                while ((g_tx_wr - g_tx_rd) >= TX_RING_SLOTS) {
                    if (g_tx_err || ++tw > 1500u) break;
                    st_txfull++;
                    VTASK_DELAY(1);
                }
                if (g_tx_err || tw > 1500u) break;
            }
            uint32_t slot = tx_slot_seq & TX_RING_MASK;
            out_ptr32 = (uint32_t *)(g_fm_field + (slot * TX_SLOT_BYTES) + tx_fill);
        } else {
            out_ptr32 = dst32 + (produced >> 2);
        }

        uint32_t n_out;
        const uint32_t st_p0 = DWT_CYCCNT_REG;
        uint32_t dc_pack = 0u;
        if (!fill_n) {
            /* DC of this chunk; at a DC step only the samples before it are taken now */
            uint32_t cut = 0u;
            dc_pack = fm_update_dc_pack(chunk_src, take, &dcf, &fm_dc_i_q10, &fm_dc_q_q10,
                                        use_async_tx ? &live_mean_abs : NULL, &cut);
            if (cut) take = cut;
        }
        if (fill_n) {
            for (uint32_t k = 0u; k < (fill_n >> 2); k++) out_ptr32[k] = fill_word;
            n_out = fill_n;
            fill_pending -= fill_n;
        } else if (wide_lag2) {
            n_out = take >> 1;
            burst_pack_fm_i8_lag2(chunk_src, out_ptr32, take >> 3, &fm_prev_s, dc_pack);
        } else if (decim2_bw) {
            n_out = take >> 1;
            burst_pack_fm_i8_decim2_aa(chunk_src, out_ptr32, take >> 3, &fm_prev_s, &fm_prev_sum, dc_pack);
        } else {
            n_out = take;
            burst_pack_fm_i8_dc(chunk_src, out_ptr32, take >> 2, &fm_prev_s, dc_pack);
        }
        st_pack += DWT_CYCCNT_REG - st_p0;
        if (div_on && use_async_tx && !fill_n && live_mean_abs != 0u) {
            const uint32_t dnow = DWT_CYCCNT_REG;
            const uint32_t env  = live_mean_abs;
            const uint32_t cmask = (expected_ctl >> 16) & 0x0fu;
            const uint32_t cur  = (cmask & 0x0cu) ? ((cmask & 0x08u) ? 3u : 2u) : ((cmask & 0x02u) ? 1u : 0u);
            uint32_t to = 4u;
            if (!g_div_ready && dnow - g_div_t_c > g_div_hold_c) g_div_ready = 1u;
            if (g_div_exam) {
                if (dnow - g_div_t_c > 2496000u) {                 /* 4 ms: mask latched, envelope settled */
                    const uint32_t was = g_div_env[g_div_prev & 3u];
                    g_div_exam = 0u;
                    g_div_env[cur] = env;
                    if (!div_test && env * 8u < was * 7u) {
                        to = g_div_prev & 3u;                      /* worse than what we left: go back */
                        g_div_hold_c = 93600000u;                  /* 150 ms */
                        if (env * 2u < was) {                      /* far worse: look less often (max 32 s) */
                            if (g_div_scan_int < 32000u) g_div_scan_int <<= 1;
                        } else {
                            g_div_scan_int = 2000u;
                        }
                    } else {
                        g_div_hold_c   = div_test ? 62400000u : 18720000u;   /* 100 ms / 30 ms */
                        g_div_scan_int = 2000u;
                    }
                }
            } else {
                if (g_div_slow == 0u) g_div_slow = env << 6;
                else g_div_slow += env - (g_div_slow >> 6);
                g_div_env[cur] = env;
                if (g_div_ready) {
                    const uint32_t slow = g_div_slow >> 6;
                    const uint32_t tick = XTASK_GET_TICK();
                    uint32_t best = 4u, best_env = 0u, unk = 4u;
                    for (uint32_t k = 0u; k < 4u; k++) {
                        if (k == cur) continue;
                        if (g_div_env[k] == 0u) { if (unk == 4u) unk = k; }
                        else if (g_div_env[k] > best_env) { best_env = g_div_env[k]; best = k; }
                    }
                    if (g_div_scan_int == 0u) g_div_scan_int = 2000u;
                    if (unk < 4u) {
                        to = unk;                                               /* never seen: look once */
                    } else if (best < 4u && env * 4u < best_env * 3u) {
                        to = best;                                              /* another chain known better */
                    } else if (env * 5u < slow * 3u && best < 4u && best_env > env) {
                        to = best;                                              /* faded to < 60 % */
                    } else if (div_test || (div_scan && tick - g_div_scan_ms > g_div_scan_int)) {
                        g_div_scan_idx = (g_div_scan_idx + 1u) & 3u;            /* periodic look, round robin */
                        if (g_div_scan_idx == cur) g_div_scan_idx = (g_div_scan_idx + 1u) & 3u;
                        to = g_div_scan_idx;
                        g_div_scan_ms = tick;
                    }
                    if (to < 4u) { g_div_prev = cur; g_div_exam = 1u; }
                }
            }
            if (to < 4u) {
                expected_ctl = (expected_ctl & 0xfff0ffffu) | ((1u << to) << 16);
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;
                g_div_t_c   = dnow;
                g_div_ready = 0u;
                g_div_slow  = 0u;
                g_n_antsw++;
            }
        }
        rd_off += take << 3;
        if (rd_off >= ring_len) rd_off -= ring_len;
        produced += n_out;

        if (use_async_tx) {
            tx_fill += n_out;
            if (tx_fill >= tx_target) {
                uint32_t slot = tx_slot_seq & TX_RING_MASK;
                g_tx_len[slot] = tx_fill;
                __asm__ volatile("dmb sy\n\t" ::: "memory");
                tx_slot_seq++;
                g_tx_wr = tx_slot_seq;
                tx_fill = 0u;
                uint32_t rem_out = total_out_bytes - produced;
                tx_target = (rem_out >= tx_chunk_max) ? tx_chunk_max : rem_out;
            }
        }
    }

    g_last_stream_overruns = overruns;
    g_stream_stats[0] = DWT_CYCCNT_REG - st_cyc0;
    g_stream_stats[1] = st_pack;
    g_stream_stats[2] = g_st_tx_cyc - st_tx0;
    g_stream_stats[3] = g_st_tx_calls - st_txn0;
    g_stream_stats[4] = produced;
    g_stream_stats[5] = st_spin;
#ifdef TARGET_G3_1400
    g_stream_stats[6] = (st_txfull & 0xffffu) | ((g_usb_req_seen & 0xffu) << 16) | (g_usb_req_big_used << 24);
#else
    g_stream_stats[6] = st_txfull;
#endif
    g_stream_stats[7] = overruns;
    g_stream_stats[8] = g_warm_cont;
    g_stream_stats[9] = g_warm_snap;
    g_stream_stats[10] = g_snap_by_lag;
    g_stream_stats[11] = g_snap_by_time;
    g_stream_stats[12] = g_snap_last_lag;
    g_stream_stats[13] = g_snap_last_us;
    g_stream_stats[14] = g_snap_last_ms;
    g_stream_stats[15] = g_cont_max_lag;
    g_stream_stats[16] = g_gap_last[0];
    g_stream_stats[17] = g_gap_last[1];
    g_stream_stats[18] = g_gap_max[0];
    g_stream_stats[19] = g_gap_max[1];
    g_stream_stats[20] = g_gain_set_us;
    if (st_still_c > st_maxstill_c) st_maxstill_c = st_still_c;
    g_stream_stats[21] = st_maxgap_c;
    g_stream_stats[22] = st_maxstill_c;
    g_stream_stats[23] = (g_n_loopstall & 0x3ffu) | ((g_n_dmastill & 0x3ffu) << 10) | ((g_n_lap & 0xfffu) << 20);
    {   /* measured ring rate (bytes per 2^20 DWT cycles), 32-bit only: q1 = B / (C>>8), then the fraction */
        uint32_t meas = 0u;
        const uint32_t c8 = flow_cyc >> 8;
        if (keep_dma_warm && c8 > 20000u) {   /* > ~9 ms of steady flow */
            const uint32_t q1 = flow_bytes / c8, r1 = flow_bytes % c8;
            meas = (q1 << 12) + ((r1 << 12) / c8);
            if (meas > (rate_nom_q20 >> 1) && meas < (rate_nom_q20 << 1))
                g_rate_q20 = g_rate_q20 ? (g_rate_q20 - (g_rate_q20 >> 3) + (meas >> 3)) : meas;
        }
        g_stream_stats[24] = (g_n_ctlfix & 0xffffu) | ((g_n_antsw & 0xfffu) << 16) |
                             (((expected_ctl >> 16) & 0x0fu) << 28);
        g_stream_stats[25] = div_on ? (((g_div_env[0] >> 3) > 255u ? 255u : (g_div_env[0] >> 3)) |
                                       (((g_div_env[1] >> 3) > 255u ? 255u : (g_div_env[1] >> 3)) << 8) |
                                       (((g_div_env[2] >> 3) > 255u ? 255u : (g_div_env[2] >> 3)) << 16) |
                                       (((g_div_env[3] >> 3) > 255u ? 255u : (g_div_env[3] >> 3)) << 24))
                                    : g_ctl_seen;
        g_stream_stats[26] = g_n_fill;
        g_stream_stats[27] = st_fill_max;
        g_stream_stats[28] = (st_miss_min == 0xffffffffu) ? 0u : st_miss_min;   /* raw (unsnapped) estimate */
        (void)st_gap_per_min;
        g_stream_stats[29] = st_gap_per_max;
        g_stream_stats[30] = g_rate_q20;
        g_stream_stats[31] = meas;
    }
    g_tx_hold = 0;

    if (use_async_tx) {
        /* Guarantee exact hdr.len bytes on USB even on unexpected early break */
        if (!g_tx_err && (tx_fill > 0u || produced < total_out_bytes)) {
            if (tx_fill > 0u) {
                uint32_t slot = tx_slot_seq & TX_RING_MASK;
                g_tx_len[slot] = tx_fill;
                __asm__ volatile("dmb sy\n\t" ::: "memory");
                tx_slot_seq++;
                g_tx_wr = tx_slot_seq;
                tx_fill = 0u;
            }
            while (!g_tx_err && produced < total_out_bytes) {
                uint32_t tw = 0u;
                while ((g_tx_wr - g_tx_rd) >= TX_RING_SLOTS && !g_tx_err && tw < 1500u) {
                    VTASK_DELAY(1); tw++;
                }
                if (g_tx_err || tw >= 1500u) break;
                uint32_t rem = total_out_bytes - produced;
                if (rem > tx_chunk_max) rem = tx_chunk_max;
                uint32_t slot = tx_slot_seq & TX_RING_MASK;
                uint32_t *zp = (uint32_t *)(g_fm_field + (slot * TX_SLOT_BYTES));
                for (uint32_t k = 0u; k < (rem >> 2); k++) zp[k] = 0u;
                g_tx_len[slot] = rem;
                __asm__ volatile("dmb sy\n\t" ::: "memory");
                tx_slot_seq++;
                g_tx_wr = tx_slot_seq;
                produced += rem;
            }
        }
        if (keep_dma_warm && !g_tx_err && !dma_frozen && produced == total_out_bytes) {
            g_warm_ctl      = expected_ctl;
            g_warm_ring_base = ring_base;
            g_warm_cyc      = DWT_CYCCNT_REG;
            g_warm_tick     = XTASK_GET_TICK();
            g_warm_rd_off   = rd_off;
            g_warm_prev_s   = fm_prev_s;
            g_warm_prev_sum = fm_prev_sum;
            g_warm_dc_i     = fm_dc_i_q10;
            g_warm_dc_q     = fm_dc_q_q10;
            g_warm_mean_abs = (live_mean_abs == 0u) ? 1u :
                              ((live_mean_abs > 0xffffu) ? 0xffffu : live_mean_abs);
        } else {
            REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
            REG32(base + 0x38u) = 1u;
            __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
            g_warm_ctl = 0u;
        }
        /* Drain before returning: the stock usb0bulk10 driver must not see DEV_READ while the TX task is
         * inside DEV_WRITE (tried: concurrent read/write resets the AP within one stream). */
        uint32_t t_drain0 = XTASK_GET_TICK();
        uint32_t loop_ms = t_drain0 - t_field0;
        uint32_t dw = 0u;
        while (g_tx_rd != g_tx_wr && dw < 2000u) {
            if ((XTASK_GET_TICK() - t_drain0) < 3u) {
                __asm__ volatile("nop" ::: "memory");
            } else {
                VTASK_DELAY(1);
                dw++;
            }
        }
        uint32_t drain_ms = XTASK_GET_TICK() - t_drain0;
        g_t_drained = DWT_CYCCNT_REG;
        g_last_stream_overruns = ((loop_ms & 0xffu) << 24) | ((drain_ms & 0xffu) << 16) |
                                 (((max_avail >> 12) & 0x3ffu) << 6) | (overruns & 0x3fu);
        g_tx_dev = NULL;
        return;
    }

    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
    g_warm_ctl = 0u;

    uint32_t fm_mean_abs = (fm_env_cnt > 0u) ? (fm_env_sum / fm_env_cnt) : 0u;
    if (fm_mean_abs > 0xffffu) fm_mean_abs = 0xffffu;
    uint32_t max_avail_4k = (max_avail >> 12) & 0x3ffu;
    uint32_t status = ((fm_mean_abs & 0xffffu) << 16) | (max_avail_4k << 6) | (overruns & 0x3fu);
    struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_FIELD_FM, status, produced };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) >= 0 && produced > 0u) {
        uint32_t sc0 = DWT_CYCCNT_REG;
        (void)usb_send_all(dev, g_fm_field, produced);
        g_stream_stats[2] = DWT_CYCCNT_REG - sc0; /* sync send: pure DEV_WRITE cost for the field */
        g_stream_stats[3] = 1u;
    }
}

#ifdef TARGET_G3_1400
/* ---- Four receivers at once (CMD_IQ_STREAM_X4) ----
 * For a mask of three or four receivers the dump engine writes int8 I/Q of all four into each 8-byte
 * record, 15.36 M records/s at 10 MHz: 122.88 MB/s, one 1 ms subframe = 122880 B. The ring is a whole
 * number of subframes (else the engine pauses at every wrap) in the part of the dump area the stock
 * radio leaves alone at 10 and 20 MHz, 0x732f0000..0x733bffff, with the frame buffer right after it.
 * Records are copied into frames {X4_MAGIC, seq, records lost before this frame, records} and sent
 * through the widened USB pool. Uncached, every ring access is a ~30-cycle bus transaction and the
 * copy cannot keep up, so for the stream's duration the D-cache is switched on with MPU R13 making
 * only the ring and the frame buffer cacheable (2 MiB at 0x73200000, subregions 3..6). Stock code
 * keeps its own non-cacheable regions and never sees the cache. */
#define X4_SUBFRAME  122880u
#define X4_RING_BASE 0x732f0000u
#define X4_RING_LEN  (6u * X4_SUBFRAME)          /* to 0x733a4000 */
#define X4_FRAME_BUF 0x733a4000u                 /* 64 KiB, to 0x733b4000 */
/* The frame on the task's own stack when the firmware gave it one in DTCM: stores there take a cycle and nothing
 * of the 8 KiB D-cache, the USB driver copies from there much faster, and no cache lines need cleaning */
#define X4_FAST_LEN 32768u
static uint8_t *g_x4_fast;
#define X4_MAGIC     0x31463458u                 /* "X4F1" */
/* Receiver 0's tick counter: it runs while a receive window is open and stands still between two */
#define X4_RX_TICKS0 0x520410b8u
/* The radio takes the receivers and the dump's mask when it prepares a window, and the next window is
 * already prepared while one is open: one held too early keeps the old setting for the whole stream
 * (receivers twice in a record, half the samples lost). So the stream starts after two windows have
 * closed, each seen by the counter standing still for 3 ms; at most X4_WIN_MS. */
#define X4_WIN_MS    600u
/* Read only, for the stats at the end: each receiver's mean I^2 + Q^2 over the last window (its counter runs
 * also when its radio chip is off, the power does not), and the radio code word that limits the number of
 * receivers on another firmware (there: 0xfe1ff7fb). */
#define X4_RX_POWER(i) (0x52041038u + 0x1000u * (i))
#define X4_RX_LIMIT    0x7302f8a8u
/* At 20 MHz (bandwidth code 5) the radio's code limits the receivers it writes to two: in a record for four, each of
 * them twice, at 30.72 M records/s. For the stream the call that limits them is replaced by one that keeps the number
 * as configured (all four), and put back after it; the radio takes it with the next window but one, which the wait
 * after the arm covers. Two records are averaged into one: 15.36 M records/s, as at 10 MHz. */
#define X4_SCAN_SLOT0_A    0x71286ab0u        /* bw << 16 | channel */
#define X4_RX_LIMIT_STOCK  0xfe1ff7fbu        /* bl limit */
#define X4_RX_LIMIT_ALL    0xbf004608u        /* mov r0, r1; nop */
/* The radio's O4 search keeps running in analog mode: it turns receivers on and off from window to window and
 * stops the receiver for whole milliseconds. For the stream one branch of it is sent to its own "keep listening"
 * exit (held), once the radio is on the channel and bandwidth asked for; released at the end. Only if the
 * firmware has the word we know, else nothing is written. */
#define X4_SEARCH_BR       0x7302a690u
#define X4_SEARCH_STOCK    0xe027e146u
#define X4_SEARCH_HOLD     0xe11ae11bu
#define X4_RF_CUR_NF       0x71248f7cu        /* what the radio is tuned to, as X4_SCAN_SLOT0_A asks for it */
/* Four receivers make clean records only with all of them in one path mode. The mode is the whole part of a delay the
 * radio's start-up I/Q calibration measures (about 4 samples), the rest a 4-tap filter; it follows the sign of a tiny
 * offset, so it differs between receivers and starts. A mode 3 receiver is moved to mode 2 with its filter one tap
 * later: the same delay. Into the calibration result too, which the firmware copies into the table again; a radio
 * start brings the calibration back. Taken with the next window but one, which the wait after the arm covers. */
#define X4_CAL_MODE(a)     (0x7120eb50u + 2u * 0x70u + (a) * 0x1cu)
#define X4_CAL_RESULT(a)   (0x73194b30u + (a) * 0x24u)

/* returns bits 0..3: receivers moved to mode 2; bits 8..15: each receiver's mode before, 2 bits */
static uint32_t x4_cal_align(void)
{
    uint32_t moved = 0u, modes = 0u;
    for (uint32_t i = 0u; i < 4u; i++) {
        const uint32_t e = REG32(X4_CAL_MODE(i));
        modes |= ((e >> 16) & 3u) << (8u + 2u * i);
        if ((e & 0xffffu) || ((e >> 16) & 0xffu) != 3u) continue;    /* not calibrated, or mode 2 already */
        const uint32_t w1 = REG32(X4_CAL_MODE(i) + 4u), w2 = REG32(X4_CAL_MODE(i) + 8u);
        const int32_t c0 = (int16_t)(w1 & 0xffffu), c1 = (int16_t)(w1 >> 16), c2 = (int16_t)(w2 & 0xffffu), c3 = (int16_t)(w2 >> 16);
        const int32_t t3 = c2 + c3;
        if (t3 > 511 || t3 < -512) continue;
        const uint32_t r = X4_CAL_RESULT(i);
        if ((REG32(r + 0x90u) & 0xffu) == 3u && REG32(r + 0xb0u)) {
            REG32(r + 0x90u) = (REG32(r + 0x90u) & ~0xffu) | 2u;
            REG32(r + 0x94u) = 0u;
            REG32(r + 0x98u) = (uint32_t)c0;
            REG32(r + 0x9cu) = (uint32_t)c1;
            REG32(r + 0xa0u) = (uint32_t)t3;
        }
        REG32(X4_CAL_MODE(i) + 4u) = (uint32_t)c0 << 16;
        REG32(X4_CAL_MODE(i) + 8u) = ((uint32_t)c1 & 0xffffu) | (uint32_t)t3 << 16;
        REG32(X4_CAL_MODE(i)) = (e & ~0xff0000u) | 2u << 16;
        moved |= 1u << i;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return moved | modes;
}
#define MPU_CTRL     0xe000ed94u
#define SCB_CCSIDR   0xe000ed80u
#define SCB_CSSELR   0xe000ed84u
#define SCB_DCISW    0xe000ef60u
#define SCB_DCCMVAC  0xe000ef68u
#define SCB_DCCISW   0xe000ef74u

static void x4_dcache_all(uint32_t reg)            /* DCISW or DCCISW on every set and way */
{
    REG32(SCB_CSSELR) = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t id = REG32(SCB_CCSIDR);
    const uint32_t sets = (id >> 13) & 0x7fffu, ways = (id >> 3) & 0x3ffu;
    for (uint32_t st = 0u; st <= sets; st++)
        for (uint32_t w = 0u; w <= ways; w++) REG32(reg) = (st << 5) | (w << 30);
    __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
}

/* On only if region 13 is free and the MPU has no background region (which would make stock's
 * unmapped RAM cacheable). Returns whether the cache is on. */
static int x4_cache(int on)
{
    if (on) {
        REG32(MPU_RNR) = 13u;
        __asm__ volatile("dsb sy" ::: "memory");
        if ((REG32(MPU_RASR) & 1u) || (REG32(MPU_CTRL) & 4u) || (REG32(SCB_CCR_ADDR) & (1u << 16))) {
            REG32(MPU_RNR) = 12u;
            return 0;
        }
    }
    __asm__ volatile("cpsid i" ::: "memory");
    if (!on && (REG32(SCB_CCR_ADDR) & (1u << 16))) {
        REG32(SCB_CCR_ADDR) &= ~(1u << 16);
        __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
        x4_dcache_all(SCB_DCCISW);                   /* write back, drop everything */
    }
    REG32(MPU_RNR)  = 13u;
    REG32(MPU_RBAR) = 0x73200000u | 0x10u | 13u;
    /* XN, AP=3 RW, TEX=1 C=1 B=1 (Normal write-back), subregions 0,1,2,7 off, SIZE=20 (2 MiB), EN */
    REG32(MPU_RASR) = on ? 0x130b8729u : 0u;
    REG32(MPU_RNR)  = 12u;
    __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
    if (on) {
        x4_dcache_all(SCB_DCISW);                    /* contents undefined until invalidated */
        REG32(SCB_CCR_ADDR) |= (1u << 16);
        __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
    }
    __asm__ volatile("cpsie i" ::: "memory");
    return on;
}

/* pairs of records in, one record out each: the bytes of the two halved and added (signed) */
static void x4_copy_avg(const uint32_t *src, uint32_t *dst, uint32_t pairs)
{
    for (uint32_t i = 0u; i < pairs; i++) {
        const uint32_t a0 = src[0], a1 = src[1], b0 = src[2], b1 = src[3];
        uint32_t o0, o1;
        __asm__("shadd8 %0, %1, %2" : "=r"(o0) : "r"(a0), "r"(b0));
        __asm__("shadd8 %0, %1, %2" : "=r"(o1) : "r"(a1), "r"(b1));
        dst[0] = o0; dst[1] = o1;
        src += 4; dst += 2;
    }
}

static void x4_copy(const uint32_t *src, uint32_t *dst, uint32_t words)   /* words % 8 == 0 */
{
    while (words) {
        uint32_t a, b, c, d, e, f, g, h;
        __asm__ volatile("pld [%0, #256]" :: "r"(src));
        a = src[0]; b = src[1]; c = src[2]; d = src[3]; e = src[4]; f = src[5]; g = src[6]; h = src[7];
        src += 8;
        dst[0] = a; dst[1] = b; dst[2] = c; dst[3] = d; dst[4] = e; dst[5] = f; dst[6] = g; dst[7] = h;
        dst += 8; words -= 8u;
    }
}

/* Headers of frames sent without the copy: the controller reads them after the call returns, so each keeps its own
 * slot until the pool's five requests have long come back */
static uint32_t g_x4_hdr[16][8] __attribute__((aligned(32)));

static int x4_zc_send(void *dev, const uint8_t *src, uint32_t len)
{
    uint32_t retries = 0u;
    while (len > 0u) {
        const int k = usb_zc_write(dev, src, len, 65536u);
        if (k > 0) { src += k; len -= (uint32_t)k; retries = 0u; }
        else if (k < 0 || ++retries > 500u) return -1;
    }
    return 0;
}

/* The second core combines the four receivers when its image is loaded (cpfuse/, s2_rf_switch.sh): a job of up to
 * 1024 samples through the mailbox, the combined I/Q (Im << 16 | Re) into one of X4F_BUFS frame buffers above the
 * ring, sent from there without a copy. The core's data cache stays off here: the mailbox and output are read
 * straight from RAM. */
#include "cpfuse/cp_fuse.h"
#define X4F_N     4096u                       /* samples a frame: 16 KiB */
#define X4F_BUFS  6u                          /* frames on their way: more than the USB pool has requests */
#define X4F_JOB   ((volatile struct cpf_job *)(uintptr_t)CPF_MAILBOX)

static int x4f_job(uint32_t pos, uint32_t ring_n, uint32_t stride_w, uint32_t out, uint32_t reset, uint32_t cpt)
{
    volatile struct cpf_job *j = X4F_JOB;
    j->ring = X4_RING_BASE; j->ring_n = ring_n; j->position = pos; j->count = 1024u;
    j->stride = stride_w; j->reset = reset; j->out = out; j->active = 1u;
    const uint32_t req = j->request + 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    j->request = req;
    __asm__ volatile("dsb sy\n\tsev" ::: "memory");
    const uint32_t t0 = DWT_CYCCNT_REG;
    while (j->done != req)
        if (DWT_CYCCNT_REG - t0 > cpt) return -1;     /* a job takes ~50 us; a millisecond means the core is gone */
    return j->error ? -1 : 0;
}

static void run_iq_stream_x4(void *dev, uint32_t frames, uint32_t ant_mask, uint32_t n, uint32_t zc_req)
{
    stop_warm_dma_if_active();
    live_search_release();
    const uint32_t base = get_live_dump_base();
    ant_mask &= 0x0fu;
    if (ant_mask == 0u || popcount4(ant_mask) < 3u) ant_mask = 0x0fu;
    /* A frame goes out as one request of the widened USB pool: it has to fit one buffer, with room to
     * spare (a frame filling the whole buffer costs a second, short transfer) */
    /* a3 bit 0: the records straight from the ring (no copy), the header as a transfer of its own; then a frame
     * is the pool buffer exactly and the ring a whole number of frames */
    const uint32_t n_max_copy = ((USB_REQ_BIG_SZ - 512u - 16u) / 8u) & ~3u;
    const uint32_t n_max = (zc_req & 1u) ? 65536u / 8u : n_max_copy;
    /* a3 bit 3: combined on the second core; refused (n = 0 in the reply) when its image is not running */
    const int fused = (zc_req & 8u) != 0u;
    if (fused) { n = X4F_N; zc_req |= 1u; }
    if (n == 0u) n = 3000u;
    if (n > n_max) n = n_max;
    n &= ~3u;                                       /* whole 32-byte lines */
    if (frames == 0u) frames = 256u;
    wait_g3_rx_active(1500u);
    const uint32_t x4_bw = REG32(X4_SCAN_SLOT0_A) >> 16;
    const uint32_t stride = (x4_bw == 5u) ? 2u : 1u;          /* ring records a record sent */
    const int zc = fused || ((zc_req & 1u) && stride == 1u && (X4_RING_LEN % (n * 8u)) == 0u);
    if (fused && X4F_JOB->ready != CPF_READY) {
        struct odji_rsp nh = { ODJI_MAGIC, CMD_IQ_STREAM_X4, 0u, 0u };
        usb_send_all(dev, (const uint8_t *)&nh, sizeof(nh));
        return;
    }
    if (!zc && n > n_max_copy) n = n_max_copy;
    const uint32_t need = n * 8u, frame_bytes = 16u + need;
    const uint32_t rneed = need * stride;                     /* ring bytes a frame */
    const uint32_t x4_swapped = (x4_bw == 5u && REG32(X4_RX_LIMIT) == X4_RX_LIMIT_STOCK) ? 1u : 0u;
    uint32_t x4_lim_seen = 0u;
    if (x4_swapped) {
        REG32(X4_RX_LIMIT) = X4_RX_LIMIT_ALL;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    const uint32_t x4_cal = x4_cal_align();
    uint32_t x4_held = 0u;
    if (REG32(X4_SEARCH_BR) == X4_SEARCH_STOCK) {
        uint32_t ms = 0u;
        while (((REG32(X4_RF_CUR_NF) ^ REG32(X4_SCAN_SLOT0_A)) & 0x00ffffffu) != 0u && ms < 600u) { VTASK_DELAY(1); ms++; }
        if (((REG32(X4_RF_CUR_NF) ^ REG32(X4_SCAN_SLOT0_A)) & 0x00ffffffu) == 0u) {
            if (ms > 3u) VTASK_DELAY(35);
            REG32(X4_SEARCH_BR) = X4_SEARCH_HOLD;
            __asm__ volatile("dsb sy" ::: "memory");
            x4_held = 1u;
        }
    }

    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    VTASK_DELAY(2);
    REG32(base + 0x38u) = 0u;
    REG32(base + 0x20u) = 0x55aau;
    REG32(base + 0x24u) = 0x00103100u;
    REG32(base + 0x28u) = X4_RING_LEN;
    REG32(base + 0x2cu) = X4_RING_BASE;
    (void)REG32(base + 0x5cu);
    REG32(base + 0x5cu) = 0u;
    REG32(base + 0x30u) = 1u;
    __asm__ volatile("isb sy\n\tdsb sy" ::: "memory");
    REG32(base + 0x30u) = 0u;
    const uint32_t ctl = 1u | (1u << 8) | (ant_mask << 16);
    REG32(L1C_RXDFE_DUMP_CTL + 0x04u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x08u) = 0xffffu;
    REG32(L1C_RXDFE_DUMP_CTL + 0x0cu) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x10u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x14u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x20u) = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = ctl;
    uint32_t wr = 0u;
    for (uint32_t w = 0u; w < 100u; w++) {
        wr = REG32(base + 0x5cu);
        if (wr >= X4_RING_BASE && wr < X4_RING_BASE + X4_RING_LEN) break;
        VTASK_DELAY(1);
    }
    {
        uint32_t was = REG32(X4_RX_TICKS0), still = 0u, closed = 0u;
        for (uint32_t ms = 0u; ms < X4_WIN_MS && closed < 2u; ms++) {
            VTASK_DELAY(1);
            const uint32_t t = REG32(X4_RX_TICKS0);
            if (t != was) still = 0u;
            else if (++still == 3u) closed++;
            was = t;
        }
        for (uint32_t w = 0u; w < 100u; w++) {
            wr = REG32(base + 0x5cu);
            if (wr >= X4_RING_BASE && wr < X4_RING_BASE + X4_RING_LEN) break;
            VTASK_DELAY(1);
        }
    }

    usb_tx_pool_upgrade(dev);
    struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_STREAM_X4, n, frames * (fused ? 16u + n * 4u : frame_bytes) + 64u };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) goto x4_stop;
    {
        REG32(0xE000EDFCu) |= (1u << 24);           /* DEMCR.TRCENA */
        REG32(0xE0001000u) |= 1u;                   /* DWT_CTRL.CYCCNTENA */
        /* core cycles in one tick: the wait for a frame is timed in them */
        VTASK_DELAY(1);
        uint32_t cpt = DWT_CYCCNT_REG;
        VTASK_DELAY(1);
        cpt = DWT_CYCCNT_REG - cpt;
        if (cpt < 100000u || cpt > 2000000u) cpt = 600000u;
        const int cached = zc ? 0 : x4_cache(1);    /* without the copy the core never reads the ring */
        const int fastbuf = g_x4_fast && frame_bytes <= X4_FAST_LEN;
        uint8_t *const buf = fastbuf ? g_x4_fast : (uint8_t *)(uintptr_t)X4_FRAME_BUF;
        uint32_t rd = (wr - X4_RING_BASE) & ~31u;
        if (zc && !fused) rd -= rd % rneed;         /* frames on the ring's own grid: none crosses the wrap */
        uint32_t sent = 0u, lost = 0u, lost_all = 0u, max_back = 0u;
        uint32_t stalls = 0u, run = 0u, spins = 0u, copy_cyc = 0u, usb_cyc = 0u, ok = 1u;
        const uint32_t c_start = DWT_CYCCNT_REG;
        uint32_t pw0 = 0u, pw1 = 0u, pw2 = 0u, pw3 = 0u, pw_n = 0u;   /* scalars: an array would be cleared by memset */
        const uint32_t tk0_a = REG32(X4_RX_TICKS0), tk2_a = REG32(X4_RX_TICKS0 + 0x2000u);
        while (sent < frames) {
            if (REG32(L1C_RXDFE_DUMP_CTL + 0x00u) != ctl) REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = ctl;
            wr = REG32(base + 0x5cu);
            if (wr < X4_RING_BASE || wr >= X4_RING_BASE + X4_RING_LEN) {
                VTASK_DELAY(1);
                if (++stalls > 500u) { ok = 0u; break; }
                continue;
            }
            /* the distance from the read offset, from the pointer as it is now (never accumulated) */
            const uint32_t wo = (wr - X4_RING_BASE) & ~31u;
            uint32_t avail = (wo >= rd) ? (wo - rd) : (X4_RING_LEN - rd + wo);
            if (avail > max_back) max_back = avail;
            /* about to be lapped: keep a quarter, count the rest. Without the copy up to five frames are still to be
             * read by the controller behind rd, so the margin starts at half the ring */
            if (avail > (zc ? X4_RING_LEN / 2u : (X4_RING_LEN * 3u) / 4u)) {
                uint32_t nrd = (wo + X4_RING_LEN - X4_RING_LEN / 4u) % X4_RING_LEN;
                if (zc && !fused) nrd -= nrd % rneed;
                const uint32_t navail = (wo >= nrd) ? (wo - nrd) : (X4_RING_LEN - nrd + wo);
                lost += (avail - navail) / (8u * stride);
                rd = nrd;
                avail = navail;
            }
            /* At least every 16 frames the task sleeps: one that never does gets the radio reset after a
             * few seconds. A sleep lasts until the next tick, up to a whole millisecond of ring (5 frames),
             * so a frame that is nearly in is waited for here instead, a few times in a row at most. */
            if (run >= 16u) {
                run = 0u; spins = 0u;
                VTASK_DELAY(1);
                continue;
            }
            if (avail < rneed) {
                const uint32_t left = ((((rneed - avail) >> 6) * (cpt / (X4_SUBFRAME / 4096u))) >> 6) / stride;  /* cycles */
                if (spins < 4u && left < (cpt * 3u) / 8u) {
                    spins++;
                    const uint32_t t0 = DWT_CYCCNT_REG;
                    while (DWT_CYCCNT_REG - t0 < left + 64u) { }
                } else {
                    spins = 0u; run = 0u;
                    VTASK_DELAY(1);
                    if (++stalls > 500u) { ok = 0u; break; }
                }
                continue;
            }
            spins = 0u;
            stalls = 0u;
            run++;
            const uint32_t c0 = DWT_CYCCNT_REG;
            if (fused) {
                /* rd is on 32 bytes, so the sample position on 4 */
                const uint32_t rec_w = 2u * stride, ring_n = X4_RING_LEN / (8u * stride);
                const uint32_t fb = CPF_OUT + (sent % X4F_BUFS) * (X4F_N * 4u);
                uint32_t pos = rd / (8u * stride);
                for (uint32_t k = 0u; k < n; k += 1024u) {
                    if (x4f_job(pos, ring_n, rec_w, fb + k * 4u, sent == 0u && k == 0u, cpt) < 0) { ok = 0u; break; }
                    pos += 1024u; if (pos >= ring_n) pos -= ring_n;
                }
                if (!ok) break;
                rd += rneed; if (rd >= X4_RING_LEN) rd -= X4_RING_LEN;
                uint32_t *zh = g_x4_hdr[sent & 15u];
                zh[0] = X4_MAGIC; zh[1] = sent; zh[2] = lost; zh[3] = n;
                lost_all += lost; lost = 0u;
                const uint32_t z1 = DWT_CYCCNT_REG;
                copy_cyc += z1 - c0;
                if (((sent == 0u || zh[2] != 0u) && x4_zc_send(dev, (const uint8_t *)zh, 16u) < 0) ||
                    x4_zc_send(dev, (const uint8_t *)(uintptr_t)fb, n * 4u) < 0) { ok = 0u; break; }
                usb_cyc += DWT_CYCCNT_REG - z1;
            } else if (zc) {
                uint32_t *zh = g_x4_hdr[sent & 15u];
                zh[0] = X4_MAGIC; zh[1] = sent; zh[2] = lost; zh[3] = n;
                lost_all += lost; lost = 0u;
                __asm__ volatile("dsb sy" ::: "memory");
                const uint32_t z1 = DWT_CYCCNT_REG;
                copy_cyc += z1 - c0;
                if (((sent == 0u || zh[2] != 0u) && x4_zc_send(dev, (const uint8_t *)zh, 16u) < 0) ||
                    x4_zc_send(dev, (const uint8_t *)(uintptr_t)(X4_RING_BASE + rd), need) < 0) { ok = 0u; break; }
                rd += rneed; if (rd >= X4_RING_LEN) rd -= X4_RING_LEN;
                usb_cyc += DWT_CYCCNT_REG - z1;
            } else {
            uint32_t first = X4_RING_LEN - rd;
            if (first > rneed) first = rneed;
            if (cached) {
                dcache_invalidate_range(X4_RING_BASE + rd, first);
                if (first < rneed) dcache_invalidate_range(X4_RING_BASE, rneed - first);
            }
            if (stride == 1u) {
                x4_copy((const uint32_t *)(uintptr_t)(X4_RING_BASE + rd), (uint32_t *)(void *)(buf + 16u), first >> 2);
                if (first < need)
                    x4_copy((const uint32_t *)(uintptr_t)X4_RING_BASE, (uint32_t *)(void *)(buf + 16u + first), (need - first) >> 2);
            } else {
                x4_copy_avg((const uint32_t *)(uintptr_t)(X4_RING_BASE + rd), (uint32_t *)(void *)(buf + 16u), first >> 4);
                if (first < rneed)
                    x4_copy_avg((const uint32_t *)(uintptr_t)X4_RING_BASE, (uint32_t *)(void *)(buf + 16u + first / 2u),
                                (rneed - first) >> 4);
            }
            rd += rneed; if (rd >= X4_RING_LEN) rd -= X4_RING_LEN;
            uint32_t *fh = (uint32_t *)(void *)buf;
            fh[0] = X4_MAGIC; fh[1] = sent; fh[2] = lost; fh[3] = n;
            lost_all += lost; lost = 0u;
            if (cached && !fastbuf) {
                for (uint32_t a = (uint32_t)(uintptr_t)buf; a < (uint32_t)(uintptr_t)buf + frame_bytes; a += 32u)
                    REG32(SCB_DCCMVAC) = a;
                __asm__ volatile("dsb sy" ::: "memory");
            }
            const uint32_t c1 = DWT_CYCCNT_REG;
            copy_cyc += c1 - c0;
            if (usb_send_all(dev, buf, frame_bytes) < 0) { ok = 0u; break; }
            usb_cyc += DWT_CYCCNT_REG - c1;
            }
            sent++;
            if ((sent & 63u) == 0u) {
                pw0 += (REG32(X4_RX_POWER(0)) & 0xffffffu) >> 6; pw1 += (REG32(X4_RX_POWER(1)) & 0xffffffu) >> 6;
                pw2 += (REG32(X4_RX_POWER(2)) & 0xffffffu) >> 6; pw3 += (REG32(X4_RX_POWER(3)) & 0xffffffu) >> 6;
                pw_n++;
            }
        }
        const uint32_t all_cyc = DWT_CYCCNT_REG - c_start;
        if (fused) X4F_JOB->active = 0u;
        if (zc) { VTASK_DELAY(2); usb_zc_restore(dev); }
        x4_cache(0);
        REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
        REG32(base + 0x38u) = 1u;
        __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
        x4_lim_seen = REG32(X4_RX_LIMIT);
        if (x4_held && REG32(X4_SEARCH_BR) == X4_SEARCH_HOLD) {
            REG32(X4_SEARCH_BR) = X4_SEARCH_STOCK;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (x4_swapped && REG32(X4_RX_LIMIT) == X4_RX_LIMIT_ALL) {
            REG32(X4_RX_LIMIT) = X4_RX_LIMIT_STOCK;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (ok) {
            const uint32_t pn = pw_n ? pw_n : 1u;
            uint32_t st[16] = { 0x53544158u /* "XATS" */, sent, lost_all, all_cyc, copy_cyc, usb_cyc, max_back,
                                (uint32_t)cached | ((uint32_t)fastbuf << 1) | ((uint32_t)zc << 2),
                                pw0 / pn, pw1 / pn, pw2 / pn, pw3 / pn,
                                REG32(X4_RX_TICKS0) - tk0_a, x4_cal,
                                x4_lim_seen, ctl | (x4_bw << 24) | (x4_swapped << 28) | (x4_held << 29) };
            usb_send_all(dev, (const uint8_t *)st, sizeof(st));
        }
        return;
    }
x4_stop:
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
    if (x4_held && REG32(X4_SEARCH_BR) == X4_SEARCH_HOLD) {
        REG32(X4_SEARCH_BR) = X4_SEARCH_STOCK;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if (x4_swapped && REG32(X4_RX_LIMIT) == X4_RX_LIMIT_ALL) {
        REG32(X4_RX_LIMIT) = X4_RX_LIMIT_STOCK;
        __asm__ volatile("dsb sy" ::: "memory");
    }
}
#endif

/* Zero-copy continuous raw 16-bit I/Q DMA streamer (CMD_IQ_STREAM_RAW) */

static void run_iq_stream_raw(void *dev, uint32_t total_out_bytes, uint32_t ant_mask,
                              uint32_t bw_code, uint32_t tap_sel)
{
    stop_warm_dma_if_active();
    uint32_t base = get_live_dump_base();
    if (total_out_bytes == 0u) total_out_bytes = 0x00090000u; /* 576 KiB clean Mode A snapshot default */
    ant_mask &= 0x0fu;                                        /* RXDFE0..RXDFE3 only */
    if (ant_mask == 0u)        ant_mask        = 0x04u;       /* ANT2 single-ant default */
    uint32_t tap = (tap_sel == 2u) ? 0u : 1u;

    const uint32_t n_chains     = popcount4(ant_mask);
    const uint32_t sample_bytes = n_chains * 4u;              /* 4/8/12/16 B per clean output sample set */
    const uint32_t align_bytes  = (n_chains == 3u) ? 192u : 64u;
    total_out_bytes = (total_out_bytes / sample_bytes) * sample_bytes;
    if (total_out_bytes == 0u) {
        struct odji_rsp err_hdr = { ODJI_MAGIC, CMD_IQ_STREAM_RAW, 0xe0000004u, 0u };
        usb_send_all(dev, (const uint8_t *)&err_hdr, sizeof(err_hdr));
        return;
    }

#ifdef TARGET_G3_1400
    if (bw_code == 4u || bw_code == 5u) (void)set_bw_code(bw_code);
    wait_g3_rx_active(1500u);
#else
    if (bw_code >= 1u && bw_code <= 6u) (void)set_bw_code(bw_code);
#endif

    const uint32_t ring_base = IQ_DUMP_DST;
    uint32_t ring_len = (IQ_DUMP_MAX < 0x00180000u) ? IQ_DUMP_MAX : 0x00180000u;
    if (n_chains == 3u) ring_len = (ring_len / 192u) * 192u;

    /* Hardware-verified 64-bit DMA beat format:
     *  - 1-ant (0x04 or 0x08): 8 B/sample = [ACTIVE_IQ, 0x00000000] -> 2x compaction to 4 B/sample
     *  - 2-ant (0x0c):        16 B/sample = [A2[k], A3[k-1], A2[k], A3[k]] -> 2x compaction to [A2[k], A3[k]]
     */
    const int compact_1ant = (n_chains == 1u) ? 1 : 0;
    const int compact_2ant = (ant_mask == 0x0cu) ? 1 : 0;
    const uint32_t hw_stride = compact_2ant ? 16u : (compact_1ant ? 8u : sample_bytes);
    const uint32_t dma_bytes_needed = (compact_1ant || compact_2ant) ? (total_out_bytes * 2u) : total_out_bytes;

    uint32_t old_wr = REG32(base + 0x5cu);

    /* Arm the DMA capture engine (stock sequence). */
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    VTASK_DELAY(2);
    REG32(base + 0x38u) = 0u;
    REG32(base + 0x20u) = 0x55aau;
    REG32(base + 0x24u) = (tap ? 0x00103100u : 0x00123100u);
    REG32(base + 0x28u) = ring_len;
    REG32(base + 0x2cu) = ring_base;
    (void)REG32(base + 0x5cu);
    REG32(base + 0x5cu) = 0u;
    REG32(base + 0x30u) = 1u;
    __asm__ volatile("isb sy\n\tdsb sy\n\t" ::: "memory");
    REG32(base + 0x30u) = 0u;

    const uint32_t expected_ctl = 1u | (tap << 8) | (ant_mask << 16);
    REG32(L1C_RXDFE_DUMP_CTL + 0x04u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x08u) = 0xffffu;
    REG32(L1C_RXDFE_DUMP_CTL + 0x0cu) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x10u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x14u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x20u) = 0u;
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;

    /* Wait for DMA write pointer to ACTUALLY move inside the ring (ignore stale old_wr). */
    uint32_t start_wr = 0u;
    int dma_started = 0;
    for (uint32_t w = 0u; w < 200u; w++) {
        uint32_t cur = REG32(base + 0x5cu);
        uint32_t dsf = (REG32(L1C_RXDFE_DUMP_CTL + 0x10u) >> 16) & 0xffffu;
        if (cur >= ring_base && cur < ring_base + ring_len && (cur != old_wr || dsf > 0u)) {
            start_wr = cur;
            dma_started = 1;
            break;
        }
        VTASK_DELAY(1);
    }
    if (!dma_started) {
        struct odji_rsp err_hdr = { ODJI_MAGIC, CMD_IQ_STREAM_RAW, 0xe0000005u, 0u };
        usb_send_all(dev, (const uint8_t *)&err_hdr, sizeof(err_hdr));
        goto stop_raw;
    }

    uint32_t t0 = XTASK_GET_TICK();
    struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_STREAM_RAW, t0, total_out_bytes };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) goto stop_raw;

    /* ---- Mode A: drop-free snapshot (capture-then-drain) when dma_bytes_needed fits the ring ---- */
    const uint32_t snap_limit = ring_len - 32768u;           /* 32 KiB headroom before wrap */
    if (dma_bytes_needed <= snap_limit) {
        uint32_t prev_off = start_wr - ring_base;
        uint32_t filled   = 0u;
        uint32_t stalls   = 0u;
        while (filled < dma_bytes_needed) {
            if (REG32(L1C_RXDFE_DUMP_CTL + 0x00u) != expected_ctl)
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;      /* re-assert if a bg task clobbered it */
            uint32_t wr = REG32(base + 0x5cu);
            if (wr < ring_base || wr >= ring_base + ring_len) {
                VTASK_DELAY(1);
                if (++stalls > 500u) break;
                continue;
            }
            uint32_t cur_off = wr - ring_base;
            uint32_t delta = (cur_off >= prev_off) ? (cur_off - prev_off)
                                                   : (ring_len - prev_off + cur_off);
            prev_off = cur_off;
            if (delta == 0u) { VTASK_DELAY(1); if (++stalls > 500u) break; continue; }
            stalls = 0u;
            filled += delta;
        }
        /* Stop DMA BEFORE draining so USB reads completely frozen memory. */
        REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
        REG32(base + 0x38u) = 1u;
        __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
        VTASK_DELAY(1);

        /* Drain the exact newest contiguous dma_bytes_needed ending at end_off. */
        uint32_t end_wr  = REG32(base + 0x5cu);
        uint32_t end_off = (end_wr >= ring_base && end_wr < ring_base + ring_len)
                               ? (end_wr - ring_base) : prev_off;
        end_off = (end_off / hw_stride) * hw_stride;
        uint32_t rd_off = (end_off + ring_len - dma_bytes_needed) % ring_len;
        dcache_invalidate_ring(ring_base, ring_len, rd_off, dma_bytes_needed);
        uint32_t out_sent = 0u;

        while (out_sent < total_out_bytes) {
            uint32_t rem   = total_out_bytes - out_sent;
            uint32_t chunk = rem < sizeof(g_stream_buf) ? rem : (uint32_t)sizeof(g_stream_buf);
            if (compact_1ant) {
                chunk &= ~3u;
                uint32_t nwords = chunk >> 2;
                uint32_t *dst = (uint32_t *)g_stream_buf;
                for (uint32_t k = 0u; k < nwords; k++) {
                    dst[k] = *(const volatile uint32_t *)(uintptr_t)(ring_base + rd_off);
                    rd_off += 8u;
                    if (rd_off >= ring_len) rd_off -= ring_len;
                }
                if (usb_send_all(dev, g_stream_buf, chunk) < 0) break;
            } else if (compact_2ant) {
                chunk &= ~7u;
                uint32_t npairs = chunk >> 3;
                uint32_t *dst = (uint32_t *)g_stream_buf;
                for (uint32_t k = 0u; k < npairs; k++) {
                    const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)(ring_base + rd_off);
                    dst[2u * k]      = src[2]; /* A2[k] */
                    dst[2u * k + 1u] = src[3]; /* A3[k] */
                    rd_off += 16u;
                    if (rd_off >= ring_len) rd_off -= ring_len;
                }
                if (usb_send_all(dev, g_stream_buf, chunk) < 0) break;
            } else {
                uint32_t contig = ring_len - rd_off;
                if (chunk > contig) chunk = contig;
                dcache_invalidate_range(ring_base + rd_off, chunk);
                if (usb_send_all(dev, (const uint8_t *)(uintptr_t)(ring_base + rd_off), chunk) < 0) break;
                rd_off += chunk;
                if (rd_off >= ring_len) rd_off = 0u;
            }
            out_sent += chunk;
        }
        goto stop_raw;
    }

    /* ---- Mode B: continuous zero-copy ring-follower for captures larger than the ring ---- */
    {
        uint32_t rd_off = ((start_wr - ring_base) / align_bytes) * align_bytes;
        uint32_t out_sent = 0u, stalls = 0u;
        uint32_t prev_wr_off = rd_off;
        const uint32_t hi_water   = (ring_len * 3u) / 4u;
        const uint32_t resync_lag = ((ring_len / 4u) / align_bytes) * align_bytes;
        while (out_sent < total_out_bytes) {
            if (REG32(L1C_RXDFE_DUMP_CTL + 0x00u) != expected_ctl)
                REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = expected_ctl;
            uint32_t wr = REG32(base + 0x5cu);
            if (wr < ring_base || wr >= ring_base + ring_len) {
                VTASK_DELAY(1);
                if (++stalls > 500u) break;
                continue;
            }
            uint32_t wr_off = ((wr - ring_base) / align_bytes) * align_bytes;
            uint32_t avail  = (wr_off >= rd_off) ? (wr_off - rd_off) : (ring_len - rd_off + wr_off);
            if (avail > hi_water) {                          /* overrun: skip ahead cleanly */
                rd_off = (wr_off + ring_len - resync_lag) % ring_len;
                rd_off = (rd_off / align_bytes) * align_bytes;
                avail  = resync_lag;
            }
            uint32_t rem  = total_out_bytes - out_sent;
            uint32_t need = rem < 65536u ? rem : 65536u;     /* 64 KiB bursts matching USB3 URB size */
            if (avail < need) {
                if (wr_off == prev_wr_off) {                 /* genuine stall */
                    VTASK_DELAY(1);
                    if (++stalls > 500u) break;
                } else {                                     /* DMA actively filling */
                    prev_wr_off = wr_off; stalls = 0u;
                    if (avail < (need / 2u)) VTASK_DELAY(1);
                }
                continue;
            }
            prev_wr_off = wr_off; stalls = 0u;
            uint32_t contig = ring_len - rd_off;
            uint32_t chunk  = need < contig ? need : contig;
            chunk = (chunk / hw_stride) * hw_stride;
            if (chunk == 0u) { rd_off = 0u; continue; }
            dcache_invalidate_range(ring_base + rd_off, chunk);
            if (usb_send_all(dev, (const uint8_t *)(uintptr_t)(ring_base + rd_off), chunk) < 0) break;
            rd_off += chunk;
            if (rd_off >= ring_len) rd_off = 0u;
            out_sent += chunk;
        }
    }

stop_raw:
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
}

static int usb_send_all(void *dev, const uint8_t *src, uint32_t len)
{
    uint32_t sent = 0;
    uint32_t retries = 0;
#ifdef TARGET_G3_1400
    usb_zc_restore(dev);   /* no copying write into a request that still points at the RX ring */
#endif
    while (sent < len) {
        uint32_t chunk = len - sent;
        if (chunk > 65536u) chunk = 65536u;
        int n = DEV_WRITE(dev, 0, src + sent, chunk);
        if (n > 0) {
            sent += (uint32_t)n;
            retries = 0;
        } else {
            if (++retries > 500u) return -1;
            VTASK_DELAY(1);
        }
    }
    return (int)sent;
}


static void send_rsp(void *dev, uint32_t cmd, uint32_t status,
                     const void *payload, uint32_t len)
{
    struct odji_rsp hdr;
    hdr.magic  = ODJI_MAGIC;
    hdr.cmd    = cmd;
    hdr.status = status;
    hdr.len    = len;
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) return;
    if (len > 0 && payload != NULL) {
        usb_send_all(dev, (const uint8_t *)payload, len);
    }
}

/* Trigger Hardware I/Q Dump Engine (via live base *(0x71201ddc)) + L1C RXDFE_DUMP_CTRL
 * (0x71202e64) into SHARERAM 0x731d8000.
 *
 * Live-verified on DJI Goggles N3 (01.00.0900):
 *  - RXDFE post-filter (30.72 MSPS/ant, DC-removed): cfg = 0x00103100, tap = 1
 *  - RXDFE raw ADC     (61.44 MSPS/ant):             cfg = 0x00123100, tap = 0
 *  - ant_mask (a2): 0x0c = ANT2+ANT3 (2x2 MIMO, 245,760 B/ms @ tap=1),
 *                   0x04 = ANT2 only (122,880 B/ms @ tap=1),
 *                   0x08 = ANT3 only (122,880 B/ms @ tap=1)
 *  - sf_count (a3): subframe count to capture (0 = auto from len, 0xffff = continuous)
 */
static uint32_t run_iq_capture(uint32_t cfg, uint32_t len, uint32_t ant_mask, uint32_t sf_count,
                               uint32_t timeout_ms, uint32_t *out_st)
{
    stop_warm_dma_if_active();
    uint32_t base = get_live_dump_base();
    if (cfg == 0u)      cfg      = 0x00103100u; /* RXDFE post-filter (30.72 MSPS, DC-removed) */
    if (len == 0u)      len      = 0x00078000u; /* 491,520 B = 2 ms x 2 antennas @ 30.72 MSPS */
    if (len > IQ_DUMP_MAX) len   = IQ_DUMP_MAX;
    if (ant_mask == 0u) ant_mask = 0x0cu;       /* ANT2 + ANT3 (N3 active 2x2 MIMO chains) */
    if (sf_count == 0u) sf_count = 0xffffu;
    if (timeout_ms == 0u) timeout_ms = 250u;

    uint32_t tap = ((cfg & 0x00020000u) == 0u) ? 1u : 0u; /* bit17=0 -> post-filter, bit17=1 -> raw ADC */

    uint32_t old_wr = REG32(base + 0x5cu);

    /* 1. Stop any previous RXDFE dump and release latched stop bit (+0x38) */
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
    VTASK_DELAY(1);
    REG32(base + 0x38u) = 0u;

    /* 2. Arm Channel 1 hardware DMA ring (keep Channel 0 +0x08/+0x14/+0x18 untouched!) */
    REG32(base + 0x20u) = 0x55aau;
    REG32(base + 0x24u) = cfg;
    REG32(base + 0x28u) = len;
    REG32(base + 0x2cu) = IQ_DUMP_DST;
    (void)REG32(base + 0x5cu);
    REG32(base + 0x5cu) = 0u;
    REG32(base + 0x30u) = 1u;
    __asm__ volatile("isb sy\n\tdsb sy\n\t" ::: "memory");
    REG32(base + 0x30u) = 0u;

    /* 3. Enable L1C RXDFE_DUMP_CTRL so L1C sets descriptor +0x9c bit 5 on active RXDFE2/3 */
    REG32(L1C_RXDFE_DUMP_CTL + 0x04u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x08u) = (sf_count & 0xffffu);
    REG32(L1C_RXDFE_DUMP_CTL + 0x0cu) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x10u) = 0u; /* countdown=0, dumped_sf=0 */
    REG32(L1C_RXDFE_DUMP_CTL + 0x14u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x20u) = 0u;
    __asm__ volatile("dsb sy\n\t" ::: "memory");
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 1u | (tap << 8) | ((ant_mask & 0xffu) << 16);

    /* 4. Wait until hardware DMA fills full len (wrap or end) or sf_count completes & settles */
    uint32_t st = 0u;
    uint32_t prev_st = 0u;
    uint32_t wrapped = 0u;
    uint32_t settle = 0u;
    int started = 0;
    for (uint32_t t = 0; t < timeout_ms; t++) {
        st = REG32(base + 0x5cu);
        uint32_t done_sf = (REG32(L1C_RXDFE_DUMP_CTL + 0x10u) >> 16) & 0xffffu;
        if (!started) {
            if (st >= IQ_DUMP_DST && st < IQ_DUMP_DST + len && (st != old_wr || done_sf > 0u)) {
                started = 1;
                prev_st = st;
            }
            VTASK_DELAY(1);
            continue;
        }
        if (st >= IQ_DUMP_DST) {
            if (prev_st > st) {
                wrapped = 1u;
                break;
            }
            if (st >= IQ_DUMP_DST + len) break;
            if (sf_count != 0xffffu) {
                if (done_sf >= sf_count && st > IQ_DUMP_DST) {
                    if (st == prev_st) {
                        if (++settle >= 3u) break;
                    } else {
                        settle = 0u;
                    }
                }
            }
            prev_st = st;
        }
        VTASK_DELAY(1);
    }

    /* 5. Clean freeze so SHARERAM snapshot is 100% coherent during USB3 readout */
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    __asm__ volatile("dsb sy\n\tisb sy\n\t" ::: "memory");
    VTASK_DELAY(1);
    if (started) st = REG32(base + 0x5cu);
    dcache_invalidate_range(IQ_DUMP_DST, len);

    if (out_st) *out_st = wrapped ? (st | 1u) : st;
    return len;
}

static void odji_sdr_task(void *arg);
#ifdef TARGET_G3_1400
static void odji_sdr_task_big(void *arg)
{
    uint8_t fast[X4_FAST_LEN] __attribute__((aligned(32)));
    if (((uintptr_t)fast >> 20) == 0x200u) g_x4_fast = fast;
    odji_sdr_task(arg);
}
#else
#define X4_FAST_LEN 0u
#define odji_sdr_task_big odji_sdr_task
#endif

static void odji_sdr_task(void *arg)
{
    (void)arg;
    VTASK_DELAY(1500);
    AP_LOG(4, "[ODJI-AP] task online tick=%u, locating usb0bulk10...\r\n", XTASK_GET_TICK());

    void *dev = NULL;
    for (int i = 0; i < 50 && !dev; i++) {
        dev = DEV_FIND_NAME("usb0bulk10");
        if (!dev) VTASK_DELAY(200);
    }
    if (!dev) {
        AP_LOG(4, "[ODJI-AP] usb0bulk10 not found!\r\n");
        for (;;) VTASK_DELAY(1000);
    }

    uint32_t dev_id = *(uint32_t *)((uint8_t *)dev + 12);
    void *opened = DEV_OPEN_ID(dev_id, 3u);
    if (!opened) {
        AP_LOG(4, "[ODJI-AP] usb0bulk10 open FAILED id=0x%08x\r\n", dev_id);
        for (;;) VTASK_DELAY(1000);
    }
    AP_LOG(4, "[ODJI-AP] usb0bulk10 OPEN OK! dev=%p id=0x%08x base=0x%08x\r\n",
           opened, dev_id, get_live_dump_base());

    for (;;) {
        int n = DEV_READ(opened, 0, g_rx_buf, sizeof(g_rx_buf));
        g_t_cmd_rx = DWT_CYCCNT_REG;
        if (n < 0) {
            VTASK_DELAY(20);
            continue;
        }
        if (n < (int)sizeof(struct odji_req)) {
            continue;
        }

        const struct odji_req *req = (const struct odji_req *)g_rx_buf;
        if (req->magic != ODJI_MAGIC) {
            continue;
        }

        switch (req->cmd) {
        case CMD_PING: {
            uint32_t base = get_live_dump_base();
            uint32_t info[8];
            info[0] = XTASK_GET_TICK();
            info[1] = REG32(base + 0x00u);
            info[2] = REG32(base + 0x24u);
            info[3] = REG32(base + 0x2cu);
            info[4] = REG32(0x52040000u);
            info[5] = REG32(0x5200c000u);
            info[6] = base;
            info[7] = g_last_stream_overruns; /* live DMA ring overrun counter from last FM stream */
            send_rsp(opened, CMD_PING, 0u, info, sizeof(info));
            break;
        }
        case CMD_R32: {
            uint32_t addr  = req->a0 & ~3u;
            uint32_t count = req->a1;
            if (count == 0u) count = 1u;
            if (count > 512u) count = 512u;
            for (uint32_t i = 0; i < count; i++) {
                g_mmio_buf[i] = REG32(addr + i * 4u);
            }
            send_rsp(opened, CMD_R32, 0u, g_mmio_buf, count * 4u);
            break;
        }
        case CMD_W32: {
            uint32_t addr = req->a0 & ~3u;
            if (is_write_forbidden(addr)) {
                uint32_t err = 0xe0000001u;
                send_rsp(opened, CMD_W32, 0xe0000001u, &err, 4u);
                break;
            }
            REG32(addr) = req->a1;
            uint32_t rb = REG32(addr);
            send_rsp(opened, CMD_W32, 0u, &rb, 4u);
            break;
        }
        case CMD_READ_MEM: {
            uint32_t addr = req->a0;
            uint32_t len  = req->a1;
            if (len > IQ_DUMP_MAX) len = IQ_DUMP_MAX;
            send_rsp(opened, CMD_READ_MEM, 0u, (const void *)(uintptr_t)addr, len);
            break;
        }
        case CMD_IQ_CAPTURE: {
            uint32_t st = 0u;
            uint32_t cap_len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 500u, &st);
            send_rsp(opened, CMD_IQ_CAPTURE, st, (const void *)(uintptr_t)IQ_DUMP_DST, cap_len);
            break;
        }
        case CMD_IQ_ARM_ONLY: {
            uint32_t st = 0u;
            uint32_t base = get_live_dump_base();
            uint32_t cap_len = run_iq_capture(req->a0, req->a1, req->a2, req->a3, 250u, &st);
            uint32_t res[8];
            res[0] = st;
            res[1] = cap_len;
            res[2] = REG32(base + 0x5cu);
            res[3] = REG32(base + 0x24u);
            res[4] = REG32(IQ_DUMP_DST + 0u);
            res[5] = REG32(IQ_DUMP_DST + 4u);
            res[6] = REG32(IQ_DUMP_DST + 8u);
            res[7] = REG32(IQ_DUMP_DST + 12u);
            send_rsp(opened, CMD_IQ_ARM_ONLY, st, res, sizeof(res));
            break;
        }
        case CMD_W32_BATCH: {
            uint32_t pairs = req->a0;
            if (pairs > 64u) pairs = 64u;
            const uint32_t *kv = (const uint32_t *)(g_rx_buf + sizeof(struct odji_req));
            uint32_t ok = 0u;
            for (uint32_t i = 0; i < pairs; i++) {
                uint32_t a = kv[i * 2u] & ~3u;
                if (is_write_forbidden(a)) continue;
                REG32(a) = kv[i * 2u + 1u];
                ok++;
            }
            send_rsp(opened, CMD_W32_BATCH, ok, NULL, 0u);
            break;
        }
        case CMD_TUNE_5G: {
            uint32_t nf = req->a0 & 0xffffu;
            if (!is_valid_n3_5g_nf(nf)) {
                uint32_t err = 0xe0000002u;
                send_rsp(opened, CMD_TUNE_5G, err, &err, 4u);
                break;
            }
            uint32_t ms = 0u;
            uint32_t cur = tune_5g_sync(nf, &ms);
            uint32_t res[2] = { cur, ms };
            send_rsp(opened, CMD_TUNE_5G, (cur == nf) ? 0u : 0xe0000003u, res, sizeof(res));
            break;
        }
        case CMD_SET_BW: {
            uint32_t bw = req->a0 & 0xffffu;
            if (bw != 4u && bw != 5u) {
                uint32_t err = 0xe0000004u;
                send_rsp(opened, CMD_SET_BW, err, &err, 4u);
                break;
            }
            uint32_t rb = set_bw_code(bw);
            send_rsp(opened, CMD_SET_BW, 0u, &rb, 4u);
            break;
        }
        case CMD_SCAN_CH: {
            /* Fast on-die channel power scan: tune nf (a0) -> capture 2 ms -> compute ANT2 & ANT3 RMS/Peak */
            uint32_t nf = req->a0 & 0xffffu;
            if (!is_valid_n3_5g_nf(nf)) {
                uint32_t err = 0xe0000002u;
                send_rsp(opened, CMD_SCAN_CH, err, &err, 4u);
                break;
            }
            uint32_t lock_ms = 0u;
            uint32_t cur = tune_5g_sync(nf, &lock_ms);
            wait_g3_rx_active(1500u);
            uint32_t cap_len = req->a1 ? req->a1 : 0x0003c000u; /* 2 ms @ 10 MHz (or 1 ms @ 20 MHz) */
            if (cap_len > 0x000f0000u) cap_len = 0x000f0000u;
            uint32_t st = 0u;
            run_iq_capture(0x00103100u, cap_len, 0x0cu, 2u, 80u, &st);
            uint32_t valid = (st > IQ_DUMP_DST && (st & 1u) == 0u) ? ((st - IQ_DUMP_DST) & ~15u) : (cap_len & ~15u);
            if (valid > cap_len) valid = cap_len & ~15u;
            /* ant=0x0c hardware writes 16-byte groups: [A2[k], A3[k-1], A2[k], A3[k]] */
            uint32_t nsamp = valid / 16u;
            /* Pass 1: mean DC (32-bit safe for up to 16384 samples) */
            if (nsamp > 16384u) nsamp = 16384u;
            int32_t sum_i2 = 0, sum_q2 = 0, sum_i3 = 0, sum_q3 = 0;
            const volatile uint32_t *p = (const volatile uint32_t *)(uintptr_t)IQ_DUMP_DST;
            for (uint32_t k = 0; k < nsamp; k++) {
                uint32_t w2 = p[4u * k + 2u];
                uint32_t w3 = p[4u * k + 3u];
                sum_i2 += (int16_t)(w2 & 0xffffu);
                sum_q2 += (int16_t)(w2 >> 16);
                sum_i3 += (int16_t)(w3 & 0xffffu);
                sum_q3 += (int16_t)(w3 >> 16);
            }
            int32_t mi2 = nsamp ? (sum_i2 / (int32_t)nsamp) : 0;
            int32_t mq2 = nsamp ? (sum_q2 / (int32_t)nsamp) : 0;
            int32_t mi3 = nsamp ? (sum_i3 / (int32_t)nsamp) : 0;
            int32_t mq3 = nsamp ? (sum_q3 / (int32_t)nsamp) : 0;
            /* Pass 2: AC power + peak (32-bit scaled to avoid libgcc uldivmod) */
            uint32_t acc2_hi = 0, acc3_hi = 0;
            uint32_t pk2 = 0, pk3 = 0;
            for (uint32_t k = 0; k < nsamp; k++) {
                uint32_t w2 = p[4u * k + 2u];
                uint32_t w3 = p[4u * k + 3u];
                int32_t di2 = (int16_t)(w2 & 0xffffu) - mi2;
                int32_t dq2 = (int16_t)(w2 >> 16)     - mq2;
                int32_t di3 = (int16_t)(w3 & 0xffffu) - mi3;
                int32_t dq3 = (int16_t)(w3 >> 16)     - mq3;
                uint32_t e2 = (uint32_t)(di2 * di2 + dq2 * dq2);
                uint32_t e3 = (uint32_t)(di3 * di3 + dq3 * dq3);
                acc2_hi += (e2 + 8u) >> 4; /* scaled by 1/16 -> fits easily in u32 */
                acc3_hi += (e3 + 8u) >> 4;
                if (e2 > pk2) pk2 = e2;
                if (e3 > pk3) pk3 = e3;
            }
            /* rms_x100 = sqrt((mean_e) * 10000) = 4 * sqrt((acc_hi * 10000) / nsamp) */
            uint32_t m2 = nsamp ? ((acc2_hi / nsamp) * 10000u + ((acc2_hi % nsamp) * 10000u) / nsamp) : 0u;
            uint32_t m3 = nsamp ? ((acc3_hi / nsamp) * 10000u + ((acc3_hi % nsamp) * 10000u) / nsamp) : 0u;
            uint32_t rms2_x100 = 4u * isqrt32(m2);
            uint32_t rms3_x100 = 4u * isqrt32(m3);
            uint32_t res[8] = {
                cur, lock_ms, nsamp, st,
                rms2_x100, isqrt32(pk2),
                rms3_x100, isqrt32(pk3)
            };
            send_rsp(opened, CMD_SCAN_CH, (cur == nf) ? 0u : 0xe0000003u, res, sizeof(res));
            break;
        }
        case CMD_IQ_STREAM_I8: {
            run_iq_stream_i8(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        }
        case CMD_IQ_STREAM_RAW: {
            run_iq_stream_raw(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        }
#ifdef TARGET_G3_1400
        case CMD_IQ_STREAM_X4: {
            run_iq_stream_x4(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        }
#endif
        case CMD_RESTORE_DIGITAL: {
            restore_digital_stock();
            uint32_t ok = REG32(L1C_SCAN_BW);
            send_rsp(opened, CMD_RESTORE_DIGITAL, 0u, &ok, 4u);
            break;
        }
        case CMD_IQ_FIELD_FM: {
            run_iq_field_fm(opened, req->a0, req->a1, req->a2, req->a3);
            break;
        }
        case CMD_STREAM_STATS: {
            send_rsp(opened, CMD_STREAM_STATS, 0u, g_stream_stats, sizeof(g_stream_stats));
            g_gap_max[0] = 0u; g_gap_max[1] = 0u;
            break;
        }
        case CMD_SET_RX_GAIN: {
#ifdef TARGET_G3_1400
            uint32_t res[4];
            res[0] = 0u; res[1] = 0u; res[2] = 0u; res[3] = 0u;
            uint32_t st = g3_set_rx_gain(req->a0, req->a1, res);
            g_gain_idx_applied = (req->a0 <= 13u && req->a1 == 0u) ? req->a0 + 1u : 0u;
            send_rsp(opened, CMD_SET_RX_GAIN, st, res, sizeof(res));
#else
            uint32_t res[4];
            res[0] = 0x7cu; res[1] = 0x16u; res[2] = 0u; res[3] = 0u;
            send_rsp(opened, CMD_SET_RX_GAIN, 0u, res, sizeof(res));
#endif
            break;
        }
        default:
            send_rsp(opened, req->cmd, 0xdead0001u, NULL, 0u);
            break;
        }
    }
}

__attribute__((section(".text.entry")))
int odji_omc_hook(void)
{
    /* Map SHARERAM 0x73000000..0x733fffff RW via unused MPU region R12 */
    map_shareram_mpu_r12();

    /* Zero .bss in already-RW former LK SRAM (0x61180000, MPU R4) */
    extern uint32_t __bss_start, __bss_end;
    for (uint32_t *p = &__bss_start; p < &__bss_end; p++) {
        *p = 0u;
    }

    int ret = STOCK_OMC_INIT();

    struct kal_task_attr attr;
    attr.name       = "odji_sdr";
    attr.stack_buf  = NULL;
    attr.stack_size = 0x1000u + X4_FAST_LEN + 0x400u;
    attr.priority   = 0x1au;
    attr.flags      = 0u;
    attr.entry      = odji_sdr_task_big;
    attr.arg        = NULL;
    attr.rsv[0]     = 0u;
    attr.rsv[1]     = 0u;
    attr.rsv[2]     = 0u;

    int rc = KAL_TASK_CREATE(&g_task_handle, &attr);

    struct kal_task_attr tx_attr;
    tx_attr.name       = "odji_tx";
    tx_attr.stack_buf  = NULL;
    tx_attr.stack_size = 0x0800u;
    tx_attr.priority   = 0x1bu; /* Higher than odji_sdr (0x1a): starts DWC3 DMA immediately then sleeps */
    tx_attr.flags      = 0u;
    tx_attr.entry      = odji_usb_tx_task;
    tx_attr.arg        = NULL;
    tx_attr.rsv[0]     = 0u;
    tx_attr.rsv[1]     = 0u;
    tx_attr.rsv[2]     = 0u;
    (void)KAL_TASK_CREATE(&g_tx_task_handle, &tx_attr);

    AP_LOG(4, "[ODJI-AP] omc_hook ret=%d task_rc=%d handle=%p tx=%p\r\n",
           ret, rc, g_task_handle, g_tx_task_handle);
    return ret;
}
