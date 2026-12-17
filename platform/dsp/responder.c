/*
 * GP-5 DSP link responder: the platform's DSP side of the link to the control processor (frames, status
 * ACKs, the periodic 0x4001 report, output level, the firmware's own commands from 0x7F10).
 * Research builds with -D STOCK_REPLIES also answer Valeton's app's start-up queries with replies recorded
 * from Valeton's DSP firmware (tools/dsp_stock/, not part of the platform).
 *
 * Link: UART0 @0x40005000, 460800 8N1, polled. Frame: [crc8][len u16 LE][0x01][payload],
 * crc8 = CRC-8 poly 0x07 over payload. Payload starts with u16 cmd = (group << 12) | index.
 *
 * Reply policy, from a survey of all 31 stock region-c handlers (dispatcher 0x5c68):
 *   data replies: (6,0) version, (2,2)/(7,2) 76-byte module info, (6,2) two floats,
 *                 (5,2) 16 bytes, (7,5) 16 bytes then ACK. Values here are zeros/placeholders.
 *   no reply:     (0,2) (4,1) (5,0) (7,4)
 *                 ((1,1) was in this list from the handler survey; on hardware the stock DSP ACKs it:
 *                 our NDS32 FW 8 gets 7 ACKs for its 7 sync commands, two of them 0x1001. 2026-11-09)
 *   every other command: status ACK  01 04 00 14   (stock 0x7b84, code 0x14 = 20)
 * Hardware so far: v1 answered only (6,0); the NDS32 accepted it, stayed in normal mode (0184),
 * and next polled (2,2) id 8 forever (black screen).
 *
 * RAM (read over J7; SWD stays enabled in this firmware):
 *   0x20007F00: [0] "GP5!" [1] heartbeat [2] boots [3] fault [4] log entries [5] log full
 *               [6] frames ok [7] data replies [8] crc errors [9] acks sent [10] silent
 *               [11] fallback ACKs (cmd/arg not in the stock table) [12] 0x4001 reports sent
 *               [13] audio blocks [14]/[15] last in L/R word [16] armed half [17] done accum [18] DMA raw status +0x1c [19] tone phase [20] non-zero input blocks
 *               [21] SPI-1 blocks armed [22] SPI-1 busy skips [23] non-zero SPI rx blocks
 *               [24] output gain, Q16 (AUDIO_LEVEL) [25] output-level commands taken [26] peak |mono| since boot
 *               [27] resident tick patch state [28] patch runs (RESIDENT_TICK_PATCH, tickpatch.h)
 *               [29] core cycles for the last audio block [30] worst block [31] late blocks (GP5_FIRMWARE)
 *               [32] pipelined link: waits for the exchange that ran out (GP5_LINK_PIPELINED)
 *   0x20000E00..0x20005BFF variables, 0x10000000..0x1001E7FF GP5_LARGE buffers (link.ld, gp5_dsp.h)
 *   0x20006E00: tick patch context, 0x20006E80: its RAM stub; 0x20000000..0x20000DC4 holds the resident's
 *               RAM image while the patch runs (nothing else of ours lives there).
 *   0x20007000: frame log, 8 bytes/entry: [cmd u16][repeat count u16][first 4 arg bytes],
 *               consecutive identical frames merged; 480 entries max. args = payload bytes 4..7.
 *   0x20006C00: 512-byte receive buffer.
 */
#include <stdint.h>

#define GP5_PLATFORM_VERSION 0x00010000u   /* 1.0: answered to the version query (the screen shows V00010000) */
#define REG(a) (*(volatile uint32_t *)(a))
#define BOOT __attribute__((cold, noinline))     /* start-up and rare paths: small rather than fast (the DSP flash is full) */
#define ST ((volatile uint32_t *)0x20007F00u)
#define LOGW ((volatile uint32_t *)0x20007000u)
#define LOG_MAX 480u
#define MAGIC 0x21355047u
#include "../board/board.h"
#include BOARD_DSP_IMPL
#define UART_DSP BOARD_DSP_UART
#define UART_CLK 96000000u
#define BAUD 460800u
#define DSP_VERSION 0x01010006u /* "V106" */

void resp_main(void) __attribute__((noreturn, used, cold));

/* No C library: GCC lowers struct copies and zero-init to these calls. volatile pointers stop GCC
 * from turning the loops back into calls to themselves. */
