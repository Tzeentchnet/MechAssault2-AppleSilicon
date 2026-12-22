/* 1.2.2 unit test: the text prompts in kit/source/game/src/pc_prompts.cpp under each Button prompts style.
 *
 * Builds pc_prompts.cpp (or, with /DPROMPTS_SOURCE=<file>, another copy of it, such as the 1.2.1 one) against stubs
 * of the game: a small guest memory, fixed key bindings, a chosen input context and prompt style. It prints one line
 * per (style, context, text) and checks the PlayStation names. tests/installer/test_pad_122.py builds it twice
 * (this tree and 1.2.1) and checks that the keyboard and Xbox lines are the same in both (no-regression).
 *
 * Build from the repo root (1.2.2 adds the language files; a 1.2.1 copy via PROMPTS_SOURCE builds without them):
 *   cl /nologo /EHsc /W3 /utf-8 /I kit\source\game\src /I kit\source\runtime\src tests\game\prompts_style_test.cpp
 *      kit\source\game\src\pc_lang.cpp kit\source\game\src\pc_prompts_lang.cpp user32.lib */
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cwchar>
#include <string>

extern "C" {
ptrdiff_t g_xbox_mem_offset;
static unsigned char guest_memory[1 << 20];          /* guest 0x100000..0x200000 */
static uint32_t heap_next = 0x180000;
uint32_t xbox_HeapAlloc(uint32_t bytes, uint32_t align)
{
    heap_next = (heap_next + align - 1) & ~(align - 1);
    uint32_t a = heap_next;
    heap_next += bytes;
    return heap_next < 0x200000 ? a : 0;
}
}
#include "platform/pc_frontend.h"
static int test_style, test_context = PC_INPUT_GAMEPLAY;
static unsigned test_revision = 1;
extern "C" {
static int test_bound_action = -1, test_bound_key;
int pc_binding_get(enum PcBinding action, int fallback) { return (int)action == test_bound_action ? test_bound_key : fallback; }
enum PcInputContext pc_input_context(void) { return (enum PcInputContext)test_context; }
unsigned pc_input_revision(void) { return test_revision; }
enum PcInputDevice pc_input_device(void) { return test_style ? PC_INPUT_GAMEPAD : PC_INPUT_KEYBOARD_MOUSE; }
int pc_prompt_style(int player) { (void)player; return test_style; }
uint32_t ma2_bots_localized(uint32_t id, uint32_t original) { (void)id; return original; }
uint32_t ma2_scn_text(uint32_t id, uint32_t original) { (void)id; return original; }
int ma2_scn_editor_test_level(void) { return 0; }
uint32_t ma2_pc_page_text(uint32_t id) { (void)id; return 0; }
#ifndef PROMPTS_SOURCE
/* pc_lang.cpp's ties to the game: no disc here (no text.mgf: the game's own words, no learnt prompts). */
void xbox_set_language(unsigned long language) { (void)language; }
BOOL xbox_translate_path(const char *xbox_path, WCHAR *host_path_buf, DWORD buf_size) { (void)xbox_path; (void)host_path_buf; (void)buf_size; return FALSE; }
int ma2_pc_ini_put(const char *ini, const char *section, const char *key, const char *value) { (void)ini; (void)section; (void)key; (void)value; return 1; }
#endif
}
#ifdef PROMPTS_SOURCE
/* The 1.2.1 copy still has the old QTE caption, whose declaration left pc_settings.h in 1.2.2 (11b125f). */
extern "C" {
typedef struct Ma2QteCaption {
    uint32_t label,alternative,legend,revision;
    uint16_t advance,legend_advance;
} Ma2QteCaption;
int ma2_pc_qte_caption(unsigned mask,Ma2QteCaption *out);
}
#define STR2(x) #x
#define STR(x) STR2(x)
#include STR(PROMPTS_SOURCE)
#else
#include "pc_prompts.cpp"
#endif

static int checks, failures;
static std::wstring guest_string(uint32_t a) { return std::wstring((const wchar_t *)(g_xbox_mem_offset + a)); }
static std::wstring prompt(const wchar_t *text)
{
    static uint32_t at = 0x100000;
    size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
    uint32_t a = at;
    at += (uint32_t)((bytes + 15) & ~15u);
    memcpy(guest_memory + (a - 0x100000), text, bytes);
    return guest_string(ma2_pc_prompt_text(a));
}
/* The game moves the input revision when the device changes (pc_input_note_gamepad / the window's keys). */
static void set_mode(int style, int context)
{
    if (style != test_style || context != test_context) test_revision++;
    test_style = style; test_context = context;
}
static void expect(const wchar_t *text, int style, int context, const wchar_t *want)
{
    set_mode(style, context);
    std::wstring got = prompt(text);
    checks++;
    if (got != want) { failures++; wprintf(L"FAIL style %d context %d: \"%ls\" -> \"%ls\", want \"%ls\"\n", style, context, text, got.c_str(), want); }
}

