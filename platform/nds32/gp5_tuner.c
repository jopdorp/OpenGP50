/* GP-5 open platform (1.1): the tuner. A firmware shows it (gp5_tuner_show, from a control of its choosing); the
 * platform then mutes the sound, finds the pitch and draws it, until a press of the foot switch or PARA closes it.
 *
 * The hand-over: the DSP is told (link command 0x7F07, dsp_ctl.c) and fades the firmware's sound out over 16 blocks;
 * then it stops calling fw_process() and sends the guitar instead, at half the sample rate, in the first 32 words of
 * the audio link (platform/dsp/audio.h). Here the firmware's on_block() stops being called 30 ms after the DSP said
 * yes, and the first words that arrive after that are skipped (still the firmware's, on their way). Closing goes the
 * other way: the DSP runs the firmware again at once with its sound still muted, on_block() comes back a few blocks
 * later, and the sound fades in. The firmware's words to the DSP are zeros meanwhile.
 *
 * The pitch: the guitar filtered and halved again here (11,025 or 12,000 samples a second), 512 samples kept, and
 * YIN (de Cheveigne and Kawahara, 2002) over 200 samples every 30 ms: 52 Hz (below a low A) to about 1,400 Hz. */
#include <stdint.h>
#include "gp5_firmware.h"
#include "gp5_font.h"
#include "gp5_tuner.h"
#include "fonts/tuner_40.h"
#include "fonts/tuner_16.h"

#define FS ((float)GP5_SAMPLE_RATE / 4.0f)
#define RING 512u
#define WIN 200u                          /* samples compared */
#define TMAX 212u                         /* longest period looked for: 52 Hz at 11,025 (a low A is 55) */
#define EVERY_MS 30u
#define HOLD_MS 500u                      /* a note stays on the screen this long after the pitch is lost */

static volatile uint8_t t_shown;          /* the screen is the tuner's */
static volatile uint8_t t_mode;           /* the link: 0 the firmware's, 1 the tuner's, 2 going back */
static volatile uint32_t t_from;          /* gp5_link_blocks from which mode 1 feeds / mode 2 gives the link back */
static volatile uint32_t t_wr;            /* samples written to ring[] */
static int16_t ring[RING];
static int32_t hist[7];                   /* the half-band filter's last inputs */
static uint8_t own[2];                    /* the tuner took this switch's press: its release is the tuner's too */
static uint32_t t_ack, t_next, t_seen, t_rd;
static float t_hz, t_pend;                /* the pitch shown (0: none), one waiting to be confirmed */

#ifdef GP5_TUNER
int gp5_tuner_show(void)
{
    if (!t_shown) { t_shown = 1; t_hz = 0; t_pend = 0; own[0] = own[1] = 0; }
    return 1;
}
#else
int gp5_tuner_show(void) { return 0; }    /* no audio link of 32 words or more (firmware.json): no tuner */
#endif
static uint8_t t_dry;                     /* gp5_tuner_sound(): the dry guitar while shown */
void gp5_tuner_sound(int dry) { t_dry = dry != 0; }
void gp5_tuner_hide(void) { t_shown = 0; }
int gp5_tuner_shown(void) { return t_shown; }