void *memset(void *d, int c, unsigned int n) {
    if (!(((uintptr_t)d | n) & 3u)) {                 /* aligned: a word at a time (a byte loop costs ~10 cycles a byte) */
        volatile uint32_t *w = d; uint32_t v = (uint8_t)c * 0x01010101u;
        for (n /= 4u; n--;) *w++ = v;
        return d;
    }
    volatile uint8_t *p = d;
    while (n--) *p++ = (uint8_t)c;
    return d;
}
void *memcpy(void *d, const void *s, unsigned int n) {
    if (!(((uintptr_t)d | (uintptr_t)s | n) & 3u)) {
        volatile uint32_t *w = d; const volatile uint32_t *r = s;
        for (n /= 4u; n--;) *w++ = *r++;
        return d;
    }
    volatile uint8_t *p = d; const volatile uint8_t *q = s;
    while (n--) *p++ = *q++;
    return d;
}
void *memmove(void *d, const void *s, unsigned int n) {
    if (d <= s && !(((uintptr_t)d | (uintptr_t)s | n) & 3u)) return memcpy(d, s, n);   /* forward, a word at a time */
    volatile uint8_t *p = d; const volatile uint8_t *q = s;
    if (p <= q) while (n--) *p++ = *q++;
    else { p += n; q += n; while (n--) *--p = *--q; }
    return d;
}
void default_handler(void);

/* Start-up: stack, floating-point unit on (full access for both privilege levels), then the C variables:
 * .data copied from flash, .bss and the GP5_LARGE buffers zeroed, GP5_CODE_RAM code copied from flash (link.ld). */
extern uint32_t __data_start[], __data_end[], __data_load[], __bss_start[], __bss_end[], __large_start[], __large_end[];
extern uint32_t __code_ram_start[], __code_ram_end[], __code_ram_load[];
static void __attribute__((noreturn, used, cold)) c_start(void) {
    uint32_t *d = __data_start;
    const uint32_t *s = __data_load;
    while (d < __data_end) *d++ = *s++;
    for (d = __bss_start; d < __bss_end; ) *d++ = 0;
    for (d = __large_start; d < __large_end; ) *d++ = 0;
    for (d = __code_ram_start, s = __code_ram_load; d < __code_ram_end; ) *d++ = *s++;
#if GP5_AUDIO_IRQ
    {   uint32_t sp;                                    /* the stack's high-water mark: untouched words keep the paint */
        __asm volatile("mov %0, sp" : "=r"(sp));
        for (d = (uint32_t *)0x20005C00u; (uint32_t)d < sp - 64u; ) *d++ = 0x5AC5A5C5u;
    }
#endif
    __asm volatile("dsb\n" "isb\n" ::: "memory");
    resp_main();
}

__attribute__((naked, noreturn)) void reset_handler(void) {
    __asm volatile("ldr r0, =0x20006C00\n"  /* stack below the rx buffer; status block stays clear */
                   "msr msp, r0\n"
                   "ldr r0, =0xE000ED88\n"  /* CPACR: CP10 + CP11 full access = the FPU */
                   "ldr r1, [r0]\n"
                   "orr r1, r1, #(0xF << 20)\n"
                   "str r1, [r0]\n"
                   "dsb\n"
                   "isb\n"
                   "b c_start\n");
}

/* Frames run from the 128 KB bank, CRC a nibble at a time: from flash, bit by bit, a status reply took ~60k cycles in the
 * main loop, more than a 32-sample block leaves free, so the next block started late. */
#define RAM_CODE __attribute__((section(".code_ram"), noinline))
static void audio_run(void);
#ifdef GP5_LATE_LATCH
static uint32_t lat_caller, lat_cmd;   /* the late-block latch's view of the main loop (audio.h): the last frame's command */
#endif
static RAM_CODE uint8_t crc8(const uint8_t *p, uint32_t n) {
    static const uint8_t t[16] = { 0x00, 0x07, 0x0E, 0x09, 0x1C, 0x1B, 0x12, 0x15, 0x38, 0x3F, 0x36, 0x31, 0x24, 0x23, 0x2A, 0x2D };
    uint8_t c = 0;
    while (n--) {
        c ^= *p++;
        c = (uint8_t)(c << 4) ^ t[c >> 4];
        c = (uint8_t)(c << 4) ^ t[c >> 4];
        if (!(n & 63u)) audio_run();
    }
    return c;
}

/* Sending never waits for the serial line (platform 0.5.5): bytes go into a queue that the main loop feeds to the
 * UART's FIFO between audio blocks. Waiting here stalled the loop for up to ~0.5 ms per reply (16 bytes of FIFO,
 * ~22 us a byte at 460800 baud); when that overlapped the end of an audio block, the next DMA transfer was armed
 * too late and the output clicked (heard in bypass with OpenGP5 Launchpad polling every 1.5 s, 2026-11-16). Only
 * if the queue is full does a byte wait, as before. Order is kept: every byte goes through the queue. */
#define TXQ_N 2048u                                  /* power of two */
static uint8_t txq[TXQ_N] __attribute__((section(".large")));
static uint32_t txq_head, txq_tail;                  /* head: next to send; tail: next free; zero at start-up */

