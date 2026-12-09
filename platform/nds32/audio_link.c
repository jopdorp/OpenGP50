/* GP-5 open platform: the audio link between the DSP and the control processor.
 *
 * The DSP is the SPI master: after each audio block it starts one exchange of GP5_LINK_WORDS 32-bit words each way
 * (SPI 1 there; the SPI slave + DMA channels 4 / 5 here, hal/spis.c). When an exchange has finished, the DMA
 * interrupt re-arms the next one at once with the words the firmware filled last time, then hands the words just
 * received to the firmware's on_block(), which fills the words for the exchange after that. Two buffers each way.
 * RAM is cached on this core and the DMA does not see the cache: received words are invalidated before they are
 * read, words to send are written back before the DMA reads them. */
#include <stdint.h>
#include <nds32_intrinsic.h>
#include "gp5_firmware.h"
#include "hal/spis.h"
#include "start/irq.h"
#include "gp5_tuner.h"

/* Framing (the DSP side, platform/dsp/audio.h, has the same): each side sends [sync word][GP5_LINK_WORDS words]
 * [PAD zero bytes]. This side's SPI slave keeps a few bytes queued from one exchange to the next, so the DSP finds
 * the sync word a few bytes in and copies from there; here the DSP's words are looked for the same way. */
#ifdef GP5_USB_AUDIO
#include "usb_audio.h"
#endif
/* The words in one exchange: the firmware's GP5_LINK_WORDS, plus USB audio's 64 (GP5_LINK_TOTAL from manifest.py; a
 * firmware without a link of its own gets one for USB audio). */
#ifdef GP5_LINK_TOTAL
#define LINK_T GP5_LINK_TOTAL
#else
#define LINK_T GP5_LINK_WORDS
#endif
#define SYNC_D 0xC0DE5A17u                         /* DSP -> here */
#define SYNC_N 0xC0DE5A71u                         /* here -> DSP */
#define PAD    32u
#define BYTES  (4u + LINK_T * 4u + PAD)
#define BUFW   (((BYTES + 31u) / 32u) * 8u + 8u)    /* whole cache lines, + slack for the search */
static int32_t rx[2][BUFW] __attribute__((aligned(32)));
static int32_t tx[2][BUFW] __attribute__((aligned(32)));
static int32_t in_copy[LINK_T];
static unsigned cur, waiting, started, resync;   /* resync: the last frame had no sync word: arm in the gap */
volatile uint32_t gp5_link_t_in, gp5_link_t_out;     /* cycle counter at the handler's last start / end (bt/ble.c) */
volatile uint32_t gp5_link_cycles, gp5_link_worst;   /* the firmware's on_block: cycles last block, worst (7E 14) */
static void (*on_block)(const int32_t *in, int32_t *out);
volatile uint32_t gp5_link_blocks, gp5_link_early, gp5_link_failed, gp5_link_lost, gp5_link_lag;
#ifdef GP5_USB_ON_DEMAND
/* USB audio's words only while the computer streams (platform/dsp/audio.h): otherwise an exchange stops before them.
 * What this run works out goes out two exchanges on, and its sync word's low bit tells the DSP whether the exchange
 * after that has them, which this side arms two runs on: idle[] keeps that choice per buffer, rx_idle[] the one
 * armed. */
#define BYTES_IDLE (4u + GP5_USB_PLAY_AT * 4u + PAD)
static uint8_t idle[2], rx_idle[2];
#endif

static const int32_t *find_words(const int32_t *raw)       /* the words after the DSP's sync word, or 0 */
{
    const uint8_t *r = (const uint8_t *)raw;
    uint8_t *d = (uint8_t *)in_copy;
    unsigned o, i;
    for (o = 0; o <= PAD; o++)
        if (r[o] == (uint8_t)SYNC_D && r[o + 1] == (uint8_t)(SYNC_D >> 8) &&
            r[o + 2] == (uint8_t)(SYNC_D >> 16) && r[o + 3] == (uint8_t)(SYNC_D >> 24)) break;
    if (o > PAD) return 0;
    gp5_link_lag = o;
    if (!(o & 3u)) return raw + o / 4u + 1u;
    for (i = 0; i < LINK_T * 4u; i++) d[i] = r[o + 4u + i];
    return in_copy;
}

