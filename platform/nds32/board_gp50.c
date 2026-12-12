#include "board_gp50.h"
#include "gp5_firmware.h"
#include "hal/adc.h"
#include "hal/backlight.h"
#include "hal/gpio.h"
#include "hal/spim.h"
#include "hal/tick.h"

#define LOAD GP5_PIN(17)
#define DATA_OUT GP5_PIN(28)
#define DATA_IN GP5_PIN(4)
#define CLOCK GP5_PIN(5)
#define CHARGE_INPUT (1u << 10)
#define PARA_ENCODER (GP5_PIN(2) | GP5_PIN(3))

/* V1.0.5 cold start with empty retained flags. */
#define COLD_OUTPUT 0x3f18u
#define UPDATE_OUTPUT_BIT (1u << 1)
#define RUN_OUTPUT_BITS (UPDATE_OUTPUT_BIT | (1u << 7))
#define MUTE_OUTPUT_BIT (1u << 4)         /* 1 = main out muted: V1.0.5 sets it with its DSP mute (0x46400 + 0x46414) and
                                            clears it with the unmute (0x46420 + 0x4640a); cold and Run start muted */
#define RING_LEDS 0x3f00u                 /* active low (cold 0x3f..): R 8/11, B 9/12, G 10/13, both rings alike */
#define JACK_RING_OUTPUT (1u << 6)        /* ADC12 reads the jack's second (Dual FS) slot */
#define POWER_BUTTONS ((1u << 12) | (1u << 13))   /* GLOBAL + SAVE: the manual's battery on/off hold */
#define POWER_HOLD_OUTPUT (1u << 5)       /* keeps the battery connected once the buttons are let go: V1.0.5 sets it
                                            after its boot logo (0x204c6) and clears it to switch off (0x27e1a) */
#define EXTERNAL_POWER ((1u << 8) | (1u << 9))   /* USB and DC 9V present, active high: V1.0.5 0x27acc counts neither as
                                                 its battery state; unlike the charger input they stay on with a full cell */
#define BACKUP8(o) (*(volatile uint8_t *)(0x40024100u + (o)))
#define BACKUP32(o) (*(volatile uint32_t *)(0x40024100u + (o)))

static const uint8_t encoder_bits[] = { 4, 0, 2 };
static const uint8_t button_bits[] = { 6, 7, 12, 13, 15 };
static struct {
    unsigned ab;
    int detents;
} encoders[sizeof encoder_bits];
static uint32_t quiet[sizeof button_bits];
static uint16_t buttons;
static uint16_t control_output = COLD_OUTPUT | POWER_HOLD_OUTPUT;
uint16_t gp50_control_input;
static gp50_status_t status = { -1, -1, GP50_BT_OFF };
static unsigned expression_raw, expression_filtered_q4, expression_last, expression_pending;
static unsigned expression_heel, expression_toe = GP50_EXPRESSION_DEFAULT_TOE, expression_reported;
static int expression_sampled, expression_remap, jack_dual, jack_ring;
static uint8_t ring_rgb[2] = { 0xFF, 0xFF };
extern void fw_gp50_jack_ring(unsigned raw) __attribute__((weak));
extern void fw_gp50_expression(unsigned value) __attribute__((weak));
__attribute__((weak)) void fw_gp50_encoder_turn(unsigned encoder, int detents) { (void)encoder; (void)detents; }
__attribute__((weak)) void fw_gp50_button(unsigned button, int down) { (void)button; (void)down; }

/* Workaround for images e15e..e15h, which enabled the chip's POWERKEY (soft mode) in the backup domain, kept while
 * USB powers it: back to the SDK's bypass (BP10 SDK PowerKeyDisable and FastPowerDownDisable, as libDriver backup.o
 * writes them under the 0xCA, 0x5C key). V1.0.5 never writes these registers. */
static void power_key_bypass(void)
{
    BACKUP32(0) = 0xCAu; BACKUP32(0) = 0x5Cu;
    BACKUP8(0x78) &= 0x7Fu; BACKUP32(0x50) &= ~1u; BACKUP8(0x04) &= (uint8_t)~0x08u;
    BACKUP32(0) = 0u;
}

