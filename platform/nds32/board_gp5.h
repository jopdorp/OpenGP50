/* GP-5 control board, compiled into main.c (it uses main.c's delay_ms; static, so the GP-5 image is upstream's byte for byte).
 * The interface is the one board_gp50.h declares for the GP-50. */

/* one port-A pin (given as its bit) as a plain digital pad, pad settings as stock: hal/gpio.c */
static void out_pin(uint32_t mask)
{
    unsigned n = 0;
    while (!(mask & 1u)) { mask >>= 1; n++; }
    gp5_gpio_a_digital(n);
}

static void board_init(void)
{
    /* 0x47d90: A24 then A22 as outputs; A22 high, A24 low */
    out_pin(GP5_PIN(24));
    out_pin(GP5_PIN(22));
    gp5_reg_bits_set(GP5_GPIO_A_PU, GP5_PIN(22) | GP5_PIN(24));
    gp5_reg_bits_set(GP5_GPIO_A_PD, GP5_PIN(22) | GP5_PIN(24));
    gp5_reg_bits_clear(GP5_GPIO_A_IE, GP5_PIN(22) | GP5_PIN(24));
    gp5_reg_bits_set(GP5_GPIO_A_OE, GP5_PIN(22) | GP5_PIN(24));
    gp5_reg_bits_set(GP5_GPIO_A_OUT, GP5_PIN(22));
    gp5_reg_bits_clear(GP5_GPIO_A_OUT, GP5_PIN(24));
    delay_ms(50);

    /* 0x47f44: A15 output, low (stock raises it after the first frame: board_panel_ready) */
    out_pin(GP5_PIN(15));
    gp5_reg_bits_set(GP5_GPIO_A_PU, GP5_PIN(15));
    gp5_reg_bits_set(GP5_GPIO_A_PD, GP5_PIN(15));
    gp5_reg_bits_clear(GP5_GPIO_A_IE, GP5_PIN(15));
    gp5_reg_bits_set(GP5_GPIO_A_OE, GP5_PIN(15));
    gp5_reg_bits_clear(GP5_GPIO_A_OUT, GP5_PIN(15));

    /* 0x47fbc: B5 output, low */
    gp5_gpio_b_digital(5);
    gp5_reg_bits_set(GP5_GPIO_B_PU, GP5_PIN(5));
    gp5_reg_bits_set(GP5_GPIO_B_PD, GP5_PIN(5));
    gp5_reg_bits_clear(GP5_GPIO_B_IE, GP5_PIN(5));
    gp5_reg_bits_set(GP5_GPIO_B_OE, GP5_PIN(5));
    gp5_reg_bits_clear(GP5_GPIO_B_OUT, GP5_PIN(5));

    /* 0x47e20: SPIM on port 0 (A5/A6/A7), THEN A7 (the port's MISO) back to GPIO for DC */
    gp5_spim_pins_port0();
    out_pin(BOARD_LCD_DC);
    out_pin(BOARD_LCD_CS);
    out_pin(BOARD_LCD_RST);
    gp5_reg_bits_set(GP5_GPIO_A_PU, BOARD_LCD_PORT_A_PINS);
    gp5_reg_bits_clear(GP5_GPIO_A_PD, BOARD_LCD_PORT_A_PINS);
    gp5_reg_bits_clear(GP5_GPIO_A_IE, BOARD_LCD_PORT_A_PINS);
    gp5_reg_bits_set(GP5_GPIO_A_OE, BOARD_LCD_PORT_A_PINS);
    gp5_reg_bits_set(GP5_GPIO_A_OUT, BOARD_LCD_DC);
    gp5_reg_bits_set(GP5_GPIO_A_OUT, BOARD_LCD_CS);
    gp5_reg_bits_set(GP5_GPIO_A_OUT, BOARD_LCD_RST);
}

static void board_panel_ready(void) { gp5_reg_bits_set(GP5_GPIO_A_OUT, GP5_PIN(15)); }   /* 0x47fa4 */

