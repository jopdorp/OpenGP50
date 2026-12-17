/*
 * GP-5 DSP audio I/O, from scratch (polled, no interrupts). Included by responder.c when built
 * with -D AUDIO_PASSTHROUGH.
 *
 * Reversed from an emulator trace of the stock init (tools/dsp_init_trace.py) and the stock
 * re-arm code (region-c RAM 0x20001538 / 0x200015e2):
 *   audio interface  0x50000000: +0x0 ctrl (0x8070741b = on), +0x4 = 0x7f, +0x8 = 0x3fff,
 *                    +0x34/+0x38 input FIFOs (L/R?), +0x3c/+0x40 output FIFOs (L/R?)
 *   audio DMA        0x40030000: channel descriptors at +0x100 + 0x20*ch:
 *                    [+0 cfg | bit0 enable][+4 req cfg][+8 src][+0xc dst][+0x14 count words]
 *                    +0x0 any-pending, +0x4 done flags (bit ch), +0x8 write-1-to-clear,
 *                    +0x1c raw done (seen 0xf with +0x24 off), +0x24 irq enable (needed for +0/+4),
 *                    +0x28 = 0xff clear-all, +0x200 + 4*ch = 0x26 (request routing)
 *   ch0 (+0x100) out  0x1001f800 -> 0x5000003c   cfg 0x21291 req 0x2410
 *   ch1 (+0x120) out  0x1001fa00 -> 0x50000040   cfg 0x21291 req 0x2618
 *   ch2 (+0x140) in   0x50000034 -> 0x1001f400   cfg 0x212c1 req 0x0080
 *   ch3 (+0x160) in   0x50000038 -> 0x1001f600   cfg 0x212c1 req 0x0288
 *   Each channel owns 0x200 bytes = two 64-word halves (ping-pong). Stock arms the next half
 *   when all 4 channels report done, then processes the half that just completed.
 * Sample rate 44.1 kHz (689 blocks of 64 per second, measured), or 48 kHz when the firmware asks (GP5_SAMPLE_RATE):
 * stock picks the audio clock 0x4000e01c from a two-entry table at DSP 0xe7d0 (stock 0x7660, index in r2):
 * 0x24f3200f (used, 44.1 kHz) and 0x2029200f, the 48 kHz family. Nothing else differs.
 * Clocks: the resident already set the PLL (0x4000e054/58/5c). Stock adds the dividers
 * 0x4000e024..30 and the audio clock 0x4000e01c / 0x4000e020 bit 3 (both inside a
 * 0x4000e014 = 1 ... 0 write window), plus GPIO mux 0x40011020 / 0x40011058.
 */
#define AIF 0x50000000u
#define ADMA 0x40030000u
#define ABUF 0x1001F400u /* 4 channels x 0x200 bytes, code RAM (unused by this firmware) */

static const uint32_t ACH_DESC[4] = {ADMA + 0x140u, ADMA + 0x160u, ADMA + 0x100u, ADMA + 0x120u};
static const uint32_t ACH_FIFO[4] = {BOARD_AIF_FIFOS};
static const uint32_t ACH_DONE[4] = {1u << 2, 1u << 3, 1u << 0, 1u << 1}; /* done bit = DMA channel index */
#define a_half ST[16] /* half currently armed (0/1) - in the status block: no .bss here */
#define a_done ST[17] /* done-flag accumulator */

#ifdef GP5_FIRMWARE
#include "gp5_dsp.h"          /* the firmware interface: fw_init / fw_process / fw_command */
#ifdef GP5_HAS_PARAMS
int32_t gp5_param_values[GP5_NPARAMS];
#endif
#endif

#ifdef AUDIO_SPI1
/* Late blocks count once the control processor exchanges steadily, 64 clean exchanges in a row (ST[33]: the block that
 * armed the count, gp5_dsp.h GP5_LATE_ARMED): while it starts, a block waits on the link and plays nothing. */
#define link_up ST[33]
static uint32_t link_clean;
#else
#define link_up 1u
#endif
#ifdef GP5_LATE_LATCH
#undef BOARD_CAPTURE                 /* its flash goes to the latch (the DSP's section is full) */
#define BOARD_CAPTURE 0
/* Late-block latch (firmware.json audio.late_latch): every block's section times and the state at its start go into
 * lat_rec; a late block keeps itself and the block before it, the first 16 and the last 16 (responder.c 0x7F0B). Every
 * poll notes the stretch of main loop before it, so a block's start lag can be told from where the loop was. The lag
 * itself is estimated from the block starts: each start's distance past one period after the previous, never below 0. */