void board_init(void)
{
    power_key_bypass();
    /* A22 is the DSP's boot select: low at a DSP reset starts its resident updater. The loader drives it low for
     * an update and high before it starts the app; V1.0.5 keeps that level. */
    const uint32_t a22 = GP5_PIN(22);
    gp5_gpio_a_digital(22);
    gp5_reg_bits_set(GP5_GPIO_A_OUT, a22);
    gp5_reg_bits_clear(GP5_GPIO_A_IE, a22);
    gp5_reg_bits_set(GP5_GPIO_A_PU, a22);
    gp5_reg_bits_set(GP5_GPIO_A_PD, a22);
    gp5_reg_bits_set(GP5_GPIO_A_OE, a22);

    /* SPIM on port 0 (A5/A6/A7), then A7 back to GPIO for DC; A24 (backlight) low until its PWM starts */
    gp5_spim_pins_port0();
    gp5_gpio_a_digital(7);
    gp5_gpio_a_digital(16);
    gp5_gpio_a_digital(24);
    gp5_reg_bits_clear(GP5_GPIO_A_OUT, GP5_PIN(24));
    gp5_reg_bits_clear(GP5_GPIO_A_IE, GP5_PIN(24));
    gp5_reg_bits_clear(GP5_GPIO_A_PU, GP5_PIN(24));
    gp5_reg_bits_set(GP5_GPIO_A_PD, GP5_PIN(24));
    gp5_reg_bits_set(GP5_GPIO_A_OE, GP5_PIN(24));
    gp5_reg_bits_set(GP5_GPIO_B_OUT, BOARD_LCD_RST);
    gp5_reg_bits_set(GP5_GPIO_B_PU, BOARD_LCD_RST);
    gp5_reg_bits_clear(GP5_GPIO_B_PD, BOARD_LCD_RST);
    gp5_reg_bits_clear(GP5_GPIO_B_IE, BOARD_LCD_RST);
    gp5_reg_bits_set(GP5_GPIO_B_OE, BOARD_LCD_RST);
    gp5_reg_bits_set(GP5_GPIO_A_PU, BOARD_LCD_PORT_A_PINS);
    gp5_reg_bits_clear(GP5_GPIO_A_PD, BOARD_LCD_PORT_A_PINS);
    gp5_reg_bits_clear(GP5_GPIO_A_IE, BOARD_LCD_PORT_A_PINS);
    gp5_reg_bits_set(GP5_GPIO_A_OE, BOARD_LCD_PORT_A_PINS);
    gp5_reg_bits_set(GP5_GPIO_A_OUT, BOARD_LCD_DC);
    gp5_reg_bits_set(GP5_GPIO_A_OUT, BOARD_LCD_CS);
#ifdef GP50_DAC_OFF
    /* Bench build (E27, noisy main out): stock board init turns the control chip's own DACs off ("DAC0 DACX All
     * Disable"). Its clock init, like hal/clock.c, has already switched every module clock on and written this
     * block's 0x4002E05C (VMID); the write waits for those gates all the same. */
    if (gp5_reg_get(0x40021030u) == 0xFFFFFFFFu) {
        *(volatile uint16_t *)0x4002E05Cu &= (uint16_t)~0x000Bu;
        *(volatile uint16_t *)0x4002E068u &= (uint16_t)~0x0001u;
    }
#endif
}

/* V1.0.5 0x4851e. Shift the high output byte first and receive the low input
 * byte first. The duplicate writes retain the stock latch and clock timing. */
static uint16_t shift_controls(uint16_t output)
{
    uint16_t in = 0;
    gp5_reg_bits_clear(GP5_GPIO_A_OUT, LOAD);
    gp5_reg_bits_clear(GP5_GPIO_A_OUT, LOAD);
    gp5_reg_bits_set(GP5_GPIO_A_OUT, LOAD);
    for (unsigned i = 0; i < 16; i++) {
        if (output & (0x8000u >> i)) gp5_reg_bits_set(GP5_GPIO_A_OUT, DATA_OUT);
        else gp5_reg_bits_clear(GP5_GPIO_A_OUT, DATA_OUT);
        if (gp5_reg_get(GP5_GPIO_B_IN) & DATA_IN) in |= (0x80u >> (i & 7u)) << (i & 8u);
        gp5_reg_bits_set(GP5_GPIO_B_OUT, CLOCK);
        gp5_reg_bits_set(GP5_GPIO_B_OUT, CLOCK);
        gp5_reg_bits_clear(GP5_GPIO_B_OUT, CLOCK);
    }
    gp5_reg_bits_clear(GP5_GPIO_A_OUT, LOAD);
    return in;
}

