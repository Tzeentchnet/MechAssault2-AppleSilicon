/* Fake "MechAssault 2.exe" for the release gate's audio_ab step (tests/installer/test_audio_ab_gate.py).
 * Writes 30 s of a deterministic music-like capture to RECOMP_AUDIO_CAPTURE at once (the interpreter run 0.5 s later than
 * the native one, as two launches start a little apart), prints the runtime's native-sound log lines, then waits to be
 * stopped. A file named "broken" next to it makes the native capture the 1.2.2 preview 2 fault: 1/256 of the level plus a
 * DC offset. A file named "nolog" leaves out the native log lines. */
#define _CRT_SECURE_NO_WARNINGS
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

static int exists_here(const char *name)
{
    char path[MAX_PATH]; char *slash;
    GetModuleFileNameA(NULL, path, MAX_PATH);
    slash = strrchr(path, '\\');
    if (!slash) return 0;
    strcpy(slash + 1, name);
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

int main(void)
{
    const char *cap = getenv("RECOMP_AUDIO_CAPTURE"), *sw = getenv("RECOMP_APU_NATIVE_DSP");
    const int interp = sw && atoi(sw) == 0, broken = !interp && exists_here("broken"), nolog = exists_here("nolog");
    const int rate = 48000, seconds = 30, lead = interp ? rate / 2 : 0;
    FILE *f;
    unsigned seed = 12345u;
    if (interp) fprintf(stderr, "[APU-NATIVE] native sound off (RECOMP_APU_NATIVE_DSP=0); using the interpreter\n");
    else if (!nolog) {
        fprintf(stderr, "[APU-NATIVE] loaded DSP parameters from dsp_params.ndsp (3 GP stages, EP=1)\n");
        fprintf(stderr, "[APU-NATIVE] sound mixing (GP) running natively\n");
    }
    fflush(stderr);
    if (cap && (f = fopen(cap, "wb"))) {
        unsigned header[11] = { 0x46464952, 36, 0x45564157, 0x20746d66, 16, 0x00020001, 48000, 192000, 0x00100004, 0x61746164, 0 };
        fwrite(header, 1, sizeof(header), f);                 /* sizes left at 0, as a stopped game can leave them */
        for (int i = 0; i < lead + rate * seconds; i++) {
            short lr[2] = { 0, 0 };
            if (i >= lead) {
                const int t = i - lead;
                const double sec = (double)t / rate;
                /* a level that changes every 0.7 s (quiet stretches included) times a tone plus a little noise */
                const int step = (int)(sec / 0.7);
                const double level = (step % 7 == 3) ? 0.0005 : 0.05 + 0.04 * ((step * 37) % 11) / 10.0;
                double v;
                seed = seed * 1664525u + 1013904223u;
                v = level * (sin(2 * 3.14159265 * 220.0 * sec) + 0.3 * ((double)(seed >> 9) / 4194304.0 - 1.0));
                if (broken) v = v / 256.0 + 0.03;
                lr[0] = lr[1] = (short)(v * 32767.0);
            }
            fwrite(lr, 1, sizeof(lr), f);
        }
        fclose(f);
    }
    for (;;) Sleep(1000);
}