#define LAT_W 16u
#define LAT_P 139400u                     /* above a 32-sample period (median 139,298, 139,232..139,440 measured): never drifts up */
static struct {           /* as 0x7F0B reads it: a header, the two rings, the firmware's, the longest gap's frame, a block */
    uint32_t n, hwm, hist[10], p, primask, iser0, lag_max, lag_hwm, pump_hwm, pump_from, pump_to;
    uint32_t first[16][2][LAT_W], last[16][2][LAT_W], extra[48], pump_cmd, snap[LAT_W], irq[10];
} lat;
static uint32_t lat_rec[2][LAT_W], lat_cur, lat_t0, lat_lag, lat_poll_t, lat_gap, lat_from, lat_to, lat_done;
static RAM_CODE void lat_poll(uint32_t f) {
    uint32_t now = REG(0xE0001004u);
    lat_gap = now - lat_poll_t, lat_poll_t = now, lat_from = lat_to, lat_to = lat_caller;
    if (f && !a_done) lat_done = now;
    if (lat_gap > lat.pump_hwm && link_up) lat.pump_hwm = lat_gap, lat.pump_from = lat_from, lat.pump_to = lat_to, lat.pump_cmd = lat_cmd;
}
static RAM_CODE uint32_t *lat_start(uint32_t t0) {
    uint32_t *r = lat_rec[lat_cur], primask, x = lat_lag + (t0 - lat_t0);
    __asm volatile("mrs %0, primask" : "=r"(primask));
    lat.p = 191900000u / GP5_SAMPLE_RATE * GP5_BLOCK;
    lat_lag = link_up && x > LAT_P ? x - LAT_P : 0u;
    r[0] = t0, r[8] = lat_lag, r[9] = t0 - lat_done, r[10] = lat_caller, r[12] = lat_gap;
    r[11] = (lat_from & 0x1FFFFu) | (REG(ACH_DESC[0] + 0x14u) & 0x7Fu) << 17;
    r[13] = lat_cmd | (REG(0x40020020u) & 3u) << 19 | (primask & 1u) << 21 | (REG(ADMA + 0x1C) & 0xFu) << 22;
    r[14] = 0, lat_t0 = t0;
    for (uint32_t i = 0; i < GP5_BLK_N; i++) gp5_blk[i] = 0;
    return r;
}
static RAM_CODE void lat_block(uint32_t *r, uint32_t dt, int late) {
    uint32_t h = dt < 400000u ? dt * 10000u / lat.p : 99999u;
    r[7] = dt;
    r[11] |= (REG(ACH_DESC[0] + 0x14u) & 0x7Fu) << 24;
    for (uint32_t i = 0; i < 4u; i++) r[2u + i] = gp5_blk[i] ? gp5_blk[i] - r[0] : 0u;
    r[14] |= gp5_blk[GP5_BLK_LOOPER];
    r[15] = gp5_blk[GP5_BLK_LOOPMEM];
    if (link_up) {
        lat.hist[h < 6000u ? 0u : h >= 11000u ? 9u : 1u + (h - 6000u) / 625u]++;
        if (dt > lat.hwm) lat.hwm = dt;
        if (lat_lag + dt > lat.lag_hwm) {           /* the worst block whole and the one before it: extra[0..31] */
            lat.lag_hwm = lat_lag + dt;
            for (uint32_t i = 0; i < LAT_W; i++) lat.extra[i] = lat_rec[lat_cur ^ 1u][i], lat.extra[LAT_W + i] = r[i];
        }
        if (lat_lag > lat.lag_max) lat.lag_max = lat_lag;
    }
    if (late && link_up) {
        uint32_t (*e)[LAT_W] = lat.last[lat.n % 16u];
        for (uint32_t i = 0; i < LAT_W; i++) e[0][i] = lat_rec[lat_cur ^ 1u][i], e[1][i] = r[i];
        if (lat.n < 16u) for (uint32_t i = 0; i < LAT_W; i++) lat.first[lat.n][0][i] = e[0][i], lat.first[lat.n][1][i] = r[i];
        lat.n++;
    }
    lat_cur ^= 1u;
    lat_poll_t = REG(0xE0001004u);              /* the block is not a stretch of main loop */
}
#define LAT(x) x
#else
#define LAT(x)
#endif

#if GP5_AUDIO_IRQ
/* The audio DMA's interrupt, IRQ33, as the factory takes it (its handler at 0x200013ba: return unless +0, ack +4 into
 * +8 and gather the done bits, else clear +0x0C into +0x10). GP5_AUDIO_IRQ 1 (image 54a): the handler only acks,
 * gathers and timestamps; the main loop's poll still runs the block, one per completed set of four bits. 2: as the
 * factory (0x200011a8 -> 0x20001108, then PendSV): the handler also arms the next half the moment the fourth bit is in
 * and pends PendSV, which runs the block under it, so a long block or a gp5_hold never delays the DMA. The line is
 * masked again for good, back to plain polling, when done bits sit unacked for two blocks (IRQ_FALLBACK 1), the handler
 * runs more than 32 times in one block (2), the boot before faulted with it on (3), or (GP5_AUDIO_IRQ 2) the main loop
 * made no pass in 64 blocks (6). */
#define IRQ_FALLBACK  ST[34]
#define IRQ_FAULT     ST[35]                      /* IRQ_FAULT_TAG | exception number, kept over a DSP reset */
#define IRQ_FAULT_TAG 0x1F0A5700u
#define IRQ_P         (191900000u / GP5_SAMPLE_RATE * GP5_BLOCK)
#define STACK_LOW     0x20005C00u
#define STACK_PAINT   0x5AC5A5C5u
#ifdef GP5_LATE_LATCH
#define IRQ_ST lat.irq   /* IRQs, blocks (the two give the rate), most IRQs in one block, worst and last lag from the fourth
                          * done bit (2: the entry) to the block, last lag from the first bit (2: longest gp5_hold),
                          * fallback | fault << 8, stack bytes used, UART receive IRQs, received bytes lost (2) */
