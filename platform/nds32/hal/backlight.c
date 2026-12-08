#include <stdint.h>
#include "backlight.h"
#include "../../board/board.h"

#define W(a)  (*(volatile uint32_t *)(a))
#define H(a)  (*(volatile uint16_t *)(a))
#define T5      0x4002F000u      /* timer 5 */
#define CTRL    (T5 + 0x00)
#define RELOAD  (T5 + 0x0C)      /* period - 1 */
#define PRESC   (T5 + 0x10)
#define OUTMODE (T5 + 0x1C)      /* 16-bit; bits 9-12: output type */
#define COMPARE (T5 + 0x24)      /* output is active while the counter is below this */

void gp5_backlight_pin(int pwm)
{
    if (pwm) {
        W(BOARD_BACKLIGHT_MUX) &= ~BOARD_BACKLIGHT_MASK;
        W(BOARD_BACKLIGHT_MUX) |= BOARD_BACKLIGHT_PWM;
    } else {
        W(BOARD_BACKLIGHT_MUX) &= ~BOARD_BACKLIGHT_MASK;
#ifdef BOARD_BACKLIGHT_PD
        W(BOARD_BACKLIGHT_PD) &= ~0x00000004u;
#endif
    }
}

void gp5_backlight_timer_setup(void)
{
    W(CTRL) &= ~0x1u;
    W(CTRL) |= 0x1000u;
    W(CTRL) |= 0x2000u;
    W(CTRL) &= ~0x2u;
    W(CTRL) &= ~0x10u;                   /* count down */
    W(CTRL) &= ~0x60u;
    W(RELOAD) = 4000u - 1u;
    W(PRESC) = 0;
    W(CTRL) &= ~0x100u;
    W(CTRL) |= 0x8u;
    H(OUTMODE) = (uint16_t)((H(OUTMODE) & ~0x1E00u) | (6u << 9));   /* plain pulse-width output */
    W(COMPARE) = 0;                      /* 0 % */
    H(T5 + 0x04) &= (uint16_t)~0x07u;
    H(T5 + 0x04) &= (uint16_t)~0x08u;
    H(T5 + 0x04) &= (uint16_t)~0x30u;
    H(T5 + 0x04) &= (uint16_t)~0x40u;
    W(CTRL) |= 0x1u;
}

void gp5_backlight_timer_start(void)
{
    W(CTRL) |= 0x1u;
    W(CTRL) |= 1u << 24;                 /* load the new values */
}

void gp5_backlight_duty(unsigned percent)
{
    uint32_t ctrl = W(CTRL), period = W(RELOAD), cmp;

    if (!(ctrl & 0x60u)) period += 1u;
    if ((ctrl & 0x70u) == 0x10u && percent >= 100u) cmp = period + 1u;
    else cmp = (uint32_t)(percent * period) / 100u;
    if (!(ctrl & 0x70u) && cmp) cmp -= 1u;
    W(COMPARE) = cmp;
}
