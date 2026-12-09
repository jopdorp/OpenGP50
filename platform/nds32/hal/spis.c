#include "spis.h"
#include <nds32_intrinsic.h>
#include "../../board/board.h"
/* Register behaviour observed in the instruction simulator (tools/nds32_drvtest/spis_cases.c);
 * the call sequence is the stock app's (init 0x496c8, per-block restart 0x123e0). */

#define SPIS      0x40004000u
#define SPIS_CTRL (SPIS + 0x00)        /* bits 0..2 clock mode, 3/6/7 set by init, 5/6 DMA requests on */
#define SPIS_CLR  (SPIS + 0x08)        /* write-one: 0 rx interrupt, 1 rx FIFO, 2 tx FIFO, 3 rx overrun */
#define SPIS_TXD  (SPIS + 0x0C)
#define SPIS_RXD  (SPIS + 0x10)
#define DMA       0x4000D000u
#define CH(n)     (DMA + 0x20u * (n))  /* +0 config, +4 length, +0x10 control, +0x14 source, +0x18 destination, +0x1C status */
#define DMA_EN    (DMA + 0x100)        /* one bit per channel */
#define CH_RX     4
#define CH_TX     5
#define PIN_MUX   BOARD_LINK_MUX_REG
#define W(a)      (*(volatile uint32_t *)(a))

static uint32_t mux_before;                         /* A20..A23 as they were: A22 is a board control output */
static int mux_saved;
static uint32_t ie_before;                          /* A23's input enable as it was */
#define A_IN  0x40010000u                           /* port A input levels */
#define A_IE  0x40010014u                           /* port A input enables */
#define CS_BIT BOARD_LINK_CS

void gp5_spis_init(void)
{
    W(DMA_EN) &= ~((1u << CH_RX) | (1u << CH_TX));
    if (!mux_saved) { mux_before = W(PIN_MUX); mux_saved = 1; }
    W(PIN_MUX) = (W(PIN_MUX) & ~BOARD_LINK_MUX_MASK) | BOARD_LINK_MUX;
    if (mux_saved == 1) { ie_before = W(A_IE) & CS_BIT; mux_saved = 2; }
    W(A_IE) |= CS_BIT;                               /* read chip select's level too (the slave works either way) */
    W(SPIS_CTRL) = (W(SPIS_CTRL) & ~0x7u) | 0xC8u;
    W(CH(CH_RX) + 0x00) = 0x00444000u;               /* peripheral -> memory */
    W(CH(CH_RX) + 0x04) = 0; W(CH(CH_RX) + 0x08) = 0; W(CH(CH_RX) + 0x0C) = 0;
    W(CH(CH_RX) + 0x10) = 0x00010000u;
    W(CH(CH_RX) + 0x14) = SPIS_RXD;
    W(CH(CH_RX) + 0x18) = 0;
    /* clear all three flags (8: done, 9: threshold, 10: error; the vendor's DMA_InterruptFlagClear). Clearing only
     * "done" left a latched error on the receive channel (status 5), and the channel never ran again: every restart
     * of the link failed (seen 2026-11-23 on Passthrough after a flash and on NAM Loader with Bluetooth at every start;
     * clearing 0x700 by hand brought the link back at once). The error bit also comes up while the link runs, harmlessly. */
    W(CH(CH_RX) + 0x1C) = 0x700u;
    W(CH(CH_TX) + 0x00) = 0x00401021u;               /* memory -> peripheral */
    W(CH(CH_TX) + 0x04) = 0; W(CH(CH_TX) + 0x08) = 0; W(CH(CH_TX) + 0x0C) = 0;
    W(CH(CH_TX) + 0x10) = 0x00010000u;
    W(CH(CH_TX) + 0x14) = 0;
    W(CH(CH_TX) + 0x18) = SPIS_TXD;
    W(CH(CH_TX) + 0x1C) = 0x700u;
    W(SPIS_CLR) |= 0xFu;
    W(DMA_EN) |= (1u << CH_RX) | (1u << CH_TX);
}