#else
static uint32_t IRQ_ST[10];
#endif
#if GP5_AUDIO_IRQ >= 2
#define BLOCK_IN_IRQ irq_on
#define BLOCK_UART() do { if (!irq_on) uart_service(); } while (0)   /* in the interrupt the main loop sends */
#endif
static volatile uint32_t irq_on, irq_acc, irq_ready, irq_n, irq_in_block, irq_t_first, irq_t_all, irq_fin;
static uint32_t irq_seen_t, irq_seen_n, irq_taken;
static int audio_poll(void);
static void audio_arm(uint32_t half);
/* in the variables RAM (0x2000xxxx), where the factory keeps its handlers: the code RAM is full */
static __attribute__((section(".data_fast"), noinline)) void audio_irq(void) {
    uint32_t t = REG(0xE0001004u), f;
    if (irq_on && (irq_n++, ++irq_in_block > 32u)) { REG(0xE000E184u) = 2u; IRQ_FALLBACK = 2; return; }   /* the main loop falls back */
    if (!REG(ADMA + 0x00)) return;
    if ((f = REG(ADMA + 0x04)) != 0) {
        REG(ADMA + 0x08) = f;
        if (!irq_acc) irq_t_first = t;
        if ((irq_acc |= f & 0xFu) == 0xFu) {
            irq_acc = 0, irq_t_all = t, irq_ready++;
#if GP5_AUDIO_IRQ >= 2
            irq_fin = a_half, a_half ^= 1u;
            audio_arm(a_half);
            if (irq_on) REG(0xE000ED04u) = 1u << 28;
#endif
        }
    } else if ((f = REG(ADMA + 0x0C)) != 0) REG(ADMA + 0x10) = f;
}
#if GP5_AUDIO_IRQ >= 2
static void audio_pendsv(void) {
    static uint32_t main_n, main_still;           /* the main loop's passes (ST[1]): none for 64 blocks with the link up,
                                                   * it is starved (before, every block waits out the wire) */
    if (!irq_on || !audio_poll()) return;
    if (!link_up || ST[1] != main_n) main_n = ST[1], main_still = 0;
    else if (++main_still > 64u) { REG(0xE000E184u) = 2u; IRQ_FALLBACK = 6; }
}
#endif
static BOOT void irq_fallback(uint32_t why) {
    REG(0xE000E184u) = 2u;
    __asm volatile("dsb\n" "isb\n" ::: "memory");
    irq_on = 0;
    IRQ_FALLBACK = why;
#if GP5_AUDIO_IRQ == 1
    a_done = irq_ready != irq_taken ? 0xFu : irq_acc;   /* what the handler acked goes to the poll */
#else
    REG(0xE000ED04u) = 1u << 27;                  /* polled, audio_poll takes the handler's sets itself */
#endif
}
static BOOT void irq_start(void) {
    if ((IRQ_FAULT & ~0xFFu) == IRQ_FAULT_TAG) { IRQ_FALLBACK = 3; return; }
#if GP5_AUDIO_IRQ >= 2
    REG(0xE000EF34u) = 0xC0000000u;               /* FPCCR: the FPU's registers saved on entry, lazily (its reset value) */
    REG(0xE000E421u) = 0x40u;                     /* the DMA and the UART's receive over the block (PendSV) */
    REG(0xE000ED22u) = 0x80u;
    REG(0xE000E408u) = 0x40u;
    REG(0xE000E280u) = 1u << 8;
    rx_irq_on = 1;
    REG(0xE000E100u) = 1u << 8;
    irq_on = 1;
#else
    REG(0xE000E421u) = 0x40u;                     /* IRQ33's priority, as the factory sets it */
    irq_acc = a_done, a_done = 0, irq_on = 1;
#endif
    REG(0xE000E284u) = 2u;
    REG(0xE000E104u) = 2u;
    __asm volatile("cpsie i" ::: "memory");
}
/* the main loop's watch: back to polling when the handler asked for it, or done bits wait two blocks with no entry */
static BOOT void irq_watch(void) {
    uint32_t now = REG(0xE0001004u);
    if (!irq_on) return;
    if (IRQ_FALLBACK) irq_fallback(IRQ_FALLBACK);
    else if (!(REG(ADMA + 0x04) & 0xFu) || irq_n != irq_seen_n) irq_seen_n = irq_n, irq_seen_t = now;
    else if (now - irq_seen_t > 2u * IRQ_P) irq_fallback(1);
}
#if GP5_AUDIO_IRQ == 1
/* the poll's side: -1 the line is off (plain polling), 0 no block yet, 1 a block's four done bits are in */
static __attribute__((noinline)) int irq_take(void) {
    irq_watch();
    if (!irq_on) return -1;
    if (irq_ready == irq_taken) return 0;
    irq_taken++;
    if (irq_in_block > IRQ_ST[2]) IRQ_ST[2] = irq_in_block;
    irq_in_block = 0;
    return 1;
}
#endif
#ifdef GP5_LATE_LATCH
static __attribute__((noinline)) void irq_block(uint32_t t0) {
    if (irq_on) {
        uint32_t lag = t0 - irq_t_all;
        IRQ_ST[4] = lag;
        if (link_up && lag > IRQ_ST[3]) IRQ_ST[3] = lag;
#if GP5_AUDIO_IRQ == 1
        IRQ_ST[5] = t0 - irq_t_first;
#endif
    }
    IRQ_ST[0] = irq_n, IRQ_ST[1] = ST[13];
    IRQ_ST[6] = IRQ_FALLBACK | (IRQ_FAULT & 0xFFu) << 8;
}
#endif
static BOOT uint32_t stack_used(void) {
    const uint32_t *p = (const uint32_t *)STACK_LOW;
    while (*p == STACK_PAINT) p++;
    return 0x20006C00u - (uint32_t)p;
}
#endif
#ifndef BLOCK_IN_IRQ
#define BLOCK_IN_IRQ 0
#define BLOCK_UART() uart_service()
#endif

static void audio_arm(uint32_t half) {
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t d = ACH_DESC[i];
        uint32_t mem = ABUF + 0x200u * i + 4u * GP5_BLOCK * half;
        if (i < 2) { REG(d + 0x08) = ACH_FIFO[i]; REG(d + 0x0C) = mem; }   /* inputs: FIFO -> RAM */
        else       { REG(d + 0x08) = mem; REG(d + 0x0C) = ACH_FIFO[i]; }   /* outputs: RAM -> FIFO */
        REG(d + 0x14) = GP5_BLOCK;
        REG(d + 0x00) |= 1u;
    }
}

static BOOT void audio_init(void) {
#ifdef GP5_FIRMWARE
#ifdef GP5_HAS_PARAMS
    for (uint32_t k = 0; k < GP5_NPARAMS; k++) gp5_param_values[k] = gp5_param_table[k].def;   /* until the control processor's */
#endif
    fw_init();
    REG(0xE000EDFCu) |= 1u << 24;      /* DEMCR.TRCENA */
    REG(0xE0001004u) = 0;
    REG(0xE0001000u) |= 1u;            /* DWT cycle counter on */
#endif
    board_audio_pads();
    /* zero both halves of all audio buffers */
    for (uint32_t a = ABUF; a < ABUF + 0x800u; a += 4) REG(a) = 0;
    /* audio DMA channel config (stock 0x77a4..0x77c6) */
    static const uint32_t cfg[4] = {0x212C1u, 0x212C1u, 0x21291u, 0x21291u};
    static const uint32_t req[4] = {0x0080u, 0x0288u, 0x2410u, 0x2618u};
    static const uint32_t route[4] = {0x200u, 0x204u, 0x208u, 0x20Cu};
    for (uint32_t i = 0; i < 4; i++) {
        REG(ACH_DESC[i] + 0x04) = req[i];
        REG(ACH_DESC[i] + 0x00) = cfg[i];
        REG(ADMA + route[i]) = 0x26u;
    }
    REG(ADMA + 0x28) = 0xFFu;
    REG(ADMA + 0x24) = 1u; /* DMA "irq enable": gates the done flags into +0x0/+0x4 (raw = +0x1c).
                            * NVIC IRQ33 stays disabled + PRIMASK set, so nothing is taken. */
    a_half = 0;
    a_done = 0;
    audio_arm(0);
    /* audio clock on (stock 0x7664) */
    REG(0x4000E014u) = 1u;
#if GP5_SAMPLE_RATE == 48000u
    REG(0x4000E01Cu) = 0x2029200Fu;    /* stock's table entry 1: 48 kHz */
#else
    REG(0x4000E01Cu) = 0x24F3200Fu;    /* entry 0: 44.1 kHz */
#endif
    REG(0x4000E020u) = (REG(0x4000E020u) & ~BOARD_AUDIO_CLOCK_CLEAR) | 8u;
    REG(0x4000E014u) = 0u;
    /* Configure and prefill the audio interface before enabling it. */
    REG(AIF + 0x04) = BOARD_AIF_CFG4;
    REG(AIF + 0x08) = BOARD_AIF_CFG8;
    for (int k = 0; k < BOARD_AIF_PREFILL; k++)
        for (uint32_t r = 0x0C; r <= 0x40; r += 4) REG(AIF + r) = 0;
    REG(AIF + 0x00) = BOARD_AIF_ENABLE;
}

