/* 1.2.2: the game's language and the PC-added in-game text in six languages.
 *
 * The language is [Language] Language= in pc_settings.ini (English, French, German, Italian, Japanese,
 * Spanish; English when missing or unknown), or RECOMP_LANGUAGE for a test run. It is handed to the
 * kernel's XC_LANGUAGE before the game starts, which is where the game itself reads it (XGetLanguage,
 * sub_002B91D3), so the game's own menus, subtitles, fonts, voices and cutscenes follow it. The game
 * picks those up as it loads them, so a change made in the menu applies after a restart.
 *
 * Our own text (settings pages, Messages, the report page, key names) lives in lang/pc_strings.json,
 * one row per string with all six languages; gen_pc_strings.py turns it into lang/pc_strings.h/.inc.
 * Rows that name a game text id use the game's own words for the running language, read from the
 * disc's text.mgf (Persistent.mgText), so our rows match the game's menus. Other lanes add rows there.
 */
#pragma once
#include <stdint.h>
#include <wchar.h>
#include "lang/pc_strings.h"
#ifdef __cplusplus
extern "C" {
#endif
/* enum Ma2Language order (bots/ma2_bot_api.h): 0 English, 1 French, 2 German, 3 Italian, 4 Japanese, 5 Spanish */
enum { MA2_PC_LANG_EN = 0, MA2_PC_LANG_FR, MA2_PC_LANG_DE, MA2_PC_LANG_IT, MA2_PC_LANG_JA, MA2_PC_LANG_ES, MA2_PC_LANG_COUNT };

void ma2_lang_initialize(const char *ini);    /* before the game starts: reads the setting, sets XC_LANGUAGE */
int  ma2_lang(void);                          /* the running language (fixed for the session) */
int  ma2_lang_chosen(void);                   /* the saved choice (the menu row); applies at the next start */
void ma2_lang_choose(int lang);               /* saves the choice to pc_settings.ini */
const char *ma2_lang_ini_name(int lang);      /* "English", "French", ... (the ini value) */

const wchar_t *ma2_text(enum Ma2PcText id);   /* our text in the running language (the game's words where it has them) */
const char *ma2_text8(enum Ma2PcText id);     /* the same as UTF-8, for the overlay (ImGui) */
const wchar_t *ma2_text_in(enum Ma2PcText id, int lang); /* one language's column (no game text), e.g. to recognise stored text */
const wchar_t *ma2_game_text(uint32_t id);    /* the disc's own text for this id in the running language, or NULL */
/* A key or mouse button's name for the settings pages and prompts: in English exactly as 1.2.1 (mouse
 * buttons, Enter and Esc by name, other keys from Windows for the keyboard layout); in the other
 * languages Space, Shift, the arrows and the other named keys come from the table too. */
void ma2_key_display_name(int vk, wchar_t *out, size_t size);
/* The text's width in the running language's row font (ArialUnicodeMSBold14 from the player's text.mgf), in
 * font pixels = 640x480 units on the settings pages; -1 when a glyph or the font is missing. */
int ma2_game_font_width(const wchar_t *text);
#ifdef __cplusplus
}
#endif
