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

static void audio_init(void) {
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
 * stock used 512 B at 0x1001fc00 / 0x1001fe00 for USB audio. Ours carries the audio link (framing below).
 * DMA0 is a Faraday FTDMAC020 (stock SPI DMA setup 0x8908, its interrupt 0xf5ca): channel +0 CSR (bit 0 on, 1/2 AHB
 * master of destination/source, 3-4/5-6 destination/source address fixed, 7 handshake mode, 8-10/11-13 widths, 15
 * abort, 16-18 burst 1/4/8/..), +4 CFG (0-2 interrupt masks, 3-6 source request line, 7 its handshake, 9-12 / 13 the
 * destination's), +8 source, +0xC destination, +0x14 count; +0x08 / +0x10 clear done / error, +0x20 busy, +0x24 on,
 * +0x28 request sync per line; +0x200 + 4 * line routes a request line (0x21 + 2n SPI-n receive, 0x20 + 2n send). */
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
static uint32_t link_n = LINK_N;         /* bytes in the next exchange */
#ifdef GP5_USB_ON_DEMAND
/* USB audio's words only while the computer streams (firmware.json audio.usb_on_demand, 1.2 bench): they end the
 * exchange, and the low bit of the control processor's sync word says whether the next exchange carries them (set)
 * or stops before them. Words not sent read as 0. */
#if GP5_USB_PLAY_AT + GP5_BLOCK != LINK_T || (defined(GP5_USB_REC_AT) && GP5_USB_REC_AT != GP5_USB_PLAY_AT) || \
    defined(GP5_LINK_PIPELINED)
#error "usb_on_demand needs USB audio's words at the end of the link, and no link_pipelined"
#endif
#define LINK_N_IDLE (4u + GP5_USB_PLAY_AT * 4u + LINK_PAD)
#define SYNC_N_LOW(b) ((b) | 1u)
#else
#define SYNC_N_LOW(b) (b)
#endif
#ifndef GP5_SPI1_CLOCK
#define GP5_SPI1_CLOCK 0x3EAu            /* SPI-1 +0x10 as stock sets it: about 8 MHz (191 DSP cycles a byte) */
#endif
/* the receive channel reads one byte per request: stock's burst of 8 reads stale bytes from 16 Mbit/s on (image 47) */
#define SPI1_RX_CSR 0x800000C1u
static void spi1_init(void) {
    for (uint32_t a = RAW_RX; a < RAW_TX + LINK_N; a += 4) REG(a) = 0;
    ST[21] = ST[22] = ST[23] = ST[32] = ST[33] = ST[34] = 0;
    REG(RAW_TX) = LINK_SYNC_D;
    REG(DMA0 + 0x108) = SPI1;   REG(DMA0 + 0x10C) = RAW_RX;
    REG(DMA0 + 0x100) = SPI1_RX_CSR & ~1u;
    REG(DMA0 + 0x104) = 0x14D7u;
    REG(DMA0 + 0x228) = 0x23u;
    REG(DMA0 + 0x128) = RAW_TX; REG(DMA0 + 0x12C) = SPI1;
    REG(DMA0 + 0x120) = 0x80020090u;          /* stock 0x80020091 without arming */
    REG(DMA0 + 0x124) = 0x324Fu;
    REG(DMA0 + 0x224) = 0x22u;
    REG(DMA0 + 0x28) = 0xFFu;
    REG(DMA0 + 0x24) = 1u;
    REG(SPI1 + 0x04) = 0x000CC100u;                       /* the clock takes only with bit 4 off (image 40's sweep) */
    REG(SPI1 + 0x10) = GP5_SPI1_CLOCK;
    REG(SPI1 + 0x08) = LINK_N;
    REG(SPI1 + 0x04) = 0x000CC110u;
}
/* The firmware's view (gp5_dsp.h, GP5_AUDIO_LINK): during fw_process() gp5_link_in() holds the words the control
 * processor sent in the exchange started after the previous block (zeros if its sync word was not found), and
 * gp5_link_out() is free; spi1_block() starts the next exchange right after fw_process(). */
#ifdef GP5_LINK_PIPELINED
/* Pipelined (firmware.json audio.link_pipelined, 1.2 bench): the control processor answers a block's words in the very
 * next exchange, so the words of the exchange that started this block are read once it has finished: the first
 * gp5_link_in() of a block waits for it (at most a block; ST[32] counts the waits that ran out). */
static uint8_t link_taken;
static void spi1_take(void);
static void link_take(void) {
    if (link_taken) return;
    link_taken = 1;
    const volatile uint8_t *r = (const volatile uint8_t *)RAW_RX;   /* the DMA's busy bit clears after a byte: wait */
    uint32_t t0 = REG(0xE0001004u), o = 0;                          /* for the control processor's word after its last */
    for (;; o = o < LINK_PAD ? o + 1u : 0u) {
        const volatile uint8_t *w = r + o + 4u + 4u * LINK_T;
        if (((uint32_t)w[0] | (uint32_t)w[1] << 8 | (uint32_t)w[2] << 16 | (uint32_t)w[3] << 24) == ~LINK_SYNC_N) break;
        if (REG(0xE0001004u) - t0 > 191900000u / GP5_SAMPLE_RATE * GP5_BLOCK) { ST[32]++; break; }
        uart_service();                                             /* the command link meanwhile (responder.c) */
    }
    spi1_take();
}
__attribute__((unused)) static const int32_t *gp5_link_in(void) { link_take(); return (const int32_t *)LINK_IN; }
/* The words before word `at` of this block's exchange as soon as word `at` reads `tag`, without waiting for the rest
 * (a series stage on the control processor puts its answer first): copied into LINK_IN, 0 when they are not in by the
 * time the wire brings that many bytes, plus a quarter. The DMA writes the bytes in order as they arrive. */
static uint32_t link_t0;
__attribute__((unused)) static const int32_t *gp5_link_head(uint32_t at, uint32_t tag) {
    const volatile uint8_t *r = (const volatile uint8_t *)RAW_RX;
    const uint32_t wait = (LINK_PAD + 8u + 4u * at) * 240u;     /* 192 DSP cycles a byte at stock's clock, + 1/4 */
    uint32_t o = 0;
    do {
        for (; o <= LINK_PAD; o++)
            if (r[o] == (uint8_t)LINK_SYNC_N && r[o + 1] == (uint8_t)(LINK_SYNC_N >> 8) &&
                r[o + 2] == (uint8_t)(LINK_SYNC_N >> 16) && r[o + 3] == (uint8_t)(LINK_SYNC_N >> 24)) break;
        if (o <= LINK_PAD) {
            const volatile uint8_t *w = r + o + 4u + 4u * at;
            if (((uint32_t)w[0] | (uint32_t)w[1] << 8 | (uint32_t)w[2] << 16 | (uint32_t)w[3] << 24) == tag) {
                volatile uint8_t *d = (volatile uint8_t *)LINK_IN;
                for (uint32_t i = 0; i < 4u * at; i++) d[i] = r[o + 4u + i];
                return (const int32_t *)LINK_IN;
            }
        } else o = 0;
        uart_service();
    } while (REG(0xE0001004u) - link_t0 < wait);
    return 0;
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
    const volatile uint8_t *r = (const volatile uint8_t *)RAW_RX;
    volatile uint8_t *d = (volatile uint8_t *)LINK_IN;
    uint32_t o;
    for (o = 0; o <= LINK_PAD; o++)
        if (SYNC_N_LOW(r[o]) == (uint8_t)LINK_SYNC_N && r[o + 1] == (uint8_t)(LINK_SYNC_N >> 8) &&
            r[o + 2] == (uint8_t)(LINK_SYNC_N >> 16) && r[o + 3] == (uint8_t)(LINK_SYNC_N >> 24)) break;
    if (o > LINK_PAD) {
        for (uint32_t i = 0; i < LINK_T; i++) REG(LINK_IN + 4u * i) = 0;
        link_lag = 0xFFFFFFFFu; ST[23]++;                 /* exchanges without the sync word */
        return;
    }
    link_lag = o;
    const uint32_t seen = ST[33];                         /* lag + 1 | how often it moved << 8 */
    if ((seen & 0xFFu) != o + 1u) ST[33] = ((seen & 0xFFu) ? (seen & ~0xFFu) + 0x100u : 0u) | (o + 1u);
#ifdef GP5_LINK_PIPELINED
    const volatile uint8_t *e = r + o + 4u + 4u * LINK_T;
    if (((uint32_t)e[0] | (uint32_t)e[1] << 8 | (uint32_t)e[2] << 16 | (uint32_t)e[3] << 24) != ~LINK_SYNC_N) ST[34]++;
#endif
#ifdef GP5_USB_ON_DEMAND
    const uint32_t nw = link_n == LINK_N ? LINK_T : GP5_USB_PLAY_AT;
    link_n = r[o] & 1u ? LINK_N : LINK_N_IDLE;
#else
    const uint32_t nw = LINK_T;
#endif
    if (!(o & 3u)) for (uint32_t i = 0; i < nw; i++) REG(LINK_IN + 4u * i) = REG(RAW_RX + o + 4u + 4u * i);
    else for (uint32_t i = 0; i < nw * 4u; i++) d[i] = r[o + 4u + i];
    for (uint32_t i = nw; i < LINK_T; i++) REG(LINK_IN + 4u * i) = 0;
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
/* The link sweep (spi_sweep.h): each candidate, a clock and a length the exchange is cut into, runs SW_RUN exchanges
 * (cut at SW_CUT bad frames) after SW_SETTLE clean ones on stock and one that announces it; fw_process() and USB audio
 * pause with the outputs silent, and stock stays at the end. One piece goes out per block; a piece is done when SPI-1's
 * count (+0x08) is down to 0, and one that is not after 8 blocks, or SW_WAIT stock exchanges without SW_SETTLE clean ones
 * in a row, starts SPI-1 and its DMA channels afresh (the candidate skipped after 4). SPI-1's receive FIFO carries an exchange's last
 * 4 bytes into the next (the link's lag of 4) and switching it off and on drops them, so the 2 frames after a switch are
 * not counted. On the pedal (image 43/44) whole exchanges stopped mid-way at divider 1 (436 bytes) and 0 (120 bytes),
 * the receive channel off and its FIFO full: the pieces tell whether short ones get through. */
#include "spi_sweep.h"
#if defined(GP5_LINK_PIPELINED) || defined(GP5_USB_ON_DEMAND)
#error "spi_sweep checks a frame before the next exchange starts and needs a fixed length"
#endif
#define SW_STOCK04 0x000CC110u
#define SW_WARM    (3u * GP5_SAMPLE_RATE / GP5_BLOCK)
#define SW_SETTLE  64u
#define SW_RUN     512u
#define SW_CUT     64u
#define SW_WAIT    4096u
#define SW_RX_CFG 0x800200C1u
/* r10: SPI-1 +0x10, len: piece length, sb: the control processor's action (spi_sweep.h), rxcfg: the receive
 * channel's CSR (0 = stock), sync: DMA0 +0x28 (0 = stock 0xFF). The receive channel bursts 8 reads per request (as the
 * audio channels): a request at fewer than 8 bytes in the FIFO reads stale ones, so burst 1 and 4 first. */
static const struct { uint16_t r10, len; uint8_t sb; uint32_t rxcfg; uint16_t sync; } sw_c[] = {
    { GP5_SPI1_CLOCK, 0, 0, 0, 0 },                       /* stock first */
    { 0x3E9, 0, 0, 0, 0 },                                /* divider 1: the stall */
    { 0x3E9, 0, 0, 0x800000C1u, 0 }, { 0x3E9, 0, 0, 0x800100C1u, 0 },
    { 0x3E8, 0, 0, 0x800000C1u, 0 },                      /* divider 0, burst 1 */
    { 0x3E9, 0, 0, 0, 0xFFFFu },                          /* request lines 8-15 synchronised too (SPI-1 has 9, 10) */
    { GP5_SPI1_CLOCK, 0, 0, 0, 0 } };                     /* stock last */
_Static_assert(sizeof sw_c / sizeof sw_c[0] == SW_N, "SW_N");
static uint32_t sw_res[SW_WORDS] __attribute__((section(".large")));
static uint32_t sw_i, sw_n, sw_ok, sw_wait, sw_busy, sw_lag, sw_tries, sw_skip, sw_at, sw_len = LINK_N;
static uint32_t sw_rxcfg = SW_RX_CFG, sw_sync = 0xFFu;
static uint8_t sw_on, sw_phase, spi_quiet;                /* spi_quiet: fw_process() pauses */
static uint32_t sw_piece(void) { return sw_phase == 2u && sw_c[sw_i].len ? sw_c[sw_i].len : link_n; }
/* +0x04 from what it reads back, as image 40's clock sweep did: bit 4 off, the clock, on */
static void sw_set(uint32_t r10) {
    const uint32_t c = REG(SPI1 + 0x04);
    REG(SPI1 + 0x04) = c & ~0x10u;
    REG(SPI1 + 0x10) = r10;
    REG(SPI1 + 0x04) = c;
}
static void sw_snap(uint32_t at, uint32_t base, uint32_t skip, uint32_t n) {   /* words skip..n-1 from base */
    for (uint32_t i = skip; i < n; i++) sw_res[SW_SNAP + at + i] = REG(base + 4u * i);
}
/* a stalled piece (every register the DSP has for it; the first of all candidates also in full): the receive buffer
 * says whether the receive channel counted bytes that never came (full of non-fill bytes past the stall) or stopped */
static void sw_stall(volatile uint32_t *rec, const volatile uint8_t *rx, uint32_t left) {
    const volatile uint8_t *p = rx + sw_at;
    uint32_t nf = 0, lead = 0, dup = 0, d = sw_len > left ? sw_len - left : 0;
    for (uint32_t i = 0; i < sw_len; i++) {
        nf += p[i] != SW_FILL;
        if (lead == i && p[i] != SW_FILL) lead++;
        dup += i && p[i] == p[i - 1];
    }
    if (!sw_res[SW_SNAP + 3]) {
        sw_res[SW_SNAP + 3] = sw_i + 1u;
        sw_snap(16u, SPI1, 0, 12u); sw_snap(28u, DMA0, 0, 12u); sw_snap(40u, DMA0 + 0x100u, 0, 16u);
        sw_snap(56u, DMA0 + 0x220u, 0, 4u);
        sw_res[SW_SNAP + 60] = nf; sw_res[SW_SNAP + 61] = lead; sw_res[SW_SNAP + 62] = dup; sw_res[SW_SNAP + 65] = d;
        sw_res[SW_SNAP + 66] = sw_len | sw_at << 16;
        for (uint32_t i = 0; i < 4; i++) {
            sw_res[SW_SNAP + 63] |= (uint32_t)(d + i >= 4 && d + i - 4 < sw_len ? p[d + i - 4] : 0) << 8 * i;
            sw_res[SW_SNAP + 64] |= (uint32_t)(d + i < sw_len ? p[d + i] : 0) << 8 * i;
        }
    }
    rec[4] = left; rec[5] = REG(DMA0 + 0x114); rec[6] = REG(DMA0 + 0x134); rec[7] = REG(DMA0 + 0x100);
    rec[8] = REG(DMA0 + 0x120); rec[9] = REG(SPI1 + 0x14); rec[10] = nf | lead << 16;
    rec[11] = (REG(SPI1) & 0xFFFFu) | (REG(DMA0 + 0x20) & 0xFFFFu) << 16;
}
/* both channels aborted (image 46's #6 stayed busy through spi1_init alone), their flags cleared, DMA0 and SPI-1 afresh */
static void spi1_reset(void) {
    REG(DMA0 + 0x100) = (REG(DMA0 + 0x100) & ~1u) | 0x8000u;
    REG(DMA0 + 0x120) = (REG(DMA0 + 0x120) & ~1u) | 0x8000u;
    for (uint32_t k = 0; k < 100000u && REG(DMA0 + 0x20) & 3u; k++) {}
    REG(DMA0 + 0x08) = 0xFFu; REG(DMA0 + 0x10) = 0xFF00FFu;
    REG(DMA0 + 0x24) = 0u;
    spi1_init();
}
static void sw_end(void);
static void sw_restart(void) {
    spi1_reset();
    sw_res[3]++;
    if (++sw_tries > 4u && sw_phase != 2u) {              /* stock never settled before it: skip it, go on */
        sw_res[4u + SW_REC * sw_i + 1u] = sw_c[sw_i].r10 | 1u << 30;
        sw_end();
    }
}
static void sw_end(void) {                                /* this candidate is over: back to stock */
    spi1_reset();
    sw_set(GP5_SPI1_CLOCK);
    sw_rxcfg = SW_RX_CFG; sw_sync = 0xFFu;
    sw_phase = 0; sw_n = sw_ok = sw_wait = sw_tries = 0;
    if (++sw_i == SW_N) { sw_res[0] = 0xFFu; spi_quiet = 8; }
}
/* before each piece, with busy = the DMA's busy bit: 0 while the last one is still running (no new one) */
static int sw_step(uint32_t busy) {
    volatile uint8_t *rx = (volatile uint8_t *)RAW_RX;
    volatile uint32_t *rec = sw_res + 4u + SW_REC * sw_i, *tx = (volatile uint32_t *)(RAW_TX + 4u);
    uint32_t x[8];
    if (sw_i >= SW_N) {
        if (spi_quiet && !--spi_quiet) for (uint32_t i = 0; i < LINK_T; i++) tx[i] = 0;   /* no stray marker after */
        return !busy;
    }
    if (!sw_on) {
        if (busy) return 0;
        sw_n = link_lag == 0xFFFFFFFFu ? 0u : sw_n + 1u;
        if (sw_n < SW_WARM) return 1;
        for (uint32_t i = 0; i < SW_WORDS; i++) sw_res[i] = 0;
        sw_res[1] = SW_N | SW_REC << 8 | LINK_T << 16;
        sw_res[SW_SNAP] = REG(SPI1 + 0x04); sw_res[SW_SNAP + 1] = REG(SPI1 + 0x10);
        sw_snap(4u, SPI1, 1u, 12u);                       /* stock at rest, without the data register (it would pop) */
        sw_on = spi_quiet = 1; sw_n = 0;
    } else if (busy || REG(SPI1 + 0x08)) {
        if (++sw_busy < 8u) return 0;
        if (sw_phase == 2u) {                             /* what had come in, and where it stopped */
            rec[1] |= 1u << 31;
            if (!sw_skip) sw_frame(rec, rx, link_n, sw_lag, LINK_SYNC_N, SW_PAT_N, sw_word(1, SW_PAT_N), LINK_T);
            sw_stall(rec, rx, REG(SPI1 + 0x08));
        }
        sw_restart();
        if (sw_phase == 2u) sw_end();
    } else if (sw_at + sw_len < link_n) {                 /* the next piece of the same exchange */
        sw_busy = 0;
        sw_at += sw_len;
        sw_len = link_n - sw_at < sw_len ? link_n - sw_at : sw_len;
        return 1;
    } else if (sw_phase == 2u && sw_skip) sw_skip--;
    else if (sw_phase == 2u) {
        sw_frame(rec, rx, link_n, sw_lag, LINK_SYNC_N, SW_PAT_N, sw_word(1, SW_PAT_N), LINK_T);
        if (++sw_n >= SW_RUN || rec[2] >> 16 >= SW_CUT) sw_end();
    } else {
        const uint32_t o = sw_find(rx, LINK_SYNC_N);
        const int ok = o != 0xFFu && !sw_check(rx, link_n, o, LINK_SYNC_N, SW_PAT_N, sw_word(1, SW_PAT_N), LINK_T, x);
        if (ok) sw_lag = o; else sw_res[2]++;
        sw_ok = ok ? sw_ok + 1u : 0u;
        if (sw_phase == 1u) {
            rec[0] = REG(SPI1 + 0x04) | (uint32_t)sw_c[sw_i].len << 20;
            rec[1] = sw_c[sw_i].r10 | (uint32_t)sw_c[sw_i].sb << 16;
            sw_set(sw_c[sw_i].r10);
            sw_rxcfg = sw_c[sw_i].rxcfg ? sw_c[sw_i].rxcfg : SW_RX_CFG; sw_sync = sw_c[sw_i].sync ? sw_c[sw_i].sync : 0xFFu;
            if (!sw_i) sw_res[SW_SNAP + 2] = REG(SPI1 + 0x10);
            sw_phase = 2; sw_skip = 2;
        } else if (sw_ok >= SW_SETTLE) sw_phase = 1;
        else if (++sw_wait > SW_WAIT) { sw_restart(); sw_wait = 0; }
    }
    sw_busy = 0;
    sw_res[0] = sw_i < SW_N ? sw_i | sw_phase << 8 | sw_n << 12 : sw_res[0];
    sw_res[3] = (sw_res[3] & 0xFFFFu) | sw_lag << 16;
    sw_at = 0; sw_len = sw_i < SW_N ? sw_piece() : link_n;
    if (sw_i >= SW_N) tx[1] = SW_HDR(0, 0, 0);            /* settling: the control processor counts nothing more */
    else {
        tx[0] = SW_PAT_D; tx[1] = SW_HDR(sw_i, sw_phase, sw_phase ? sw_c[sw_i].sb : 0);
        for (uint32_t i = 2; i < LINK_T; i++) tx[i] = sw_word(i, SW_PAT_D);
        for (uint32_t i = 0; i < link_n; i += 4) REG(RAW_RX + i) = SW_FILL * 0x01010101u;
    }
    return 1;
}
#define SW_AT  sw_at
#define SW_LEN sw_len
#define SW_SYNC sw_sync
#define SW_RXCFG sw_rxcfg
#else
#define SW_AT  0u
#define SW_LEN link_n
#define SW_SYNC 0xFFu
#define SW_RXCFG SPI1_RX_CSR
#endif
static void spi1_block(void) {
    if (dsp_quiet) return;
    REG(SPI1 + 0x04) |= 0x1000u;                          /* stock 0x5768 */
#ifdef GP5_SPI_SWEEP
    if (!sw_step(REG(DMA0 + 0x20) & 0x2u)) { ST[22]++; return; }
#else
    if (REG(DMA0 + 0x20) & 0x2u) { ST[22]++; return; }    /* previous transfer still busy */
#endif
#ifdef GP5_SPI_SWEEP
    REG(DMA0 + 0x100) &= ~1u;                             /* channels start afresh: one left armed short ran on */
    REG(DMA0 + 0x120) &= ~1u;
#endif
#ifdef GP5_LINK_PIPELINED
    for (uint32_t i = 0; i < LINK_PAD + 4u; i += 4u)      /* no stale sync or end word for gp5_link_head, link_take */
        REG(RAW_RX + i) = 0, REG(RAW_RX + 4u + 4u * LINK_T + i) = 0;
#endif
    REG(SPI1 + 0x04) &= ~0x1000u;                         /* stock 0x7dfc */
    REG(SPI1 + 0x08) = SW_LEN;
    REG(DMA0 + 0x114) = SW_LEN;
    REG(DMA0 + 0x108) = SPI1;   REG(DMA0 + 0x10C) = RAW_RX + SW_AT;
    REG(DMA0 + 0x104) = 0x14D7u;
    REG(DMA0 + 0x100) = SW_RXCFG;
    REG(DMA0 + 0x134) = SW_LEN;
    REG(DMA0 + 0x128) = RAW_TX + SW_AT; REG(DMA0 + 0x12C) = SPI1;
    REG(DMA0 + 0x120) = 0x80020091u;
    REG(DMA0 + 0x28) = SW_SYNC;
#ifdef GP5_LINK_PIPELINED
    link_t0 = REG(0xE0001004u);
#endif
    if (ST[21] - 8192u < 16u) {                           /* the wire's pace once the link runs: cycles for bytes 16..80 */
        const uint32_t t0 = REG(0xE0001004u);
        while (REG(DMA0 + 0x114) > SW_LEN - 16u && REG(0xE0001004u) - t0 < 100000u) {}
        const uint32_t t1 = REG(0xE0001004u);
        while (REG(DMA0 + 0x114) > SW_LEN - 80u && REG(0xE0001004u) - t0 < 100000u) {}
        ST[35] = REG(0xE0001004u) - t1;
    }
#ifdef GP5_SPI_SWEEP
    if (sw_sync != 0xFFu) sw_res[SW_SNAP + 67] = REG(DMA0 + 0x28);
#endif
    ST[21]++;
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
    const volatile uint32_t *play = (const volatile uint32_t *)(LINK_IN + 4u * GP5_USB_PLAY_AT);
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
#ifdef GP5_SPI_SWEEP
#define SPI_QUIET spi_quiet
#else
#define SPI_QUIET 0
#endif
static int audio_poll(void) {
    ST[18] = REG(ADMA + 0x1C);
    if (!REG(ADMA + 0x00)) return 0;
    uint32_t f = REG(ADMA + 0x04) & 0xFu;
    if (!f) return 0;
    REG(ADMA + 0x08) = f;
    a_done |= f;
    if (a_done != 0xFu) return 0;
    a_done = 0;
    uint32_t fin = a_half;
    a_half = fin ^ 1u;
    audio_arm(fin ^ 1u);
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
            if (!tuning) fw_link_early(blk, (int32_t *)LINK_OUT);
            for (uint32_t i = 0; i < LINK_T; i++) REG(RAW_TX + 4u + 4u * i) = REG(LINK_OUT + 4u * i);
            spi1_block();
#endif
#endif
            if (tuning || SPI_QUIET) for (int i = 0; i < (int)GP5_BLOCK; i++) { bl[i] = 0; br[i] = 0; }
            else fw_process(blk, bl, br);
#ifdef TUNER_ON
            tuner_fade(bl, br, blk);
#endif
#if defined(GP5_USB_AUDIO) && defined(AUDIO_SPI1)
#ifdef GP5_LINK_PIPELINED
            link_take();                                       /* the computer's playback rides the same exchange */
#endif
            if (!SPI_QUIET) usb_audio_block(bl, br);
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
        if (dt > ST[30]) ST[30] = dt;                          /* worst block since boot */
        if (REG(ADMA + 0x04) & 0xFu) ST[31]++;                 /* next block already done: too slow */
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