/* 1 once the control processor announced a hand-over to its loader (link command 0x7F05): the firmware's processing
 * and the audio link stop, so that the main loop answers the serial link promptly (the loader talks to the DSP, and
 * the DSP reads its serial port only between blocks). Plain passthrough until the next start. */
static uint32_t dsp_quiet;

#ifdef AUDIO_SPI1
/* SPI-1 <-> NDS32 block stream (stock: init 0x7c18/0x7d52, per block callback 0x572c -> 0x7da8).
 * One exchange each way per audio block via DMA0 (0x40020000) ch0 (SPI1 -> RAW_RX) and ch1 (RAW_TX -> SPI1);
 * stock used 512 B at 0x1001fc00 / 0x1001fe00 for USB audio. Ours carries the audio link (framing below). */
#define SPI1 0x4000C000u
#define DMA0 0x40020000u
/* Link framing. The control processor's SPI slave keeps a few bytes queued from one exchange to the next (its first
 * bytes out are the previous exchange's last ones; how many depends on start-up timing: 1 and 5 measured on the
 * pedal, 2026-11-13). So each side sends [sync word][GP5_LINK_WORDS words][LINK_PAD zero bytes], and the receiver
 * looks for the other side's sync word in the first LINK_PAD + 1 byte positions and copies the words after it into
 * a buffer of its own. The copy also keeps the words steady while the next exchange is already being received. */
#define LINK_SYNC_D 0xC0DE5A17u          /* DSP -> control processor */
#define LINK_SYNC_N 0xC0DE5A71u          /* control processor -> DSP */
#define LINK_PAD    32u
#ifndef GP5_LINK_WORDS                   /* a firmware may ask for more (build.py passes its #define) */
#define GP5_LINK_WORDS 128u
#endif
/* The words in one exchange: the firmware's GP5_LINK_WORDS, plus USB audio's 64 (manifest.py: GP5_LINK_TOTAL, with
 * GP5_USB_PLAY_AT / GP5_USB_REC_AT where they are). A firmware without the link of its own gets one for USB audio. */
#ifdef GP5_LINK_TOTAL
#define LINK_T      GP5_LINK_TOTAL
#else
#define LINK_T      GP5_LINK_WORDS
#endif
#define LINK_N      (4u + LINK_T * 4u + LINK_PAD)   /* bytes per exchange (0x224 for 128 words) */
#if LINK_T > 128u
/* More words than fit the platform's 3 KB at 0x1001E800: the four buffers go into the large block instead. */
#define LINK_NW     ((LINK_N + 31u) / 32u * 8u)
static uint32_t link_buf[2u * LINK_NW + 2u * LINK_T] __attribute__((section(".large"), aligned(32)));
#define RAW_RX      ((uint32_t)&link_buf[0])
#define LINK_IN     ((uint32_t)&link_buf[LINK_NW])
#define RAW_TX      ((uint32_t)&link_buf[LINK_NW + LINK_T])
#define LINK_OUT_AT ((uint32_t)&link_buf[2u * LINK_NW + LINK_T])
#else
#define RAW_RX      0x1001E800u          /* as received */
#define LINK_IN     0x1001EA40u          /* the words after the sync word, for fw_process() */
#define RAW_TX      0x1001EC40u          /* sync word, the firmware's words, padding */
#define LINK_OUT_AT 0x1001EE80u
#endif
#define SPI_RX      LINK_IN
static uint32_t link_lag = 0xFFFFFFFFu;  /* bytes before the sync word in the last exchange (0xFFFFFFFF = none) */
#ifndef GP5_SPI1_CLOCK
#define GP5_SPI1_CLOCK 0x3EAu            /* SPI-1 +0x10 as stock sets it: about 8 MHz (191 DSP cycles a byte) */
#endif
static BOOT void spi1_init(void) {
    for (uint32_t a = RAW_RX; a < RAW_TX + LINK_N; a += 4) REG(a) = 0;
    REG(RAW_TX) = LINK_SYNC_D;
    REG(DMA0 + 0x108) = SPI1;   REG(DMA0 + 0x10C) = RAW_RX;
    REG(DMA0 + 0x100) = 0x800200C0u;          /* stock 0x800200c1 without arming */
    REG(DMA0 + 0x104) = 0x14D7u;
    REG(DMA0 + 0x228) = 0x23u;
    REG(DMA0 + 0x128) = RAW_TX; REG(DMA0 + 0x12C) = SPI1;
    REG(DMA0 + 0x120) = 0x80020090u;          /* stock 0x80020091 without arming */
    REG(DMA0 + 0x124) = 0x324Fu;
    REG(DMA0 + 0x224) = 0x22u;
    REG(DMA0 + 0x28) = 0xFFu;
    REG(DMA0 + 0x24) = 1u;
    REG(SPI1 + 0x04) = 0x0007C110u;           /* bits 16-19: 2n DSP cycles a bit, stock 0xC = 8 MHz; 7 = 13.7 MHz, */
    REG(SPI1 + 0x10) = GP5_SPI1_CLOCK;        /* one step below 16 MHz, which is clean, and 19.2, which is not (session 22) */
    REG(SPI1 + 0x08) = LINK_N;
    REG(SPI1 + 0x04) = 0x0007C110u;
#ifdef GP5_SPI_SWEEP
    for (uint32_t i = 46; i < 62; i++) ST[i] = 0;
#endif
    link_up = 0;
}
/* The firmware's view (gp5_dsp.h, GP5_AUDIO_LINK): during fw_process() gp5_link_in() holds the words the control
 * processor sent in the exchange started after the previous block (zeros if its sync word was not found), and
 * gp5_link_out() is free; spi1_block() starts the next exchange right after fw_process(). */
#ifdef GP5_LINK_PIPELINED
/* Pipelined (firmware.json audio.link_pipelined, 1.2 bench): the control processor answers a block's words in the very
 * next exchange, so the words of the exchange that started this block are read once it has finished: the first
 * gp5_link_in() of a block waits for it (at most a block; ST[32] counts the waits that ran out). */
static uint8_t link_taken;
/* Read in place (image 55): the next exchange is received 0-3 bytes on so its words land on word boundaries, and the
 * firmware reads them where the DMA put them instead of a byte copy. link_in_place 0 (latch [all ones - 2]) receives
 * at RAW_RX as before: words that land off a word boundary are copied byte by byte. */
