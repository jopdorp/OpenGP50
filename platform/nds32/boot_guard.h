#ifndef GP5_BOOT_GUARD_H
#define GP5_BOOT_GUARD_H
#include <stdint.h>

#define BOOT_TRIALS 3                 /* unconfirmed starts of a new app before update mode */

struct gp5_ident {                    /* found in the image by tools/iterate.py, answered by 7E 1A */
    char magic[8];                    /* "GP5IDNT" */
    uint32_t built;                   /* unix time */
    char board[16];                   /* BOARD_USB_PRODUCT */
    char sha[16];                     /* git commit, "+" when the tree had changes */
};
extern const struct gp5_ident gp5_ident;
extern const uint32_t gp5_bootrec[64];
extern int boot_trial;                /* this start is on trial: confirm it or the watchdog restarts the chip */

int boot_guard_start(void);           /* at start-up: 1 = go to update mode instead of starting this app */
unsigned boot_guard_tries(void);
void boot_guard_confirm(void);
#endif