/* A channel only (re)starts when its enable bit goes from 0 to 1: switch each one off before giving it a new buffer
 * and on again afterwards (the vendor's DMA_BlockBufSet + DMA_ChannelEnable order; the hardware showed it). Writing
 * the buffer into a channel that stays enabled leaves it stopped. */
void gp5_spis_start(const void *tx, void *rx, uint32_t n)
{
    W(SPIS_CLR) |= 0x2u;                             /* empty both FIFOs */
    W(SPIS_CLR) |= 0x4u;
    W(DMA_EN) &= ~(1u << CH_TX);
    W(CH(CH_TX) + 0x14) = (uint32_t)tx; W(CH(CH_TX) + 0x04) = n;
    W(DMA_EN) &= ~(1u << CH_RX);
    W(CH(CH_RX) + 0x18) = (uint32_t)rx; W(CH(CH_RX) + 0x04) = n;
    W(DMA_EN) |= 1u << CH_TX;
    W(DMA_EN) |= 1u << CH_RX;
    W(SPIS_CTRL) |= 0x40u;                           /* slave DMA requests on */
    W(SPIS_CTRL) |= 0x20u;
}

/* clear the channels' flags without touching anything else (they keep running): a link whose receive channel stopped
 * with done + error starts again from this, where re-arming it from scratch ran straight back into done + error
 * (2026-11-23, NAM Loader with Bluetooth: clearing these from the computer brought the link back every time) */
void gp5_spis_clear_flags(void)
{
    W(CH(CH_RX) + 0x1C) = 0x700u;
    W(CH(CH_TX) + 0x1C) = 0x700u;
}

int gp5_spis_done(void)
{
    if (!(W(CH(CH_RX) + 0x1C) & 1u) || !(W(CH(CH_TX) + 0x1C) & 1u)) return 0;
    W(SPIS_CTRL) &= ~0x60u;
    return 1;
}

void gp5_spis_rearm(const void *tx, void *rx, uint32_t n)
{
    W(SPIS_CLR) |= 0x9u;                             /* rx interrupt + overrun flags */
    W(CH(CH_RX) + 0x1C) |= 0x100u;
    W(CH(CH_TX) + 0x1C) |= 0x100u;
    gp5_spis_start(tx, rx, n);
}

/* Stop the slave (DMA requests off, both channels off) and give A20..A23 back their earlier function: the factory
 * loader needs A22 as the board control output it was, or its update session gives up. */
void gp5_spis_release(void)
{
    W(SPIS_CTRL) &= ~0x60u;
    W(DMA_EN) &= ~((1u << CH_RX) | (1u << CH_TX));
    if (mux_saved) { W(PIN_MUX) = mux_before; W(A_IE) = (W(A_IE) & ~CS_BIT) | ie_before; }
}

int gp5_spis_cs_idle(void) { return (W(A_IN) & CS_BIT) != 0; }   /* chip select high: no exchange running */

uint32_t gp5_spis_flags(void) { return W(SPIS_CLR); }
uint32_t gp5_spis_ch_status(int tx) { return W(CH(tx ? CH_TX : CH_RX) + 0x1C); }
uint32_t gp5_spis_ctrl(void) { return W(SPIS_CTRL) & ~0x60u; }
void gp5_spis_ctrl_set(uint32_t v) { W(SPIS_CTRL) = (W(SPIS_CTRL) & 0x60u) | (v & ~0x60u); }

#ifdef GP5_SPI_SWEEP
#define A_DS  0x40010094u                           /* port A drive bits */
#define PADS  0x00F00000u
void gp5_spis_pads(int on, uint32_t *v)
{
    static uint32_t ds, ie;
    if (on) { ds = W(A_DS); ie = W(A_IE); W(A_DS) = ds | PADS; W(A_IE) = ie | PADS; }
    else { W(A_DS) = (W(A_DS) & ~PADS) | (ds & PADS); W(A_IE) = (W(A_IE) & ~PADS) | (ie & PADS); }
    v[0] = W(A_DS); v[1] = W(A_IE);
}

