/* GP-5 open platform: the tuner's insides, for the platform's own files (main.c, audio_link.c, dsp_ctl.c, the
 * simulator). A firmware uses gp5_tuner_show / gp5_tuner_hide / gp5_tuner_shown from gp5_firmware.h. */
#ifndef GP5_TUNER_INTERNAL_H
#define GP5_TUNER_INTERNAL_H
#include <stdint.h>

/* The words the DSP sends while tuning: the guitar at half the sample rate, one 32-bit sample a word. */
#define GP5_TUNER_WORDS 32u

/* The audio link's interrupt, every block, before the firmware's on_block(): 1 = the tuner has the link this block
 * (on_block is not called, out is cleared), 0 = the firmware's as usual. n = the words in each direction. */
int gp5_tuner_link(const int32_t *in, int32_t *out, unsigned n);
void gp5_tuner_poll(void);             /* every main-loop pass: the hand-over with the DSP and the pitch */
int gp5_tuner_draw(int force);         /* the screen while the tuner is shown (as fw_draw) */
uint32_t gp5_tuner_led(void);          /* the LEDs' colour while it is shown */
/* A switch while the tuner is shown: 1 = the tuner took it (the firmware isn't told). which: 0 foot, 1 PARA. A press
 * closes the tuner; the release of a press made before it opened still goes to the firmware. */
int gp5_tuner_input(unsigned which, int down);

/* dsp_ctl.c: what the DSP is told (1 = tuning, command 0x7F07) and what it has acknowledged */
extern volatile uint8_t dsp_ctl_tuner, dsp_ctl_tuner_acked;

/* The pitch finder alone (no hardware; the host test uses it): samples at fs, returns Hz or 0 for no clear pitch. */
float gp5_tuner_pitch(const int16_t *x, unsigned mask, uint32_t from, float fs);
/* Hz to the nearest note (0 = C .. 11 = B) and how far off it is, in cents (-50 .. +50), with A = 440 Hz. */
void gp5_tuner_note(float hz, int *note, float *cents);
#endif
