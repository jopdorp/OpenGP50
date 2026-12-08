#include "flash.h"

#include <nds32_intrinsic.h>

/* No EX9 / IFC compaction in this file: an ex9.it instruction executes an entry of a table that lives in
 * flash, which must not be read while a flash command runs (build.sh compiles this file with
 * -fno-toplevel-reorder so these two lines stay around the code; the markers apply to the section they
 * are in, so they are placed in .ramfunc). */
__asm__(".pushsection .ramfunc,\"ax\",@progbits\n\t.no_ex9_begin\n\t.no_ifc_begin\n\t.popsection");

/* Flash controller registers (as the vendor driver uses them; names are ours). */
#define F(off) (*(volatile uint32_t *)(0x40007000u + (off)))
#define F_GO   (*(volatile uint32_t *)0x40030000u)
#define F_DATA    0x00u     /* read data */
#define F_WDATA   0x04u     /* write data (FIFO) */
#define F_CTRL    0x08u     /* bit 3 cleared after every erase / program */
#define F_LEN     0x0Cu     /* bytes - 1 of a data phase, 0 = none */
#define F_OP      0x10u
#define F_ADDR    0x14u
#define F_PHASES  0x18u
#define F_MODE    0x1Cu
#define F_START   0x20u
#define F_RBUSY   0x24u     /* bit 0: read data pending; bit 3: write FIFO full */
#define F_READ    0x28u
#define F_CBUSY   0x2Cu     /* command in progress */
#define F_CRM     0x54u     /* bit 0: continuous-read mode active */

enum { OP_ID, OP_STATUS, OP_READ, OP_ERASE, OP_PROGRAM };
#define RAMFUNC_INLINE static inline __attribute__((always_inline))
/* small helpers kept apart (not copied into every caller): also in RAM, so calling them from RAM is safe */
#define RAMFUNC static __attribute__((section(".ramfunc"), noinline, noclone))   /* (a clone would land after the no-EX9 end marker) */

RAMFUNC void cmd(uint32_t op, uint32_t a, uint32_t b, uint32_t mode, uint32_t len)
{
    F(F_OP) = op;
    F(F_PHASES) = (a << 6) | b;
    F(F_MODE) = mode;
    F(F_LEN) = len;
    F(F_START) = 1;
    F_GO = 0; F_GO = 1; F_GO = 2;
    if (!len) while (F(F_CBUSY) & 1u) {}
}

RAMFUNC void exit_crm(void)
{
    if (!(F(F_CRM) & 1u)) return;
    cmd(0xFF, 7, 0, 0x700, 0);
    F(F_WDATA) = 0xFF;
    cmd(0xFF, 7, 0, 0x500, 0);
}

RAMFUNC uint32_t read_reg(uint32_t op, uint32_t len)
{
    uint32_t v;
    exit_crm();
    F(F_READ) = 1;
    cmd(op, 7, 0, 0x600, len);
    while (F(F_RBUSY) & 1u) {}
    v = F(F_DATA);
    F_GO = 0;
    F(F_READ) = 0;
    return v;
}

/* Erases and programs no longer hold interrupts for their whole length (OpenGP5 1.1). A 4 KB erase takes the flash
 * tens to hundreds of ms and a page about a ms, and the whole time the processor could run nothing from the flash:
 * interrupts off, the audio link's exchanges missed (about 30 ms of a control-processor reverb lost per settings save,
 * measured with a test reverb) and the main loop stopped. The flash can suspend an erase or a program (0x75) and
 * resume it (0x7A); while suspended, it reads as usual everywhere but in the sector being changed, so code runs from
 * it again. The command runs in slices: at least SLICE_MIN_US each (the flash needs that long after a resume to make
 * progress: the vendor's driver resumes for 100 us on this chip), longer while no interrupt waits, and the moment one
 * does (any enabled line, INT_PEND2 & INT_MASK2), it is suspended, interrupts are let in (the waiting handlers run,
 * from the flash), and it resumes. An interrupt now waits at most about SLICE_MIN_US + SUSPEND_US. */
#ifndef GP5_CTL_MHZ
#define GP5_CTL_MHZ 288u
#endif
#define US(n)        ((uint32_t)(n) * GP5_CTL_MHZ)          /* cycles (performance counter 0 counts them, main.c) */
#define SLICE_MIN_US 100u
#define SLICE_MAX_US 1000u                                 /* without a waiting interrupt: a window anyway */
#define SUSPEND_US   40u                                   /* suspend -> readable: at most 30 us on this kind of flash */
RAMFUNC_INLINE uint32_t now(void) { return __nds32__mfsr(NDS32_SR_PFMC0); }
RAMFUNC_INLINE int irq_waiting(void) { return (__nds32__mfsr(NDS32_SR_INT_PEND2) & __nds32__mfsr(NDS32_SR_INT_MASK2)) != 0; }
RAMFUNC int busy(void) { return read_reg(0x05, 0) & 1u; }
RAMFUNC_INLINE void delay(uint32_t c) { uint32_t t = now(), n = 0; while (now() - t < c && ++n < c) {} }   /* (bounded even
                                                     * if the cycle counter were stopped) */

