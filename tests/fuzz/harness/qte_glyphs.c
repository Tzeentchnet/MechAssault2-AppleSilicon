/* pc_assets\qte-glyphs.txt, the installer's list of key and mouse sprites (kit/source/game/src/pc_gui_bridge.c
 * qte_glyph_known). */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <stdio.h>
#include <string.h>
#include "fuzz_common.h"

#include "slice0.inc"

static int fuzz_one(const uint8_t *data, size_t size)
{
    static int ready;
    if (!ready) {
        const char *dir = fuzz_temp_path("_qte");
        CreateDirectoryA(dir, NULL); _chdir(dir); CreateDirectoryA("pc_assets", NULL); ready = 1;
    }
    FILE *f = fopen("pc_assets/qte-glyphs.txt", "wb");
    if (!f) return 0;
    fwrite(data, 1, size, f); fclose(f);
    qte_glyphs_loaded = 0; qte_glyph_count = 0;
    qte_glyph_known('K', "Esc");
    qte_glyph_known('M', "WU");
    return 0;
}