static void uart_pump(void) {
    while (txq_head != txq_tail && ((REG(UART_DSP + 0x0C) >> 11) & 0x1Fu) < 16u) {
        REG(UART_DSP + 0x00) = txq[txq_head & (TXQ_N - 1u)];
        txq_head++;
    }
}

/* Received bytes into the frame buffer the main loop parses. Also called while a block waits for the audio link's wire
 * (audio.h): a 32-sample block that waits for its exchange outlasts the 16-byte receive FIFO at 460800 baud. */
#define RX_BUF ((uint8_t *)0x20006C00u)
#define RX_MAX 512u
static uint32_t rx_have, rx_got, rx_seen, rx_last;   /* bytes taken in; rx_last: the cycle count when rx_got last moved */
static uint32_t rx_full, rx_flags, rx_offs;   /* reads that found the FIFO full, its status bits seen with bytes, storm offs */
#if GP5_AUDIO_IRQ >= 2 || (!GP5_AUDIO_IRQ && defined(BOARD_DSP_RX_IRQ))
#define RX_IRQ
/* The UART's receive interrupt (uart_rx_irq) fills this ring and only the main loop empties it, with the block in the
 * audio interrupt or polled: a polled block's longest stretch without a wait on the wire (a load's slot setup) outlasts
 * the 16-byte FIFO. While that interrupt is off (before irq_start / rx_irq_start, or masked by uart_rx_irq) the main loop
 * reads the FIFO itself. */
#define RXR_N 256u
static uint8_t rxr[RXR_N];
static volatile uint32_t rxr_in, rxr_out, rx_irq_on, rx_idle, rxr_lost;
#define RX_LOST rxr_lost
#else
#define RX_LOST 0u
#endif
static BOOT void uart_service(void) {
    uart_pump();
#ifdef RX_IRQ
    uint32_t by_irq = rx_irq_on;   /* read first: bytes the handler took before it stopped go out before the FIFO's */
    while (rxr_out != rxr_in) {
        if (++rx_got, rx_have < RX_MAX) RX_BUF[rx_have++] = rxr[rxr_out & (RXR_N - 1u)];
        rxr_out++;
    }
    if (by_irq) return;
#endif
    uint32_t st = REG(UART_DSP + 0x0C), n = (st >> 4) & 0x1Fu;
    if (n) rx_flags |= st, rx_full += n >= 16u;
    for (; n; n--) {
        uint8_t b = (uint8_t)REG(UART_DSP + 0x00);
        if (++rx_got, rx_have < RX_MAX) RX_BUF[rx_have++] = b;
        audio_run();
    }
}

static RAM_CODE void uart_put(uint8_t b) {          /* sent by uart_service: a register read a byte is slow */
    while (txq_tail - txq_head >= TXQ_N) uart_pump(), audio_run();   /* full: wait for the line, the audio meanwhile */
    txq[txq_tail & (TXQ_N - 1u)] = b;
    if (!(++txq_tail & 15u)) audio_run();
}

static void send_frame(const uint8_t *payload, uint32_t n);
#ifndef GP5_LATE_LATCH
#define GP5_FMT_NO_FLOAT                            /* no %f here: it pulls in the double-precision library (3 KB of the DSP's flash) */
#include "gp5_fmt.h"
#include <stdarg.h>
static BOOT void gp5_log(const char *fmt, ...) {         /* gp5_dsp.h: a log line as frame 0x4F10 [cmd][len][text] */
    uint8_t f[4 + 101];
    va_list ap;
    unsigned n;
    va_start(ap, fmt);
    n = gp5_vfmt((char *)f + 4, 101, fmt, ap);
    va_end(ap);
    f[0] = 0x10; f[1] = 0x4F; f[2] = (uint8_t)(4 + n); f[3] = 0;
    send_frame(f, 4 + n);
}
#endif
static RAM_CODE void send_frame(const uint8_t *payload, uint32_t n) {
    uint32_t len = n + 4u;
    audio_run();
    uart_put(crc8(payload, n));
    uart_put((uint8_t)len);
    uart_put((uint8_t)(len >> 8));
    uart_put(0x01u);
    for (uint32_t i = 0; i < n; i++) uart_put(payload[i]);
    ST[7]++;
}

static void send_ack(void) { /* stock 0x7b84(20): byte0 is a literal 1, not a CRC */
    uart_put(0x01u); uart_put(0x04u); uart_put(0x00u); uart_put(0x14u);
    ST[9]++;
}


static void log_frame(uint32_t cmd, const uint8_t *args, uint32_t nargs) {
    uint32_t a = 0;
    for (uint32_t i = 0; i < 4 && i < nargs; i++) a |= (uint32_t)args[i] << (8 * i);
    uint32_t n = ST[4];
    if (n && (LOGW[2 * (n - 1)] & 0xFFFFu) == cmd && LOGW[2 * (n - 1) + 1] == a
        && (LOGW[2 * (n - 1)] >> 16) < 0xFFFFu) {
        LOGW[2 * (n - 1)] += 0x10000u;
        return;
    }
    if (n >= LOG_MAX) { ST[5] = 1; return; }
    LOGW[2 * n] = cmd | 0x10000u;
    LOGW[2 * n + 1] = a;
    ST[4] = n + 1;
}

