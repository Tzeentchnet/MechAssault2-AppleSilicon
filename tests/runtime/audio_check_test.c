/* Output check (apu/apu_output_check.h, report MA2-XRCFPU "no sound"): the counting that lets a game
 * log say whether sound left the game. Blocks are 1024 stereo frames, as the APU thread sends them. */
#include <windows.h>
#include "apu/apu_output_check.h"
#include "rt_test.h"

#define BLOCK 1024
static int16_t g_block[BLOCK * 2];

static void fill(int value)
{
    for (int i = 0; i < BLOCK * 2; i++) g_block[i] = 0;
    g_block[517] = (int16_t)value;          /* one sample is enough for a peak */
}

/* Feed `blocks` blocks of the current g_block; returns the last non-NONE event and counts events. */
static int feed(ApuOutputCheck *c, int blocks, int *firsts, int *periods)
{
    int last = 0;
    for (int i = 0; i < blocks; i++) {
        int e = apu_output_check_feed(c, g_block, BLOCK);
        if (e == APU_OUTPUT_CHECK_FIRST) (*firsts)++;
        if (e == APU_OUTPUT_CHECK_PERIOD) (*periods)++;
        if (e) last = e;
    }
    return last;
}

#define BLOCKS_60S ((48000 * 60 + BLOCK - 1) / BLOCK)   /* 2813 */

/* The reported case seen from the game's side: sound is produced the whole time. */
static void test_sound_from_the_start(void)
{
    ApuOutputCheck c = {0};
    char line[256];
    int firsts = 0, periods = 0;
    fill(0);
    feed(&c, 141, &firsts, &periods);                       /* 3 s of silence while the game loads */
    CHECK(firsts == 0 && periods == 0 && !c.heard, "silence made an event");
    fill(-4000);
    CHECK(apu_output_check_feed(&c, g_block, BLOCK) == APU_OUTPUT_CHECK_FIRST, "first sound not reported");
    apu_output_check_line(&c, APU_OUTPUT_CHECK_FIRST, 100, 0, 0, line, sizeof line);
    CHECK(!strcmp(line, "[AUDIO] first sound sent to the output device after 3 s (peak 12% of full scale)"), "%s", line);
    fill(13500);
    feed(&c, BLOCKS_60S, &firsts, &periods);
    CHECK(firsts == 0 && periods == 1, "firsts %d periods %d", firsts, periods);
    apu_output_check_line(&c, APU_OUTPUT_CHECK_PERIOD, 100, 0, 0, line, sizeof line);
    CHECK(!strcmp(line, "[AUDIO] output check: last 60 s peak 41% of full scale, 3 s of it silent; volume setting 100"),
          "%s", line);
    CHECK(c.period_peak == 13500 && c.period_silent == 0 && c.period_samples == 142ull * BLOCK,
          "period not restarted: %llu samples", c.period_samples);
}

/* A silent game: one line a minute says so, with the reason when the game knows it. */
static void test_silent_game(void)
{
    ApuOutputCheck c = {0};
    char line[256];
    int firsts = 0, periods = 0;
    fill(8);                                                /* at the floor: still silence */
    feed(&c, BLOCKS_60S, &firsts, &periods);
    CHECK(firsts == 0 && periods == 1, "firsts %d periods %d", firsts, periods);
    apu_output_check_line(&c, APU_OUTPUT_CHECK_PERIOD, 100, 0, 0, line, sizeof line);
    CHECK(!strcmp(line, "[AUDIO] output check: no sound sent to the output device in the first 60 s; volume setting 100"),
          "%s", line);
    apu_output_check_line(&c, APU_OUTPUT_CHECK_PERIOD, 0, 0, 0, line, sizeof line);
    CHECK(strstr(line, "volume setting 0; the volume setting is 0") != NULL, "%s", line);
    apu_output_check_line(&c, APU_OUTPUT_CHECK_PERIOD, 100, 1, 0, line, sizeof line);
    CHECK(strstr(line, "; window in the background (muted)") != NULL, "%s", line);
    apu_output_check_line(&c, APU_OUTPUT_CHECK_PERIOD, 100, 1, 1, line, sizeof line);
    CHECK(strstr(line, "; output silenced by RECOMP_AUDIO_SILENT") != NULL, "%s", line);
    feed(&c, BLOCKS_60S, &firsts, &periods);
    apu_output_check_line(&c, APU_OUTPUT_CHECK_PERIOD, 100, 0, 0, line, sizeof line);
    CHECK(periods == 2 && strstr(line, "in the last 60 s") != NULL, "periods %d: %s", periods, line);
    /* sound arriving later is still reported once */
    fill(32767);
    feed(&c, 10, &firsts, &periods);
    CHECK(firsts == 1 && c.first_at == (unsigned long long)BLOCKS_60S * 2 * BLOCK, "firsts %d at %llu", firsts, c.first_at);
}

static void test_edges(void)
{
    ApuOutputCheck c = {0};
    char line[64];
    CHECK(apu_output_check_percent(0) == 0 && apu_output_check_percent(8) == 0, "floor percent");
    CHECK(apu_output_check_percent(9) == 1, "quiet sound must not read as 0%%");
    CHECK(apu_output_check_percent(32768) == 100 && apu_output_check_percent(32767) == 100, "full scale");
    fill(-32768);                                           /* abs(INT16_MIN) must not overflow */
    CHECK(apu_output_check_feed(&c, g_block, BLOCK) == APU_OUTPUT_CHECK_FIRST && c.first_peak == 32768, "peak %u", c.first_peak);
    CHECK(apu_output_check_feed(NULL, g_block, BLOCK) == 0 && apu_output_check_feed(&c, NULL, BLOCK) == 0 &&
          apu_output_check_feed(&c, g_block, 0) == 0, "bad arguments");
    CHECK(apu_output_check_line(&c, APU_OUTPUT_CHECK_NONE, 100, 0, 0, line, sizeof line) == 0 && !line[0], "NONE made a line");
    apu_output_check_line(&c, APU_OUTPUT_CHECK_FIRST, 100, 0, 0, line, sizeof line);
    CHECK(strlen(line) == sizeof line - 1, "line not cut to the buffer");
}

int main(void)
{
    test_sound_from_the_start();
    test_silent_game();
    test_edges();
    return rt_done("audio_check_test");
}