void board_controls_init(void)
{
    gp5_reg_bits_clear(GP5_GPIO_A_ANA_EN, DATA_OUT);
    gp5_gpio_a_digital(15);
    gp5_gpio_b_digital(5);
    gp5_reg_bits_clear(0x400100F8u, 0x00007700u); /* B2/B3 function select */
    gp5_reg_bits_clear(GP5_GPIO_A_OUT, DATA_OUT);
    gp5_reg_bits_set(GP5_GPIO_A_OUT, LOAD);
    gp5_reg_bits_clear(GP5_GPIO_B_OUT, CLOCK);
    gp5_reg_bits_set(GP5_GPIO_A_IE, GP50_PARA_PIN);
    gp5_reg_bits_clear(GP5_GPIO_A_IE, LOAD | DATA_OUT);
    gp5_reg_bits_set(GP5_GPIO_A_OE, LOAD | DATA_OUT);
    gp5_reg_bits_clear(GP5_GPIO_A_OE, GP50_PARA_PIN);
    gp5_reg_bits_set(GP5_GPIO_A_PU, LOAD | DATA_OUT);
    gp5_reg_bits_clear(GP5_GPIO_A_PU, GP50_PARA_PIN);
    gp5_reg_bits_clear(GP5_GPIO_A_PD, LOAD | DATA_OUT | GP50_PARA_PIN);
    gp5_reg_bits_set(GP5_GPIO_B_IE, PARA_ENCODER | DATA_IN);
    gp5_reg_bits_clear(GP5_GPIO_B_IE, CLOCK);
    gp5_reg_bits_set(GP5_GPIO_B_OE, CLOCK);
    gp5_reg_bits_clear(GP5_GPIO_B_OE, PARA_ENCODER | DATA_IN);
    gp5_reg_bits_set(GP5_GPIO_B_PU, CLOCK | DATA_IN);
    gp5_reg_bits_clear(GP5_GPIO_B_PU, PARA_ENCODER);
    gp5_reg_bits_clear(GP5_GPIO_B_PD, CLOCK | DATA_IN | PARA_ENCODER);
    shift_controls(control_output);
    /* V1.0.5 enters Run at 0x27d7c before its first DSP version query. */
    gp5_delay_ms(50);
    control_output |= RUN_OUTPUT_BITS;
    gp50_control_input = shift_controls(control_output);
    buttons = (uint16_t)~gp50_control_input;                 /* the power-on press is no press */
    for (unsigned i = 0; i < sizeof encoder_bits; i++)
        encoders[i].ab = (gp50_control_input >> encoder_bits[i]) & 3u;
}

void board_sample(void)
{
    gp50_control_input = shift_controls(control_output);
    for (unsigned i = 0; i < sizeof encoder_bits; i++) {
        unsigned ab = (gp50_control_input >> encoder_bits[i]) & 3u;
        encoders[i].detents += gp50_encoder_delta(encoders[i].ab, ab);
        encoders[i].ab = ab;
    }
}

void board_sound_on(void) { control_output &= (uint16_t)~MUTE_OUTPUT_BIT; }

void board_prepare_update(void)
{
    /* V1.0.5 clears and clocks out bit 1 twice, waiting 100 ticks after each. */
    control_output = (uint16_t)((control_output | MUTE_OUTPUT_BIT) & ~UPDATE_OUTPUT_BIT);
    for (unsigned i = 0; i < 2; i++) {
        shift_controls(control_output);
        gp5_delay_ms(100);
    }
}

/* On battery the pedal goes dark once the buttons are let go. Still running means USB powers it: stay dark, off
 * the bus, until the same hold restarts it. */
