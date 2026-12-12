/* GP-50 DSP board (platform/board/gp50.h): clock, pin mux and codec set-up from the V1.0.5 DSP startup trace. */
#define GP50_GPIO 0x40011000u
#define CODEC_IN  REG(GP50_GPIO + 0x3Cu)
#define CODEC_OE  REG(GP50_GPIO + 0x44u)
#define CODEC_SET REG(GP50_GPIO + 0x48u)
#define CODEC_CLR REG(GP50_GPIO + 0x4Cu)
#define CODEC_SDA BOARD_CODEC_SDA
#define CODEC_SCL BOARD_CODEC_SCL

static BOOT void dsp_pins(void)
{
    static const struct { uint8_t reg; uint32_t mask, bits; } mux[] = {
        {0x18, 0x77777777u, 0x33333333u}, {0x1c, 0x77777777u, 0x22222222u},
        {0x20, 0x07000070u, 0x05000020u}, {0x24, 0x77777777u, 0x44446666u},
        {0x54, 0x00777777u, 0x00222222u}, {0x58, 0x77707777u, 0x22203300u},
    };
    REG(GP50_GPIO + 0x30u) = 0x55555555u;
    REG(GP50_GPIO + 0x34u) = 0x55555555u;
    REG(GP50_GPIO + 0x6cu) = 0x55555555u;
    for (unsigned i = 0; i < sizeof mux / sizeof mux[0]; ++i) {
        unsigned reg = GP50_GPIO + mux[i].reg;
        REG(reg) = (REG(reg) & ~mux[i].mask) | mux[i].bits;
    }
}

static void gp50_delay(unsigned ticks)
{
    __asm volatile("1: nop\n subs %0, #1\n bne 1b" : "+r"(ticks) :: "cc", "memory");
}

static BOOT void dsp_clock(void)
{
    /* V1.0.5 startup (0x58ec and 0x8eb6). Keep a PLL already set by the resident. */
    REG(0x4000E014u) = 1u;
    uint32_t select = REG(0x4000E020u);
    if (REG(0x4000E054u) != 0x03000F00u ||
        REG(0x4000E058u) != 0x0B400000u ||
        REG(0x4000E05Cu) != 0x03002222u) {
        select &= ~3u;
        REG(0x4000E020u) = select;
        REG(0x4000E054u) = 0x03000F01u;
        REG(0x4000E058u) = 0x0B400000u;
        REG(0x4000E05Cu) = 0x03002222u;
        gp50_delay(200);
        REG(0x4000E054u) = 0x03000F00u;
        gp50_delay(200);
    }
    REG(0x4000E020u) = (select & ~0x80400u) | 2u; /* stock 0x5bba clears the retained clock bits */
    REG(0x4000E014u) = 0;
    REG(0x4000E00Cu) = 0x0001FC3Fu;
}

static void __attribute__((noinline)) codec_delay(unsigned ticks)
{
    /* V1.0.5 bit-bang delay at 0x7968. */
    __asm volatile("b 2f\n1: nop\n2: subs %0, %0, #1\n uxth %0, %0\n bcs 1b"
                   : "+l"(ticks) :: "cc", "memory");
}

static BOOT int codec_byte(uint8_t value)
{
    for (unsigned bit = 0; bit < 8; ++bit) {
        codec_delay(120);
        if (value & 0x80u) CODEC_SET = CODEC_SDA;
        else CODEC_CLR = CODEC_SDA;
        value <<= 1;
        codec_delay(120);
        CODEC_SET = CODEC_SCL;
        codec_delay(480);
        CODEC_CLR = CODEC_SCL;
    }
    codec_delay(480);
    CODEC_OE &= ~CODEC_SDA;
    __asm volatile("dsb" ::: "memory");
    CODEC_SET = CODEC_SCL;
    codec_delay(480);
    int ack = !(CODEC_IN & CODEC_SDA);
    CODEC_CLR = CODEC_SCL;
    CODEC_OE |= CODEC_SDA;
    return ack;
}

static unsigned gp50_codec_nacks;

static BOOT unsigned gp50_codecs_write(void)
{
    static const uint8_t writes[][3] = {
        {BOARD_CODEC_ADC, 0x00, 0x01}, {BOARD_CODEC_ADC, 0x06, 0x00}, {BOARD_CODEC_ADC, 0x05, 0x1b},
        {BOARD_CODEC_ADC, 0x01, 0x00}, {BOARD_CODEC_ADC, 0x07, 0xc0}, {BOARD_CODEC_ADC, 0x09, 0x00},
        {BOARD_CODEC_ADC, 0x0d, 0xa0}, {BOARD_CODEC_ADC, 0x08, 0x11}, {BOARD_CODEC_ADC, 0x05, 0x13},
        {BOARD_CODEC_DAC, 0x13, 0x10},
    };
    unsigned nacks = 0;
    for (unsigned i = 0; i < sizeof writes / sizeof writes[0]; ++i) {
        CODEC_SET = CODEC_SCL;
        codec_delay(120);
        CODEC_SET = CODEC_SDA;
        codec_delay(480);
        CODEC_CLR = CODEC_SDA;
        codec_delay(480);
        CODEC_CLR = CODEC_SCL;
        int ok = codec_byte(writes[i][0]) && codec_byte(writes[i][1]) && codec_byte(writes[i][2]);
        codec_delay(120);
        CODEC_CLR = CODEC_SDA;
        codec_delay(240);
        CODEC_SET = CODEC_SCL;
        codec_delay(480);
        CODEC_SET = CODEC_SDA;
        if (!ok) nacks |= 1u << i;
    }
    return nacks;
}

static BOOT int board_codecs_init(void)
{
    CODEC_OE |= CODEC_SCL;
    CODEC_OE |= CODEC_SDA;
    CODEC_SET = CODEC_SCL;
    codec_delay(480);
    CODEC_SET = CODEC_SDA;
    /* The DSP starts together with the analog rail, and the ES7243 at 0x26 ignores
     * I2C until it is powered and sees MCLK: repeat the sequence for about a second. */
    unsigned nacks = gp50_codecs_write();
    for (unsigned attempt = 0; nacks && attempt < 50; ++attempt) {
        gp50_delay(1000000);
        nacks = gp50_codecs_write();
    }
    gp50_codec_nacks = nacks;
    /* Stock runs audio when the 0x26 device is absent and 0x10 responds. */
    return nacks != 0x3ffu;
}

static BOOT void board_dsp_start(void)
{
#ifdef GP50_SFI_STOCK
    /* Bench build (E23: a slot costs ~3.9 cycles running from flash): the flash controller set-up stock's init makes
     * at 0x8ab0..0x8ac2, in its order; meaning unknown (a fetch cache or prefetch window is the guess). */
    REG(0x40050034u) |= 8u;
    REG(0x4005004Cu) = 0x40000u;
    REG(0x40050034u) = 0x400u;
#endif
    dsp_clock();
    dsp_pins();
    ST[13] = 0;   /* block count, DMA flags: the resident leaves them set */
    ST[17] = 0;
    ST[18] = 0;
}

static void board_audio_pads(void) {}