static uint32_t link_in_place = 3u;            /* the shift mask: 3 on, 0 off */
static uint32_t rx_at = RAW_RX, link_in = LINK_IN, link_t0;
static void spi1_take(void);
static void link_take(void) {
    if (link_taken) return;
    link_taken = 1;
    const volatile uint8_t *r = (const volatile uint8_t *)rx_at;    /* the DMA's busy bit clears after a byte: wait */
    uint32_t o = 0;                                                  /* for the control processor's word after its last */
    for (;; o = o < LINK_PAD ? o + 1u : 0u) {
        const volatile uint8_t *w = r + o + 4u + 4u * LINK_T;
        if (((uint32_t)w[0] | (uint32_t)w[1] << 8 | (uint32_t)w[2] << 16 | (uint32_t)w[3] << 24) == ~LINK_SYNC_N) break;
        /* not in by the exchange's wire time and a quarter from its start: the control processor missed it (it re-arms
         * after its on_block, so exchanges closer than that, as blocks catching up come, are lost); waiting longer only
         * made each catching-up block a whole period longer, and the DSP never caught up (Yngwie, 2026-12-17) */
        if (REG(0xE0001004u) - link_t0 > LINK_N * 20u * (REG(SPI1 + 0x04) >> 16 & 0xFu)) { ST[32]++; link_clean = 0; break; }
        BLOCK_UART();                                               /* the command link meanwhile (responder.c) */
    }
    spi1_take();
}
__attribute__((unused)) static const int32_t *gp5_link_in(void) { link_take(); return (const int32_t *)link_in; }
/* The words before word `at` of this block's exchange as soon as word `at` reads `tag`, without waiting for the rest
 * (a series stage on the control processor puts its answer first): copied into LINK_IN, 0 when they are not in by the
 * time the wire brings that many bytes, plus a quarter. The DMA writes the bytes in order as they arrive. */
__attribute__((unused)) static const int32_t *gp5_link_head(uint32_t at, uint32_t tag) {
    const volatile uint8_t *r = (const volatile uint8_t *)rx_at;
    const uint32_t wait = (LINK_PAD + 8u + 4u * at) * 240u;     /* 192 DSP cycles a byte at stock's clock, + 1/4 */
    uint32_t o = 0;
    do {
        for (; o <= LINK_PAD; o++)
            if (r[o] == (uint8_t)LINK_SYNC_N && r[o + 1] == (uint8_t)(LINK_SYNC_N >> 8) &&
                r[o + 2] == (uint8_t)(LINK_SYNC_N >> 16) && r[o + 3] == (uint8_t)(LINK_SYNC_N >> 24)) break;
        if (o <= LINK_PAD) {
            const volatile uint8_t *w = r + o + 4u + 4u * at;
            if (((uint32_t)w[0] | (uint32_t)w[1] << 8 | (uint32_t)w[2] << 16 | (uint32_t)w[3] << 24) == tag) {
                if (!((uint32_t)(r + o) & 3u)) return (const int32_t *)(r + o + 4u);
                volatile uint8_t *d = (volatile uint8_t *)LINK_IN;
                for (uint32_t i = 0; i < 4u * at; i++) d[i] = r[o + 4u + i];
                return (const int32_t *)LINK_IN;
            }
        } else o = 0;
        BLOCK_UART();
    } while (REG(0xE0001004u) - link_t0 < wait);
    return 0;
}
/* Overlap (firmware.json audio.link_overlap): fw_link_early writes into the frame itself and starts the exchange with
 * gp5_link_go() when it likes, before its own work or after (the platform starts it after fw_link_early otherwise).
 * gp5_link_tx_open: 1 while the wire, by the master's clock (2n DSP cycles a bit, SPI-1 +0x04 bits 16-19), is still
 * `margin` bytes or more ahead of word `at`; after that a word written there may already have left. */
static uint8_t link_went;
static void spi1_block(void);
__attribute__((unused)) static void gp5_link_go(void) { if (!link_went) link_went = 1, spi1_block(); }
__attribute__((unused)) static int gp5_link_tx_open(uint32_t at, uint32_t margin) {
    return !link_went || REG(0xE0001004u) - link_t0 < (4u + 4u * at - margin) * 16u * (REG(SPI1 + 0x04) >> 16 & 0xFu);
}
#else
__attribute__((unused)) static const int32_t *gp5_link_in(void) { return (const int32_t *)LINK_IN; }
#endif
#ifdef GP5_LINK_EARLY
/* Early exchange (firmware.h: #define GP5_LINK_EARLY): one exchange takes about 105,000 cycles (38 % of a block,
 * measured 2026-11-14), so one started after a long fw_process() is still running when the next block begins and
 * the firmware would get the previous exchange's words again (heard as clicks). Here the exchange starts at the
 * beginning of the block instead and has the whole block to finish. The firmware writes its words into a buffer
 * of its own (gp5_link_out()), which goes out at the start of the next block; fw_link_early(), which the firmware
 * defines, may put words that are ready at once (the new input) straight into the exchange about to start. */
#define LINK_OUT    LINK_OUT_AT
__attribute__((unused)) static int32_t *gp5_link_out(void) { return (int32_t *)LINK_OUT; }
static void fw_link_early(const int32_t *in, int32_t *out);
#else
__attribute__((unused)) static int32_t *gp5_link_out(void) { return (int32_t *)(RAW_TX + 4u); }
#endif
static void spi1_take(void) {                             /* before fw_process(): find the sync word, copy */
    const volatile uint8_t *r = (const volatile uint8_t *)rx_at;
    volatile uint8_t *d = (volatile uint8_t *)LINK_IN;
    uint32_t o;
    link_in = LINK_IN;
    for (o = 0; o <= LINK_PAD; o++)
        if (r[o] == (uint8_t)LINK_SYNC_N && r[o + 1] == (uint8_t)(LINK_SYNC_N >> 8) &&
            r[o + 2] == (uint8_t)(LINK_SYNC_N >> 16) && r[o + 3] == (uint8_t)(LINK_SYNC_N >> 24)) break;
    if (o > LINK_PAD) {
        for (uint32_t i = 0; i < LINK_T; i++) REG(LINK_IN + 4u * i) = 0;
        link_lag = 0xFFFFFFFFu; ST[23]++; link_clean = 0;  /* exchanges without the sync word */
        return;
    }
    link_lag = o;
    if (!link_up && ++link_clean >= 64u) link_up = ST[13];
    rx_at = RAW_RX + ((0u - o) & link_in_place);
    if (!((uint32_t)(r + o) & 3u)) link_in = (uint32_t)(r + o + 4u);
    else for (uint32_t i = 0; i < LINK_T * 4u; i++) d[i] = r[o + 4u + i];
}
/* Before a hand-over (0x7F05): SPI-1 back to the state of a firmware without the link (control 0x21000, as measured)
 * and its two DMA channels off, so the wires to the control processor are as the factory loader expects them. */
