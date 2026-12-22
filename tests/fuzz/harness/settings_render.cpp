/* pc_settings.ini [Render] as the runtime reads it (1.2.4): the pipeline switch reader pc_switch.h through main.c
 * pc_switch_ini_read, the executor wake keys (xbox_memory_layout.c nv2a_wake_init: ExecWake, ExecActiveUs, ExecWindowUs),
 * PresentPacing (nv2a_gpu_d3d11.c present_pacing_first; its value is read once per process, so the first input of a run
 * goes through its clamp and every input through the same reader call), FenceBoost, PbBulk, DrawFast, TexRowDecode, and
 * [Internal] StickyKeysSaved as the game checks it before it goes back to Windows (pc_sticky_keys.h, where the branch has it).
 * The input is written as the ini file; GetPrivateProfile* reads it as in the game. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include "fuzz_common.h"
#include "pc_path.h"
#include "platform/pc_switch.h"
#if __has_include("pc_sticky_keys.h")
#include "pc_sticky_keys.h"
#define HAVE_STICKY 1
#endif

extern "C" unsigned pc_cpu_logical(void) { return 16; }

#include "slice0.inc"
#include "slice1.inc"
#include "slice2.inc"

static int fuzz_one(const uint8_t *data, size_t size)
{
    char ini[MAX_PATH], full[MAX_PATH];
    const char *d = getenv("FUZZ_TEMP");
    snprintf(ini, sizeof ini, "%s\\render_%lu.ini", d && *d ? d : ".", (unsigned long)_getpid());
    GetFullPathNameA(ini, MAX_PATH, full, nullptr);
    FILE *f = fopen(full, "wb");
    if (!f) abort();
    fwrite(data, 1, size, f); fclose(f);
    static const char *const env[] = {"RECOMP_NV2A_WAKE", "RECOMP_NV2A_ACTIVE_US", "RECOMP_NV2A_WINDOW_US", "RECOMP_PRESENT_PACING",
                                      "RECOMP_FENCE_BOOST", "RECOMP_PB_BULK", "RECOMP_DRAW_FAST", "RECOMP_TEX_ROW_DECODE"};
    for (const char *e : env) _putenv_s(e, "");
    snprintf(g_pc_switch_ini_path, sizeof g_pc_switch_ini_path, "%s", full);
    pc_switch_ini = pc_switch_ini_read;

    /* xbox_memory_layout.c: every value lands in its documented range */
    s_exec_wake = -1;
    nv2a_wake_init();
    if (s_exec_wake < 0 || s_exec_wake > 2 || s_exec_active_us < 0 || s_exec_active_us > 2000 ||
        s_exec_window_us < 50 || s_exec_window_us > 250) abort();
    /* nv2a_gpu_d3d11.c: the wait order is 0 or 1 whatever the mode (ini 0, 1, 3 or 4; 2, the A/B test, only from the environment) */
    int pacing = present_pacing_first();
    if (pacing < 0 || pacing > 1) abort();
    int source = 0;
    (void)pc_switch_ex("RECOMP_PRESENT_PACING", "Render", "PresentPacing", PRESENT_PACING_DEFAULT, &source);
    /* the plain integer switches of [Render] */
    (void)pc_switch("RECOMP_FENCE_BOOST", "Render", "FenceBoost", 0);
    (void)pc_switch("RECOMP_PB_BULK", "Render", "PbBulk", 1);
    (void)pc_switch("RECOMP_DRAW_FAST", "Render", "DrawFast", 0);
    (void)pc_switch("RECOMP_TEX_ROW_DECODE", "Render", "TexRowDecode", 1);
#ifdef HAVE_STICKY
    /* pc_native_settings.cpp ma2_pc_sticky_keys: the saved flags go back to Windows only when this game could have saved them */
    char left[32];
    GetPrivateProfileStringA("Internal", "StickyKeysSaved", "", left, sizeof(left), full);
    static const unsigned long nows[] = {0x0UL, 0x1F2UL, 0x1F0UL, 0x0012UL, 0x8001F2UL};
    for (unsigned long now : nows) {
        unsigned long flags = 0;
        if (left[0] && pc_sticky_keys_leftover(left, now, &flags) &&
            ((flags ^ now) & PC_STICKY_SETTING_BITS & ~PC_STICKY_HOTKEY_BITS)) abort();   /* only the hotkey bits may differ */
    }
#endif
    return 0;
}
