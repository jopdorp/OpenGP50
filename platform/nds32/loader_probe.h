#ifndef GP50_LOADER_PROBE_H
#define GP50_LOADER_PROBE_H
#include <stdint.h>

#define PROBE_WARM       0x01   /* hand over from the running app (jump to 0, no reset) */
#define PROBE_WDG_RESET  0x02   /* flags, then let the 1 s watchdog reset the chip */
#define PROBE_SYS_RESET  0x04   /* flags, then a system reset, no hand-over mark */
#define PROBE_USB_DETACH 0x08   /* D+ pull-up off and 500 ms before the hand-over */
#define PROBE_STOCK_BITS 0x10   /* 0x4000100C bits 18, 19 as stock has them while it runs */
#define PROBE_RC_CLOCK   0x20   /* system clock off the PLL before the jump, as the vendor's own jump (0xcc4e8) */
#define PROBE_320MHZ     0x40   /* main PLL relocked at stock's 320 MHz (core at 1.25 V) first */

void probe_capture(void);               /* first thing at start-up */
void probe_record(void);                /* once flash writes work: append this start's record */
void probe_note(uint32_t v);            /* word 7 of this start's record, once */
unsigned probe_read(unsigned back, uint8_t *out);   /* 7E 1B: <count> <record, 32 bytes>; returns bytes written */
int probe_known(unsigned v);
void probe_variant(unsigned v);         /* does not return (variant 4 is main.c's restart_to_loader) */
#endif