static void spi1_quiet(void) {
    REG(DMA0 + 0x100) &= ~1u;
    REG(DMA0 + 0x120) &= ~1u;
    REG(DMA0 + 0x28) = 0xFFu;
    REG(SPI1 + 0x04) = 0x00021000u;
}
#ifdef GP5_SPI_SWEEP
/* SPI-1 clock sweep (1.2 bench, firmware.json audio.spi_sweep): the stock +0x10 value's field is not documented, so
 * each candidate below runs for 2 s (after 0.5 s back on stock to let both sides find each other again) and is
 * scored by the exchanges without the control processor's sync word and by the wire time, timed every 32nd exchange
 * by waiting for it. A candidate with more than 50 misses is cut short. Then the fastest one with no misses stays.
 * Results (command 0x7F0F): one word per candidate, value | misses (to 255) << 12 | wire cycles / 64 << 20;
 * then the chosen value and the state (candidate index, 0xFF done). */
static const uint16_t spi_try[] = { 0x3EA, 0x3E9, 0x3E8, 0x3E6, 0x3E4, 0x3E2, 0x3E0, 0x2EA, 0x1EA, 0x0EA, 0x3DA, 0x3CA,
                                    0x3AA, 0x36A };
#define SPI_N   (sizeof spi_try / sizeof spi_try[0])
#define SPI_RES ((volatile uint32_t *)&ST[46])            /* ST[46..59], then the chosen value and the state */
static uint32_t spi_i, spi_n, spi_miss0, spi_wire;
static void spi_sweep(void) {
    const uint32_t per_s = GP5_SAMPLE_RATE / GP5_BLOCK, settle = per_s / 2u, run = 2u * per_s;
    if (spi_i >= SPI_N) return;
    if (spi_n == settle) { REG(SPI1 + 0x10) = spi_try[spi_i]; spi_miss0 = ST[23]; spi_wire = 0; }
    uint32_t miss = spi_n > settle ? ST[23] - spi_miss0 : 0;
    if (spi_n > settle && (miss > 50u || spi_n >= settle + run)) {
        SPI_RES[spi_i] = spi_try[spi_i] | (miss > 255u ? 255u : miss) << 12 | (spi_wire / 64u > 4095u ? 4095u : spi_wire / 64u) << 20;
        REG(SPI1 + 0x10) = GP5_SPI1_CLOCK;
        spi_n = 0;
        if (++spi_i == SPI_N) {
            uint32_t best = 0;
            for (uint32_t i = 1; i < SPI_N; i++)
                if (!(SPI_RES[i] >> 12 & 0xFFu) && SPI_RES[i] >> 20 && SPI_RES[i] >> 20 < SPI_RES[best] >> 20) best = i;
            REG(SPI1 + 0x10) = SPI_RES[SPI_N] = spi_try[best];
        }
        SPI_RES[SPI_N + 1] = spi_i == SPI_N ? 0xFFu : spi_i;
        return;
    }
    spi_n++;
}
#endif
static void spi1_block(void) {
    if (dsp_quiet) return;
    REG(SPI1 + 0x04) |= 0x1000u;                          /* stock 0x5768 */
    if (REG(DMA0 + 0x20) & 0x2u) { ST[22]++; return; }    /* previous transfer still busy */
#ifdef GP5_SPI_SWEEP
    spi_sweep();
#endif
#ifdef GP5_LINK_PIPELINED
    for (uint32_t i = 0; i < LINK_PAD + 8u; i += 4u)      /* no stale sync or end word for gp5_link_head, link_take */
        REG(RAW_RX + i) = 0, REG(RAW_RX + 4u + 4u * LINK_T + i) = 0;
#endif
    REG(SPI1 + 0x04) &= ~0x1000u;                         /* stock 0x7dfc */
    REG(SPI1 + 0x08) = LINK_N;
    REG(DMA0 + 0x114) = LINK_N;
    REG(DMA0 + 0x108) = SPI1;   REG(DMA0 + 0x10C) = rx_at;
    REG(DMA0 + 0x100) = 0x800200C1u;
    REG(DMA0 + 0x134) = LINK_N;
    REG(DMA0 + 0x128) = RAW_TX; REG(DMA0 + 0x12C) = SPI1;
    REG(DMA0 + 0x120) = 0x80020091u;
    REG(DMA0 + 0x28) = 0xFFu;                             /* clear done flags (polled design) */
#ifdef GP5_LINK_PIPELINED
    link_t0 = REG(0xE0001004u);
#endif
    ST[21]++;
#ifdef GP5_SPI_SWEEP
    if (spi_i < SPI_N && spi_n > GP5_SAMPLE_RATE / GP5_BLOCK / 2u && !(spi_n & 31u)) {
        uint32_t t0 = REG(0xE0001004u), dt = 0;
        while ((REG(DMA0 + 0x20) & 0x3u) && (dt = REG(0xE0001004u) - t0) < 2u * 191900000u / GP5_SAMPLE_RATE * GP5_BLOCK) {}
        if (dt > spi_wire) spi_wire = dt;
    }
#endif
}
#endif

#if defined(GP5_USB_AUDIO) && defined(AUDIO_SPI1) && defined(GP5_FIRMWARE)
/* USB audio (OpenGP5 1.0): the platform's 64 words of the link, one stereo 16-bit frame each (left in the low half),
 * as on the USB wire. Recording (unless the firmware records on the control processor): the firmware's finished
 * output, before the computer's playback is mixed in (no echo in a recording) and before the output level (the
 * volume knob is for listening). Playback: the computer's sound from the control processor, added to the outputs
 * before the output level, saturated. Full scale is +-2^31 on this side. */
/* The pedal's own sound at the outputs (command 0x7F06, from the control processor): off while the computer plays
 * it back (a DAW monitoring its input would otherwise be heard twice). Recording is unchanged. Glides over a block. */
