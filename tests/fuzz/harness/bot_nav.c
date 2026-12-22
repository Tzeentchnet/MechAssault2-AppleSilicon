/* Bot navigation files the game reads back (kit/source/game/src/bots/ma2_bot_nav.c): the text graph (a retail
 * Pathfinding\*_Mech.map, or %LOCALAPPDATA%\MechAssault2\BotNav\gen_*.map written by an earlier run) through
 * ma2_nav_load_text + nav_finalize and a nearest-node query, and the traversal cache file through
 * ma2_trav_cache_read. First input byte: 'C' = cache file (the rest of the input), anything else = text graph. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include "fuzz_common.h"
#include "ma2_bot_api.h"

#include "slice0.inc"

static int fuzz_one(const uint8_t *data, size_t size)
{
    if (size == 10 && !memcmp(data, "GEN:degree", 10)) {   /* one node linked to 200,000 others (too big to keep as a file) */
        size_t cap = 16u << 20, n = 0;
        char *t = (char *)malloc(cap);
        n += (size_t)sprintf(t + n, "[Nodes]\n=0 0 0 0 0 0\n");
        for (int i = 1; i <= 200000; i++) n += (size_t)sprintf(t + n, "=%d\n", i);
        for (int i = 1; i <= 200000; i++) n += (size_t)sprintf(t + n, "=%d 0 0 %d 0 %d\n", i, i % 1000, i / 1000);
        DWORD t0 = GetTickCount();
        Ma2Nav *nv = ma2_nav_load_text(t, n);
        if (!nv || GetTickCount() - t0 > 5000) { fprintf(stderr, "load %s in %lu ms\n", nv ? "took" : "failed", GetTickCount() - t0); abort(); }
        ma2_nav_free(nv); free(t);
        return 0;
    }
    if (size && data[0] == 'C') {
        const char *p = fuzz_temp_path(".navc");
        FILE *f = fopen(p, "wb");
        if (!f) return 0;
        fwrite(data + 1, 1, size - 1, f); fclose(f);
        wchar_t w[512]; MultiByteToWideChar(CP_ACP, 0, p, -1, w, 512);
        int st = 0;
        /* the key and size the game passes for a 64 x 32 m map: grid 33 x 17 */
        void *img = ma2_trav_cache_read(w, "k", 64.f, 32.f, &st);
        free(img);
        return 0;
    }
    char *text = (char *)malloc(size + 1);
    memcpy(text, data, size); text[size] = 0;
    Ma2Nav *nv = ma2_nav_load_text(text, size);
    free(text);
    if (!nv) return 0;
    if ((double)nv->hw * nv->hh > 4.0 * nv->n + 4096.0) { fprintf(stderr, "hash grid %d x %d for %d nodes\n", nv->hw, nv->hh, nv->n); abort(); }
    Ma2Vec3 q[4] = {{0, 0, 0}, {1e7f, 0, -1e7f}, {123.f, 5.f, 456.f}, {-50.f, 0, 50.f}};
    for (int i = 0; i < 4; i++) {
        int k = ma2_nav_nearest(nv, q[i]);
        if (k >= nv->n) abort();
    }
    ma2_nav_free(nv);
    return 0;
}
