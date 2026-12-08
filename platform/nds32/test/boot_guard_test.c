/* Host test of boot_guard.c on a simulated NOR record (programming only clears bits; a cut program clears some):
 * a new app gets BOOT_TRIALS starts, then update mode at every start until confirmed or reflashed.
 *   cc -std=c99 -Wall -DGP50_BOARD=1 -I platform/nds32 platform/nds32/test/boot_guard_test.c -o /tmp/bg && /tmp/bg */
#include <assert.h>
#include <stdint.h>
#include <string.h>

static uint32_t rec[64];
static int cut_bits = -1;            /* power cut: the next program clears only these bits of its word */
#define BOOTREC_WORD(i) (rec[i])
#define BOOTREC_ADDR(i) ((uint32_t)(i))

int gp5_flash_program(uint32_t addr, const uint32_t *src, unsigned len)
{
    uint32_t clear = ~*src;
    assert(addr < 64 && len == 4);
    if (cut_bits >= 0) { clear &= (uint32_t)cut_bits; cut_bits = -1; }
    rec[addr] &= ~clear;
    return 0;
}
#include "../boot_guard.c"

static int boots_until_loader(void)
{
    int n = 0;
    while (!boot_guard_start()) { assert(boot_trial); n++; assert(n < 40); }
    return n;
}

int main(void)
{
    memset(rec, 0xFF, sizeof rec);
    assert(boots_until_loader() == BOOT_TRIALS);
    assert(boot_guard_start() == 1 && boot_guard_tries() == BOOT_TRIALS);       /* stays in update mode */

    memset(rec, 0xFF, sizeof rec);                                                  /* reflashed */
    assert(!boot_guard_start() && boot_trial);
    boot_guard_confirm();
    assert(!boot_trial);
    for (int i = 0; i < 10; i++) assert(!boot_guard_start() && !boot_trial);     /* confirmed: never counted again */

    memset(rec, 0xFF, sizeof rec);
    cut_bits = 0;                                                                   /* cut before the bit cleared */
    assert(!boot_guard_start());
    assert(boots_until_loader() == BOOT_TRIALS);                                   /* one trial more, no more */

    memset(rec, 0xFF, sizeof rec);
    assert(!boot_guard_start());
    cut_bits = 0x10;                                                                /* a cut confirmation */
    boot_guard_confirm();
    assert(!boot_guard_start() && !boot_trial);
    return 0;
}
