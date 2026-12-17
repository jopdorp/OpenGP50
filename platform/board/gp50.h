/* Valeton GP-50 (board.h lists what a board defines). Control behaviour: platform/nds32/board_gp50.c,
 * DSP behaviour: platform/dsp/gp50_audio.h, stock comparison: docs/platform/gp50-port.md.
 *
 * What is known and how. measured = seen working (or failing) on a GP-50 running our firmware;
 * dump = read from the stock V1.0.5 update (disassembly or emulator trace), not yet seen on hardware;
 * guessed = inferred, verify first at bring-up.
 *
 *  Item                               Value                                     Source
 *  Panel size, controller             160 x 128, ST7735S-type, SPI port 0       measured (draws full screen)
 *  Panel DC / CS / reset              A7 / A16 / B6                             measured
 *  Panel orientation                  MADCTL 0xA8, RGB565, offset 0,0           measured (9504a5b)
 *  Panel gamma, power, timing         BOARD_LCD_INIT values                     dump (0x47e48)
 *  Backlight                          A24, timer 5 PWM, mux 0x400100F4 = 0xA    measured (lights)
 *  Control shift chain                A17 load, A28 out, B4 in, B5 clock        measured (controls read)
 *  Knobs L / M / R                    shift in 4/5, 0/1, 2/3, detent at 00      measured (direction 8edcfff)
 *  PARA turn / push                   B2/B3, A15 active low                     measured
 *  FS1 (A) / FS2 (B)                  shift in 14 / 15, active low              dump (0x14dac)
 *  DRUM / EXIT / GLOBAL / SAVE        shift in 6 / 7 / 12 / 13, active low      dump (0x14dac)
 *  EXP / external FS jack             ADC12 on A31, shift out 6 low = EXP slot  dump (0x49370)
 *  EXP raw range                      heel 0, toe 200 of 4095                   dump (factory settings)
 *  Battery voltage / current          ADC10 on A29 / ADC11 on A30               dump (0x47580, 0x14640)
 *  Charger present                    shift in 10, active low                   dump (0x14784)
 *  Battery power latch                not found; SAVE+GLOBAL hold power today   guessed (E27: see board_gp50.c)
 *  Run outputs                        shift out 0x3f18 cold, 0x3f9a at Run      dump (0x27d7c)
 *    bit 1 DSP side, 3 through DSP, 7 analog power, 4 main out mute         dump strings; bit 4: set with the
 *                                                                               DSP mute, cleared at sound on (0x46414)
 *  A22                                DSP boot select, high (low: resident)     dump (loader 0x49a6, 0x5146); measured
 *  Ring LEDs                          shift out 8..13 (R 8/11, B 9/12, G 10/13) dump bits; colour order and
 *                                                                               active-low guessed (cold 0x3f)
 *  Control-DSP link                   control UART0 A0/A1, DSP UART1, 460800    measured
 *  MIDI jacks                         control UART1 A9/A10, 31250 baud          dump (unused by us)
 *  DSP core clock                     ~191.9 MHz (PLL as stock)                 measured (block counts)
 *  Audio                              44.1 kHz, 64-sample blocks, ~689/s        measured
 *  I2S FIFOs in L/R, out L/R          0x5000000C/10, 0x50000014/18              measured (headphones play)
 *  I2S config / enable                0x207F, 0x3FF0, 0x741F                    dump (0x7d20, 0x76b8)
 *  ADC (guitar in)                    ES7243 at wire 0x26, left at unity        dump (register list); address as
 *                                                                               the ES7243 PB p.4 (AD1=AD0=0);
 *                                                                               NACKs at cold start; register
 *                                                                               values from ESP-ADF (no map in PB)
 *  DAC + headphone driver             ES8156 at wire 0x10, hardware mode        measured (ACKs); address ES8156 PB
 *                                     (stock writes only 0x13)                  p.8 (CE=0); hardware mode default
 *                                                                               p.7, needs AVDD > 3 V p.10
 *  Codec I2C                          bit-banged, DSP GPIO 8 SDA / 9 SCL        measured (0x10 ACKs)
 *  Main 1/4" out                      ES8156 through a switched analog stage    guessed (no second DAC found)
 *  Flash: loader / app                0x0..0xFFFF / 0x10000..0x162FFF           dump (stock app to 0x165338)
 *  Flash: boot trial record          256 B page inside the app (.bootrec)      ours (boot_guard.c)
 *  Flash: our journal                 0x163000..0x164FFF, inside the stock app  ours (stock reflash erases it)
 *  Flash: stock data, keep out        0x176000, 0x190000, 0x1F3000, 0x1FF000,   dump
 *                                     0x114000..0x1CFFFF (DSP assets, user IR)
 *  DSP program section 0x63           0xC348 bytes, XIP from 0x4400             region as GP-5; stock 0xB874 (dump)
 *  Looper RAM                         0x29000000, 1 MiB (aliased above it); ~18 measured; stock's DSP app sets
 *                                     cycles a read, ~10 a write, any width.    nothing up for it (dump); cause
 *                                     Reads come back one byte late: a byte or  of the late byte unknown
 *                                     halfword at X holds X-1, an aligned word
 *                                     0xFF then X..X+2
 *  USB                                stock 84EF:018A, loader 84EF:018B          measured
 *  Audio link, control SPI slave      A20..A23 (mux 0x400100F0 = 0x1812....),   dump (0x4945a -> SDK pin set 0x62a8c
 *                                     A23 chip select, DMA 0x4000D000 ch 4/5     option 1); measured (USB audio plays)
 *  Audio link, DSP SPI1 + DMA0        0x4000C000 = 0xCC110 / 0x3EA, ch 0/1      dump (runtime trace), measured
 *  Audio link, DSP SPI1 pins          the boot mux of gp50_audio.h (stock adds  dump (stock DSP runtime trace);
 *                                     none for SPI1)                            measured (0 exchanges lost)
 *  Audio clock at 48 kHz              same two clock words as the GP-5           dump (0x785c); 44.1 measured
 *  Control low RAM 0x20000000..2FFF   free for .lowram (log, store)              guessed (same chip as the GP-5)
 *  Control flash chip, erase suspend  hal/flash.c 1.1 suspends erases            guessed (JEDEC id unread)
 *  DSP flash controller (SFI)         stock init 0x8ab0: +0x34 |= 8, +0x4C =    measured: no effect on flash code
 *                                     0x40000, +0x34 = 0x400; ours: off unless   or 0x29; GP50_SFI_STOCK bench
 *                                     GP50_SFI_STOCK                            build
 *  DSP flash read mode (SFI +0x30)    resident 0x20003000 (03 read), stock       measured: stock's mode runs flash
 *                                     0x1A5EB404 (EB quad, 0x200003EC); ours:    code ~1.4x faster
 *                                     the resident's
 *  Control chip DACs (DAC0/DACX)      stock clears 0x4002E05C bits 0,1,3 and     dump; GP50_DAC_OFF bench build
 *                                     0x4002E068 bit 0; ours: off only with flag */