/* Control map, confirmed on hardware with an input monitor (2026-11-09) */
#define FOOT_PIN  GP5_PIN(17)    /* port A: foot switch, active low */
#define PARA_PIN  GP5_PIN(6)     /* port B: PARA knob push button, active low */
#define ENC_PINS  (GP5_PIN(2) | GP5_PIN(3))   /* port B: PARA knob quadrature (both high at a detent) */

static void board_controls_init(void)
{
    /* inputs with pull-up: IE set, OE clear, PU set, PD clear (stock @0x47ee4 for B6 and A17) */
    gp5_reg_bits_set(GP5_GPIO_B_IE, PARA_PIN | ENC_PINS);
    gp5_reg_bits_clear(GP5_GPIO_B_OE, PARA_PIN | ENC_PINS);
    gp5_reg_bits_set(GP5_GPIO_B_PU, PARA_PIN | ENC_PINS);
    gp5_reg_bits_clear(GP5_GPIO_B_PD, PARA_PIN | ENC_PINS);
    gp5_reg_bits_set(GP5_GPIO_A_IE, FOOT_PIN);
    gp5_reg_bits_clear(GP5_GPIO_A_OE, FOOT_PIN);
    gp5_reg_bits_set(GP5_GPIO_A_PU, FOOT_PIN);
    gp5_reg_bits_clear(GP5_GPIO_A_PD, FOOT_PIN);

    /* LEDs: outputs, low (stock @0x4800c) */
    out_pin(GP5_PIN(31));
    out_pin(GP5_PIN(30));
    out_pin(GP5_PIN(29));
    gp5_reg_bits_set(GP5_GPIO_A_PU, LED_PINS);
    gp5_reg_bits_set(GP5_GPIO_A_PD, LED_PINS);
    gp5_reg_bits_clear(GP5_GPIO_A_IE, LED_PINS);
    gp5_reg_bits_set(GP5_GPIO_A_OE, LED_PINS);
    gp5_reg_bits_clear(GP5_GPIO_A_OUT, LED_PINS);
}

static inline void board_sample(void) {}
static inline int board_foot(uint32_t a, uint32_t b) { (void)b; return !(a & FOOT_PIN); }
static inline int board_para(uint32_t a, uint32_t b) { (void)a; return !(b & PARA_PIN); }
static inline void board_dispatch(void) {}
static inline void board_prepare_update(void) {}
static inline void board_sound_on(void) {}
static inline void board_leds(uint32_t colour) { led_set_effect(colour); }

/* PARA quadrature step table, index = (previous AB << 2) | current AB; a detent every 2 steps: at 11 and at 00 */
static inline int board_para_step(unsigned previous, unsigned ab)
{
    static const int8_t qstep[16] = { 0,1,-1,0, -1,0,0,1, 1,0,0,-1, 0,-1,1,0 };
    return qstep[(previous << 2) | ab];
}
#define BOARD_PARA_DETENT_SHIFT 1

/* Volume knob: a pot on A28 = SAR ADC channel 9, set up and filtered as stock does it
 * (0x5a450: clock divider 7, Vref 1, mode 0, calibration; 0x47ce8: analog enable for A28;
 * 0x47d10 every 10 ms: filt = (sample + 3 * filt) / 4, a new value is taken when it differs from the
 * last one by 64 or more at once, or by 16 or more for over 20 readings). Value = 12 bits >> 4. */
static uint32_t knob_filt, knob_last;
static uint8_t knob_cnt;

static void board_analog_init(void)
{
    gp5_adc_init();                              /* clock divider setting 7, reference = supply, calibrated */
    gp5_reg_bits_set(GP5_GPIO_A_ANA_EN, GP5_PIN(28));
}

static void board_poll(void)
{
    uint32_t v = (uint16_t)gp5_adc_read(9), d;

    knob_filt = (v + 3 * knob_filt) >> 2;
    d = knob_filt > knob_last ? knob_filt - knob_last : knob_last - knob_filt;
    if (!(d >> 4)) { knob_cnt = 0; return; }
    if (knob_cnt++ < 21 && !(d >> 6)) return;
    knob_last = knob_filt;
    knob_cnt = 0;
}

static unsigned knob_value(void) { return (knob_last >> 4) & 0xFF; }
