/* Saves written whole (1.2.4): the recovery paths that read what an earlier run left on the disk.
 *   - pc_settings.ini: ma2_pc_ini_repair (pc_storage.c) at start, then a settings save (ma2_pc_ini_put), with any main file and
 *     any <ini>.ma2bak.
 *   - the title's profiles and GlobalSettings.dat: save_check_on_read (kernel_file.c), which puts <name>.ma2bak back over a
 *     damaged save before the title reads it, and xbox_file_shadow_sweep, which removes the *.ma2tmp left by a crash.
 *
 * Input: byte 0 picks the file (bits 0-1: pc_settings.ini, MASave.sav, MAScns.sav, GlobalSettings.dat), whether the main file
 * (bit 2) and the copy (bit 3) exist, leftover temporary files (bit 4) and a settings save after the repair (bit 5); then the
 * main file's bytes, a 0x01 byte, and the copy's bytes. Besides crashes it checks what the recovery promises: a whole file is
 * never touched, a damaged one is replaced by a whole copy or (pc_settings.ini only) removed, the copy is never changed, the
 * damaged ini is kept aside, and no temporary file is left behind. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz_common.h"
#include "pc_storage.h"
#include "platform/atomic_file.h"

static WCHAR g_save_root[MAX_PATH];
const WCHAR *xbox_save_root(void) { return g_save_root; }

#include "slice0.inc"
#include "slice1.inc"

static unsigned char *slurp(const WCHAR *path, size_t *size)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER n; DWORD got = 0; unsigned char *b;
    *size = 0;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &n) || n.QuadPart > (1 << 24)) abort();
    b = (unsigned char *)malloc((size_t)n.QuadPart + 1);
    if (!b || (n.QuadPart && (!ReadFile(h, b, (DWORD)n.QuadPart, &got, NULL) || got != (DWORD)n.QuadPart))) abort();
    CloseHandle(h);
    *size = (size_t)n.QuadPart;
    return b;
}
static void put(const WCHAR *path, const unsigned char *data, size_t size)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w = 0;
    if (h == INVALID_HANDLE_VALUE) abort();
    if (size && (!WriteFile(h, data, (DWORD)size, &w, NULL) || w != size)) abort();
    CloseHandle(h);
}
static int same(const unsigned char *a, size_t na, const unsigned char *b, size_t nb)
{
    if (!a || !b) return !a && !b;
    return na == nb && !memcmp(a, b, na);
}
#define FAIL(...) do { fprintf(stderr, "RECOVERY: " __VA_ARGS__); fputc('\n', stderr); abort(); } while (0)

static void clear_folder(const WCHAR *dir)
{
    WCHAR pat[MAX_PATH], p[MAX_PATH]; WIN32_FIND_DATAW fd; HANDLE h;
    _snwprintf_s(pat, MAX_PATH, _TRUNCATE, L"%s\\*", dir);
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { clear_folder(p); RemoveDirectoryW(p); }
        else { SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL); DeleteFileW(p); }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
/* 1 = a file whose name ends in `suffix` is somewhere under dir */
static int any_with_suffix(const WCHAR *dir, const WCHAR *suffix)
{
    WCHAR pat[MAX_PATH], p[MAX_PATH]; WIN32_FIND_DATAW fd; HANDLE h; int found = 0;
    size_t ns = wcslen(suffix);
    _snwprintf_s(pat, MAX_PATH, _TRUNCATE, L"%s\\*", dir);
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        size_t n = wcslen(fd.cFileName);
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) found |= any_with_suffix(p, suffix);
        else if (n >= ns && !_wcsicmp(fd.cFileName + n - ns, suffix)) found = 1;
    } while (!found && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

/* An independent reading of "a UTF-16 ini" (1.2.4): whole units, no NUL unit, a [ at the start of a line. A file that starts
 * with the UTF-16 BOM must meet it to count as whole (before, any FF FE file did, so a damaged one was kept). */
static int utf16_ini_ok(const unsigned char *s, size_t n)
{
    int section = 0;
    if (n % 2) return 0;
    for (size_t i = 0; i < n; i += 2) {
        unsigned c = s[i] | (unsigned)s[i + 1] << 8;
        if (!c) return 0;
        if (c == '[' && (i == 0 || (s[i - 2] == '\n' && !s[i - 1]))) section = 1;
    }
    return section;
}

static void check_ini(const WCHAR *dir, const unsigned char *m, size_t nm, int have_m, const unsigned char *b, size_t nb, int have_b,
                      int leftovers, int save_after)
{
    WCHAR path[MAX_PATH], bak[MAX_PATH], aside[MAX_PATH], tmp[MAX_PATH];
    char narrow[MAX_PATH * 2];
    size_t n0, n1, nbk, nas;
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\pc_settings.ini", dir);
    _snwprintf_s(bak, MAX_PATH, _TRUNCATE, L"%s.ma2bak", path);
    _snwprintf_s(aside, MAX_PATH, _TRUNCATE, L"%s.damaged", path);
    if (have_m) put(path, m, nm);
    if (have_b) put(bak, b, nb);
    if (leftovers) {   /* a crash during an earlier settings save leaves <ini>.<pid>.tmp */
        _snwprintf_s(tmp, MAX_PATH, _TRUNCATE, L"%s.%lu.tmp", path, GetCurrentProcessId()); put(tmp, b, nb);
        _snwprintf_s(tmp, MAX_PATH, _TRUNCATE, L"%s.4242.tmp", path); put(tmp, m, nm);
    }
    if (!WideCharToMultiByte(CP_ACP, 0, path, -1, narrow, sizeof narrow, NULL, NULL)) abort();
    int wm = ma2_pc_ini_whole(path), wb = ma2_pc_ini_whole(bak);
    if (have_m && nm >= 2 && m[0] == 0xFF && m[1] == 0xFE && wm == 1 && !utf16_ini_ok(m + 2, nm - 2))
        FAIL("a UTF-16 pc_settings.ini (BOM) that is not a whole ini was judged whole");
    unsigned char *before = slurp(path, &n0), *bk0 = slurp(bak, &nbk);
    ma2_pc_ini_repair(narrow);
    unsigned char *after = slurp(path, &n1), *bk1 = slurp(bak, &nbk), *as = slurp(aside, &nas);
    if (!same(bk0, nbk, bk1, nbk)) FAIL("the repair changed pc_settings.ini.ma2bak");
    if (wm != 0 && !same(before, n0, after, n1)) FAIL("a whole or absent pc_settings.ini was changed (whole=%d)", wm);
    if (wm == 0) {
        if (!same(before, n0, as, nas)) FAIL("the damaged pc_settings.ini was not kept aside as .damaged");
        if (wb == 1 && !same(after, n1, bk1, nbk)) FAIL("damaged pc_settings.ini with a whole copy: not restored from it");
        if (wb != 1 && after) FAIL("damaged pc_settings.ini without a whole copy: not removed");
    }
    if (after && ma2_pc_ini_whole(path) == 0) FAIL("pc_settings.ini is still damaged after the repair");
    if (save_after) {
        /* Whether the key reads back is Windows' own parsing (a malformed [section line swallows the next one); what the
         * recovery owns is that the file it just saved and mirrored never reads as damaged at the next start (it would be
         * deleted, with the copy, and every setting lost). */
        free(after); free(bk1);
        if (!ma2_pc_ini_put(narrow, "Render", "PresentPacing", "1")) FAIL("a settings save after the repair failed");
        after = slurp(path, &n1); bk1 = slurp(bak, &nbk);
        if (!same(after, n1, bk1, nbk)) FAIL("after a settings save the .ma2bak is not the saved file");
        if (ma2_pc_ini_whole(path) != 1) FAIL("a settings save wrote a file that reads as damaged");
    }
    free(before); free(after); free(bk0); free(bk1); free(as);
}

static void check_save(const WCHAR *dir, const WCHAR *name, const unsigned char *m, size_t nm, int have_m,
                       const unsigned char *b, size_t nb, int have_b, int leftovers)
{
    WCHAR path[MAX_PATH], bak[MAX_PATH], tmp[MAX_PATH], sub[MAX_PATH];
    size_t n0, n1, nbk0, nbk1;
    int kind = save_kind(name);
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, name);
    _snwprintf_s(bak, MAX_PATH, _TRUNCATE, L"%s%s", path, SAVE_BAK_SUFFIX);
    if (have_m) put(path, m, nm);
    if (have_b) put(bak, b, nb);
    int wm = save_file_whole(path, kind, NULL), wb = save_file_whole(bak, kind, NULL);
    unsigned char *before = slurp(path, &n0), *bk0 = slurp(bak, &nbk0);
    save_check_on_read(path);
    unsigned char *after = slurp(path, &n1), *bk1 = slurp(bak, &nbk1);
    if (!same(bk0, nbk0, bk1, nbk1)) FAIL("the check on read changed the .ma2bak");
    if (wm != 0 && !same(before, n0, after, n1)) FAIL("a whole or absent save was changed (whole=%d)", wm);
    if (wm == 0 && wb == 1 && !same(after, n1, bk1, nbk1)) FAIL("a damaged save with a whole copy was not restored");
    if (wm == 0 && wb != 1 && !same(before, n0, after, n1)) FAIL("a damaged save without a whole copy was changed");
    if (any_with_suffix(dir, SHADOW_SUFFIX)) FAIL("the check on read left a temporary file");
    if (leftovers) {   /* a crash during a save: shadows beside the save and one folder down; the next start removes them */
        _snwprintf_s(tmp, MAX_PATH, _TRUNCATE, L"%s.1234-1%s", path, SHADOW_SUFFIX); put(tmp, m, nm);
        _snwprintf_s(sub, MAX_PATH, _TRUNCATE, L"%s\\sub", dir); CreateDirectoryW(sub, NULL);
        _snwprintf_s(tmp, MAX_PATH, _TRUNCATE, L"%s\\x.sav.9-9%s", sub, SHADOW_SUFFIX); put(tmp, b, nb);
        _snwprintf_s(tmp, MAX_PATH, _TRUNCATE, L"%s\\x.sav", sub); put(tmp, b, nb);
        SetFileAttributesW(tmp, FILE_ATTRIBUTE_READONLY);
        xbox_file_shadow_sweep();
        if (any_with_suffix(dir, SHADOW_SUFFIX)) FAIL("the sweep left a *.ma2tmp");
        if (GetFileAttributesW(tmp) == INVALID_FILE_ATTRIBUTES) FAIL("the sweep removed a save");
        unsigned char *a2 = slurp(path, &n0), *b2 = slurp(bak, &nbk0);
        if (!same(after, n1, a2, n0) || !same(bk1, nbk1, b2, nbk0)) FAIL("the sweep changed a save or its copy");
        free(a2); free(b2);
        SetFileAttributesW(tmp, FILE_ATTRIBUTE_NORMAL);
    }
    free(before); free(after); free(bk0); free(bk1);
}

