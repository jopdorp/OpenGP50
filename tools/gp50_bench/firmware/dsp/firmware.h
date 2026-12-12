/* Lite cycle bench: plays one exported Lite (bench_blob.h) on every block so the platform's DWT count per block
 * (gp5_link.py status: last / worst cycles) measures the player. BENCH_LARGE puts the player state in the 128 KB bank
 * and copies the hot code there (image B); otherwise both sit in the 32 KB bank at 0x20000E00 (image A). */
#include "lite_player.h"
#include "bench_blob.h"

#ifdef BENCH_LARGE
#define BENCH_STATE GP5_LARGE
extern uint32_t __large_code_start[], __large_code_end[], __large_code_load[];
#else
#define BENCH_STATE
#endif

static unsigned char bench_memory[BENCH_STATE_BYTES] __attribute__((aligned(8))) BENCH_STATE;
static lite_player *bench_player;
static float bench_buffer[GP5_BLOCK];

static void fw_init(void)
{
#ifdef BENCH_LARGE
    for (uint32_t *d = __large_code_start, *s = __large_code_load; d < __large_code_end; ) *d++ = *s++;
    __asm volatile("dsb\n isb" ::: "memory");
#endif
    bench_player = lite_player_load(bench_memory, bench_blob, sizeof bench_blob);
    if (bench_player)
        lite_player_reset(bench_player);
}

static void fw_process(const int32_t *in, int32_t *out_left, int32_t *out_right)
{
    if (!bench_player) {
        for (uint32_t i = 0; i < GP5_BLOCK; i++) out_left[i] = out_right[i] = in[i];
        return;
    }
    for (uint32_t i = 0; i < GP5_BLOCK; i++) bench_buffer[i] = (float)in[i] * (1.2f / GP5_FULL_SCALE);
    lite_player_process(bench_player, bench_buffer, (int)GP5_BLOCK);
    for (uint32_t i = 0; i < GP5_BLOCK; i++) {
        float y = bench_buffer[i] * (0.25f * GP5_FULL_SCALE);
        int32_t q = y >= 2147483520.0f ? INT32_MAX : y <= -2147483648.0f ? INT32_MIN : (int32_t)y;
        out_left[i] = out_right[i] = q;
    }
}

static int fw_command(uint32_t cmd, const uint8_t *payload, uint32_t n)
{
    (void)cmd; (void)payload; (void)n;
    return 0;
}
