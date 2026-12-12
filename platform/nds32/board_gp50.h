#ifndef GP50_BOARD_GP50_H
#define GP50_BOARD_GP50_H
#include <stdint.h>

/* GP-50 control board (pins and sources: platform/board/gp50.h). The same interface as board_gp5.h. */
#define GP50_PARA_PIN (1u << 15)          /* port A */
#define GP50_FS1_BIT (1u << 14)           /* shift input */

#define GP50_EXPRESSION_MAX_RAW 4095u
#define GP50_EXPRESSION_DEFAULT_TOE 200u

static inline int gp50_expression_range_valid(unsigned heel, unsigned toe)
{
    return heel <= toe && toe <= GP50_EXPRESSION_MAX_RAW && toe - heel >= 51u;
}

void board_init(void);
void board_controls_init(void);
void board_sample(void);
void board_dispatch(void);
void board_prepare_update(void);
void board_sound_on(void);
void board_analog_init(void);
void board_poll(void);
void board_leds(uint32_t colour);
void gp50_power_poll(void);
void gp50_expression_poll(void);
extern uint16_t gp50_control_input;

static inline void board_panel_ready(void) {}
static inline int board_foot(uint32_t a, uint32_t b) { (void)a; (void)b; return !(gp50_control_input & GP50_FS1_BIT); }
static inline int board_para(uint32_t a, uint32_t b) { (void)b; return !(a & GP50_PARA_PIN); }
static inline unsigned knob_value(void) { return 255u; }   /* no volume knob: full level */

/* Count a detent on the transition to both phases low. Clockwise increases. */
static inline int gp50_encoder_delta(unsigned previous, unsigned ab)
{
    return ab == 0 ? (previous == 2) - (previous == 1) : 0;
}
#define board_para_step gp50_encoder_delta
#define BOARD_PARA_DETENT_SHIFT 0

#endif
