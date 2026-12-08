/* The tremolo's parameters (OpenGP5 1.0: platform/dsp/gp5_params.h). The platform sends them to the DSP, keeps
 * them across power-off, puts RATE, DEPTH and SHAPE in presets, and lets a computer read and set all of them. */
#if defined(GP50_BOARD) && GP50_BOARD                     /* GP-50 bench: a test tone to find the outputs that work */
#define TEST_TONE 1
#define TEST_TONE_NAME "|Test 220Hz"
#else
#define TEST_TONE 0
#define TEST_TONE_NAME
#endif
#define GP5_PARAMS(P, C)                                                                                     \
    P(RATE,  "Rate",  "Tremolo", 50, 1500, 500, GP5_U_CUSTOM,  GP5_P_DSP | GP5_P_PRESET)  /* 1/100 Hz */      \
    P(DEPTH, "Depth", "Tremolo", 0, 100, 50, GP5_U_PERCENT,     GP5_P_DSP | GP5_P_PRESET)                    \
    C(SHAPE, "Shape", "Tremolo", 3 + TEST_TONE, "Sine|Triangle|Square" TEST_TONE_NAME, 0, GP5_P_DSP | GP5_P_PRESET) \
    C(ON,    "Effect", "Tremolo", 2, "Off|On", 1,               GP5_P_DSP)                    /* foot switch */
