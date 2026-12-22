/* Output check (1.2.4, report MA2-XRCFPU "no sound"): what the game actually hands to the sound device.
 *
 * A "no sound" report used to carry a log that could not tell a silent game (nothing mixed, volume 0)
 * from a game that plays normally into a device the player does not hear (muted device, muted in the
 * Windows volume mixer, another default device). This counts the peak of the 16-bit stereo blocks on
 * their way to the device, so the log can say which one it was:
 *
 *   [AUDIO] first sound sent to the output device after 3 s (peak 12% of full scale)
 *   [AUDIO] output check: last 60 s peak 41% of full scale, 0 s of it silent; volume setting 100
 *   [AUDIO] output check: no sound sent to the output device in the first 60 s (...)
 *
 * Pure counting, no clock and no I/O, so tests/runtime/audio_check_test.c can drive it. Time is counted
 * in samples (48000 a second). One thread at a time (the APU thread). */
#ifndef APU_OUTPUT_CHECK_H
#define APU_OUTPUT_CHECK_H

#include <stdint.h>
#include <stdio.h>

#define APU_OUTPUT_CHECK_RATE     48000u
#define APU_OUTPUT_CHECK_PERIOD_S 60u
/* A block whose peak is at or below this (of 32768) counts as silent: dither and DC residue, not sound. */
#define APU_OUTPUT_CHECK_FLOOR    8u

enum { APU_OUTPUT_CHECK_NONE = 0, APU_OUTPUT_CHECK_FIRST = 1, APU_OUTPUT_CHECK_PERIOD = 2 };

typedef struct {
    unsigned long long samples;         /* all samples seen */
    unsigned long long period_samples;  /* samples in the running period */
    unsigned long long period_silent;   /* of those, in silent blocks */
    unsigned period_peak;               /* 0..32768 */
    unsigned first_peak;                /* peak of the block that first carried sound */
    unsigned long long first_at;        /* samples before that block */
    int heard;                          /* some block carried sound */
    unsigned periods;                   /* period reports made */
    /* the last finished period, for the line */
    unsigned last_peak;
    unsigned long long last_samples, last_silent;
} ApuOutputCheck;

static __inline unsigned apu_output_check_percent(unsigned peak)
{
    unsigned p = (peak * 100u + 16384u) / 32768u;
    if (!p && peak > APU_OUTPUT_CHECK_FLOOR) p = 1;   /* quiet but real sound never reads as 0% */
    return p > 100u ? 100u : p;
}

/* Feed one block of `frames` interleaved stereo frames. Returns APU_OUTPUT_CHECK_FIRST when this block is
 * the first one with sound, APU_OUTPUT_CHECK_PERIOD when a 60 s period just ended (FIRST wins when both
 * happen in one block; the period is then reported with the next block), else NONE. */
static __inline int apu_output_check_feed(ApuOutputCheck *c, const int16_t *samples, int frames)
{
    unsigned peak = 0;
    int event = APU_OUTPUT_CHECK_NONE;
    if (!c || !samples || frames <= 0) return APU_OUTPUT_CHECK_NONE;
    for (int i = 0; i < frames * 2; i++) {
        int v = samples[i];
        unsigned m = (unsigned)(v < 0 ? -v : v);
        if (m > peak) peak = m;
    }
    if (peak > c->period_peak) c->period_peak = peak;
    if (peak <= APU_OUTPUT_CHECK_FLOOR) c->period_silent += (unsigned)frames;
    else if (!c->heard) {
        c->heard = 1;
        c->first_peak = peak;
        c->first_at = c->samples;
        event = APU_OUTPUT_CHECK_FIRST;
    }
    c->samples += (unsigned)frames;
    c->period_samples += (unsigned)frames;
    if (event == APU_OUTPUT_CHECK_NONE &&
        c->period_samples >= (unsigned long long)APU_OUTPUT_CHECK_RATE * APU_OUTPUT_CHECK_PERIOD_S) {
        c->last_peak = c->period_peak;
        c->last_samples = c->period_samples;
        c->last_silent = c->period_silent;
        c->period_peak = 0;
        c->period_samples = c->period_silent = 0;
        c->periods++;
        event = APU_OUTPUT_CHECK_PERIOD;
    }
    return event;
}

/* The log line for an event (no newline). `volume` is the [Audio] Volume setting 0..100, `background` is
 * 1 while the window is in the background and muted, `silenced` is 1 under RECOMP_AUDIO_SILENT.
 * Returns the number of characters written, 0 for NONE. */
static __inline int apu_output_check_line(const ApuOutputCheck *c, int event, int volume, int background,
                                          int silenced, char *out, size_t size)
{
    if (!c || !out || !size) return 0;
    out[0] = 0;
    if (event == APU_OUTPUT_CHECK_FIRST)
        return snprintf(out, size, "[AUDIO] first sound sent to the output device after %llu s (peak %u%% of full scale)",
                        c->first_at / APU_OUTPUT_CHECK_RATE, apu_output_check_percent(c->first_peak));
    if (event != APU_OUTPUT_CHECK_PERIOD) return 0;
    {
        unsigned secs = (unsigned)(c->last_samples / APU_OUTPUT_CHECK_RATE);
        unsigned silent = (unsigned)(c->last_silent / APU_OUTPUT_CHECK_RATE);
        const char *why = silenced ? "; output silenced by RECOMP_AUDIO_SILENT" :
                          background ? "; window in the background (muted)" :
                          volume <= 0 ? "; the volume setting is 0" : "";
        if (c->last_peak <= APU_OUTPUT_CHECK_FLOOR)
            return snprintf(out, size, "[AUDIO] output check: no sound sent to the output device in %s %u s; "
                            "volume setting %d%s", c->periods == 1 ? "the first" : "the last", secs, volume, why);
        return snprintf(out, size, "[AUDIO] output check: last %u s peak %u%% of full scale, %u s of it silent; "
                        "volume setting %d%s", secs, apu_output_check_percent(c->last_peak), silent, volume, why);
    }
}

#endif /* APU_OUTPUT_CHECK_H */