static void power_off(void)
{
    control_output = (uint16_t)((control_output | MUTE_OUTPUT_BIT | RING_LEDS) & ~(POWER_HOLD_OUTPUT | RUN_OUTPUT_BITS));
    shift_controls(control_output);
    gp5_backlight_duty(0);
    *(volatile uint32_t *)0x40030004u &= ~0x03u;            /* USB D+ pull-up off, as hal/usb.c */
    int armed = 0;
    for (uint32_t held = 0; held < 2000u; gp5_delay_ms(10)) {
        int both = (~shift_controls(control_output) & POWER_BUTTONS) == POWER_BUTTONS;
        armed |= !both;
        held = armed && both ? held + 10u : 0u;
    }
    *(volatile uint32_t *)0x40022008u = 1;                   /* system reset */
}

void board_dispatch(void)
{
    uint32_t now = gp5_ms();
    uint16_t pressed = (uint16_t)~gp50_control_input;
    static uint32_t off_since;
    static int off_armed;                                    /* the power-on press must end first */
    if ((pressed & POWER_BUTTONS) != POWER_BUTTONS) { off_armed = 1; off_since = 0; }
    else if (off_armed && !off_since) off_since = now | 1u;
    else if (off_armed && (int32_t)(now - off_since) >= 2000) power_off();
    static uint32_t powered, unplugged_since;                /* the supply going away switches off, as a pedalboard's */
    if (gp50_control_input & EXTERNAL_POWER) powered = 1, unplugged_since = 0;
    else if (powered && !unplugged_since) unplugged_since = now | 1u;
    else if (unplugged_since && (int32_t)(now - unplugged_since) >= 500 && now >= 5000u) power_off();
    for (unsigned i = 0; i < sizeof encoder_bits; i++) {
        if (encoders[i].detents) {
            fw_gp50_encoder_turn(i, encoders[i].detents);
            encoders[i].detents = 0;
        }
    }
    for (unsigned i = 0; i < sizeof button_bits; i++) {
        unsigned mask = 1u << button_bits[i];
        if (((buttons ^ pressed) & mask) && (int32_t)(now - quiet[i]) >= 0) {
            buttons ^= mask;
            quiet[i] = now + 30u;
            fw_gp50_button(i, (buttons & mask) != 0);
        }
    }
}

void board_analog_init(void)
{
    /* V1.0.5 0x47580: voltage ADC10/A29 and current ADC11/A30.
     * Shift bit 6 already selects expression ADC12/A31 when used. */
    uint32_t pins = GP5_PIN(29) | GP5_PIN(30);
    if (fw_gp50_expression) pins |= GP5_PIN(31);
    gp5_reg_bits_set(GP5_GPIO_A_ANA_EN, pins);
    gp5_adc_init();
}

gp50_status_t gp50_status(void)
{
    status.inputs = gp50_control_input, status.outputs = control_output;
    return status;
}

void board_poll(void)
{
    gp50_power_poll();
    gp50_expression_poll();
}

void board_leds(uint32_t colour)
{
    static const uint16_t bits[3] = { 0x0900u, 0x2400u, 0x1200u };   /* R, G, B on both rings */
    uint16_t lit = 0;
    if (!(colour & 0x01000000u)) lit = colour ? bits[1] | bits[2] : bits[0];   /* GP5_LED_ON mint, bypass red */
    else for (unsigned i = 0; i < 3; i++)
        if (((colour >> (8 * i)) & 0xffu) >= 8u) lit |= bits[i];    /* no PWM on the chain: on from a quarter */
    for (unsigned r = 0; r < 2; r++)
        if (ring_rgb[r] != 0xFF) {
            uint16_t mask = r ? 0x3800u : 0x0700u, own = 0;
            for (unsigned i = 0; i < 3; i++) if (ring_rgb[r] >> i & 1u) own |= bits[i];
            lit = (uint16_t)((lit & ~mask) | (own & mask));
        }
    control_output = (uint16_t)((control_output | RING_LEDS) & ~lit);
}