/* circular mode as the vendor's DMA_CircularConfig sets it up (stock 0x4e838): the channel's registers cleared, the
 * block configuration + bit 21 (circular) + bit 22, +4 the FIFO size, +0x10 the threshold with bit 16, the FIFO
 * and the peripheral address as in block mode. Pointers (bytes): +8 the one the DMA moves, +0xC the program's. */
#define CIRC_N 2048u
static uint8_t crx[CIRC_N] __attribute__((aligned(32))), ctx[CIRC_N] __attribute__((aligned(32)));
static void circ_ch(int ch, uint32_t cfg, uint32_t thr, void *fifo, uint32_t per, int tx)
{
    uint32_t a;
    for (a = 0; a < 0x20; a += 4) W(CH(ch) + a) = 0;
    W(CH(ch) + 0x00) = cfg;
    W(CH(ch) + 0x04) = CIRC_N;
    W(CH(ch) + 0x10) = 0x00010000u | thr;
    W(CH(ch) + (tx ? 0x14 : 0x18)) = (uint32_t)fifo;
    W(CH(ch) + (tx ? 0x18 : 0x14)) = per;
    W(CH(ch) + 0x1C) = 0x700u;
}
static void circ_cache(void *p, uint32_t n, int inval)
{
    uint32_t a;
    for (a = (uint32_t)p; a < (uint32_t)p + n; a += 32u) {
        if (inval) __nds32__cctlva_wbinval_one_lvl(NDS32_CCTL_L1D_VA_INVAL, (void *)a);
        else __nds32__cctlva_wbinval_one_lvl(NDS32_CCTL_L1D_VA_WB, (void *)a);
    }
    __nds32__dsb();
}
void gp5_spis_circ_start(const void *tx, uint32_t n)
{
    W(DMA_EN) &= ~((1u << CH_RX) | (1u << CH_TX));
    circ_ch(CH_RX, 0x00004000u | 1u << 21 | 1u << 22 | 1u << 19, n, crx, SPIS_RXD, 0);
    circ_ch(CH_TX, 0x00001021u | 1u << 21 | 1u << 22, 0, ctx, SPIS_TXD, 1);
    W(SPIS_CLR) |= 0xFu;
    gp5_spis_circ_put(tx, n);
    W(DMA_EN) |= (1u << CH_RX) | (1u << CH_TX);
    W(SPIS_CTRL) |= 0x60u;
}
int gp5_spis_circ_ready(uint32_t n)
{
    return (CIRC_N + W(CH(CH_RX) + 0x08) - W(CH(CH_RX) + 0x0C)) % CIRC_N >= n;
}
void gp5_spis_circ_take(void *rx, uint32_t n)
{
    uint32_t rp = W(CH(CH_RX) + 0x0C), i;
    uint8_t *d = rx;
    circ_cache(crx, CIRC_N, 1);
    for (i = 0; i < n; i++) { d[i] = crx[rp]; rp = (rp + 1u) % CIRC_N; }
    W(CH(CH_RX) + 0x0C) = rp;
    W(CH(CH_RX) + 0x1C) = 0x700u;
}
void gp5_spis_circ_put(const void *tx, uint32_t n)
{
    uint32_t wp = W(CH(CH_TX) + 0x0C), i;
    const uint8_t *s = tx;
    for (i = 0; i < n; i++) { ctx[wp] = s[i]; wp = (wp + 1u) % CIRC_N; }
    circ_cache(ctx, CIRC_N, 0);
    W(CH(CH_TX) + 0x0C) = wp;
}
uint32_t gp5_spis_ch_reg(int tx, uint32_t off) { return W(CH(tx ? CH_TX : CH_RX) + off); }
#endif