/* Statistics (main.c logs the worst wait when it grows): windows given to interrupts, and the longest an interrupt
 * waited for one, from when it was first seen waiting (cycles). Slices with nothing waiting run on by design and
 * don't count. */
volatile uint32_t gp5_flash_windows, gp5_flash_wait_worst, gp5_flash_last_cycles;

/* Runs the erase or program the flash is busy with until it is done (0) or, with budget cycles spent, leaves it
 * suspended (1) to be resumed later (gp5_flash_service). gie: interrupts were on in the caller (let them in). */
RAMFUNC int run(uint32_t budget, uint32_t gie, uint32_t t0)
{
    uint32_t ts = now(), tw = 0;                             /* tw: when an interrupt was first seen waiting (0: none) */
    for (;;) {
        while (busy()) {
            uint32_t e = now() - ts;
            if (!tw && irq_waiting()) tw = now() | 1u;
            if (e >= US(SLICE_MIN_US) && (e >= US(SLICE_MAX_US) || tw)) break;
        }
        if (!busy()) break;
        cmd(0x75, 7, 0, 0x700, 0);                          /* suspend */
        delay(US(SUSPEND_US));
        { uint32_t d = 0; while (busy() && ++d < 100000u) {} }
        if (now() - t0 >= budget) return 1;                 /* (whatever waits runs once the caller lets it) */
        if (gie) {                                          /* the window: whatever waits runs now, from the flash */
            if (tw && now() - tw > gp5_flash_wait_worst) gp5_flash_wait_worst = now() - tw;
            gp5_flash_windows++;
            __nds32__setgie_en(); __nds32__dsb();
            __nds32__nop(); __nds32__nop(); __nds32__nop(); __nds32__nop();
            __nds32__setgie_dis(); __nds32__dsb();
            tw = 0;
        }
        exit_crm();                                         /* the handlers read the flash: the controller may be in
                                                             * continuous-read mode again */
        cmd(0x7A, 7, 0, 0x700, 0);                          /* resume */
        ts = now();
    }
    if (tw && now() - tw > gp5_flash_wait_worst) gp5_flash_wait_worst = now() - tw;   /* (it runs as the caller returns) */
    return 0;
}

enum { OP_RESUME = OP_PROGRAM + 1 };
/* Everything that talks to the flash, in RAM: while a command runs the flash cannot fetch our code. No calls
 * out of this function but to the RAMFUNC helpers above (anything else would land in flash). Returns 1 when an erase was left suspended (budget spent). */
static int __attribute__((section(".ramfunc"), noinline)) flash_op(unsigned op, uint32_t addr, const uint32_t *src,
                                                                     unsigned len, uint32_t *out, uint32_t budget)
{
    uint32_t psw = __nds32__mfsr(NDS32_SR_PSW), t0 = now();
    unsigned i;
    int left = 0;
    __nds32__setgie_dis();
    __nds32__dsb();
    if (op == OP_ID) *out = read_reg(0x9F, 2) & 0xFFFFFFu;
    else if (op == OP_STATUS) *out = read_reg(0x05, 0) & 0xFFu;
    else if (op == OP_READ) {                              /* fast read through the controller, not the cache */
        exit_crm();
        F(F_ADDR) = addr;
        F(F_READ) = 1;
        cmd(0x0B, 7, 0x1F, 0x380, len - 1);
        for (i = 0; i < len / 4; i++) {
            while (F(F_RBUSY) & 1u) {}
            out[i] = F(F_DATA);
            F_GO = 0;
        }
        F(F_READ) = 0;
    } else if (op == OP_ERASE) {
        exit_crm();
        F(F_ADDR) = addr;
        cmd(0x06, 7, 0, 0x700, 0);                         /* write enable */
        cmd(0x20, 7, 0x17, 0x300, 0);                      /* 4 KB sector erase */
        while (F(F_CBUSY)) {}
        left = run(budget, psw & 1u, t0);
    } else if (op == OP_RESUME) {                          /* an erase left suspended */
        exit_crm();
        cmd(0x7A, 7, 0, 0x700, 0);
        left = run(budget, psw & 1u, t0);
    } else {
        exit_crm();
        cmd(0x06, 7, 0, 0x700, 0);                         /* write enable */
        F(F_ADDR) = addr;
        F(F_WDATA) = src[0];
        cmd(0x02, 7, 0x17, 0x340, len - 1);                /* page program, single line */
        for (i = 1; i < len / 4; i++) {
            while (F(F_RBUSY) & 8u) {}
            F(F_WDATA) = src[i];
            F_GO = 0;
        }
        while (F(F_CBUSY)) {}
        run(0xFFFFFFFFu, psw & 1u, t0);
    }
    if (op >= OP_ERASE && !left) F(F_CTRL) &= ~8u;
    gp5_flash_last_cycles = now() - t0;
    __nds32__dsb();
    if (psw & 1u) __nds32__setgie_en();
    return left;
}