/* ---- the link's interrupt ---- */
static void feed(const int32_t *in)
{
    unsigned i, k;
    uint32_t w = t_wr;
    for (i = 0; i < GP5_TUNER_WORDS; i++) {
        for (k = 0; k < 6u; k++) hist[k] = hist[k + 1];
        hist[6] = in[i] >> 6;
        if (i & 1u) {                     /* half-band low-pass (-1 0 9 16 9 0 -1) / 32, every second sample */
            int32_t y = (16 * hist[3] + 9 * (hist[2] + hist[4]) - hist[0] - hist[6]) >> 14;
            ring[w++ & (RING - 1u)] = (int16_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
        }
    }
    t_wr = w;
}

int gp5_tuner_link(const int32_t *in, int32_t *out, unsigned n)
{
    unsigned m = t_mode, i;
    if (!m) return 0;
    if ((int32_t)(gp5_link_blocks - t_from) >= 0) {
        if (m == 2u) { t_mode = 0; return 0; }
        feed(in);
    }
    for (i = 0; i < n; i++) out[i] = 0;
    return 1;
}

/* ---- the pitch ---- */
float gp5_tuner_pitch(const int16_t *x, unsigned mask, uint32_t from, float fs)
{
    unsigned tau, j, tmin = (unsigned)(fs / 1400.0f);
    float sum = 0, p1 = 1, d1 = 0, d2 = 0, e = 0;
    int found = 0;
    for (j = 0; j < WIN + TMAX; j++) { float v = x[(from + j) & mask]; e += v * v; }
    if (e < (float)(WIN + TMAX) * 60.0f * 60.0f) return 0;            /* below about -55 dBFS: nothing played */
    for (tau = 1; tau <= TMAX; tau++) {
        float d = 0, cm;
        for (j = 0; j < WIN; j++) {
            float v = (float)(x[(from + j) & mask] - x[(from + j + tau) & mask]);
            d += v * v;
        }
        sum += d;
        cm = sum > 0 ? d * (float)tau / sum : 1.0f;
        if (!found) found = tau >= tmin && cm < 0.15f;
        else if (cm >= p1) {              /* the dip was at tau - 1: refine it on the differences around it */
            float den = d2 - 2.0f * d1 + d, off = den > 0 ? 0.5f * (d2 - d) / den : 0, t = (float)(tau - 1u) + off;
            unsigned k = (unsigned)((float)(TMAX - 3u) / (t + 1.0f)), c, i, best = 0;   /* (c + 2 stays below TMAX) */
            float dd[5];
            if (k < 2u) return fs / t;
            /* a short period: the dip k periods along is as deep and k times as precise. Look around it. */
            c = (unsigned)((float)k * t + 0.5f);
            for (i = 0; i < 5u; i++) {
                dd[i] = 0;
                for (j = 0; j < WIN; j++) {
                    float v = (float)(x[(from + j) & mask] - x[(from + j + c - 2u + i) & mask]);
                    dd[i] += v * v;
                }
                if (dd[i] < dd[best]) best = i;
            }
            if (best == 0 || best == 4u) return fs / t;
            den = dd[best - 1] - 2.0f * dd[best] + dd[best + 1];
            off = den > 0 ? 0.5f * (dd[best - 1] - dd[best + 1]) / den : 0;
            return fs * (float)k / ((float)(c - 2u + best) + off);
        }
        p1 = cm; d2 = d1; d1 = d;
    }
    return 0;
}

static float log2_(float x)               /* (no C library here) */
{
    union { float f; uint32_t u; } v = { x };
    int e = (int)((v.u >> 23) & 255u) - 127;
    float m, s, s2;
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;          /* 1 <= m < 2 */
    m = v.f;
    if (m > 1.41421356f) { m *= 0.5f; e++; }
    s = (m - 1.0f) / (m + 1.0f); s2 = s * s;        /* ln m = 2 atanh s */
    return (float)e + 2.0f * s * (1.0f + s2 * (1.0f / 3 + s2 * (1.0f / 5 + s2 * (1.0f / 7 + s2 / 9)))) * 1.44269504f;
}

void gp5_tuner_note(float hz, int *note, float *cents)
{
    float m = 69.0f + 12.0f * log2_(hz / 440.0f);
    int n = (int)(m + 0.5f);
    *cents = (m - (float)n) * 100.0f;
    *note = ((n % 12) + 12) % 12;
}

static float cents_apart(float a, float b) { float c = 1200.0f * log2_(a / b); return c < 0 ? -c : c; }

void gp5_tuner_poll(void)
{
    uint32_t now = gp5_ms(), w;
    float hz;
    dsp_ctl_tuner = (uint8_t)(t_shown ? 1u + t_dry : 0u);   /* 0x7F07: 1 silence, 2 the dry guitar */
    if (t_shown) {
        if (dsp_ctl_tuner_acked && t_mode != 1u) {
            if (!t_ack) t_ack = now | 1u;
            else if (now - t_ack >= 30u) { t_from = gp5_link_blocks + 4u; t_rd = t_wr; t_mode = 1; }
        }
    } else {
        t_ack = 0;
        if (t_mode == 1u && !dsp_ctl_tuner_acked) { t_from = gp5_link_blocks + 3u; t_mode = 2; }
    }
    if (t_mode != 1u || (int32_t)(now - t_next) < 0) return;
    t_next = now + EVERY_MS;
    w = t_wr;
    if (w - t_rd < WIN + TMAX) return;                 /* not enough since the tuner opened */
    hz = gp5_tuner_pitch(ring, RING - 1u, w - (WIN + TMAX), FS);
    if (t_wr - w > RING - (WIN + TMAX)) return;        /* written over while we looked (a long pause): drop it */
    if (hz <= 0) { if (t_hz > 0 && now - t_seen > HOLD_MS) t_hz = 0; return; }
    t_seen = now;
    if (t_hz > 0 && cents_apart(hz, t_hz) < 40.0f) t_hz += 0.4f * (hz - t_hz);   /* steady: smooth it */
    else if (t_pend > 0 && cents_apart(hz, t_pend) < 40.0f) t_hz = hz;            /* a new note, seen twice */
    t_pend = hz;
}

/* ---- the screen and the LEDs ---- */
#define BLACK 0x000000u
#define GREY  0x707070u
#define GREEN 0x40E070u
#define AMBER 0xFFB030u
#define IN_TUNE 3                         /* cents either way */
#define BAND_H 4u                         /* text is drawn in bands of 4 rows, at most 56 pixels wide (on the stack) */
#define BAND_W 56u
#define NOTE_X 52u                        /* the note: 56 pixels, centred */
#define NOTE_Y 8u
#define CENTS_X 116u                      /* the cents: 40 pixels, right-aligned */
#define METER_Y 64u
#define METER_H 12u

static const char *const NAMES[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };

/* s in w x f->h pixels at sx, sy on the screen: black behind it, x = where the text starts in that box */
static void text(unsigned sx, unsigned sy, unsigned w, int x, const gp5_font_t *f, const char *s, uint32_t fg)
{
    uint16_t band[BAND_W * BAND_H], bg = gp5_color(BLACK);
    unsigned y0, i;
    for (y0 = 0; y0 < f->h; y0 += BAND_H) {
        unsigned h = f->h - y0 < BAND_H ? f->h - y0 : BAND_H;
        for (i = 0; i < w * h; i++) band[i] = bg;
        if (*s) gp5_draw_text(band, w, h, x, -(int)y0, f, s, fg);
        gp5_blit(sx, sy + y0, w, h, band);
    }
}

static int shown_note = -2, shown_cents = 999;

int gp5_tuner_draw(int force)
{
    int note = -1, c = 0;
    char s[5];
    uint32_t colour;
    if (t_hz > 0) { float fc; gp5_tuner_note(t_hz, &note, &fc); c = (int)(fc < 0 ? fc - 0.5f : fc + 0.5f); }
    if (force) {
        uint16_t row[GP5_SCREEN_W], bg = gp5_color(BLACK);
        unsigned i;
        for (i = 0; i < GP5_SCREEN_W; i++) row[i] = bg;
        for (i = 0; i < GP5_SCREEN_H; i++) gp5_blit(0, i, GP5_SCREEN_W, 1, row);
        text(4, 2, 48, 0, &gp5_font_tuner_16, "TUNER", GREY);
        shown_note = -2; shown_cents = 999;
    }
    if (note == shown_note && (note < 0 || c == shown_cents)) return 0;
    colour = c >= -IN_TUNE && c <= IN_TUNE ? GREEN : AMBER;
    if (note != shown_note) {
        const char *n = note < 0 ? "-" : NAMES[note];
        text(NOTE_X, NOTE_Y, BAND_W, ((int)BAND_W - gp5_text_width(&gp5_font_tuner_40, n)) / 2, &gp5_font_tuner_40, n,
             note < 0 ? GREY : 0xFFFFFFu);
    }
    {   /* the cents: +12, -3, 0 */
        int a = c < 0 ? -c : c, k = 0;
        if (note >= 0) {
            if (c) s[k++] = c > 0 ? '+' : '-';
            if (a >= 10) s[k++] = (char)('0' + a / 10);
            s[k++] = (char)('0' + a % 10);
        }
        s[k] = 0;
        text(CENTS_X, 2, 40, 40 - gp5_text_width(&gp5_font_tuner_16, s), &gp5_font_tuner_16, s, colour);
    }
    {   /* the meter: -50 .. +50 cents across 141 pixels, a mark every 10, the needle where the pitch is */
        uint16_t row[GP5_SCREEN_W], bg = gp5_color(BLACK), mk = gp5_color(0x404040u), ctr = gp5_color(0xC0C0C0u),
                 nd = gp5_color(colour);
        unsigned y, x;
        int at = note < 0 ? -100 : 80 + c * 7 / 5;
        for (y = 0; y < METER_H; y++) {
            for (x = 0; x < GP5_SCREEN_W; x++) {
                int d = (int)x - 80;
                uint16_t p = bg;
                if (d >= -70 && d <= 70 && d % 14 == 0 && y >= 3u && y < METER_H - 3u) p = mk;
                if (d == 0) p = ctr;
                if ((int)x >= at - 2 && (int)x <= at + 2) p = nd;
                row[x] = p;
            }
            gp5_blit(0, METER_Y + y, GP5_SCREEN_W, 1, row);
        }
    }
    shown_note = note; shown_cents = c;
    return 0;
}

uint32_t gp5_tuner_led(void)
{
    int note, c;
    float fc;
    if (t_hz <= 0) return GP5_LED(0, 6, 10);                   /* listening */
    gp5_tuner_note(t_hz, &note, &fc);
    c = (int)(fc < 0 ? -fc : fc);
    return c <= IN_TUNE ? GP5_LED(0, 32, 0) : GP5_LED(32, 6, 0);
}

int gp5_tuner_input(unsigned which, int down)
{
    if (which > 1u) return 0;
    if (down) {
        if (!t_shown) { own[which] = 0; return 0; }
        own[which] = 1;
        t_shown = 0;
        return 1;
    }
    if (own[which]) { own[which] = 0; return 1; }
    return 0;
}
