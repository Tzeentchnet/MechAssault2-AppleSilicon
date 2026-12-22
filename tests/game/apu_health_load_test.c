/* 1.2.4 unit test: the audio load fields on [HEALTH] (kit/source/runtime/src/apu/apu_health_load.h, report MA2-ED2Q6O).
 * Build from the repo root: cl /nologo /W3 /WX tests\game\apu_health_load_test.c /Fe:apu_health_load_test.exe */
#include <string.h>
#include "../../kit/source/runtime/src/apu/apu_health_load.h"

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

int main(void)
{
    char t[48];
    apu_health_load_counts a = {0, 0, 0, 0}, b;
    const long long F = 10000000;   /* QPC ticks per second */

    /* 60 s at real time: 90000 frames, the voice stage used 13.8 s, every GP frame native */
    b.frames = 90000; b.vp_ticks = 138 * F / 10; b.gp_frames = 90000; b.gp_native = 90000;
    check(apu_health_load_text(&a, &b, 60e6, F, 81, t, sizeof t) > 0 && !strcmp(t, "aud=100 vp=23 vmax=81 nat=100"), "keeping up, native");

    /* the weak-PC model at 147 voices: 3260 frames in 5 s, the voice stage took 4.7 s of them */
    b.frames = 3260; b.vp_ticks = 47 * F / 10; b.gp_frames = 3260; b.gp_native = 3260;
    apu_health_load_text(&a, &b, 5e6, F, 163, t, sizeof t);
    check(!strcmp(t, "aud=43 vp=94 vmax=163 nat=100"), "voices over budget");

    /* interpreter, behind: 65 % of real time, voice stage light */
    b.frames = 58500; b.vp_ticks = 6 * F; b.gp_frames = 58500; b.gp_native = 0;
    apu_health_load_text(&a, &b, 60e6, F, 40, t, sizeof t);
    check(!strcmp(t, "aud=65 vp=10 vmax=40 nat=0"), "interpreter behind");

    /* a delta, not the totals */
    {
        apu_health_load_counts p = {90000, 10 * F, 90000, 45000}, n = {180000, 16 * F, 180000, 135000};
        apu_health_load_text(&p, &n, 60e6, F, 7, t, sizeof t);
        check(!strcmp(t, "aud=100 vp=10 vmax=7 nat=100"), "interval delta");
    }
    /* bad input: no time, no frequency, counters going backwards, native above total */
    b.frames = 100; b.vp_ticks = F; b.gp_frames = 10; b.gp_native = 50;
    apu_health_load_text(&a, &b, 0.0, F, 3, t, sizeof t);
    check(!strcmp(t, "aud=0 vp=0 vmax=3 nat=100"), "zero interval");
    apu_health_load_text(&a, &b, 1e6, 0, 3, t, sizeof t);
    check(!strcmp(t, "aud=7 vp=0 vmax=3 nat=100"), "zero frequency");
    apu_health_load_text(&b, &a, 1e6, F, 0, t, sizeof t);
    check(!strcmp(t, "aud=0 vp=0 vmax=0 nat=0"), "counters backwards");
    /* a catch-up burst is capped, and the text always fits the caller's 47 characters */
    b.frames = 4000000000ULL; b.vp_ticks = 4000000000LL * F; b.gp_frames = 1; b.gp_native = 1;
    check(apu_health_load_text(&a, &b, 1e6, F, 4294967295u, t, sizeof t) > 0 && !strcmp(t, "aud=999 vp=999 vmax=4294967295 nat=100"), "capped");
    check(strlen(t) < 47, "fits");
    /* too small a buffer: empty, not cut */
    t[0] = 'x';
    check(apu_health_load_text(&a, &b, 1e6, F, 1, t, 8) == 0 && t[0] == 0, "small buffer = empty");
    check(apu_health_load_text(&a, &b, 1e6, F, 1, NULL, 8) == 0, "no buffer");

    printf("apu_health_load_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
