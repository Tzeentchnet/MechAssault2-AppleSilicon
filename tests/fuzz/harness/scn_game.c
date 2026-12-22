/* The game's .ma2map reader (kit/source/game/src/scenario/ma2_scenario.c): archive (plain or block-compressed MGF
 * with its inflate), scenario.ini, the world id remap, and the archive the index build writes back from the
 * scenario's own files (read again here, as the engine would mount it). */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>
#include <time.h>
#include "fuzz_common.h"

static const uint8_t *g_in; static size_t g_inlen;
static uint8_t *g_written; static size_t g_written_n;

static void xbox_log_redact(char *text, size_t size) { (void)text; (void)size; }
/* the file reads of the shipped code, served from the fuzz input */
static uint8_t *read_file_w(const wchar_t *path, uint32_t *size)
{
    (void)path;
    if (!g_inlen || g_inlen >= (512u << 20)) return NULL;
    uint8_t *d = (uint8_t *)malloc(g_inlen + 1);
    memcpy(d, g_in, g_inlen); d[g_inlen] = 0; *size = (uint32_t)g_inlen;
    return d;
}
static int write_file_w(const wchar_t *path, const void *data, size_t size)
{
    (void)path;
    free(g_written); g_written = (uint8_t *)malloc(size ? size : 1); memcpy(g_written, data, size); g_written_n = size;
    return 1;
}
static FILETIME file_time(const wchar_t *path) { FILETIME t = {0, 0}; (void)path; return t; }
static void skipped(const wchar_t *path, const wchar_t *why) { (void)path; (void)why; }

#include "slice0.inc"

/* Regression inputs too big to keep as files are made here: "GEN:writer" (one folder with more files than the old
 * fixed child list held) and "GEN:strings" (every [Strings] n and thousands of text properties naming none). */
static uint8_t g_zero[4];
static int generated(const uint8_t *data, size_t size)
{
    if (size == 10 && !memcmp(data, "GEN:writer", 10)) {
        Writer w = {0};
        static char names[5000][32];
        for (int i = 0; i < 5000; i++) { snprintf(names[i], 32, "Terrain/f%05d.tif", i); w_add(&w, names[i], g_zero, 4); }
        w_add(&w, "scenario.ini", g_zero, 4);
        if (!w_write(&w, L"x")) abort();
        Mgf back; uint8_t *copy = (uint8_t *)malloc(g_written_n);
        memcpy(copy, g_written, g_written_n);
        if (!mgf_load(&back, copy, (uint32_t)g_written_n) || back.n != 5001) { fprintf(stderr, "writer lost files\n"); abort(); }
        for (int i = 0; i < 5000; i++) if (!mgf_find(&back, names[i])) { fprintf(stderr, "writer lost %s\n", names[i]); abort(); }
        mgf_free(&back); free(w.e);
        return 1;
    }
    if (size == 11 && !memcmp(data, "GEN:strings", 11)) {
        Buf ini = {0}, world = {0};
        buf_str(&ini, "[Scenario]\nFormatVersion = 1\nId = 0A0B0C0D\nName = n\nBase = boggeddown.mgf\n[Strings]\n");
        char line[32];
        for (int n = 1; n <= 65535; n++) { snprintf(line, sizeof line, "%d=t\n", n == 77 ? 1 : n); buf_str(&ini, line); }
        buf_u32(&world, 0xFF002F00u); for (int i = 0; i < 4; i++) buf_u32(&world, 0);
        for (int o = 0; o < 3000; o++) {
            buf_u32(&world, 0xFF012F01u); buf_u32(&world, 100); buf_u32(&world, 0x1234);
            for (int p = 0; p < 100; p++) { buf_u32(&world, 0xFF022F02u); buf_u32(&world, 3); buf_u32(&world, p); buf_u32(&world, 4); buf_u32(&world, SCN_TEXT_LOCAL + 77); }
        }
        Writer w = {0};
        w_add(&w, "scenario.ini", ini.p, (uint32_t)ini.n); w_add(&w, "world.wdf", world.p, (uint32_t)world.n);
        if (!w_write(&w, L"x")) abort();
        free(w.e); free(ini.p); free(world.p);
        uint8_t *arc = g_written; size_t n = g_written_n; g_written = NULL; g_written_n = 0;
        g_in = arc; g_inlen = n;
        Scn *s = load_scenario(L"gen.ma2map");
        if (!s || s->nstrings != 65535) { fprintf(stderr, "generated scenario did not load\n"); abort(); }
        DWORD t0 = GetTickCount();
        if (remap_world(s, s->world, s->world_size) != 1) abort();
        if (GetTickCount() - t0 > 5000) { fprintf(stderr, "remap_world took %lu ms\n", GetTickCount() - t0); abort(); }
        for (int i = 0; i < s->nstrings; i++) free(s->strings[i].text);
        free(s->strings); free(s->world); mgf_free(&s->mgf); free(s); free(arc);
        return 1;
    }
    return 0;
}

