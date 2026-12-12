/* Valeton GP-5 (board.h lists what a board defines). Pins and values from the stock V1.0.6 app and DSP
 * (addresses in the comments of platform/nds32/board_gp5.h and platform/dsp/gp5_audio.h), all confirmed
 * on hardware: docs/platform/hardware.md. */
#ifndef GP5_BOARD_GP5_H
#define GP5_BOARD_GP5_H

#define BOARD_USB_MAKER "OpenGP5"         /* USB strings ("GP-5 Open FW" before 1.0) */
#define BOARD_USB_PRODUCT "OpenGP5"
#define BOARD_USB_MIDI "OpenGP5 MIDI"
#define BOARD_CTL_IMPL "board_gp5.h"

/* ST7735S-type panel on SPI master port 0 (A5 clock, A6 data) */
#define GP5_SCREEN_W 160
#define GP5_SCREEN_H 80
#define BOARD_LCD_DC  GP5_PIN(7)     /* A7  low = command (the SPIM port-0 MISO pin, taken back as GPIO) */
#define BOARD_LCD_CS  GP5_PIN(9)     /* A9  low = selected */
#define BOARD_LCD_RST GP5_PIN(16)    /* A16 low = reset */
#define BOARD_LCD_RST_OUT GP5_GPIO_A_OUT
#define BOARD_LCD_PORT_A_PINS (BOARD_LCD_DC | BOARD_LCD_CS | BOARD_LCD_RST)
/* stock init sequence (@0x48330) as {cmd, n_args, args...} */
#define BOARD_LCD_INIT \
    0x11, 0,  0x21, 0, \
    0xB1, 3, 0x05,0x3A,0x3A,  0xB2, 3, 0x05,0x3A,0x3A, \
    0xB3, 6, 0x05,0x3A,0x3A,0x05,0x3A,0x3A,  0xB4, 1, 0x03, \
    0xC0, 3, 0x62,0x02,0x04,  0xC1, 1, 0xC0,  0xC2, 2, 0x0D,0x00, \
    0xC3, 2, 0x8D,0x6A,  0xC4, 2, 0x8D,0xEE,  0xC5, 1, 0x0E, \
    0xE0, 16, 0x10,0x0E,0x02,0x03,0x0E,0x07,0x02,0x07,0x0A,0x12,0x27,0x37,0x00,0x0D,0x0E,0x10, \
    0xE1, 16, 0x10,0x0E,0x03,0x03,0x0F,0x06,0x02,0x08,0x0A,0x13,0x26,0x36,0x00,0x0D,0x0E,0x10, \
    0x3A, 1, 0x05,  0x36, 1, 0xA0,  0x28, 0,  0x29, 0     /* 0x36 = 0xA0: rotation; colour order bit clear (0xA8 swapped red and blue) */
#define BOARD_LCD_X0 1               /* panel offsets (stock fill_rect @0x48268) */
#define BOARD_LCD_Y0 26
#define BOARD_LCD_RESET_MS 120
#define BOARD_LCD_SLEEP_OUT_MS 0
#define BOARD_LCD_ON_AFTER_CLEAR 0

/* backlight: timer 5 output on A10 */
#define BOARD_BACKLIGHT_MUX  0x400100ECu      /* bits 8-11: function of A10 (5 = timer 5 output) */
#define BOARD_BACKLIGHT_MASK 0x00000F00u
#define BOARD_BACKLIGHT_PWM  0x00000500u
#define BOARD_BACKLIGHT_PD   0x400100D0u      /* bit 2: pull-down-current drive for this output (off) */

#define BOARD_APP_SIZE 0x168000

/* Writable flash: FILES run A (0x13F000 .. 0x15FFFF), the STORE (two 4 KB sectors at 0x160000) and FILES run B
 * (0x162000 .. 0x189FFF), from the end of Valeton's app (0x13E168 on V1.0.6) through Valeton's user-preset area
 * (docs/platform/storage.md). */
#define BOARD_HAS_FILES 1
#define GP5_FLASH_STORE      0x160000u
#define GP5_FLASH_DATA       0x162000u
#define GP5_FLASH_DATA_SIZE  0xE000u
#define GP5_FLASH_FILES_A    0x13F000u
#define GP5_FLASH_FILES_A_SIZE 0x21000u                                  /* 0x13F000 .. 0x15FFFF, 33 sectors */
#define GP5_FLASH_FILES_B    GP5_FLASH_DATA
#define GP5_FLASH_FILES_B_SIZE 0x28000u                                  /* 0x162000 .. 0x189FFF, 40 sectors */
#define GP5_FLASH_AREA       GP5_FLASH_FILES_A                         /* everything writable, A .. B */
#define GP5_FLASH_AREA_SIZE  (GP5_FLASH_FILES_B + GP5_FLASH_FILES_B_SIZE - GP5_FLASH_FILES_A)

#define BOARD_PWM_LEDS 1
#define BOARD_VOLUME_KNOB 1
#define BOARD_PARA_LIST_DIR 1
#define BOARD_BOOT_GUARD 0
#define BOARD_RAW_TOOLS 1

/* the audio link's control-side SPI slave (hal/spis.c): A20..A23, A23 = chip select (vendor gpio.h: spis_cs_1) */
#define BOARD_LINK_MUX_REG  0x400100F0u
#define BOARD_LINK_MUX_MASK 0xFFFF0000u
#define BOARD_LINK_MUX      0x18120000u
#define BOARD_LINK_CS       (1u << 23)

/* DSP */
#define BOARD_DSP_IMPL "gp5_audio.h"
#define BOARD_DSP_UART 0x40005000u
#define BOARD_CODEC_I2C 0
#define BOARD_CAPTURE 0
#define BOARD_AIF_FIFOS AIF + 0x34u, AIF + 0x38u, AIF + 0x3Cu, AIF + 0x40u   /* in L, in R, out L, out R */
#define BOARD_AIF_CFG4 0x7Fu
#define BOARD_AIF_CFG8 0x3FFFu
#define BOARD_AIF_PREFILL 8
#define BOARD_AIF_ENABLE 0x8070741Bu
#define BOARD_AUDIO_CLOCK_CLEAR 0u
#define BOARD_GUITAR(l, r) (((int32_t)(l) >> 1) - ((int32_t)(r) >> 1))     /* differential input */

#endif
