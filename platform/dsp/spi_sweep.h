/* The audio link's SPI sweep (1.2 bench, firmware.json audio.spi_sweep): what both processors share.
 *
 * After 3 s of link the DSP (audio.h) runs SW_N candidate settings in turn: its SPI-1 clock and the length its exchange
 * is cut into (the control processor's SPI slave control bit too, audio_link.c, none at present). Both sides send fixed frames [sync][marker][header][pattern]
 * and check every frame they receive byte for byte. Per candidate and side a record of SW_REC words:
 *   [0] SPI-1 +0x04 | piece length << 20 (control side: the DSP's header)  [1] SPI-1 +0x10 | slave bit + 1 << 16 |
 *   SPI-1 +0x08 / 8 when it stalled << 24 | stalled << 31
 *   [2] good frames | bad frames << 16  [3] first bad word (0 = sync) | sync seen at (0xFF none) << 16 |
 *   frames with nothing received << 24  [4..11] the first bad frame XOR what was expected, from its first bad word.
 * A DSP record that stalled has instead of [4..11]: SPI-1 +08 (bytes left), DMA0 +114 (receive channel's count left),
 * +134 (send channel's), +100, +120, SPI-1 +14, [10] receive buffer bytes not SW_FILL | the leading ones << 16 (of the
 * piece), [11] SPI-1 +00 | DMA0 +20 << 16.
 * The XOR tells a bit shift (sampling phase) from zeros or repeats (a slave that ran dry) and byte shifts (overrun).
 * Results: SW_WORDS words, 4 of state, the records, then SW_SNAP registers the DSP read (audio.h). */
#ifndef GP5_SPI_SWEEP_H
#define GP5_SPI_SWEEP_H
#include <stdint.h>

#define SW_PAT_D   0x5EED5A17u                     /* the DSP's marker */
#define SW_PAT_N   0x5EED5A71u                     /* the control processor's */
#define SW_N       20u
#define SW_REC     12u
#define SW_SNAP    (4u + SW_N * SW_REC)
#define SW_SNAPN   68u                             /* the snapshot words after the records, see audio.h */
#define SW_WORDS   (SW_SNAP + SW_SNAPN)
/* a candidate's slave field (SW_HDR, below) from 0x80 on is an action of the control processor, not a control bit:
 * pads A20-A23 at the stronger drive with their input enables on, the slave DMA in circular mode with the transmit
 * FIFO filled before chip select, both */
#define SW_CTL_PADS  0x81u
#define SW_CTL_CIRC  0x82u
#define SW_CTL_BOTH  0x83u
#define SW_FILL    0xEEu                           /* receive buffers before each exchange */
/* the DSP's header: candidate, phase (0 settling on stock, 1 the next exchange runs the candidate, 2 running it), the
 * slave bit + 1 the candidate flips (0 none) */
#define SW_HDR(i, ph, sb) (0xA5000000u | (uint32_t)(sb) << 16 | (uint32_t)(ph) << 8 | (uint32_t)(i))
#define SW_HDR_OK(h)      ((h) >> 24 == 0xA5u && ((h) & 0xFFu) < SW_N && ((h) >> 8 & 0xFFu) <= 2u)

static inline uint32_t sw_word(uint32_t i, uint32_t seed) {
    uint32_t x = i * 0x9E3779B9u ^ seed;
    x ^= x << 13; x ^= x >> 17; return x ^ x << 5;
}
static inline uint32_t sw_rd(const volatile uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
/* word j of a frame of t link words from its sync word on: sync, marker, header, pattern, then zero padding */
static inline uint32_t sw_expect(uint32_t j, uint32_t sync, uint32_t mark, uint32_t hdr, uint32_t t) {
    return j == 0 ? sync : j == 1 ? mark : j == 2 ? hdr : j <= t ? sw_word(j - 1u, mark) : 0u;
}
static inline uint32_t sw_find(const volatile uint8_t *raw, uint32_t sync) {   /* where the sync word starts, or 0xFF */
    for (uint32_t o = 0; o <= 32u; o++) if (sw_rd(raw + o) == sync) return o;
    return 0xFFu;
}
/* the n bytes received against the frame expected from byte lag on: 0 when all is there, else 1 + its first bad word,
 * with the XOR of 8 words from there (fewer at the end) in x */
static inline uint32_t sw_check(const volatile uint8_t *raw, uint32_t n, uint32_t lag, uint32_t sync, uint32_t mark,
                                uint32_t hdr, uint32_t t, uint32_t *x) {
    const uint32_t words = (n - lag) / 4u;
    for (uint32_t j = 0; j < words; j++) {
        if (sw_rd(raw + lag + 4u * j) == sw_expect(j, sync, mark, hdr, t)) continue;
        const uint32_t f = j + 8u > words ? words - 8u : j;
        for (uint32_t k = 0; k < 8u; k++)
            x[k] = sw_rd(raw + lag + 4u * (f + k)) ^ sw_expect(f + k, sync, mark, hdr, t);
        return j + 1u;
    }
    return 0;
}
/* check a frame against a candidate's record: counts it, keeps the first bad one; 1 when it was good */
static inline int sw_frame(volatile uint32_t *r, const volatile uint8_t *raw, uint32_t n, uint32_t lag, uint32_t sync,
                           uint32_t mark, uint32_t hdr, uint32_t t) {
    uint32_t x[8], bad = sw_check(raw, n, lag, sync, mark, hdr, t, x), e = 0;
    if (!bad) { if ((r[2] & 0xFFFFu) != 0xFFFFu) r[2]++; return 1; }
    if (!(r[2] >> 16)) {
        r[3] = (bad - 1u) | sw_find(raw, sync) << 16;
        for (uint32_t k = 0; k < 8u; k++) r[4 + k] = x[k];
    }
    if (r[2] >> 16 != 0xFFFFu) r[2] += 0x10000u;
    for (uint32_t i = 0; i < n; i++) e |= raw[i] ^ SW_FILL;
    if (!e && r[3] >> 24 != 0xFFu) r[3] += 1u << 24;
    return 0;
}
#endif