void gp50_power_poll(void)
{
    static uint32_t next;
    static unsigned charge_changes;
    uint32_t now = gp5_ms();
    if ((int32_t)(now - next) < 0) return;
    next = now + 100;

    /* V1.0.5 0x14784: the active-low charger input debounces independently of the ADC. */
    int charge = !(gp50_control_input & CHARGE_INPUT);
    if (charge == status.charging) charge_changes = 0;
    else if (status.charging < 0 || ++charge_changes == 6) {
        status.charging = charge;
        charge_changes = 0;
    }

    int voltage = gp5_adc_read(10);
    int current = gp5_adc_read(11);
    if ((unsigned)voltage > 4095u || (unsigned)current > 4095u) return;
    status.voltage_raw = (unsigned)voltage;
    status.current_raw = (unsigned)current;

    /* V1.0.5 0x14640 and 0x14950: compensate for current before applying hysteresis. */
    static const unsigned rising[] = { 3630, 3680, 3812, 3956 };
    static const unsigned falling[] = { 3615, 3665, 3797, 3928 };
    int current_ua = current * 359 - 489000;
    int adjusted_uv = voltage * 109022 / 100 - current_ua * 1563 / 5000;
    int bars = 0;
    for (unsigned i = 0; i < sizeof rising / sizeof rising[0]; ++i)
        bars += current_ua > 0 ? adjusted_uv > (int)rising[i] * 1000 :
                                adjusted_uv >= (int)falling[i] * 1000;
    if (status.battery < 0 || (current_ua > 0 ? bars > status.battery : bars < status.battery))
        status.battery = bars;
}

int gp50_expression_read_raw(unsigned *value)
{
    if (!expression_sampled) return 0;
    *value = expression_raw;
    return 1;
}

int gp50_expression_set_range(unsigned heel, unsigned toe)
{
    if (!gp50_expression_range_valid(heel, toe)) return 0;
    if (heel != expression_heel || toe != expression_toe) expression_remap = expression_sampled;
    expression_heel = heel;
    expression_toe = toe;
    return 1;
}

void gp50_ring_led(unsigned ring, unsigned rgb) { if (ring < 2) ring_rgb[ring] = (uint8_t)rgb; }
void gp50_jack_dual(int on) { jack_dual = on && fw_gp50_jack_ring; }

static unsigned expression_value(unsigned raw)
{
    if (raw <= expression_heel) return 0;
    if (raw >= expression_toe) return 255;
    return (raw - expression_heel) * 255u / (expression_toe - expression_heel);
}

void gp50_expression_poll(void)
{
    if (!fw_gp50_expression) return;
    unsigned sample = (unsigned)gp5_adc_read(12);
    if (sample > GP50_EXPRESSION_MAX_RAW) return;
    if (jack_ring || jack_dual) {               /* the output bit is shifted out before the next poll */
        control_output = (uint16_t)(jack_ring ? control_output & ~JACK_RING_OUTPUT : control_output | JACK_RING_OUTPUT);
        if ((jack_ring = !jack_ring) == 0) { fw_gp50_jack_ring(sample); return; }
    }
    expression_raw = sample;
    if (!expression_sampled) {
        expression_filtered_q4 = sample << 4;
        expression_last = sample;
        expression_reported = expression_value(sample);
        expression_sampled = 1;
        return;
    }

    /* V1.0.5 0x4763c uses a 1/4 EMA. Extra fraction bits let a stable heel
     * or toe settle exactly, and reaching a stop completes the sweep. */
    expression_filtered_q4 = ((sample << 4) + 3u * expression_filtered_q4) >> 2;
    unsigned filtered = (expression_filtered_q4 + 8u) >> 4;
    unsigned delta = filtered > expression_last ? filtered - expression_last : expression_last - filtered;
    int reached_stop = (filtered <= expression_heel && expression_reported != 0u)
                    || (filtered >= expression_toe && expression_reported != 255u);
    if (!expression_remap && !reached_stop) {
        if (delta < 16u) { expression_pending = 0; return; }
        if (expression_pending++ < 21u && delta < 64u) return;
    }
    expression_last = filtered;
    expression_pending = 0;
    expression_remap = 0;
    unsigned value = expression_value(expression_last);
    if (value != expression_reported) {
        expression_reported = value;
        fw_gp50_expression(value);
    }
}