#ifndef GP5_BOARD_GP50_H
#define GP5_BOARD_GP50_H

#define BOARD_USB_MAKER "GP-50 Open"      /* kept apart from the GP-5's "OpenGP5": GP-5 tools must never take a GP-50 */
#define BOARD_USB_PRODUCT "GP-50 Open FW" /* tools/gp50_flash.py looks for it */
#define BOARD_USB_MIDI "GP-50 Open MIDI"
#define BOARD_CTL_IMPL "board_gp50.h"

#define GP5_SCREEN_W 160
#define GP5_SCREEN_H 128
#define BOARD_LCD_DC  GP5_PIN(7)
#define BOARD_LCD_CS  GP5_PIN(16)
#define BOARD_LCD_RST GP5_PIN(6)     /* port B */
#define BOARD_LCD_RST_OUT GP5_GPIO_B_OUT
#define BOARD_LCD_PORT_A_PINS (BOARD_LCD_DC | BOARD_LCD_CS)
#define BOARD_LCD_INIT \
    0x11, 0, \
    0xB1, 3, 0x05,0x3A,0x3A,  0xB2, 3, 0x05,0x3A,0x3A, \
    0xB3, 6, 0x05,0x3A,0x3A,0x05,0x3A,0x3A,  0xB4, 1, 0x03, \
    0xC0, 3, 0x62,0x02,0x04,  0xC1, 1, 0xC0,  0xC2, 2, 0x0D,0x00, \
    0xC3, 2, 0x8D,0x6A,  0xC4, 2, 0x8D,0xEE,  0xC5, 1, 0x12, \
    0xE0, 16, 0x03,0x1B,0x12,0x11,0x3F,0x3A,0x32,0x34,0x2F,0x2B,0x30,0x3A,0x00,0x01,0x02,0x05, \
    0xE1, 16, 0x03,0x1B,0x12,0x11,0x32,0x2F,0x2A,0x2F,0x2E,0x2C,0x35,0x3F,0x00,0x00,0x01,0x05, \
    0x36, 1, 0xA8,  0x3A, 1, 0x55,  0x2C, 0     /* 0xA8: both axes reversed in the panel, OpenGP5 draws unrotated */
