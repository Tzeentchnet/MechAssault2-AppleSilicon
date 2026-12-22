/* 1.2.4: audio load on the [HEALTH] line (report MA2-ED2Q6O).
 *
 * A player report carries the [HEALTH] lines but not [APU-TIME] (that needs RECOMP_AUDIO_STATS), so
 * a report could show underruns and resyncs without saying which stage was short of time. These
 * four fields say it, for the interval since the previous [HEALTH] line:
 *
 *   aud=<n>   audio frames made, in % of real time (100 = keeping up; lower = the sound falls behind)
 *   vp=<n>    time the voice stage (VP, APU thread) took, in % of real time. It runs on one thread,
 *             so near 100 means the voices alone no longer fit, whatever the DSP stage does.
 *   vmax=<n>  most voices mixed in one frame
 *   nat=<n>   % of the mixing (GP) frames that ran natively (0 = interpreter)
 *
 * Reading: aud<100 with vp high = too many voices for this CPU; aud<100 with vp low and nat=0 =
 * the interpreted DSP stage; aud=100 with underruns = the output or the scheduler, not the load.
 * While the game holds or pauses the APU no frames are made, so aud is also low then: judge it
 * together with underruns= and resyncs= on the same line.
 *
 * Pure C, no Windows calls: tests/game/apu_health_load_test.c builds it alone.
 * Switch: [Audio] HealthLoad / RECOMP_HEALTH_LOAD (default 1); 0 leaves the line as 1.2.3 wrote it. */
#ifndef APU_HEALTH_LOAD_H
#define APU_HEALTH_LOAD_H

#include <stdio.h>

#define APU_HEALTH_FRAME_US 666.6666667   /* one APU frame: 32 samples at 48 kHz */

typedef struct {
    unsigned long long frames;       /* audio frames made (cumulative) */
    long long vp_ticks;              /* QPC ticks in the voice stage, test slow-down included (cumulative) */
    long long gp_frames, gp_native;  /* GP frames run / run natively (cumulative) */
} apu_health_load_counts;

static __inline int apu_health_pct_(double part, double whole)
{
    double p;
    if (!(whole > 0.0) || !(part > 0.0)) return 0;
    p = part * 100.0 / whole + 0.5;
    return p > 999.0 ? 999 : (int)p;
}

/* Text for one interval: now - before over wall_us microseconds; ticks_per_s = QPC frequency.
 * An interval with no time or a counter that went backwards gives zeros, never garbage.
 * Returns the number of characters written (0 when out is too small to hold anything). */
static __inline int apu_health_load_text(const apu_health_load_counts *before, const apu_health_load_counts *now,
                                         double wall_us, long long ticks_per_s, unsigned voices_max,
                                         char *out, int size)
{
    double frames, vp_us, gp, gp_nat;
    int n;
    if (!out || size <= 0) return 0;
    frames = now->frames >= before->frames ? (double)(now->frames - before->frames) : 0.0;
    vp_us = (now->vp_ticks >= before->vp_ticks && ticks_per_s > 0)
          ? (double)(now->vp_ticks - before->vp_ticks) * 1e6 / (double)ticks_per_s : 0.0;
    gp = now->gp_frames >= before->gp_frames ? (double)(now->gp_frames - before->gp_frames) : 0.0;
    gp_nat = now->gp_native >= before->gp_native ? (double)(now->gp_native - before->gp_native) : 0.0;
    if (gp_nat > gp) gp_nat = gp;
    n = snprintf(out, (size_t)size, "aud=%d vp=%d vmax=%u nat=%d",
                 apu_health_pct_(frames * APU_HEALTH_FRAME_US, wall_us), apu_health_pct_(vp_us, wall_us),
                 voices_max, apu_health_pct_(gp_nat, gp));
    if (n < 0 || n >= size) { out[0] = 0; return 0; }
    return n;
}

#endif