/* the cache operation must be a constant: one loop per kind */
#define LINES(p, op) do { uint32_t a_; \
    for (a_ = (uint32_t)(p); a_ < (uint32_t)(p) + BYTES; a_ += 32u) __nds32__cctlva_wbinval_one_lvl(op, (void *)a_); \
    __nds32__dsb(); } while (0)

/* until chip select is high (between two exchanges); at most ~200,000 polls (a few ms), so a missing level can't hang */
static void wait_gap(void)
{
    unsigned n = 200000u;
    while (!gp5_spis_cs_idle() && --n) { }
}

/* Diagnostics (1.1), to find why heavy on_block work can leave the link at half rate (a test reverb's convolver, 2026-12-03:
 * the receive here completes only every other exchange until the work pauses). Each handler run records what the
 * hardware says: the slave's flags (receive overrun?), both DMA channels' status (error?), chip select at entry and when
 * re-armed (high = between exchanges, as it should be), the cycles since the last run. The last LK_N runs are kept in a
 * ring; at the second frame in a row without the DSP's sync word the ring is frozen after LK_N / 2 more runs, and the
 * main loop logs it (gp5_link_check). A few register reads a block. */
#define LK_N 12u
typedef struct { uint32_t dt, spis, rxs, txs; uint8_t cs_in, cs_arm, sync, early; } lk_ev_t;
static lk_ev_t lk_ring[LK_N];
static unsigned lk_pos, lk_after, lk_bad;
static volatile int lk_state;                       /* 0 recording, 1 counting down, 2 frozen (to be logged) */
volatile uint32_t gp5_link_mid, gp5_link_ovr, gp5_link_err, gp5_link_slow;   /* re-armed mid-exchange, overruns, DMA
                                                     * errors, runs more than 1.5 blocks after the one before */
static uint32_t lk_prev, lk_early_seen;
#ifdef GP5_LINK_PIPELINED
volatile uint8_t gp5_link_now = 1;
#endif
#define LK_BLOCK (GP5_CTL_MHZ * 1000000u / GP5_SAMPLE_RATE * GP5_BLOCK)

#ifdef GP5_SPI_SWEEP
static unsigned circ_on, circ_revert, circ_snap;     /* the slave DMA in circular mode (a sweep candidate) */
#define CIRC circ_on
#define LINK_READY() (circ_on ? gp5_spis_circ_ready(BYTES) : gp5_spis_done())
#else
#define CIRC 0
#define LINK_READY() gp5_spis_done()
#endif

static void link_rearm(int32_t *send, lk_ev_t *ev)
{
#ifdef GP5_SPI_SWEEP
    if (circ_on) { ev->cs_arm = (uint8_t)gp5_spis_cs_idle(); gp5_spis_circ_put(send, BYTES); return; }
#endif
    if (resync) wait_gap();
    ev->cs_arm = (uint8_t)gp5_spis_cs_idle();
    if (!ev->cs_arm) gp5_link_mid++;
#ifdef GP5_USB_ON_DEMAND
    rx_idle[cur] = idle[cur ^ 1u];
    gp5_spis_rearm(send, rx[cur], rx_idle[cur] ? BYTES_IDLE : BYTES);
#else
    gp5_spis_rearm(send, rx[cur], BYTES);
#endif
}

#ifdef GP5_SPI_SWEEP
/* The DSP's link sweep (platform/dsp/spi_sweep.h, audio.h): while its frames carry SW_PAT_D, on_block() and USB audio
 * pause, this side answers with its fixed frame and checks each of the DSP's against the candidate its last good header
 * named (records in gp5_sw_ctl, read by the computer through the firmware), and flips the slave bit a candidate asks
 * for from the exchange after its announcement until a settling header comes, or after SW_SLAVE_MS. */
