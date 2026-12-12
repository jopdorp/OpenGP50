/* GP-50 bench probe (E24, build flag GP50_LOADER_PROBE): which way into the factory loader works from our app, and
 * what the loader saw. Two software entries reached the loader's update path but came back to the app after ~4 s
 * without enumerating (11-26 warm jump, 12-08 restart + early hand-over); stock's own 11 6F enumerates in 0.5 s.
 *
 * Boot record, at every start before anything touches them: the retained boot flags (0x4000100C), the reset cause
 * (0x4002200C bits 0-5; cleared afterwards with bit 7, as stock does at its start, 0x55016), the hand-over mark and
 * the probe's RAM words next to it. Appended as 8 words to a 4 KB page of the app image (FF as flashed, never erased,
 * 128 starts per flash); word 5 = starts since power-up and word 6 = the variant run before this start (both from RAM,
 * 0 and FF when RAM did not survive), word 7 = the DSP's first version answer. 7E 1B <n> reads record n (0 = newest),
 * 7E 1C <v> runs variant v (probe_variant()). */
#include <stdint.h>
#include <nds32_intrinsic.h>
#include "../board/board.h"
#include "hal/flash.h"
#include "hal/wdg.h"
#include "hal/tick.h"
#include "hal/clock.h"
#include "start/cache.h"
#include "start/irq.h"
#include "hal/timer.h"
#include "proto.h"
#include "board_gp50.h"
#include "loader_probe.h"

#define REG32(a) (*(volatile uint32_t *)(a))
#define BOOT_FLAGS  0x4000100Cu
#define RESET_CAUSE 0x4002200Cu
#define TOP ((volatile uint32_t *)0x20047FE0u)     /* [0],[1] hand-over mark (main.c), [2] magic, [3] starts, [4] armed */
#define TOP_MAGIC 0x50524231u                      /* "PRB1" */

__asm__(".pushsection .bootrec,\"a\"\n.balign 256\n.global probe_log\nprobe_log: .fill 1024, 4, 0xffffffff\n.popsection");
extern const uint32_t probe_log[1024];
#define LOG(i) (((volatile const uint32_t *)probe_log)[i])

static uint32_t boot[8];
static unsigned slot = ~0u;

void probe_capture(void)
{
    int warm = TOP[2] == TOP_MAGIC;
    boot[1] = REG32(BOOT_FLAGS);
    boot[2] = REG32(RESET_CAUSE);
    boot[3] = TOP[0];
    boot[4] = TOP[1];
    boot[5] = warm ? TOP[3] + 1u : 0u;
    boot[6] = warm ? TOP[4] : 0xFFu;
    TOP[2] = TOP_MAGIC; TOP[3] = boot[5]; TOP[4] = 0;
    REG32(RESET_CAUSE) = (REG32(RESET_CAUSE) & 0xFFu) | 0x80u;
}

void probe_record(void)
{
    unsigned i;
    for (i = 0; i < 128 && LOG(8 * i) != 0xFFFFFFFFu; i++) ;
    if (i == 128) return;
    boot[0] = 0x50520000u | i;
    if (!gp5_flash_program((uint32_t)&probe_log[8 * i], boot, 28)) slot = i;
}

void probe_note(uint32_t v)
{
    if (slot < 128 && LOG(8 * slot + 7) == 0xFFFFFFFFu) gp5_flash_program((uint32_t)&probe_log[8 * slot + 7], &v, 4);
}

unsigned probe_read(unsigned back, uint8_t *out)
{
    unsigned n = 0, i;
    while (n < 128 && LOG(8 * n) != 0xFFFFFFFFu) n++;
    out[0] = (uint8_t)n;
    if (back >= n) return 1;
    for (i = 0; i < 32; i++) out[1 + i] = (uint8_t)(LOG(8 * (n - 1 - back) + i / 4) >> (8 * (i % 4)));
    return 33;
}

/* loader_handover() (proto.c, a copy of stock 0x496a0) with the probe's options at the points stock's sibling, the
 * vendor's generic jump 0xcc4e8, has them. */
static void handover(unsigned opts)
{
    uint32_t flags, a;

    REG32(BOOT_FLAGS) |= 0x02;
    REG32(BOOT_FLAGS) |= 0x20;
    if (opts & PROBE_STOCK_BITS) REG32(BOOT_FLAGS) |= 0xC0000u;     /* stock's run-time bits 18, 19 (cold emulator) */
    flags = REG32(BOOT_FLAGS);
    gp5_wdg_enable_1s();
    __nds32__gie_dis();
    gp5_cache_off();
    NVIC_DisableIRQ(0);
    gp5_timer_int_clear(1);
    if (opts & PROBE_RC_CLOCK) REG32(0x40021024u) &= ~1u;           /* 0xcc528: system clock off the PLL */
    REG32(0x4000D100) = 0;
    for (a = 0x4000D000; a < 0x4000D104; a += 4) REG32(a) = 0;
    REG32(0x40022000) = (REG32(0x40022000) & ~0x0077FFF8u) | 0x007FFFF8u;
    REG32(0x40022004) = (REG32(0x40022004) & ~0x7FFFF7FFu) | 0x7FFFF7FFu;
    REG32(BOOT_FLAGS) = flags;
    __nds32__mtsr(0, NDS32_SR_INT_MASK2);
    __nds32__mtsr(0, NDS32_SR_HSP_CTL);
    __asm__("nop");
    gp5_chip_reset_mask();
    ((void (*)(void))0)();
    for (;;) ;
}

static const uint16_t variants[] = {
    [1] = PROBE_WARM,
    [2] = PROBE_WDG_RESET,
    [3] = PROBE_SYS_RESET,
    [5] = PROBE_WARM | PROBE_USB_DETACH,
    [6] = PROBE_WARM | PROBE_STOCK_BITS,
    [7] = PROBE_WARM | PROBE_RC_CLOCK,
    [8] = PROBE_WARM | PROBE_USB_DETACH | PROBE_STOCK_BITS | PROBE_RC_CLOCK | PROBE_320MHZ,
    [9] = PROBE_WARM | PROBE_320MHZ,
};

int probe_known(unsigned v) { return v == 4 || (v < sizeof variants / sizeof variants[0] && variants[v]); }

void probe_variant(unsigned v)
{
    unsigned opts = variants[v];

    TOP[4] = v;
    board_prepare_update();                      /* stock 0x42d70..0x4711c: update output off, two 100 ms waits */
    if (opts & PROBE_USB_DETACH) {
        REG32(0x40030004u) &= ~0x03u;            /* D+ pull-up off, as hal/usb.c */
        gp5_delay_ms(500);
    }
    if (opts & PROBE_320MHZ) gp5_clock_relock(320);
    if (v == 1) loader_handover();               /* the 11-26 route, byte for byte */
    if (opts & PROBE_WARM) handover(opts);
    REG32(BOOT_FLAGS) |= 0x02;
    REG32(BOOT_FLAGS) |= 0x20;
    __nds32__gie_dis();
    if (opts & PROBE_WDG_RESET) gp5_wdg_enable_1s();
    else REG32(0x40022008u) = 1;                 /* system reset (main.c) */
    for (;;) ;
}