static volatile uint8_t usb_direct_off;
static int32_t usb_direct_g = 65536;                           /* Q16, the level applied */
static volatile uint32_t usb_play_cut;                         /* Q16 taken off the computer's playback (0x7F06 word 2) */
static int32_t usb_play_g = 65536;
static void usb_audio_block(int32_t *bl, int32_t *br) {
    const volatile uint32_t *play = (const volatile uint32_t *)(gp5_link_in() + GP5_USB_PLAY_AT);
#ifndef GP5_USB_RECORD_CONTROL
    int32_t *rec = gp5_link_out() + GP5_USB_REC_AT;
    for (int i = 0; i < (int)GP5_BLOCK; i++)
        rec[i] = (int32_t)(((uint32_t)bl[i] >> 16) | ((uint32_t)br[i] & 0xFFFF0000u));
#endif
    {
        int32_t g0 = usb_direct_g, d = (usb_direct_off ? 0 : 65536) - g0;
        if (g0 != 65536 || d) {
            for (int i = 0; i < (int)GP5_BLOCK; i++) {
                int32_t gi = g0 + (d * (i + 1)) / (int32_t)GP5_BLOCK;
                bl[i] = (int32_t)(((int64_t)bl[i] * gi) >> 16);
                br[i] = (int32_t)(((int64_t)br[i] * gi) >> 16);
            }
            usb_direct_g = g0 + d;
        }
    }
    int32_t p0 = usb_play_g, pd = 65536 - (int32_t)usb_play_cut - p0;
    usb_play_g = p0 + pd;
    for (int i = 0; i < (int)GP5_BLOCK; i++) {
        uint32_t w = play[i];
        int32_t g = p0 + (pd * (i + 1)) / (int32_t)GP5_BLOCK;
        int64_t l = (int64_t)bl[i] + (((int64_t)(int32_t)(w << 16) * g) >> 16);
        int64_t r = (int64_t)br[i] + (((int64_t)(int32_t)(w & 0xFFFF0000u) * g) >> 16);
        bl[i] = l > 0x7FFFFFFF ? 0x7FFFFFFF : l < -0x7FFFFFFF - 1 ? -0x7FFFFFFF - 1 : (int32_t)l;
        br[i] = r > 0x7FFFFFFF ? 0x7FFFFFFF : r < -0x7FFFFFFF - 1 ? -0x7FFFFFFF - 1 : (int32_t)r;
    }
}
#endif

#if defined(GP5_TUNER) && defined(AUDIO_SPI1) && defined(GP5_FIRMWARE) && defined(AUDIO_LEVEL)
/* The tuner (OpenGP5 1.1, platform/nds32/gp5_tuner.c). Told by the control processor (0x7F07), the firmware's sound
 * fades out over 16 blocks; then fw_process() pauses and the guitar goes to the control processor instead, at half
 * the sample rate, in the link's first 32 words. Told to stop, the firmware runs again at once, its sound held off for
 * 6 blocks (while its own link words come back) and then faded in. With the dry guitar asked for (0x7F07 value 2), the
 * guitar takes the firmware's place: the two crossfade. */
#define TUNER_ON
static volatile uint8_t tuner_want, tuner_dry;
static uint8_t tuner_hold;
static int32_t tuner_g = 65536;                                /* Q16: the firmware's sound */
static void tuner_fade(int32_t *bl, int32_t *br, const int32_t *dry) {
    int32_t t, d;
    if (tuner_want) tuner_hold = 6; else if (tuner_hold) tuner_hold--;
    t = tuner_hold ? 0 : 65536; d = t - tuner_g;
    if (d > 4096) d = 4096; else if (d < -4096) d = -4096;
    if (tuner_g == 65536 && !d) return;
    for (int i = 0; i < (int)GP5_BLOCK; i++) {
        int32_t gi = tuner_g + ((d * (i + 1)) >> 6);
        int64_t dg = tuner_dry ? (int64_t)dry[i] * (65536 - gi) : 0;
        bl[i] = (int32_t)(((int64_t)bl[i] * gi + dg) >> 16);
        br[i] = (int32_t)(((int64_t)br[i] * gi + dg) >> 16);
    }
    tuner_g += d;
}
#endif

#if BOARD_CAPTURE && defined(GP5_FIRMWARE) && defined(AUDIO_LEVEL)
/* Debug capture (link commands 0x7F08..0x7F0A, tools/gp50_capture.py): the free end of the 128 KB bank holds 16-bit
 * samples, a source the computer uploaded first, the recording after it. While a capture runs the source loops in
 * place of the ADC, and each block's ADC input or output (what goes to the DAC) is recorded, >> (16 - shift). */
extern uint32_t __code_ram_end[];
#define CAP ((int16_t *)__code_ram_end)
#define CAP_N ((0x1001E800u - (uint32_t)(uintptr_t)__code_ram_end) / 2u)
static uint32_t cap_src_len, cap_len, cap_pos, cap_src_pos, cap_tap, cap_shift;
static void cap_record(const int32_t *x) {
    for (int i = 0; i < (int)GP5_BLOCK && cap_pos < cap_len; i++) {
        int32_t s = x[i] >> (16 - cap_shift);
        CAP[cap_src_len + cap_pos++] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
    }
}
#endif

/* Poll: when all 4 channels finished a block, arm the other half and pass the finished input
 * half straight to the finished output half (it plays one block later). Returns 1 per block. */