#include "spi_sweep.h"
#define SW_SLAVE_MS 3500u                           /* a candidate's SW_RUN exchanges, and some */
volatile uint32_t gp5_sw_ctl[SW_WORDS];
static uint32_t sw_on, sw_hdr, sw_lag, sw_bit, sw_base, sw_t, sw_pads_on, sw_pads[2];
static void sw_ctl_regs(uint32_t at)               /* both DMA channels' registers, as read */
{
    uint32_t i;
    for (i = 0; i < 8u; i++) {
        gp5_sw_ctl[SW_SNAP + at + i] = gp5_spis_ch_reg(0, 4u * i);
        gp5_sw_ctl[SW_SNAP + at + 8u + i] = gp5_spis_ch_reg(1, 4u * i);
    }
}
static void sw_ctl_on(uint32_t b)                  /* an action of this side (SW_CTL_*) */
{
    if (b != SW_CTL_CIRC) {
        gp5_spis_pads(1, sw_pads); sw_pads_on = 1;
        gp5_sw_ctl[SW_SNAP] = sw_pads[0]; gp5_sw_ctl[SW_SNAP + 1] = sw_pads[1];
    }
    if (b != SW_CTL_PADS) {
        gp5_spis_circ_start(tx[cur], BYTES);
        sw_ctl_regs(20u);
        circ_on = circ_snap = 1;
    }
}
static void sw_ctl_off(void)
{
    if (sw_pads_on) gp5_spis_pads(0, sw_pads);
    sw_pads_on = 0;
    if (circ_on) circ_revert = 1;                   /* block mode again from the main loop (gp5_link_check) */
}
static void sw_slave(uint32_t b)                   /* the slave bit + 1 to flip, 0 for none, or an action */
{
    const uint32_t was = sw_bit;
    if (b == was) return;
    if (was >= 0x80u) sw_ctl_off();
    else if (!was) sw_base = gp5_spis_ctrl();
    if (b >= 0x80u) sw_ctl_on(b);
    else if (was < 0x80u) gp5_spis_ctrl_set(b ? sw_base ^ 1u << (b - 1u) : sw_base);
    sw_bit = b; sw_t = gp5_ms();
}
static int link_sweep(int32_t *raw_words, uint32_t *out)  /* 1 while the sweep runs */
{
    const volatile uint8_t *raw = (const volatile uint8_t *)raw_words;
    const uint32_t o = sw_find(raw, SYNC_D), h = o == 0xFFu ? 0u : sw_rd(raw + o + 8u);
    uint32_t x[8], i;
    if (o != 0xFFu && sw_rd(raw + o + 4u) != SW_PAT_D) { sw_slave(0); return (int)(sw_on = 0); }
    if (!sw_on) {
        if (o == 0xFFu) return 0;
        for (i = 0; i < SW_WORDS; i++) gp5_sw_ctl[i] = 0;
        gp5_sw_ctl[1] = SW_N | SW_REC << 8 | LINK_T << 16;
        sw_on = 1; sw_hdr = 0;
    }
    if (o != 0xFFu && SW_HDR_OK(h) && (h >> 8 & 0xFu) < 2u && !sw_check(raw, BYTES, o, SYNC_D, SW_PAT_D, h, LINK_T, x)) {
        sw_slave(h >> 8 & 0xFu ? h >> 16 & 0xFFu : 0u);
        if (h >> 8 & 0xFu) gp5_sw_ctl[4u + SW_REC * (h & 0xFFu)] = h;
        sw_hdr = gp5_sw_ctl[0] = h; sw_lag = o;
    } else if (sw_hdr >> 8 & 0xFu)
        sw_frame(gp5_sw_ctl + 4u + SW_REC * (sw_hdr & 0xFFu), raw, BYTES, sw_lag, SYNC_D, SW_PAT_D,
                 (sw_hdr & ~0xF00u) | 0x200u, LINK_T);
    else gp5_sw_ctl[2]++;
    gp5_sw_ctl[3] = (gp5_sw_ctl[3] & 0xFFFFu) | sw_lag << 16;
    for (i = 0; i < BYTES; i += 4u) raw_words[i / 4u] = (int32_t)(SW_FILL * 0x01010101u);
    LINES(raw_words, NDS32_CCTL_L1D_VA_WBINVAL);
    out[0] = SW_PAT_N;
    for (i = 1; i < LINK_T; i++) out[i] = sw_word(i, SW_PAT_N);
    return 1;
}
#endif