static int fuzz_one(const uint8_t *data, size_t size)
{
    static const WCHAR *const names[] = {L"pc_settings.ini", L"MASave.sav", L"MAScns.sav", L"GlobalSettings.dat"};
    WCHAR dir[MAX_PATH];
    if (!g_save_root[0]) {
        MultiByteToWideChar(CP_ACP, 0, fuzz_temp_path("_saves"), -1, g_save_root, MAX_PATH);
        CreateDirectoryW(g_save_root, NULL);
    }
    if (!size) return 0;
    unsigned flags = data[0];
    const unsigned char *m = data + 1, *b;
    const unsigned char *sep = (const unsigned char *)memchr(m, 1, size - 1);
    size_t nm = sep ? (size_t)(sep - m) : size - 1, nb;
    b = sep ? sep + 1 : m + nm; nb = sep ? size - 1 - nm - 1 : 0;
    /* the saves sit in <root>\UserData\<title>\<profile> as on the PC (the sweep looks under UserData and TitleData) */
    _snwprintf_s(dir, MAX_PATH, _TRUNCATE, L"%s\\UserData", g_save_root); CreateDirectoryW(dir, NULL);
    _snwprintf_s(dir, MAX_PATH, _TRUNCATE, L"%s\\UserData\\4d530064", g_save_root); CreateDirectoryW(dir, NULL);
    clear_folder(dir);
    if ((flags & 3) == 0) check_ini(dir, m, nm, flags & 4, b, nb, flags & 8, flags & 16, flags & 32);
    else check_save(dir, names[flags & 3], m, nm, flags & 4, b, nb, flags & 8, flags & 16);
    return 0;
}