#ifdef STOCK_REPLIES
#include "../../tools/dsp_stock/stock_replies.h"
#endif
#ifdef AUDIO_PASSTHROUGH
#include "audio.h"
/* The audio block runs from the main loop and from long command work (uart_put, crc8, gp5_yield), never inside itself:
 * a reply or a frame being checked holds the next block back by a slice of it, not the whole of it. */
static uint8_t audio_on, audio_in;
static __attribute__((noinline)) void audio_run(void) {
    if (!audio_on || audio_in || BLOCK_IN_IRQ) return;
    LAT(lat_caller = (uint32_t)(uintptr_t)__builtin_return_address(0));
    audio_in = 1;
    audio_poll();
    audio_in = 0;
}
#else
static void audio_run(void) {}
#endif
#ifdef RX_IRQ
static __attribute__((section(".data_fast"), noinline)) void uart_rx_irq(void) {
    uint32_t st = REG(UART_DSP + 0x0C), n = (st >> 4) & 0x1Fu;
#if GP5_AUDIO_IRQ
    IRQ_ST[8]++, IRQ_ST[9] = rxr_lost;
#endif
    if (!n && ++rx_idle > 64u) REG(0xE000E180u) = 1u << 8, rx_irq_on = 0, rx_offs++;   /* entries with nothing to read: polling */
    if (n) rx_flags |= st, rx_full += n >= 16u;
    for (; n; n--) {
        uint8_t b = (uint8_t)REG(UART_DSP + 0x00);
        if (rxr_in - rxr_out < RXR_N) rxr[rxr_in++ & (RXR_N - 1u)] = b;
        else rxr_lost++;
        rx_idle = 0;
    }
}
#endif
#if GP5_AUDIO_IRQ >= 2
static uint32_t hold_t;
static __attribute__((noinline)) void gp5_hold(void) {
    __asm volatile("msr basepri, %0" :: "r"(0x80u) : "memory");
    hold_t = REG(0xE0001004u);
}
static void gp5_release(void) {
    uint32_t t = REG(0xE0001004u) - hold_t;
    __asm volatile("msr basepri, %0" :: "r"(0u) : "memory");
    if (t > IRQ_ST[5]) IRQ_ST[5] = t;
}
#endif
#ifndef LAT
#define LAT(x)
#endif
#ifdef RESIDENT_TICK_PATCH
#include "tickpatch.h"
#endif

/* Stock DSP-initiated status report (region c 0x7fac/0x8088): every 32 audio blocks (~43 ms) the
 * main loop sends cmd 0x4001 with 20 bytes from 0x20003bb4 (all zero when idle, per the live RAM
 * snapshot). Handler (4,1) sends the same frame on demand. */
static void send_report(void) {
    static const uint8_t r[24] = {0x01, 0x40, 24, 0}; /* + 20 zero bytes (meters idle) */
    send_frame(r, sizeof r);
    ST[12]++;
}

/* Payload = [cmd u16][len u16][arg u32 ...]; arg = id for the module queries. Replies are the
 * exact stock bytes (stock_replies.h). Unknown (cmd, arg) -> the stock reply type for cmd. */