#define BOARD_LCD_X0 0
#define BOARD_LCD_Y0 0
#define BOARD_LCD_RESET_MS 130
#define BOARD_LCD_SLEEP_OUT_MS 120
#define BOARD_LCD_ON_AFTER_CLEAR 1   /* display on only after the panel RAM is cleared, as stock */

#define BOARD_BACKLIGHT_MUX  0x400100F4u      /* A24: timer 5 output */
#define BOARD_BACKLIGHT_MASK 0x0000000Fu
#define BOARD_BACKLIGHT_PWM  0x0000000Au

#define BOARD_APP_SIZE 0x153000      /* up to the journal */

/* Writes are limited to the journal inside the stock app span. */
#define BOARD_HAS_FILES 0
#define GP5_FLASH_STORE      0x163000u
#define GP5_FLASH_AREA       GP5_FLASH_STORE
#define GP5_FLASH_AREA_SIZE  GP5_FLASH_STORE_SIZE

#define BOARD_PWM_LEDS 0
#define BOARD_VOLUME_KNOB 0
#define BOARD_PARA_LIST_DIR (-1)    /* owner, 12-08: PARA turned the values right but moved through lists the wrong way */
#define BOARD_BOOT_GUARD 1
#ifdef GP50_LOADER_PROBE                     /* bench builds: 7E 06 flash id and the other raw tools */
#define BOARD_RAW_TOOLS 1
#else
#define BOARD_RAW_TOOLS 0
#endif

/* Audio link: USB audio in bench builds only (GP50_USB_AUDIO=1, platform/manifest.py on_gp50). The pins are stock's. */
#define BOARD_LINK_MUX_REG  0x400100F0u
#define BOARD_LINK_MUX_MASK 0xFFFF0000u
#define BOARD_LINK_MUX      0x18120000u
#define BOARD_LINK_CS       (1u << 23)

/* DSP */
#define BOARD_DSP_IMPL "gp50_audio.h"
#define BOARD_DSP_UART 0x40006000u
#define BOARD_DSP_RX_IRQ              /* its receive interrupt is IRQ8 (responder.c uart_rx_irq) */
#define BOARD_CODEC_I2C 1             /* the DSP sets the codecs up and logs their NACKs (7E 14 2) */
#define BOARD_CAPTURE 1               /* debug capture, 7E 1D..1F (tools/gp50_capture.py) */
#define BOARD_CODEC_ADC 0x26          /* ES7243 wire address (7-bit 0x13) */
#define BOARD_CODEC_DAC 0x10          /* ES8156 wire address (7-bit 0x08) */
#define BOARD_CODEC_SDA (1u << 8)     /* DSP GPIO, bit-banged */
#define BOARD_CODEC_SCL (1u << 9)
#define BOARD_AIF_FIFOS AIF + 0x0Cu, AIF + 0x10u, AIF + 0x14u, AIF + 0x18u
#define BOARD_AIF_CFG4 0x207Fu
#define BOARD_AIF_CFG8 0x3FF0u       /* configured fields from stock 0x7d20 */
#define BOARD_AIF_PREFILL 16
#define BOARD_AIF_ENABLE 0x741Fu
#define BOARD_AUDIO_CLOCK_CLEAR 4u   /* stock 0x788e selects the internal audio clock */
#define BOARD_GUITAR(l, r) ((int32_t)(l))     /* stock V1.0.5 plays the ES7243 left input at unity */

#endif