static int fuzz_one(const uint8_t *data, size_t size)
{
    if (generated(data, size)) return 0;
    g_in = data; g_inlen = size;
    Scn *s = load_scenario(L"fuzz.ma2map");
    if (!s) return 0;
    /* what a loaded scenario may never hold: an Id that is not 8 hex digits, an archive name that is a path */
    if (strspn(s->id, "0123456789ABCDEF") != 8 || strpbrk(s->base, "/\\:") || strstr(s->base, "..")) {
        fprintf(stderr, "loaded a bad Id or Base: '%s' '%s'\n", s->id, s->base); abort();
    }
    for (int i = 0; i < s->nassets; i++)
        if (strpbrk(s->assets[i].archive, "/\\:") || strstr(s->assets[i].archive, "..")) { fprintf(stderr, "asset archive is a path\n"); abort(); }
    s->slot = 7; s->text_base = 0x100;
    remap_world(s, s->world, s->world_size);
    /* build_index: the scenario's own files go into the index archive at their own paths */
    Writer w = {0};
    for (int f = 0; f < s->mgf.n; f++) {
        const MgfEntry *e = &s->mgf.e[f];
        if (!_stricmp(e->path, "scenario.ini") || !_stricmp(e->path, "world.wdf") || istarts(e->path, "editor/") ||
            istarts(e->path, "audio/")) continue;
        w_add(&w, e->path, s->mgf.raw + e->offset, e->size);
    }
    w_add(&w, "Multiplay/x.wdf", s->world, s->world_size);
    if (w.n && w_write(&w, L"index.mgf")) {
        /* what was written must read back with every file in place */
        Mgf back;
        uint8_t *copy = (uint8_t *)malloc(g_written_n + 1);
        memcpy(copy, g_written, g_written_n); copy[g_written_n] = 0;
        if (!mgf_load(&back, copy, (uint32_t)g_written_n)) { fprintf(stderr, "written index does not load\n"); abort(); }
        for (int i = 0; i < w.n; i++) {
            /* a path with an empty segment ("a//b", "a/", "") names no file and is dropped; so is one too deep to name */
            const char *p = w.e[i].path; int depth = 1, empty = !*p || p[strlen(p) - 1] == '/';
            for (const char *c = p; *c; c++) if (*c == '/') { depth++; if (c[1] == '/') empty = 1; }
            if (empty || depth > 30 || strlen(p) > 180) continue;
            const MgfEntry *e = mgf_find(&back, w.e[i].path);
            if (!e || e->size != w.e[i].size || (e->size && memcmp(back.raw + e->offset, w.e[i].data, e->size))) {
                fprintf(stderr, "written index lost %s\n", w.e[i].path); abort();
            }
        }
        mgf_free(&back);
    }
    free(w.e);
    for (int i = 0; i < s->nstrings; i++) free(s->strings[i].text);
    free(s->strings); free(s->assets); free(s->world);
    mgf_free(&s->mgf);
    free(s);
    return 0;
}
