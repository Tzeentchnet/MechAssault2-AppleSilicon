/* The PC layer's readers of the disc's text.mgf: pc_prompts_lang.cpp read_text_tables + Lang::learn (the prompt words
 * of the other five languages) and pc_lang.cpp load_game_text (Persistent.mgText and the row font's advances). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "pc_lang.h"
#include "pc_prompts_lang.h"
#include "fuzz_common.h"

static char g_path[512];
static BOOL xbox_translate_path(const char *xbox_path, WCHAR *host, DWORD size)
{
    (void)xbox_path;
    return MultiByteToWideChar(CP_ACP, 0, g_path, -1, host, (int)size) > 0;
}

#include "slice0.inc"

static int fuzz_one(const uint8_t *data, size_t size)
{
    std::vector<uint8_t> d(data, data + size);
    static const char *langs[] = {"english", "french", "german", "italian", "japanese", "spanish"};
    ma2prompt::Table english, local;
    const int lang = (int)(size % 6);
    if (ma2prompt::read_text_tables(d, "english", english) && ma2prompt::read_text_tables(d, langs[lang], local)) {
        ma2prompt::Lang l;
        l.learn(local, english, lang == 4);
        if (l.learnt()) (void)l.summary();
    }
    if (!g_path[0]) snprintf(g_path, sizeof g_path, "%s", fuzz_temp_path("_text.mgf"));
    FILE *f = fopen(g_path, "wb");
    if (!f) return 0;
    fwrite(data, 1, size, f); fclose(f);
    running = lang;
    game_words.clear(); font_advance.clear();
    load_game_text();
    return 0;
}