#ifdef AUDIO_LEVEL
/* IEEE-754 single bits -> Q16 gain, 0..65536 (1.0), no FPU use. */
static uint32_t gain_q16(uint32_t f) {
    uint32_t e = (f >> 23) & 0xFFu, m = (f & 0x7FFFFFu) | 0x800000u;
    if ((f >> 31) || e < 110u) return 0;         /* negative, or below 2^-17 */
    if (e >= 127u) return 65536u;                /* 1.0 or more */
    return m >> (134u - e);                      /* m * 2^(e-150) * 2^16 */
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
#endif

#if defined(GP5_FIRMWARE) && defined(AUDIO_LEVEL)
__attribute__((unused)) static void gp5_reply(const uint8_t *payload, uint32_t n) { send_frame(payload, n); }
__attribute__((unused)) static void gp5_ack(void) { send_ack(); }
__attribute__((unused)) static uint32_t gp5_get32(const uint8_t *p) { return get32(p); }
__attribute__((unused)) static void gp5_yield(void) { audio_run(); }
#include "gp5_dsp.h"          /* the interface: declarations the firmware implements and may use */
#include "firmware.h"         /* firmwares/<name>/dsp/firmware.h, chosen by build.py --firmware */
#endif

#ifdef GP5_LATE_LATCH
/* the late-block latch (audio.h): [from word u32] -> [cmd][len][from u32][7 words of lat] */
static RAM_CODE void lat_dump(const uint8_t *p, uint32_t n) {
    uint8_t f[8 + 28] = { 0x0B, 0x7F, sizeof f, 0 };
    uint32_t from = n >= 8 ? get32(p + 4) : 0, k;
    __asm volatile("mrs %0, primask" : "=r"(lat.primask));
    lat.iser0 = REG(0xE000E100u) | REG(0xE000E104u);
    if (from == 0xFFFFFFFFu) lat.hwm = lat.lag_max = lat.lag_hwm = lat.pump_hwm = 0;   /* [all ones]: the worst marks again */
    if (from == 0xFFFFFFFDu) link_in_place ^= 3u;
#if GP5_AUDIO_IRQ
    if (from == 0xFFFFFFFFu) lat.irq[2] = lat.irq[3] = lat.irq[5] = 0;
    lat.irq[7] = stack_used();
#endif
    if (from == 0xFFFFFFFEu) for (k = 0; k < LAT_W; k++) lat.snap[k] = lat_rec[lat_cur ^ 1u][k];   /* the last block's */
    for (k = 0; k < 4; k++) f[4 + k] = (uint8_t)(from >> (8 * k));
    for (k = 0; k < 28; k++) f[8 + k] = from + k / 4 < sizeof lat / 4 ? (uint8_t)((&lat.n)[from + k / 4] >> (8 * (k % 4))) : 0;
    send_frame(f, sizeof f);
}
#endif

static void handle(const uint8_t *p, uint32_t n) {
    uint32_t cmd = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
    audio_run();
#ifdef AUDIO_LEVEL
    /* Output level (docs/platform/protocols.md): 0x1000 globals +0x08, or
     * 0x1001 sub 0. Our NDS32 firmware sends the volume knob this way. */
    if (cmd == 0x1000 && n >= 12) { ST[24] = gain_q16(get32(p + 8)); ST[25]++; }
    if (cmd == 0x1001 && n >= 12 && get32(p + 4) == 0) { ST[24] = gain_q16(get32(p + 8)); ST[25]++; }
#endif
    uint32_t arg = n >= 8 ? (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24) : 0;
    log_frame(cmd, p + 4, n >= 4 ? n - 4 : 0);
#ifdef RESIDENT_TICK_PATCH
    if (tp_handle(cmd, p, n)) return;
#endif
#if defined(GP5_FIRMWARE) && defined(AUDIO_LEVEL)
#ifdef GP5_HAS_PARAMS
    if (cmd == 0x7F10 && n >= 12) {                              /* a parameter (1.0): [id u32][value u32] */
        uint32_t id = get32(p + 4);
        if (id < GP5_NPARAMS) {
            const gp5_param_desc_t *d = &gp5_param_table[id];
            int32_t v = (int32_t)get32(p + 8);
            v = v < d->min ? d->min : v > d->max ? d->max : v;
            gp5_param_values[id] = v;
            fw_param(id, v);
        }
        send_ack();
        return;
    }
#endif
    if (cmd >= 0x7F10 && fw_command(cmd, p, n)) return;        /* the firmware's own commands */
#endif
#ifdef STOCK_REPLIES
    for (uint32_t i = 0; i < N_REPLIES; i++) {
        if (REPLIES[i].cmd == cmd && (REPLIES[i].arg == arg || cmd == 0x6000 || cmd == 0x6002 || cmd == 0x5002)) {
            if (REPLIES[i].len) send_frame(REPLY_BLOB + REPLIES[i].off, REPLIES[i].len);
            if (REPLIES[i].ack) send_ack();
            return;
        }
    }
#else
    (void)arg;
#endif
    switch (cmd) {
#if defined(GP5_USB_AUDIO) && defined(AUDIO_SPI1) && defined(GP5_FIRMWARE) && defined(AUDIO_LEVEL)
    case 0x7F06:                      /* USB audio (1.0): [cmd][12][1 = the pedal's own sound off at the outputs] */
        if (n >= 8) usb_direct_off = get32(p + 4) != 0;
        if (n >= 12) usb_play_cut = get32(p + 8);
        send_ack();
        return;
#endif
#ifdef GP5_FIRMWARE
#ifdef AUDIO_PASSTHROUGH
#ifdef TUNER_ON
    case 0x7F07:                      /* the tuner (1.1): [cmd][12][0 off, 1 tuning, 2 tuning with the dry guitar] */
        if (n >= 8) { uint32_t v = get32(p + 4); tuner_want = v != 0; if (v) tuner_dry = v == 2; }
        send_ack();
        return;
#endif
    case 0x7F05:                      /* the control processor is about to hand over to its loader: go quiet */
#if GP5_AUDIO_IRQ
        if (irq_on) irq_fallback(4);
#endif
        dsp_quiet = 1;
#ifdef AUDIO_SPI1
        spi1_quiet();
#endif
        send_ack();
        break;
#endif
#if defined(AUDIO_SPI1) && !defined(GP5_LATE_LATCH)   /* the latch takes its flash */
    case 0x7F0E: {                    /* the audio link, for a look (gp5_link.py raw 0e7f0000): [cmd][68] blocks,
                                         exchanges started, busy skips, no sync, lag, SPI-1 +0..+0x10, DMA0 +0, +4, +0x20,
                                         +0x100, +0x104, +0x114, +0x120, +0x124 */
        uint8_t r[4 + 64] = { 0x0E, 0x7F, 68, 0 };
        uint32_t v[16] = { ST[13], ST[21], ST[22], ST[23], link_lag, REG(SPI1), REG(SPI1 + 4), REG(SPI1 + 8), REG(SPI1 + 0x10),
                           REG(DMA0), REG(DMA0 + 4), REG(DMA0 + 0x20), REG(DMA0 + 0x100), REG(DMA0 + 0x104), REG(DMA0 + 0x114),
                           REG(DMA0 + 0x120) };
        for (uint32_t i = 0; i < 64; i++) r[4 + i] = (uint8_t)(v[i / 4] >> (8 * (i % 4)));
        send_frame(r, sizeof r);
        break;
    }
#endif
#ifdef GP5_SPI_SWEEP
    case 0x7F0F: {                    /* the SPI-1 clock sweep (audio.h): [cmd][len] ST[46..61] */
        uint8_t r[4 + 64] = { 0x0F, 0x7F, 68, 0 };
        for (uint32_t i = 0; i < 64; i++) r[4 + i] = (uint8_t)(ST[46 + i / 4] >> (8 * (i % 4)));
        send_frame(r, sizeof r);
        break;
    }
#endif
#ifdef GP5_LATE_LATCH
    case 0x7F0B: lat_dump(p, n); break;   /* late-block latch (audio.h) */
#endif
#if GP5_AUDIO_IRQ
    case 0x7F0C:                      /* the audio interrupt off, back to polling (audio.h irq_fallback 5) -> ACK */
        if (irq_on) irq_fallback(5);
        send_ack();
        break;
#endif
    case 0x7F04: {                    /* DSP load: [cmd][36][cycles last block][worst since boot][late blocks]
                                         [variables in use, bytes][GP5_LARGE in use, bytes] (1.0: the last two)
                                         [receive FIFO found full][its status bits seen, counts masked | times the
                                         receive interrupt went off << 16][bytes the ring had no room for] */
        uint8_t r[36] = { 0x04, 0x7F, 36, 0 };
        gp5_hold();
        uint32_t v[8] = { ST[29], ST[30], ST[31], (uint32_t)((uintptr_t)__bss_end - (uintptr_t)__data_start),
                         (uint32_t)((uintptr_t)__large_end - (uintptr_t)__large_start), rx_full, (rx_flags & ~0xF9F0u) | rx_offs << 16, RX_LOST };
        if (n >= 8 && get32(p + 4) == 1u) { ST[30] = 0; ST[31] = 0; rx_full = rx_flags = 0; }   /* [1]: start the worst and late counts again */
        gp5_release();
        for (uint32_t i = 0; i < 32; i++) r[4 + i] = (uint8_t)(v[i / 4] >> (8 * (i % 4)));
        send_frame(r, sizeof r);
#if BOARD_CODEC_I2C && defined(AUDIO_PASSTHROUGH) && !defined(GP5_LATE_LATCH)
        if (n >= 8 && get32(p + 4) == 2u)
            gp5_log("audio codec NACK=%03x blocks=%lu DMA raw=%08lx pending=%lx", gp50_codec_nacks,
                    (unsigned long)ST[13], (unsigned long)REG(ADMA + 0x1C), (unsigned long)a_done);
#endif
        break;
    }
#endif
#if BOARD_CAPTURE && defined(GP5_FIRMWARE) && defined(AUDIO_LEVEL)
    case 0x7F08: {                    /* capture (audio.h): [source samples u32][record samples u32][tap: 0 out, 1 ADC]
                                         [shift] -> [cmd][12][started u32][room, samples u32] */
        uint32_t s = n >= 20 ? get32(p + 4) : CAP_N + 1u, r = n >= 20 ? get32(p + 8) : 0, room = CAP_N;
        uint8_t f[12] = { 0x08, 0x7F, 12, 0 };
        f[4] = s <= room && r <= room - s && get32(p + 16) <= 16u;
        if (f[4]) { gp5_hold(); cap_src_len = s; cap_tap = get32(p + 12); cap_shift = get32(p + 16); cap_src_pos = 0; cap_pos = 0; cap_len = r; gp5_release(); }
        for (uint32_t i = 0; i < 4; i++) f[8 + i] = (uint8_t)(room >> (8 * i));
        send_frame(f, sizeof f);
        break;
    }
    case 0x7F09: {                    /* capture read: [from u32] -> [cmd][len][recorded u32][record length u32][<= 40 samples] */
        uint8_t f[12 + 80] = { 0x09, 0x7F };
        uint32_t from = n >= 8 ? get32(p + 4) : 0, k, v[2] = { cap_pos, cap_len };
        for (k = 0; k < 8; k++) f[4 + k] = (uint8_t)(v[k / 4] >> (8 * (k % 4)));
        for (k = 0; k < 40 && from + k < cap_pos; k++) {
            uint16_t x = (uint16_t)CAP[cap_src_len + from + k];
            f[12 + 2 * k] = (uint8_t)x; f[13 + 2 * k] = (uint8_t)(x >> 8);
        }
        f[2] = (uint8_t)(12 + 2 * k);
        send_frame(f, 12 + 2 * k);
        break;
    }
    case 0x7F0A:                      /* capture source: [at u32][samples i16...] -> ACK; ignored while a capture runs */
        if (n >= 8 && cap_pos >= cap_len)
            for (uint32_t k = 0, at = get32(p + 4); 9 + 2 * k < n && at + k < CAP_N; k++)
                CAP[at + k] = (int16_t)(p[8 + 2 * k] | p[9 + 2 * k] << 8);
        send_ack();
        break;
#endif
    case 0x6000: {                    /* version query: [cmd][len 12][1 u32][version u32], the control side waits for it */
        static const uint8_t r[12] = { 0x00, 0x60, 12, 0, 1, 0, 0, 0,
                                       (uint8_t)GP5_PLATFORM_VERSION, (uint8_t)(GP5_PLATFORM_VERSION >> 8),
                                       (uint8_t)(GP5_PLATFORM_VERSION >> 16), (uint8_t)(GP5_PLATFORM_VERSION >> 24) };
        send_frame(r, sizeof r);
        ST[7]++;
#if BOARD_CODEC_I2C && defined(AUDIO_PASSTHROUGH)
        if (ST[7] == 1 && gp50_codec_nacks) gp5_log("audio codec NACK=%03x", gp50_codec_nacks);
#endif
#if defined(GP5_FW_ID) && !defined(GP5_LATE_LATCH)   /* the latch takes its flash; 0x7F04 has the same numbers */
        {   static int told;                  /* once: what runs here (it reaches the control processor's log) */
            if (!told) {
                told = 1;
                gp5_log("firmware %s, variables %lu of 19968 bytes, GP5_LARGE %lu of 124928", GP5_FW_ID,
                        (unsigned long)((uintptr_t)__bss_end - (uintptr_t)__data_start), (unsigned long)((uintptr_t)__large_end - (uintptr_t)__large_start));
            }
        }
#endif
        break;
    }
    case 0x4001:
        send_report();
        break;
    case 0x0002: case 0x5000: case 0x7004:
        ST[10]++;                     /* stock never replies to these */
        break;
    default:
        ST[11]++;                     /* not in the table (incl. unseen ids): stock "set" ACK */
        send_ack();
        break;
    }
}

/* in code RAM: from flash, a frame's handling pushed the block's own code out of the fetch cache, and the block after a
 * looper press ran 7-9k cycles longer, started up to 20k late (pedal session 25) */
RAM_CODE void resp_main(void) {
    REG(0xE000ED08u) = 0x4400u;
    uint32_t boots;
    if (ST[0] == MAGIC) {
        boots = ST[2] + 1u;
    } else {
        boots = 1u;
        for (int i = 4; i < 32; i++) ST[i] = 0;
        ST[35] = 0;                   /* IRQ_FAULT (audio.h): kept over a DSP reset only */
    }
    ST[34] = 0;
    ST[1] = 0;
    ST[2] = boots;
    ST[3] = 0;
    ST[0] = MAGIC;
    ST[24] = 0;                       /* output muted until the NDS32 sends a level */
    ST[25] = 0;
    ST[26] = 0;
    ST[29] = 0; ST[30] = 0; ST[31] = 0;

    board_dsp_start();
    REG(UART_DSP + 0x10) = (UART_CLK + BAUD * 8u) / (BAUD * 16u) - 1u;
    REG(UART_DSP + 0x08) = 0x202Eu;
    REG(UART_DSP + 0x04) = 0x703u;
    REG(UART_DSP + 0x14) = 0x5000u;

    /* SysTick, polled (no TICKINT): COUNTFLAG every ~2.75M core cycles = 43 ms at 64 MHz,
     * 14 ms at 192 MHz (core clock under the resident is not pinned yet). */
    REG(0xE000E010u) = 0;
    REG(0xE000E014u) = 2750000u - 1u;
    REG(0xE000E018u) = 0;
    REG(0xE000E010u) = 5u;

#ifdef AUDIO_PASSTHROUGH
#ifdef AUDIO_SPI1
    spi1_init();
#endif
    audio_init();
#if BOARD_CODEC_I2C
    audio_on = (uint8_t)board_codecs_init();
    if (!audio_on) REG(AIF) = 0;                     /* no codec answered: the audio interface stays off */
#else
    audio_on = 1;
#endif
#if GP5_AUDIO_IRQ
    if (audio_on) irq_start();
#elif defined(RX_IRQ)
    REG(0xE000E408u) = 0x40u;                     /* the receive interrupt alone; nothing else is enabled */
    REG(0xE000E280u) = 1u << 8;
    rx_irq_on = 1;
    REG(0xE000E100u) = 1u << 8;
    __asm volatile("cpsie i" ::: "memory");
#endif
#endif
    uint8_t *const buf = RX_BUF;
    for (;;) {
        ST[1]++;
#if GP5_AUDIO_IRQ >= 2
        irq_watch();
#endif
        audio_run();
        uart_service();
        if (REG(0xE000E010u) & 0x10000u) send_report();
        if (rx_got != rx_seen) rx_seen = rx_got, rx_last = REG(0xE0001004u);
        while (rx_have >= 4u) {
            uint32_t len = (uint32_t)buf[1] | ((uint32_t)buf[2] << 8);
            /* a frame still short 20 ms after the last byte (none since, this pass either) never comes whole: a lost
             * byte left a false header (a cab SLOT's slot, token, on, engine read as one), which resends only feed */
            int stale = rx_have < len && rx_got == rx_seen && REG(0xE0001004u) - rx_last > 192000000u / 50u;
            if (stale || len < 6u || len > RX_MAX || buf[3] != 0x01u) {
                for (uint32_t k = 1; k < rx_have; k++) {
                    buf[k - 1] = buf[k];
                    if (!(k & 63u)) audio_run();
                }
                rx_have--;
                continue;
            }
            if (rx_have < len) break;
            LAT(lat_cmd = (uint32_t)buf[4] | (uint32_t)buf[5] << 8 | (buf[8] & 7u) << 16 | (buf[10] & 63u) << 26);   /* + a SET's id, value */
            if (crc8(buf + 4, len - 4u) == buf[0]) { ST[6]++; handle(buf + 4, len - 4u); }
            else ST[8]++;
            for (uint32_t k = len; k < rx_have; k++) {     /* rx_have may grow inside a yield: read each pass */
                buf[k - len] = buf[k];
                if (!(k & 63u)) audio_run();
            }
            rx_have -= len;
            break;                                   /* one frame a pass: the next block is not held up by a queue */
        }
    }
}

/* An exception nobody handles. With the audio interrupt (GP5_AUDIO_IRQ): an unexpected line is masked and the code
 * carries on; a fault while the interrupt is on masks everything and resets the DSP, whose next start stays polled
 * (audio.h IRQ_FAULT). A fault in plain polling stops here as it always has. */
__attribute__((cold)) void default_handler(void) {
    uint32_t v = REG(0xE000ED04u) & 0x1FFu;
    ST[3] = 0xDEAD0000u | v;
#if GP5_AUDIO_IRQ
    if (v >= 16u) { REG(0xE000E180u + 4u * ((v - 16u) >> 5)) = 1u << ((v - 16u) & 31u); return; }
    if (irq_on) {
        __asm volatile("cpsid i" ::: "memory");
        REG(0xE000E184u) = 2u;
        IRQ_FAULT = IRQ_FAULT_TAG | v;
        REG(0xE000ED0Cu) = 0x05FA0004u;           /* SYSRESETREQ */
        __asm volatile("dsb" ::: "memory");
    }
#endif
    for (;;) {}
}

__attribute__((section(".vectors"), used))
void (*const vectors[16 + 48])(void) = {
    (void (*)(void))0x20006C00u,
    reset_handler,
#if GP5_AUDIO_IRQ
#if GP5_AUDIO_IRQ >= 2
    [2 ... 13] = default_handler,
    [14] = audio_pendsv,
    [15 ... 16 + 7] = default_handler,
    [16 + 8] = uart_rx_irq,
    [16 + 9 ... 16 + 32] = default_handler,
#else
    [2 ... 16 + 32] = default_handler,
#endif
    [16 + 33] = audio_irq,
    [16 + 34 ... 16 + 47] = default_handler,
#elif defined(RX_IRQ)
    [2 ... 16 + 7] = default_handler,
    [16 + 8] = uart_rx_irq,
    [16 + 9 ... 16 + 47] = default_handler,
#else
    [2 ... 16 + 47] = default_handler,
#endif
};