void gp5_link_irq(void)
{
    unsigned k = cur;
    lk_ev_t ev = { 0 };
    gp5_link_t_in = __nds32__mfsr(NDS32_SR_PFMC0);
#ifdef GP5_USB_AUDIO
    uint32_t t0 = __nds32__mfsr(NDS32_SR_PFMC0);             /* a fixed time after the DSP's block: USB audio's clock */
#endif
    if (!LINK_READY()) {                                      /* receive done before send: comes again */
        gp5_link_early++;
        /* never finishing would keep this interrupt firing and starve everything else (USB too): give up */
        if (++waiting > 100000u) { gp5_irq_disable(GP5_IRQ_SPIS_DMA); gp5_link_failed = 1; }
        return;
    }
    waiting = 0;
    cur ^= 1u;
    ev.dt = gp5_link_t_in - lk_prev; lk_prev = gp5_link_t_in;
    ev.spis = gp5_spis_flags(); ev.rxs = gp5_spis_ch_status(0); ev.txs = gp5_spis_ch_status(1);
    ev.cs_in = (uint8_t)gp5_spis_cs_idle();
    ev.early = (uint8_t)(gp5_link_early - lk_early_seen); lk_early_seen = gp5_link_early;
#ifdef GP5_SPI_SWEEP
    if (circ_on) {
        gp5_spis_circ_take(rx[k], BYTES);
        if (circ_snap) { circ_snap = 0; sw_ctl_regs(4u); gp5_sw_ctl[SW_SNAP + 2] = ev.spis; gp5_sw_ctl[SW_SNAP + 3] = gp5_spis_ctrl(); }
    }
#endif
    if (ev.spis & 8u) gp5_link_ovr++;
    if ((ev.rxs | ev.txs) & 0x400u) gp5_link_err++;
    if (gp5_link_blocks > 10u && ev.dt > LK_BLOCK + LK_BLOCK / 2u) gp5_link_slow++;
    /* After a hiccup (interrupts off longer than a block, e.g. a flash write on a preset switch) this handler can run in
     * the middle of one of the DSP's exchanges: arming then starts our transfers part-way into its frames, and they
     * stay cut in two (2026-11-17: ~30 s without sync per switch at 320 MHz). So after a frame without the sync word
     * the next exchange is armed between two of the DSP's (chip select high, ~80 us of each block): back in step at
     * once. Otherwise at once, as always (a few bytes late is fine: the sync word is looked for in the first PAD
     * bytes; waiting for the gap every time skipped whole exchanges now and then: clicks). */
#ifdef GP5_LINK_PIPELINED
    if (!gp5_link_now)
#endif
    link_rearm(tx[cur], &ev);
    if (!CIRC) LINES(rx[k], NDS32_CCTL_L1D_VA_INVAL);
#ifdef GP5_USB_AUDIO
    if (1) {                                                  /* USB audio needs the words even without on_block */
#else
    if (on_block) {
#endif
        const int32_t *in = find_words(rx[k]);
        unsigned i;
        resync = !in;
#ifdef GP5_SPI_SWEEP
        if (CIRC && resync) circ_revert = 1;              /* a cut exchange left the stream out of step: chip select realigns the block mode */
#endif
        if (!in) { for (i = 0; i < LINK_T; i++) in_copy[i] = 0; in = in_copy; gp5_link_lost++; }
        ev.sync = (uint8_t)!resync;
#ifdef GP5_USB_ON_DEMAND
        if (rx_idle[k]) { for (i = 0; i < LINK_T; i++) in_copy[i] = i < GP5_USB_PLAY_AT ? in[i] : 0; in = in_copy; }
#endif
#ifdef GP5_SPI_SWEEP
        const int pattern = link_sweep(rx[k], (uint32_t *)tx[k] + 1);
#else
        const int pattern = 0;
#endif
        if (lk_state < 2) {
            lk_ring[lk_pos] = ev; lk_pos = (lk_pos + 1u) % LK_N;
            lk_bad = resync ? lk_bad + 1u : 0u;
            if (lk_state == 0 && lk_bad >= 2u && gp5_link_blocks > 2000u) { lk_state = 1; lk_after = LK_N / 2u; }
            else if (lk_state == 1 && !--lk_after) lk_state = 2;
        }
        if (!pattern && gp5_tuner_link(in, tx[k] + 1, LINK_T)) {  /* the tuner has the link (1.1): no on_block, and */
            for (i = 0; i < LINK_T; i++) in_copy[i] = 0;          /* nothing recorded from the guitar it was sent */
            in = in_copy;
        } else if (!pattern && on_block) {
            uint32_t c0 = __nds32__mfsr(NDS32_SR_PFMC0);          /* its cycles, for the load report (7E 14) */
            on_block(in, tx[k] + 1);
            gp5_link_cycles = __nds32__mfsr(NDS32_SR_PFMC0) - c0;
            if (gp5_link_cycles > gp5_link_worst && gp5_link_blocks > 100u) gp5_link_worst = gp5_link_cycles;
        }
#ifdef GP5_USB_AUDIO
        if (!pattern) usb_audio_link_block(in, tx[k] + 1, t0); /* after the firmware: its recorded block is in */
#endif
    }
#ifdef GP5_USB_ON_DEMAND
    idle[k] = !usb_audio_get_interface(USB_AUDIO_IF_PLAY) && !usb_audio_get_interface(USB_AUDIO_IF_REC);
    tx[k][0] = (int32_t)(idle[k] ? SYNC_N - 1u : SYNC_N);
#endif
    LINES(tx[k], NDS32_CCTL_L1D_VA_WB);
#ifdef GP5_LINK_PIPELINED
    if (gp5_link_now) link_rearm(tx[k], &ev);                 /* what was just worked out goes in the next exchange */
#endif
    gp5_link_blocks++;
    gp5_link_t_out = __nds32__mfsr(NDS32_SR_PFMC0);
}

static void link_arm(void)                         /* (re)start the exchanges from a clean state */
{
    unsigned i;
    gp5_irq_disable(GP5_IRQ_SPIS_DMA);
#ifdef GP5_SPI_SWEEP
    circ_on = 0;
#endif
    for (i = 0; i < BUFW; i++) { rx[0][i] = rx[1][i] = 0; tx[0][i] = tx[1][i] = 0; }
    tx[0][0] = tx[1][0] = (int32_t)SYNC_N;
    tx[0][1 + LINK_T] = tx[1][1 + LINK_T] = (int32_t)~SYNC_N;   /* after the words: the DSP knows they are all in */
    LINES(rx[0], NDS32_CCTL_L1D_VA_WBINVAL); LINES(rx[1], NDS32_CCTL_L1D_VA_WBINVAL);
    LINES(tx[0], NDS32_CCTL_L1D_VA_WB); LINES(tx[1], NDS32_CCTL_L1D_VA_WB);
    cur = 0; waiting = 0; resync = 0; gp5_link_failed = 0;
#ifdef GP5_USB_ON_DEMAND
    idle[0] = idle[1] = rx_idle[0] = rx_idle[1] = 0;
#endif
    gp5_spis_init();
    /* Lowest priority: a heavy on_block() can take most of a block, and the 1 ms tick (0) and the DSP link's
     * receive (2, a 4-byte FIFO that overruns after ~80 us) must be able to interrupt it. The handler re-arms
     * the next exchange first, so a short pause costs nothing (NAM, 2026-11-14: at 83 % the DSP's replies
     * were lost, so the output level never reached it and the outputs stayed muted). */
    gp5_irq_priority(GP5_IRQ_SPIS_DMA, 3);
    wait_gap();                                     /* start between two exchanges too */
    gp5_spis_start(tx[0], rx[0], BYTES);
    gp5_irq_enable(GP5_IRQ_SPIS_DMA);
}

void gp5_link_start(void (*fn)(const int32_t *in, int32_t *out))
{
    on_block = fn;
    started = 1;
    link_arm();
}

/* The main loop calls this every pass. If the exchanges stop for LINK_STALL_MS while the link should run, they are
 * started again and the log says so. On the pedal (2026-11-19) some builds of Dreamcatcher 1.4.0 never got a single
 * exchange after start-up, every time, while the same code with two more log lines ran every time: the cause
 * depends on where the code lands and was not found. Whatever stops the link, it must not stay stopped: a firmware
 * whose sound runs here would play dry with no sign of why. (Since 1.1 a flash write no longer holds the link's
 * interrupt for long: hal/flash.c suspends it whenever an interrupt waits.) */
#define LINK_STALL_MS 50u                           /* ~34 blocks */
uint32_t gp5_link_restarts;
void gp5_link_check(void)
{
    static uint32_t seen, since;
    uint32_t now = gp5_ms(), b = gp5_link_blocks;
    if (!started) return;
#ifdef GP5_SPI_SWEEP
    if (circ_revert) { circ_revert = 0; link_arm(); }
    if (sw_bit && now - sw_t > SW_SLAVE_MS) {       /* the DSP's settling header never came through */
        const int g = GIE_STATE_GET();
        GIE_DISABLE(); sw_slave(0); gp5_sw_ctl[3]++;
        if (g) GIE_ENABLE();
    }
#endif
    if (lk_state == 2) {                            /* the diagnostics' ring, frozen around a run of lost frames */
        static unsigned dumps;
        unsigned i;
        if (dumps++ < 4u) {
            gp5_log("audio link: frames lost (mid-exchange re-arms %u, overruns %u, DMA errors %u, slow runs %u, lost %u, early %u); last %u runs:",
                    (unsigned)gp5_link_mid, (unsigned)gp5_link_ovr, (unsigned)gp5_link_err, (unsigned)gp5_link_slow,
                    (unsigned)gp5_link_lost, (unsigned)gp5_link_early, LK_N);
            for (i = 0; i < LK_N; i++) {
                const lk_ev_t *e = &lk_ring[(lk_pos + i) % LK_N];
                gp5_log(" dt %u%% spis %x rx %x tx %x cs %u/%u sync %u early %u", (unsigned)(e->dt * 100u / LK_BLOCK),
                        (unsigned)e->spis, (unsigned)e->rxs, (unsigned)e->txs, e->cs_in, e->cs_arm, e->sync, e->early);
            }
        }
        lk_bad = 0; lk_state = 0;                   /* record again (logged at most 4 times) */
    }
    if (b != seen || !since) { seen = b; since = now ? now : 1u; return; }
    if (now - since < LINK_STALL_MS) return;
    gp5_link_restarts++;
    if (gp5_link_restarts & 1u) {                   /* first: clear the DMA flags and let the channels run on (a channel
                                                     * stopped with done + error comes back from this; arming afresh
                                                     * ran into the same state again, 2026-11-23) */
        gp5_spis_clear_flags();
        seen = gp5_link_blocks; since = gp5_ms() ? gp5_ms() : 1u;
        return;
    }
    if (gp5_link_restarts <= 10u)
        gp5_log("audio link: no exchange for %u ms (%u so far, %s, %u waits, %u lost): starting it again",
                (unsigned)(now - since), (unsigned)b, gp5_link_failed ? "handler gave up" : "no interrupt",
                (unsigned)gp5_link_early, (unsigned)gp5_link_lost);
    link_arm();
    seen = gp5_link_blocks; since = gp5_ms() ? gp5_ms() : 1u;
}

/* Before the hand-over to the factory loader (main.c): no more link interrupts, the slave stopped, and pins
 * A20..A23 back as they were (the loader needs A22). Harmless when the link never started. */
void gp5_link_stop(void)
{
    gp5_irq_disable(GP5_IRQ_SPIS_DMA);
    gp5_spis_release();
}

int gp5_link_running(void) { return started; }
