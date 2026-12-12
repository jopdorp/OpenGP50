/* The board seam: everything that differs between the GP-5 and the GP-50, chosen at build time
 * (GP50_BOARD=1 for the GP-50, the GP-5 otherwise). Only macros, so both processors, the linker
 * script and the computer simulator read the same description.
 *
 * A board header defines:
 *   BOARD_USB_MAKER/PRODUCT/MIDI       USB strings
 *   BOARD_CTL_IMPL, BOARD_DSP_IMPL     the board's control and DSP code (platform/nds32, platform/dsp)
 *   GP5_SCREEN_W, GP5_SCREEN_H         panel size in pixels
 *   BOARD_LCD_DC/CS/RST, BOARD_LCD_RST_OUT, BOARD_LCD_PORT_A_PINS
 *   BOARD_LCD_INIT                     panel command list {cmd, n, args...}
 *   BOARD_LCD_X0, BOARD_LCD_Y0         panel RAM offset of pixel 0,0
 *   BOARD_LCD_RESET_MS, BOARD_LCD_SLEEP_OUT_MS, BOARD_LCD_ON_AFTER_CLEAR
 *   BOARD_BACKLIGHT_MUX/MASK/PWM       pin function select of the timer 5 output
 *   BOARD_APP_SIZE                     control app flash window from 0x10000
 *   GP5_FLASH_STORE, GP5_FLASH_AREA(_SIZE), BOARD_HAS_FILES   writable flash
 *   BOARD_PWM_LEDS                     LEDs on control GPIO, driven by the timer 2 interrupt
 *   BOARD_VOLUME_KNOB                  an analog volume knob sets the output level
 *   BOARD_PARA_LIST_DIR                1, or -1 when PARA moves through rows and menus against its value direction
 *   BOARD_BOOT_GUARD                   a new app runs on trial and falls back to update mode (boot_guard.c)
 *   BOARD_RAW_TOOLS                    host commands 7E 02..08 (raw DSP link, flash tools)
 *   BOARD_DSP_UART, BOARD_AIF_*        DSP side: link UART, audio interface FIFOs and set-up
 *   BOARD_CODEC_I2C                    the DSP sets the codecs up over I2C (and reports NACKs)
 *   BOARD_CAPTURE                      debug capture of the DSP's input and output (7E 1D..1F)
 *   BOARD_LINK_*                       the audio link's control-side SPI slave pins (hal/spis.c)
 * The control code's interface: board_gp50.h (board_init, board_controls_init, board_sample, board_foot, ...). */
#ifndef GP5_BOARD_H
#define GP5_BOARD_H
#if defined(GP50_BOARD) && GP50_BOARD
#include "gp50.h"
#else
#include "gp5.h"
#endif
#endif
