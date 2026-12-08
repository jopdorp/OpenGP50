#ifndef GP5_HAL_FLASH_H
#define GP5_HAL_FLASH_H
#include <stdint.h>

/* Writing the control processor's own SPI flash, our own driver (see hal/gpio.h for how these are written;
 * the command sequences follow what the vendor driver was observed to do, docs: platform/README.md).
 *
 * Only the board's storage area can be erased or written (GP5_FLASH_AREA, platform/board/): every other address is
 * refused, so the factory loader (0x0 .. 0xFFFF), the app and Valeton's data are out of reach. The one exception: bits of
 * the running app's trial record may be programmed (never erased), boot_guard.c. The flash commands run
 * from RAM (the app itself runs from this flash).
 * Since 1.1 an erase or program no longer holds interrupts for its whole length: it is suspended whenever an
 * interrupt waits, the handlers run, and it resumes (hal/flash.c), so the audio link keeps its step. An erase can also
 * run in the background, a slice per main-loop pass (gp5_flash_erase_begin + gp5_flash_service). */
#include "../../board/board.h"
#define GP5_FLASH_STORE_SIZE 0x2000u
#define GP5_FLASH_SECTOR     0x1000u
#define GP5_FLASH_PAGE       0x100u

uint32_t gp5_flash_id(void);                    /* JEDEC id: maker | type << 8 | capacity << 16 */
uint32_t gp5_flash_status(void);                /* status register 1 (bit 0 = busy, bits 2..6 = protection) */
/* Read up to 64 bytes (a multiple of 4) with the controller's read command instead of through the memory map:
 * a check that the controller takes addresses as expected (the bytes must equal the mapped ones). */
int gp5_flash_read_cmd(uint32_t addr, uint32_t *dst, unsigned len);
/* Erase the 4 KB sector at addr (sector-aligned, inside the storage area). 0 = done, -1 = refused. Returns when done
 * (interrupts run meanwhile; the caller waits). */
int gp5_flash_erase(uint32_t addr);
/* Start erasing the sector at addr and spend at most budget_us on it now: 0 = done, 1 = left suspended (the rest runs
 * in gp5_flash_service), -1 = refused. While an erase is left suspended its sector reads as undefined; every other
 * flash operation here finishes it first. */
int gp5_flash_erase_begin(uint32_t addr, uint32_t budget_us);
/* Go on with an erase left suspended for at most budget_us: 0 = none left, 1 = still going. The main loop calls it. */
int gp5_flash_service(uint32_t budget_us);
uint32_t gp5_flash_pending(void);               /* the sector being erased in the background, or 0 */
/* Windows given to interrupts, the longest an interrupt waited for one (cycles), the cycles of the last operation. */
extern volatile uint32_t gp5_flash_windows, gp5_flash_wait_worst, gp5_flash_last_cycles;
/* Program len bytes (a multiple of 4, addr 4-aligned, all inside the storage area) from a RAM buffer. Erased bits are 1;
 * programming can only clear bits. 0 = done, -1 = refused. */
int gp5_flash_program(uint32_t addr, const uint32_t *src, unsigned len);
#endif
