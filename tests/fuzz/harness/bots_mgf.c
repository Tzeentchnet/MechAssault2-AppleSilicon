/* The bots' own archive reader (kit/source/game/src/bots/ma2_bots_core.c): a level archive from game_files (plain or
 * block-compressed MGF) opened to find its Pathfinding\*_Mech.map graph, plus a few reads across the archive. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz_common.h"

#include "slice0.inc"

static int fuzz_one(const uint8_t *data, size_t size)
{
    const char *p = fuzz_temp_path(".mgf");
    FILE *f = fopen(p, "wb");
    if (!f) return 0;
    fwrite(data, 1, size, f); fclose(f);
    Mgf m;
    if (!mgf_open(&m, p)) return 0;
    uint32_t len = 0;
    char *text = mgf_find_file(&m, "pathfinding", "_mech.map", &len);
    if (text && strlen(text) > len) abort();
    free(text);
    uint8_t buf[256];
    uint32_t at[4] = {0, 64, m.size / 2, m.size > 256 ? m.size - 256 : 0};
    for (int i = 0; i < 4; i++) mgf_read(&m, at[i], m.size - at[i] < 256 ? m.size - at[i] : 256, buf);
    mgf_close(&m);
    return 0;
}