int main()
{
    g_xbox_mem_offset = (ptrdiff_t)guest_memory - 0x100000;
    static const wchar_t *corpus[] = {
        L"Press A to continue", L"Press A to update or B to cancel", L"Pull the Right trigger to fire",
        L"Pull the Left trigger to switch weapons", L"Press the White button to use the special weapon",
        L"Press the Black button", L"Press START to pause", L"Press the START button to review the current objective",
        L"Press the Y button to exit your vehicle", L"Press X to repair", L"Hold the A button to use your jump jets",
        L"Press B to go back", L"Press a key", L"Use the D-pad to choose", L"Move the Left thumbstick up to walk",
        L"Click the Right thumbstick to zoom", L"Press START on the new player's controller.", L"No buttons here." };
    /* Every line, for the 1.2.1 comparison (keyboard and Xbox must not change). */
    for (int style = 0; style < 3; style++)
        for (int context = 0; context < 2; context++)
            for (const wchar_t *t : corpus) {
                set_mode(style, context);
                wprintf(L"LINE %d %d %ls => %ls\n", style, context, t, prompt(t).c_str());
            }
    for (int style = 0; style < 3; style++) {
        set_mode(style, test_context);
        wprintf(L"LINE %d id94 => %ls\n", style, guest_string(ma2_pc_localized(94, 0)).c_str());
        for (uint32_t n = 0; n < 6; n++) wprintf(L"LINE %d key%u => %ls\n", style, n, guest_string(ma2_pc_localized(0x70010000u + n, 0)).c_str());
    }
#ifndef PROMPTS_SOURCE
    /* PlayStation names (style 2), in play and in the menus. */
    for (int c = 0; c < 2; c++) {
        expect(L"Press A to continue", 2, c, L"Press Cross to continue");
        expect(L"Press A to update or B to cancel", 2, c, L"Press Cross to update or Circle to cancel");
        expect(L"Pull the Right trigger to fire", 2, c, L"Pull R2 to fire");
        expect(L"Pull the Left trigger to switch weapons", 2, c, L"Pull L2 to switch weapons");
        expect(L"Press the White button to use the special weapon", 2, c, L"Press R1 to use the special weapon");
        expect(L"Press the Black button", 2, c, L"Press L1");
        expect(L"Press START to pause", 2, c, L"Press Options to pause");
        expect(L"Press the Y button to exit your vehicle", 2, c, L"Press Triangle to exit your vehicle");
        expect(L"Press X to repair", 2, c, L"Press Square to repair");
        expect(L"Hold the A button to use your jump jets", 2, c, L"Hold Cross to use your jump jets");
        expect(L"Press B to go back", 2, c, L"Press Circle to go back");
        expect(L"Press a key", 2, c, L"Press a key");
        expect(L"Press START on the new player's controller.", 2, c, L"Press START on the new player's controller.");
    }
    /* Xbox names stay. */
    expect(L"Press A to continue", 1, 1, L"Press A to continue");
    expect(L"Pull the Right trigger to fire", 1, 0, L"Pull RT to fire");
    expect(L"Press START to pause", 1, 0, L"Press Menu to pause");
    /* The style is part of the cache: the same text changes with the pad. */
    expect(L"Press X to repair", 1, 0, L"Press X to repair");
    expect(L"Press X to repair", 2, 0, L"Press Square to repair");
    set_mode(2, test_context);
    checks++; if (guest_string(ma2_pc_localized(94, 0)) != L"Press Options to start") { failures++; wprintf(L"FAIL id 94\n"); }
    static const wchar_t *keys[] = { L"Cross", L"Circle", L"Square", L"Triangle", L"R1", L"L1" };
    for (uint32_t n = 0; n < 6; n++) {
        checks++;
        if (guest_string(ma2_pc_localized(0x70010000u + n, 0)) != keys[n]) { failures++; wprintf(L"FAIL footer key %u\n", n); }
    }
#ifdef PC_VK_WHEEL_UP
    /* The QTE lane's wheel bindings have names. */
    test_bound_action = PC_A;
    test_bound_key = PC_VK_WHEEL_UP; checks++; if (key_name(PC_A) != L"Wheel up") { failures++; wprintf(L"FAIL wheel up\n"); }
    test_bound_key = PC_VK_WHEEL_DOWN; checks++; if (key_name(PC_A) != L"Wheel down") { failures++; wprintf(L"FAIL wheel down\n"); }
    test_bound_action = -1;
#endif
    /* 1.2.2 languages: the PlayStation names, the title line and the wheel names follow the game language
     * (German here; the learnt prompt rewrite needs the disc's text.mgf and is tested in prompts_lang_test). */
    _putenv("RECOMP_LANGUAGE=German");
    ma2_lang_initialize(nullptr);
    set_mode(2, test_context);
    checks++; if (guest_string(ma2_pc_localized(94, 0)) != L"Options dr\u00fccken zum Starten") { failures++; wprintf(L"FAIL de id 94\n"); }
    static const wchar_t *keys_de[] = { L"Kreuz", L"Kreis", L"Quadrat", L"Dreieck", L"R1", L"L1" };
    for (uint32_t n = 0; n < 6; n++) {
        checks++;
        if (guest_string(ma2_pc_localized(0x70010000u + n, 0)) != keys_de[n]) { failures++; wprintf(L"FAIL de footer key %u\n", n); }
    }
    set_mode(1, test_context);
    checks++; if (guest_string(ma2_pc_localized(94, 0)) != L"Men\u00fc dr\u00fccken zum Starten") { failures++; wprintf(L"FAIL de id 94 pad\n"); }
    test_bound_action = PC_A;
    test_bound_key = PC_VK_WHEEL_UP; checks++; if (key_name(PC_A) != L"Mausrad hoch") { failures++; wprintf(L"FAIL de wheel up\n"); }
    test_bound_key = PC_VK_WHEEL_DOWN; checks++; if (key_name(PC_A) != L"Mausrad runter") { failures++; wprintf(L"FAIL de wheel down\n"); }
    test_bound_action = -1;
    wprintf(L"prompts_style_test: %d checks, %d failed\n", checks, failures);
#endif
    return failures ? 1 : 0;
}
