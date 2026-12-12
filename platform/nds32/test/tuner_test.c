/* The tuner's pitch finder on the computer (tools/test_all.sh): plucked-string notes, made at the rate the DSP sends
 * (half the sample rate), go through the same filter and pitch finder as on the pedal; each must come out as the
 * right note within 1.5 cents. Also: silence and a quiet note. */
#include <stdio.h>
#include <math.h>
#ifndef M_PI                     /* glibc hides it under -std=c99 (Linux CI) */
#define M_PI 3.14159265358979323846
#endif
#include <stdlib.h>
#include "gp5_firmware.h"
#include "gp5_font.h"

/* what gp5_tuner.c uses from the rest of the platform */
volatile uint32_t gp5_link_blocks;
volatile uint8_t dsp_ctl_tuner, dsp_ctl_tuner_acked;
uint32_t gp5_ms(void) { return 0; }
void gp5_blit(unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *px) { (void)x; (void)y; (void)w; (void)h; (void)px; }
uint16_t gp5_color(uint32_t rgb) { return (uint16_t)rgb; }
int gp5_text_width(const gp5_font_t *f, const char *s) { (void)f; (void)s; return 0; }
int gp5_draw_text(uint16_t *b, unsigned w, unsigned h, int x, int y, const gp5_font_t *f, const char *s, uint32_t fg)
{ (void)b; (void)w; (void)h; (void)y; (void)f; (void)s; (void)fg; return x; }
#include "gp5_tuner.c"

static unsigned seed = 1;
static double noise(void) { seed = seed * 1103515245u + 12345u; return ((seed >> 8) & 0xFFFF) / 32768.0 - 1.0; }

/* a note: 6 harmonics, the higher ones weaker and dying faster, a little noise; level in dB below full scale.
 * Returns the pitch found (Hz) after `ms` of playing. */
static float play(double hz, double db, double ms)
{
    const double rate = GP5_SAMPLE_RATE / 2.0;
    int32_t words[GP5_TUNER_WORDS], out[GP5_TUNER_WORDS];
    double a = pow(10.0, db / 20.0) * 2147483647.0 * 0.4, t = 0;
    unsigned blocks = (unsigned)(ms / 1000.0 * rate / GP5_TUNER_WORDS), b, i, h;
    t_mode = 1; t_from = 0; t_wr = 0;
    for (i = 0; i < 7; i++) hist[i] = 0;
    for (b = 0; b < blocks; b++) {
        for (i = 0; i < GP5_TUNER_WORDS; i++, t += 1.0 / rate) {
            double v = 0;
            if (hz > 0)
                for (h = 1; h <= 6; h++) v += sin(2 * M_PI * hz * h * t + h) * exp(-t * (1.0 + h)) / h;
            words[i] = (int32_t)(a * v + a * 0.01 * noise());
        }
        gp5_tuner_link(words, out, GP5_TUNER_WORDS);
    }
    return gp5_tuner_pitch(ring, RING - 1u, t_wr - (WIN + TMAX), FS);
}

int main(void)
{
    static const double notes[] = { 55.0, 61.74, 82.41, 110.0, 146.83, 196.0, 246.94, 329.63, 440.0, 659.26, 1046.5 };
    static const double off[] = { 0, -20, +7, -3, +45 };
    static const char *const nm[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    unsigned i, k, bad = 0;
    float worst = 0;
    for (i = 0; i < sizeof notes / sizeof notes[0]; i++)
        for (k = 0; k < sizeof off / sizeof off[0]; k++) {
            double hz = notes[i] * pow(2.0, off[k] / 1200.0);
            int want_note, got_note;
            float want_c, got_c, f = play(hz, -12.0, 300.0), err;
            gp5_tuner_note((float)hz, &want_note, &want_c);
            if (f <= 0) { printf("FAIL %.2f Hz: no pitch\n", hz); bad++; continue; }
            gp5_tuner_note(f, &got_note, &got_c);
            err = fabsf(got_c - want_c);
            if (err > 50) err = 100 - err;
            if (err > worst) worst = err;
            if (got_note != want_note || err > 1.5f) {
                printf("FAIL %.2f Hz (%s %+.1f): found %.2f Hz (%s %+.1f)\n", hz, nm[want_note], want_c, f, nm[got_note], got_c);
                bad++;
            }
        }
    printf("tuner: %u notes, worst %.2f cents off\n", (unsigned)(sizeof notes / sizeof notes[0] * sizeof off / sizeof off[0]), worst);
    if (play(0, -12.0, 300.0) != 0) { printf("FAIL silence gave a pitch\n"); bad++; }
    {
        float f = play(110.0, -40.0, 300.0);
        if (f < 109.9f || f > 110.1f) { printf("FAIL a quiet A (-40 dB): %.2f Hz\n", f); bad++; }
    }
    {   /* log2_ against the C library's */
        float x;
        for (x = 0.01f; x < 1000.0f; x *= 1.37f)
            if (fabsf(log2_(x) - log2f(x)) > 2e-6f * (fabsf(log2f(x)) + 1.0f)) { printf("FAIL log2_(%g)\n", x); bad++; break; }
    }
    if (bad) { printf("%u failed\n", bad); return 1; }
    printf("ok\n");
    return 0;
}