/* Called through a pointer: a direct call from flash could not reach RAM. */
static int (*volatile flash_op_ptr)(unsigned, uint32_t, const uint32_t *, unsigned, uint32_t *, uint32_t) = flash_op;

static int in_store(uint32_t addr, unsigned len)
{
    return addr >= GP5_FLASH_AREA && len <= GP5_FLASH_AREA_SIZE &&
           addr - GP5_FLASH_AREA <= GP5_FLASH_AREA_SIZE - len;
}

static void forget_cached(uint32_t addr, unsigned len)       /* the data cache may still hold the old bytes */
{
    uint32_t a;
    for (a = addr & ~31u; a < addr + len; a += 32u) __nds32__cctlva_wbinval_one_lvl(NDS32_CCTL_L1D_VA_INVAL, (void *)a);
    __nds32__dsb();
}

/* An erase left suspended (gp5_flash_erase_begin): its sector, or 0. Every other operation finishes it first. */
static uint32_t pending;
static int finish(void)
{
    if (!pending) return 0;
    flash_op_ptr(OP_RESUME, 0, 0, 0, 0, 0xFFFFFFFFu);
    forget_cached(pending, GP5_FLASH_SECTOR);
    pending = 0;
    return 0;
}

uint32_t gp5_flash_id(void) { uint32_t v = 0; finish(); flash_op_ptr(OP_ID, 0, 0, 0, &v, 0); return v; }
uint32_t gp5_flash_status(void) { uint32_t v = 0; finish(); flash_op_ptr(OP_STATUS, 0, 0, 0, &v, 0); return v; }

int gp5_flash_read_cmd(uint32_t addr, uint32_t *dst, unsigned len)
{
    if (!len || len > 64u || (len & 3u) || addr >= 0x200000u || 0x200000u - addr < len) return -1;
    finish();
    flash_op_ptr(OP_READ, addr, 0, len, dst, 0);
    return 0;
}

int gp5_flash_erase_begin(uint32_t addr, uint32_t budget_us)
{
    if ((addr & (GP5_FLASH_SECTOR - 1u)) || !in_store(addr, GP5_FLASH_SECTOR)) return -1;
    finish();
    forget_cached(addr, GP5_FLASH_SECTOR);
    if (flash_op_ptr(OP_ERASE, addr, 0, 0, 0, US(budget_us))) { pending = addr; return 1; }
    forget_cached(addr, GP5_FLASH_SECTOR);
    return 0;
}

int gp5_flash_service(uint32_t budget_us)
{
    if (!pending) return 0;
    if (flash_op_ptr(OP_RESUME, 0, 0, 0, 0, US(budget_us))) return 1;
    forget_cached(pending, GP5_FLASH_SECTOR);
    pending = 0;
    return 0;
}

uint32_t gp5_flash_pending(void) { return pending; }

int gp5_flash_erase(uint32_t addr)
{
    int r = gp5_flash_erase_begin(addr, 0xFFFFFFFFu / GP5_CTL_MHZ);
    if (r > 0) finish();
    return r < 0 ? -1 : 0;
}

#if BOARD_BOOT_GUARD
extern const uint32_t gp5_bootrec[64];
static int in_bootrec(uint32_t addr, unsigned len)        /* the app's own trial record (boot_guard.c): program only */
{
#ifdef GP50_LOADER_PROBE
    extern const uint32_t probe_log[1024];
    if (addr >= (uint32_t)probe_log && len <= sizeof probe_log && addr - (uint32_t)probe_log <= sizeof probe_log - len) return 1;
#endif
    return addr >= (uint32_t)gp5_bootrec && len <= sizeof gp5_bootrec && addr - (uint32_t)gp5_bootrec <= sizeof gp5_bootrec - len;
}
#else
#define in_bootrec(addr, len) 0
#endif

int gp5_flash_program(uint32_t addr, const uint32_t *src, unsigned len)
{
    if (!len || (len & 3u) || (addr & 3u) || !(in_store(addr, len) || in_bootrec(addr, len))) return -1;
    finish();
    while (len) {
        unsigned n = GP5_FLASH_PAGE - (addr & (GP5_FLASH_PAGE - 1u));    /* never across a page */
        if (n > len) n = len;
        flash_op_ptr(OP_PROGRAM, addr, src, n, 0, 0);
        forget_cached(addr, n);
        addr += n; src += n / 4; len -= n;
    }
    return 0;
}

__asm__(".pushsection .ramfunc,\"ax\",@progbits\n\t.no_ifc_end\n\t.no_ex9_end\n\t.popsection");
