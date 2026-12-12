/* GP-5 DSP board (platform/board/gp5.h): the codecs need no set-up from here. */
static inline void board_dsp_start(void) {}

static inline void board_audio_pads(void) {
    /* GPIO pad config (stock 0x5a54), 2 bits per pin. The resident's pre-boot init (0x6d0) leaves
     * +0x34 = 0x55557555; stock sets it back to 0x55555555 on every boot. Kept to match stock. It is
     * NOT what makes the input work: tested on hardware 2026-11-10, input stayed zero. */
    REG(0x40011030u) = 0x55555555u;
    REG(0x40011034u) = 0x55555555u;
    REG(0x4001106Cu) = 0x55555555u;
    /* GPIO mux (stock 0x5a54) */
    REG(0x40011020u) = 0x00444400u;
    REG(0x40011058u) = 0x00000011u;
    /* clock dividers (stock 0x8474). Stock changes single fields and KEEPS the other bits. On hardware
     * the registers end as +0x24 = 0x115, +0x28 = 0x1839db, +0x2c = 0x39db, +0x30 = 0x796079 (read under
     * stock 2026-11-10). Plain writes of 0x114 / 0xdb / 0xdb cleared the kept bits (0x183900, 0x3900,
     * bit 0): frame clock still ran, all converter data was zero. */
    REG(0x4000E028u) = (REG(0x4000E028u) & ~0x000040FFu) | 0xDBu;
    REG(0x4000E02Cu) = (REG(0x4000E02Cu) & ~0x000040FFu) | 0xDBu;
    REG(0x4000E030u) = (REG(0x4000E030u) & ~0x067FEF7Fu) | 0x00796079u;
    REG(0x4000E024u) = (REG(0x4000E024u) & ~0x0000237Eu) | 0x114u;
}
