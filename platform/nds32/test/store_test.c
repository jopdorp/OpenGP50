/* Host test of gp5_store.c with a simulated NOR flash: programming can only clear bits, erase sets a sector to
 * FF, and the power can be cut in the middle of an erase or a program.
 *   cc -std=c99 -Wall -I platform/nds32 platform/nds32/test/store_test.c -o /tmp/store_test && /tmp/store_test */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

static uint8_t flash[0x2000];
#define STORE_BYTE(off) (flash[(off)])
#define STORE_WORD(off) (*(const uint32_t *)&flash[(off)])

static int cut_after = -1;           /* power cut: stop after this many bytes of the next program / erase */
static int erases, programs;

int gp5_flash_erase(uint32_t addr);
int gp5_flash_program(uint32_t addr, const uint32_t *src, unsigned len);
/* The background erase (1.1): begin leaves the sector "suspended", reading as garbage, until service finishes it in
 * steps; the store must finish it before it reads anything. */
static uint32_t bg_pending, bg_steps; static int bg_begins;
int gp5_flash_erase_begin(uint32_t addr, uint32_t budget_us);
int gp5_flash_service(uint32_t budget_us);
uint32_t gp5_flash_pending(void) { return bg_pending; }
#include "../gp5_store.c"

int gp5_flash_erase_begin(uint32_t addr, uint32_t budget_us)
{
    unsigned off = addr - GP5_FLASH_STORE, i;
    (void)budget_us;
    assert(!bg_pending && off % GP5_FLASH_SECTOR == 0 && off < sizeof flash);
    for (i = 0; i < GP5_FLASH_SECTOR; i++) flash[off + i] = (uint8_t)(i * 151u + 77u);   /* undefined while suspended */
    bg_pending = addr; bg_steps = 5; bg_begins++;
    return 1;
}
int gp5_flash_service(uint32_t budget_us)
{
    (void)budget_us;
    if (!bg_pending) return 0;
    if (--bg_steps) return 1;
    memset(flash + (bg_pending - GP5_FLASH_STORE), 0xFF, GP5_FLASH_SECTOR); bg_pending = 0; erases++;
    return 0;
}

int gp5_flash_erase(uint32_t addr)
{
    unsigned off = addr - GP5_FLASH_STORE, n = GP5_FLASH_SECTOR;
    assert(off % GP5_FLASH_SECTOR == 0 && off < sizeof flash);
    erases++;
    if (cut_after >= 0) { if ((unsigned)cut_after < n) n = (unsigned)cut_after; cut_after = -2; }
    memset(flash + off, 0xFF, n);
    return 0;
}

int gp5_flash_program(uint32_t addr, const uint32_t *src, unsigned len)
{
    unsigned off = addr - GP5_FLASH_STORE, i;
    assert(off + len <= sizeof flash && len % 4 == 0);
    programs++;
    if (cut_after >= 0) { if ((unsigned)cut_after < len) len = (unsigned)cut_after; cut_after = -2; }
    for (i = 0; i < len; i++) flash[off + i] &= ((const uint8_t *)src)[i];
    return 0;
}

#define ID_A 0x41414141u
#define ID_B 0x42424242u

static void fill(uint8_t *d, unsigned n, unsigned seed) { for (unsigned i = 0; i < n; i++) d[i] = (uint8_t)(seed * 31 + i * 7); }

