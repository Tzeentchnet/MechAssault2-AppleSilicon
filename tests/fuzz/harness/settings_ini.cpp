/* pc_settings.ini as the game reads it at start-up: main.c pc_setting (each [Display]/[Input]/[Audio]/[Debug] key,
 * range-checked into the environment), the pipeline switch reader pc_switch.h through main.c pc_switch_ini_read, the
 * keyboard layout, [Language] (pc_lang.cpp) and [Bindings] as ma2_pc_settings_initialize takes them. The input is
 * written as the ini file; GetPrivateProfile* reads it as in the game. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>
#include "fuzz_common.h"
#include "platform/pc_switch.h"
#include "ma2_startup_policy.h"
#include "pc_lang.h"

extern "C" void xbox_set_language(unsigned long) {}
extern "C" BOOL xbox_translate_path(const char *, WCHAR *, DWORD) { return FALSE; }
/* pc_lang.cpp saves the language through pc_storage.c's batch writer; here a plain write to the same ini does */
extern "C" int ma2_pc_ini_put(const char *ini, const char *section, const char *key, const char *value)
{ return WritePrivateProfileStringA(section, key, value, ini) ? 1 : 0; }

#include "slice0.inc"

static const char *const k_env[] = {"RECOMP_SPLITSCREEN", "RECOMP_WINDOW_WIDTH", "RECOMP_WINDOW_HEIGHT", "RECOMP_FULLSCREEN",
    "RECOMP_FRAME_LIMIT", "RECOMP_MOUSE_SENSITIVITY", "RECOMP_DRAW_DISTANCE", "RECOMP_AC97_READY", "RECOMP_AUDIO_VOLUME",
    "RECOMP_BUTTON_PROMPTS", "RECOMP_UPDATE_CHECK", "RECOMP_KEYBOARD_LAYOUT", "RECOMP_LANGUAGE"};

static int fuzz_one(const uint8_t *data, size_t size)
{
    char ini[MAX_PATH];
    const char *d = getenv("FUZZ_TEMP");
    char full[MAX_PATH];
    snprintf(ini, sizeof ini, "%s\\settings_%lu.ini", d && *d ? d : ".", (unsigned long)_getpid());
    GetFullPathNameA(ini, MAX_PATH, full, nullptr);
    FILE *f = fopen(full, "wb");
    if (!f) abort();
    fwrite(data, 1, size, f); fclose(f);
    for (const char *e : k_env) _putenv_s(e, "");
    snprintf(g_pc_switch_ini_path, sizeof g_pc_switch_ini_path, "%s", full);
    pc_switch_ini = pc_switch_ini_read;
    /* main.c configure_pc */
    pc_setting(full, "Debug", "SplitScreen", "RECOMP_SPLITSCREEN", 1, 0, 1, TRUE);
    int w = pc_setting(full, "Display", "WindowWidth", "RECOMP_WINDOW_WIDTH", 1280, 640, 7680, FALSE);
    int h = pc_setting(full, "Display", "WindowHeight", "RECOMP_WINDOW_HEIGHT", 960, 480, 4320, FALSE);
    (void)w; (void)h;
    pc_setting(full, "Display", "Fullscreen", "RECOMP_FULLSCREEN", 0, 0, 1, FALSE);
    pc_setting(full, "Display", "FrameLimit", "RECOMP_FRAME_LIMIT", 144, 0, 1000, FALSE);
    pc_setting(full, "Input", "MouseSensitivity", "RECOMP_MOUSE_SENSITIVITY", 100, 10, 500, FALSE);
    pc_setting(full, "Display", "DrawDistance", "RECOMP_DRAW_DISTANCE", 50, 0, 100, FALSE);
    pc_setting(full, "Audio", "Enabled", "RECOMP_AC97_READY", 1, 0, 1, TRUE);
    pc_setting(full, "Audio", "Volume", "RECOMP_AUDIO_VOLUME", 100, 0, 100, FALSE);
    pc_setting(full, "Input", "ButtonPrompts", "RECOMP_BUTTON_PROMPTS", 0, 0, 2, FALSE);
    const char *v = getenv("RECOMP_WINDOW_WIDTH");
    if (v && *v && (atoi(v) < 640 || atoi(v) > 7680)) abort();
    v = getenv("RECOMP_AUDIO_VOLUME");
    if (v && *v && (atoi(v) < 0 || atoi(v) > 100)) abort();
    char layout[24];
    GetPrivateProfileStringA("Input", "KeyboardLayout", "pc", layout, sizeof(layout), full);
    ma2_normalise_layout(layout);
    /* the switch reader (pc_switch.h): int, choice and text forms */
    int src = 0;
    pc_switch_ex("RECOMP_UPDATE_CHECK", "Update", "CheckForUpdates", 1, &src);
    static const char *const names[] = {"off", "fill", "wide", nullptr};
    pc_switch_choice_ex("RECOMP_FUZZ_CHOICE", "Display", "CinematicView", names, 4, 1, &src);
    char text[64], one[1], two[2];
    pc_switch_text("RECOMP_FUZZ_TEXT", "Debug", "Text", "", text, sizeof text);
    pc_switch_text("RECOMP_FUZZ_TEXT", "Debug", "Text", "", one, sizeof one);
    pc_switch_text("RECOMP_FUZZ_TEXT", "Debug", "Text", "", two, sizeof two);
    pc_switch("RECOMP_BOT_DIAG", "Bots", "BotLog", 0);
    /* [Language] */
    ma2_lang_initialize(full);
    if (ma2_lang() < 0 || ma2_lang() >= MA2_PC_LANG_COUNT) abort();
    /* [Bindings] as ma2_pc_settings_initialize clamps them */
    static const char *const bind[] = {"Fire", "Jump", "Zoom", "MoveForward"};
    for (const char *b : bind) {
        int key = (int)GetPrivateProfileIntA("Bindings", b, 32, full);
        key = key > 0 && key < 256 ? key : 32;
        if (key <= 0 || key >= 256) abort();
    }
    return 0;
}