#define GUITAR(i) BOARD_GUITAR(inL[i], inR[i])
#define LEVEL_GLIDE 4096                                       /* Q16 level per block */
static int audio_poll(void) {
    ST[18] = REG(ADMA + 0x1C);
#if GP5_AUDIO_IRQ >= 2
    if (!irq_on) audio_irq();                     /* polled: the handler's own take, arm included */
    LAT(lat_poll(0));
    if (irq_ready == irq_taken) return 0;
    irq_taken = irq_ready, irq_in_block = 0;      /* the handler armed over a late block: the latest half */
    LAT(lat_done = irq_t_first);
    uint32_t fin = irq_fin;
#else
#if GP5_AUDIO_IRQ == 1
    int by_irq = irq_take();
    if (by_irq >= 0) {
        LAT(lat_poll(0));
        if (!by_irq) return 0;
        LAT(lat_done = irq_t_first);
    } else
#endif
    {
    LAT(lat_poll(REG(ADMA + 0x04) & 0xFu));
    if (!REG(ADMA + 0x00)) return 0;
    uint32_t f = REG(ADMA + 0x04) & 0xFu;
    if (!f) return 0;
    REG(ADMA + 0x08) = f;
    a_done |= f;
    if (a_done != 0xFu) return 0;
    a_done = 0;
    }
    uint32_t fin = a_half;
    a_half = fin ^ 1u;
    audio_arm(fin ^ 1u);
#endif
    volatile uint32_t *inL = (volatile uint32_t *)(ABUF + 0x000u + 4u * GP5_BLOCK * fin);
    volatile uint32_t *inR = (volatile uint32_t *)(ABUF + 0x200u + 4u * GP5_BLOCK * fin);
    volatile uint32_t *outL = (volatile uint32_t *)(ABUF + 0x400u + 4u * GP5_BLOCK * fin);
    volatile uint32_t *outR = (volatile uint32_t *)(ABUF + 0x600u + 4u * GP5_BLOCK * fin);
#ifdef AUDIO_TONE
    /* test tone: about 405 Hz square, +/-0x08000000 (~ -24 dBFS if 32-bit left-justified), both outs */
    for (int i = 0; i < (int)GP5_BLOCK; i++) {
        uint32_t ph = ST[19]++ % 109u;                 /* period 109 samples: 405 Hz at 44.1 kHz */
        uint32_t v = ph < 55u ? 0x08000000u : 0xF8000000u;
        outL[i] = v; outR[i] = v;
    }
#elif defined(AUDIO_LEVEL)
    /* As stock's main mode: guitar = inA/2 - inB/2 (differential input), the same mono sample to both
     * outputs, times the output level the NDS32 sent (Q16, 0 until it sends one). */
    {
        int32_t g = (int32_t)ST[24];
        uint32_t peak = ST[26];
#ifdef GP5_FIRMWARE
        int32_t blk[GP5_BLOCK], bl[GP5_BLOCK], br[GP5_BLOCK];
        uint32_t t0 = REG(0xE0001004u);                        /* DWT cycle counter */
        LAT(uint32_t *lr = lat_start(t0));
#if GP5_AUDIO_IRQ
        LAT(irq_block(t0));
#endif
        for (int i = 0; i < (int)GP5_BLOCK; i++) {
            int32_t m = GUITAR(i);
            uint32_t a = m < 0 ? (uint32_t)-m : (uint32_t)m;
            if (a > peak) peak = a;
            blk[i] = m;
        }
#if BOARD_CAPTURE
        const int capturing = cap_pos < cap_len;
        if (capturing && cap_tap) cap_record(blk);
        if (capturing && cap_src_len)
            for (int i = 0; i < (int)GP5_BLOCK; i++, cap_src_pos = cap_src_pos + 1 < cap_src_len ? cap_src_pos + 1 : 0)
                blk[i] = (int32_t)CAP[cap_src_pos] << 16;
#endif
        if (dsp_quiet) {                                       /* before an update: plain passthrough */
            for (int i = 0; i < (int)GP5_BLOCK; i++) { bl[i] = blk[i]; br[i] = blk[i]; }
        } else {
#ifdef TUNER_ON
            const int tuning = tuner_want && !tuner_g;         /* faded out: the guitar goes to the tuner */
#else
            const int tuning = 0;
#endif
#ifdef AUDIO_SPI1
#ifdef GP5_LINK_PIPELINED
            link_taken = 0;
#else
            spi1_take();
#endif
#ifdef GP5_LINK_EARLY
#ifdef GP5_LINK_OVERLAP
            for (uint32_t i = 0; i < LINK_T; i++) REG(RAW_TX + 4u + 4u * i) = REG(LINK_OUT + 4u * i);
            if (!tuning) fw_link_early(blk, (int32_t *)(RAW_TX + 4u));
            gp5_link_go();
            link_went = 0;
#else
            if (!tuning) fw_link_early(blk, (int32_t *)LINK_OUT);
            for (uint32_t i = 0; i < LINK_T; i++) REG(RAW_TX + 4u + 4u * i) = REG(LINK_OUT + 4u * i);
            spi1_block();
#endif
#endif
#endif
            LAT(lr[1] = REG(0xE0001004u) - t0);
            if (tuning) for (int i = 0; i < (int)GP5_BLOCK; i++) { bl[i] = 0; br[i] = 0; }
            else fw_process(blk, bl, br);
            LAT(lr[6] = REG(0xE0001004u) - t0);
#ifdef TUNER_ON
            tuner_fade(bl, br, blk);
#endif
#if defined(GP5_USB_AUDIO) && defined(AUDIO_SPI1)
#ifdef GP5_LINK_PIPELINED
            link_take();                                       /* the computer's playback rides the same exchange */
#endif
            usb_audio_block(bl, br);
#endif
#ifdef TUNER_ON
            if (tuning) {                                      /* after USB audio's words: these win */
                int32_t *o = gp5_link_out();
                for (int i = 0; i < 32; i++) o[i] = (blk[2 * i] >> 1) + (blk[2 * i + 1] >> 1);
            }
#endif
        }
        /* The level glides to the one the NDS32 sent, at most LEVEL_GLIDE per block (full scale in 16 blocks, 23 ms):
         * the sound fades in when it comes on after start-up, and a change makes no click. */
        {
            static int32_t g_now;                              /* the level applied (0 at start: muted) */
            int32_t d = g - g_now;
            if (d > LEVEL_GLIDE) d = LEVEL_GLIDE; else if (d < -LEVEL_GLIDE) d = -LEVEL_GLIDE;
            for (int i = 0; i < (int)GP5_BLOCK; i++) {
                int32_t gi = g_now + (d * (i + 1)) / (int32_t)GP5_BLOCK;
                outL[i] = (uint32_t)(int32_t)(((int64_t)bl[i] * gi) >> 16);
                outR[i] = (uint32_t)(int32_t)(((int64_t)br[i] * gi) >> 16);
            }
            g_now += d;
        }
#if BOARD_CAPTURE
        if (capturing && !cap_tap) cap_record((const int32_t *)outL);
#endif
        uint32_t dt = REG(0xE0001004u) - t0;
        ST[29] = dt;                                           /* core cycles for this block */
        int late = (REG(ADMA + 0x04) & 0xFu) != 0;
#if GP5_AUDIO_IRQ == 1
        late |= irq_on && (irq_acc || irq_ready != irq_taken);   /* the handler acks the next bits as they come */
#elif GP5_AUDIO_IRQ
        if (irq_on) {                             /* late: the next half was armed over this one; [2]: a next bit was in */
            if (link_up && (late || irq_acc)) IRQ_ST[2]++;
            late = irq_ready != irq_taken;
        }
#endif
        if (link_up && dt > ST[30]) ST[30] = dt;               /* worst block since the link is up */
        if (link_up && late) ST[31]++;                         /* next block already done: too slow */
        LAT(lat_block(lr, dt, late));
#else
        for (int i = 0; i < (int)GP5_BLOCK; i++) {
            int32_t m = GUITAR(i);
            uint32_t a = m < 0 ? (uint32_t)-m : (uint32_t)m;
            if (a > peak) peak = a;
            m = (int32_t)(((int64_t)m * g) >> 16);
            outL[i] = (uint32_t)m; outR[i] = (uint32_t)m;
        }
#endif
        ST[26] = peak;
    }
#else
    for (int i = 0; i < (int)GP5_BLOCK; i++) { outL[i] = inL[i]; outR[i] = inR[i]; }
#endif
    ST[13]++;
#if defined(AUDIO_SPI1) && !defined(GP5_LINK_EARLY)
    spi1_block();
#endif
    uint32_t orv = 0;
    for (int i = 0; i < (int)GP5_BLOCK; i++) orv |= inL[i] | inR[i];
    ST[14] = inL[0];
    ST[15] = inR[0];
    if (orv) ST[20]++;            /* blocks with any non-zero input sample */
    return 1;
}