int main(void)
{
    uint8_t in[GP5_STORE_MAX], out[GP5_STORE_MAX];
    unsigned i, k;
    memset(flash, 0xFF, sizeof flash);

    /* nothing saved yet */
    assert(gp5_store_load(ID_A, out, sizeof out) == 0);

    /* round trip, several lengths, newest wins */
    for (k = 1; k <= 300; k++) {
        unsigned n = (k * 37) % 200 + 1;
        fill(in, n, k);
        assert(gp5_store_save(ID_A, in, n) == 0);
        memset(out, 0, sizeof out);
        assert(gp5_store_load(ID_A, out, sizeof out) == n);
        assert(memcmp(in, out, n) == 0);
    }
    printf("300 saves of 1..200 bytes: %d erases, %d programs\n", erases, programs);
    assert(erases < 30);

    /* two firmwares' ids: each finds its own, as long as its last record has not been overwritten */
    fill(in, 100, 7); assert(gp5_store_save(ID_B, in, 100) == 0);
    fill(in, 50, 8); assert(gp5_store_save(ID_A, in, 50) == 0);
    assert(gp5_store_load(ID_A, out, sizeof out) == 50 && memcmp(in, out, 50) == 0);
    fill(in, 100, 7);
    assert(gp5_store_load(ID_B, out, sizeof out) == 100 && memcmp(in, out, 100) == 0);
    assert(gp5_store_load(0x43434343u, out, sizeof out) == 0);
    /* load copies at most max bytes but reports the stored length */
    memset(out, 0xEE, sizeof out);
    assert(gp5_store_load(ID_B, out, 10) == 100 && out[10] == 0xEE);

    /* largest record; too large is refused */
    fill(in, GP5_STORE_MAX, 9);
    assert(gp5_store_save(ID_A, in, GP5_STORE_MAX) == 0);
    assert(gp5_store_load(ID_A, out, sizeof out) == GP5_STORE_MAX && memcmp(in, out, GP5_STORE_MAX) == 0);
    assert(gp5_store_save(ID_A, in, GP5_STORE_MAX + 1) == -1);

    /* power cuts: during a program at every possible point, and during an erase. The previous value
     * survives every cut, and the store keeps working afterwards. */
    for (k = 0; k < 400; k++) {
        uint8_t prev[200], next[200];
        unsigned n = 150;
        fill(prev, n, 1000 + k); assert(gp5_store_save(ID_A, prev, n) == 0);
        fill(next, n, 2000 + k);
        cut_after = (int)((k * 13) % (16 + n));                    /* somewhere inside the record */
        gp5_store_save(ID_A, next, n);                             /* may fail half-way: that is the point */
        i = gp5_store_load(ID_A, out, sizeof out);
        if (cut_after == -2) {                                     /* the cut happened */
            assert(i == n && (memcmp(out, prev, n) == 0 || memcmp(out, next, n) == 0));
        }
        cut_after = -1;
        fill(next, n, 3000 + k); assert(gp5_store_save(ID_A, next, n) == 0);
        assert(gp5_store_load(ID_A, out, sizeof out) == n && memcmp(out, next, n) == 0);
    }
    /* a cut early in an erase: the sector starts blank but holds old bytes further on; saving still works */
    for (k = 0; k < 64; k++) {
        unsigned n = 600;                                          /* big records: a sector switch every 6 saves */
        int before = erases;
        fill(in, n, 5000 + k);
        cut_after = (int)(k * 61 % 4096);
        gp5_store_save(ID_A, in, n);
        if (erases == before) cut_after = -1;                      /* no erase this time: try the next save */
        cut_after = -1;
        fill(in, n, 6000 + k); assert(gp5_store_save(ID_A, in, n) == 0);
        assert(gp5_store_load(ID_A, out, sizeof out) == n && memcmp(out, in, n) == 0);
    }
    /* the background erase (1.1): with the main loop's tidy + service between saves, a sector switch finds the other
     * sector already blank (no erase inside a save), nothing is lost, and a save or load in the middle of a background
     * erase finishes it first */
    {
        int sync_before, sync_in_saves = 0, pass;
        memset(flash, 0xFF, sizeof flash); bg_begins = 0;
        fill(in, 30, 1); assert(gp5_store_save(ID_B, in, 30) == 0);          /* another firmware's record */
        for (k = 0; k < 200; k++) {
            unsigned n = 300;
            fill(in, n, 7000 + k);
            sync_before = erases - bg_begins;
            assert(gp5_store_save(ID_A, in, n) == 0);
            if (erases - bg_begins != sync_before && bg_begins) sync_in_saves++;
            for (pass = 0; pass < (int)(k % 7); pass++) { gp5_store_tidy(); gp5_flash_service(1000); }   /* a few passes */
            assert(gp5_store_load(ID_A, out, sizeof out) == n && memcmp(out, in, n) == 0);
            fill(in, 30, 1); assert(gp5_store_load(ID_B, out, sizeof out) == 30 && memcmp(out, in, 30) == 0);
        }
        printf("background erase: %d started, erases inside a save after the first: %d\n", bg_begins, sync_in_saves);
        assert(bg_begins > 10 && sync_in_saves <= 2);
    }
    /* a record only in the old sector keeps that sector from being erased: 17 other ids, one more than a switch keeps
     * (KEEP_IDS), so the last one found (the 17th) is left behind in the old sector; the tidy must leave that sector alone */
    {
        uint32_t id; int pass, begins;
        memset(flash, 0xFF, sizeof flash);
        for (id = 0; id < 17; id++) { fill(in, 8, 100 + id); assert(gp5_store_save(0x50000000u + id, in, 8) == 0); }
        for (k = 0; k < 100; k++) {                                     /* fill sector 0 until the switch */
            uint8_t before = flash[GP5_FLASH_SECTOR];
            fill(in, 200, 8000 + k); assert(gp5_store_save(ID_A, in, 200) == 0);
            if (before == 0xFF && flash[GP5_FLASH_SECTOR] != 0xFF) break;  /* the first record in sector 1: switched */
        }
        assert(k < 100);
        { rec_t r = { 0, 0, 0, 0 }; uint32_t top = 0xFFFFFFFFu; unsigned e; scan(1, 0x50000010u, 0, &r, &top, &e); assert(!r.found); }
        begins = bg_begins;
        for (pass = 0; pass < 20; pass++) { gp5_store_tidy(); gp5_flash_service(1000); }
        assert(bg_begins == begins);                                    /* not erased */
        fill(in, 8, 116); assert(gp5_store_load(0x50000010u, out, sizeof out) == 8 && memcmp(out, in, 8) == 0);
        puts("a record only in the old sector: that sector kept");
    }
    puts("ALL OK: round trips, ids, size limits, power cuts during program and erase, background erase");
    return 0;
}
