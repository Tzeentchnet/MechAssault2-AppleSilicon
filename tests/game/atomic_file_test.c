/* Host files written whole (task/atomic-writes): platform/atomic_file.h and the pc_settings.ini transaction in
 * game/src/pc_storage.c (ma2_pc_ini_begin / put / end, ma2_pc_ini_whole, ma2_pc_ini_repair).
 *
 *   A  atomic_file_write: new file, replace, and a failed write / flush / rename (ATOMIC_FILE_FAULT) keeps the old file and
 *      leaves no temporary file.
 *   B  the ini transaction: one batch is one replace, the bytes are what WritePrivateProfileString writes in place, the
 *      last good copy (.ma2bak) follows, a key that cannot be written (disk full, injected) keeps the whole old file.
 *   C  crash during a settings save: a child process saves 300 keys in a loop and is killed at a random moment; the file
 *      must read whole and every key must come from the same save. The same with the old in-place writes shows the damage.
 *   D  read after damage: a zero-filled or empty pc_settings.ini is restored from .ma2bak, or removed and recreated from the
 *      packaged defaults; a whole or absent file is left alone (also through ma2_pc_settings_path).
 *   E  the generated bot graph (BotNav gen_*.map, bots/ma2_bot_nav.c ma2_nav_save_text): written whole through a temp,
 *      the old file stays when the folder refuses the write, and the closing [Quadrants] the cache loader requires is last.
 *
 * pc_storage.c is included so the faults can be injected. Runs in a scratch folder under %TEMP%.
 * build: tests/game/run_tests.py (or cl /O1 /W3 /I kit\source\game\src /I kit\source\runtime\src tests\game\atomic_file_test.c
 *        user32.lib shell32.lib ole32.lib) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fault;                              /* atomic_file.h stage to fail: 1 write, 2 flush, 3 rename */
static int g_ini_write_fail_at = -1;             /* WritePrivateProfileStringA call number that fails (disk full) */
static int g_ini_writes;
static int g_fault2;                             /* a second stage to fail at the same time */
static int g_read_fail;                          /* n: the next n reads of ma2_pc_ini_whole fail (ERROR_LOCK_VIOLATION) */
#define ATOMIC_FILE_FAULT(stage) (g_fault == (stage) || g_fault2 == (stage))
static BOOL test_ini_read(HANDLE f, void *buffer, DWORD size, DWORD *got)
{
    if (g_read_fail > 0) { g_read_fail--; SetLastError(ERROR_LOCK_VIOLATION); return FALSE; }
    return ReadFile(f, buffer, size, got, NULL);
}
#define PC_INI_READ(f, buffer, size, got) test_ini_read((f), (buffer), (size), (got))
static BOOL test_WritePrivateProfileStringA(LPCSTR section, LPCSTR key, LPCSTR value, LPCSTR file)
{
    if (g_ini_writes++ == g_ini_write_fail_at) { SetLastError(ERROR_DISK_FULL); return FALSE; }
    return WritePrivateProfileStringA(section, key, value, file);
}
#define WritePrivateProfileStringA test_WritePrivateProfileStringA
#include "pc_storage.c"
#undef WritePrivateProfileStringA
#include "bots/ma2_bot_api.h"

const char *xbox_log_path(const char *path, char *out, size_t size) { (void)out; (void)size; return path; }
const char *xbox_log_pathw(const wchar_t *path, char *out, size_t size) { (void)path; snprintf(out, size, "(path)"); return out; }
void xbox_log_redact(char *text, size_t size) { (void)text; (void)size; }
void xbox_path_init(const char *a, const char *b) { (void)a; (void)b; }
/* bots/ma2_bot_nav.c's ties to the game (frame-hitch notes, cache diagnostics) */
int nv2a_hitch_enabled(void) { return 0; }
void nv2a_hitch_note(const char *what, double ms) { (void)what; (void)ms; }
void navcache_cell_probe(float x, float z) { (void)x; (void)z; }

static unsigned checks, failures;
static void check(int ok, const char *name) { checks++; if (!ok) { failures++; printf("FAIL %s\n", name); } }

static char dir[MAX_PATH];
static wchar_t wdir[MAX_PATH];

static long file_bytes(const char *path, char *out, long cap)
{
    FILE *f = fopen(path, "rb"); long n;
    if (!f) return -1;
    n = (long)fread(out, 1, cap, f); fclose(f);
    return n;
}
static int same_file(const char *a, const char *b)
{
    static char x[1 << 16], y[1 << 16];
    long n = file_bytes(a, x, sizeof x), m = file_bytes(b, y, sizeof y);
    return n >= 0 && n == m && !memcmp(x, y, n);
}
static void put_text(const char *path, const char *text, long size)
{
    FILE *f = fopen(path, "wb"); fwrite(text, 1, size, f); fclose(f);
}
/* Temporary files left in the scratch folder (<name>.<pid>.tmp). */
static int temps_left(void)
{
    WIN32_FIND_DATAA e; char pattern[MAX_PATH]; int n = 0; HANDLE h;
    snprintf(pattern, sizeof pattern, "%s\\*.tmp", dir);
    h = FindFirstFileA(pattern, &e);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do n++; while (FindNextFileA(h, &e));
    FindClose(h);
    return n;
}

/* ---------------- A ---------------- */
static void part_a(void)
{
    wchar_t path[MAX_PATH]; char narrow[MAX_PATH], text[64];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\a.bin", wdir);
    snprintf(narrow, sizeof narrow, "%s\\a.bin", dir);
    check(atomic_file_write(path, "first", 5) && file_bytes(narrow, text, sizeof text) == 5 && !memcmp(text, "first", 5),
          "A new file written");
    check(atomic_file_write(path, "second!", 7) && file_bytes(narrow, text, sizeof text) == 7 && !memcmp(text, "second!", 7),
          "A file replaced");
    /* write or flush failing, or the rename and the in-place fallback both refused: failure, old file intact */
    for (int k = 0; k < 3; k++) {
        char name[96];
        int stage = k == 2 ? 3 : k + 1;
        g_fault = stage; g_fault2 = k == 2 ? 5 : 0;
        SetLastError(0);
        int ok = atomic_file_write(path, "third-version", 13);
        DWORD error = GetLastError();
        snprintf(name, sizeof name, "A fault %d%s: write reports failure with an error", stage, g_fault2 ? "+5" : "");
        check(!ok && error != 0, name);
        snprintf(name, sizeof name, "A fault %d%s: the old file is intact", stage, g_fault2 ? "+5" : "");
        check(file_bytes(narrow, text, sizeof text) == 7 && !memcmp(text, "second!", 7), name);
        snprintf(name, sizeof name, "A fault %d%s: no temporary file left", stage, g_fault2 ? "+5" : "");
        check(temps_left() == 0, name);
    }
    g_fault = g_fault2 = 0;
    /* release review S1: the rename refused on every try (a program holds the file without delete sharing): written in
     * place, as before atomic writes, instead of not at all */
    g_fault = 3;
    check(atomic_file_write(path, "in-place!", 9) && file_bytes(narrow, text, sizeof text) == 9 && !memcmp(text, "in-place!", 9),
          "A S1 rename refused: written in place");
    check(temps_left() == 0, "A S1 rename refused: no temporary file left");
    g_fault = 0;
    {   /* release review S1: atomic_file_commit cannot reopen the temporary file to flush it: put in place unflushed */
        wchar_t temp[MAX_PATH + 32];
        atomic_file_temp_name(path, temp, MAX_PATH + 32);
        {   FILE *t = _wfopen(temp, L"wb"); fwrite("reopen!", 1, 7, t); fclose(t); }
        g_fault = 4;
        check(atomic_file_commit(temp, path) && file_bytes(narrow, text, sizeof text) == 7 && !memcmp(text, "reopen!", 7),
              "A S1 no reopen: replaced without the flush, not dropped");
        g_fault = 0;
        check(temps_left() == 0, "A S1 no reopen: no temporary file left");
        /* a real holder: another handle on the temporary file with read sharing only (no write, no delete) */
        {   FILE *t = _wfopen(temp, L"wb"); fwrite("holder!", 1, 7, t); fclose(t); }
        {
            HANDLE holder = CreateFileW(temp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            int ok = atomic_file_commit(temp, path);
            CloseHandle(holder);
            DeleteFileW(temp);
            check(ok && file_bytes(narrow, text, sizeof text) == 7 && !memcmp(text, "holder!", 7),
                  "A S1 held temporary file: the reopen and the rename are refused, the file is written in place");
        }
    }
    {   /* release review N4: a read-only file fails at once (no 200 ms of retries), unchanged */
        DWORD t0;
        int ok;
        SetFileAttributesW(path, FILE_ATTRIBUTE_READONLY);
        t0 = GetTickCount();
        ok = atomic_file_write(path, "nope", 4);
        check(!ok && GetLastError() == ERROR_ACCESS_DENIED && GetTickCount() - t0 < 150, "A N4 read-only file: refused at once");
        SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
        check(file_bytes(narrow, text, sizeof text) == 7 && !memcmp(text, "holder!", 7) && temps_left() == 0,
              "A N4 read-only file: unchanged, no temporary file");
    }
    {   /* release review N3: a crashed run's <path>.<pid>.tmp goes at the next write; a running program's stays */
        wchar_t dead[MAX_PATH + 32], live[MAX_PATH + 32];
        DWORD parent = 0;
        _snwprintf_s(dead, MAX_PATH + 32, _TRUNCATE, L"%s.%lu.tmp", path, 4000000000ul);
        {   /* a running process other than this one: the parent (the test runner) or, failing that, the shell */
            HWND w = GetShellWindow(); if (w) GetWindowThreadProcessId(w, &parent);
        }
        _snwprintf_s(live, MAX_PATH + 32, _TRUNCATE, L"%s.%lu.tmp", path, (unsigned long)parent);
        {   FILE *t = _wfopen(dead, L"wb"); fputs("x", t); fclose(t); }
        if (parent) { FILE *t = _wfopen(live, L"wb"); fputs("x", t); fclose(t); }
        check(atomic_file_write(path, "second!", 7), "A N3 write");
        check(GetFileAttributesW(dead) == INVALID_FILE_ATTRIBUTES, "A N3 an ended process's temporary file is removed");
        check(!parent || GetFileAttributesW(live) != INVALID_FILE_ATTRIBUTES, "A N3 a running process's temporary file is kept");
        DeleteFileW(live);
    }
    {   /* a 40 MB file goes through the multi-piece write */
        size_t big = 40u << 20; char *data = (char *)malloc(big); LARGE_INTEGER size; WIN32_FILE_ATTRIBUTE_DATA info;
        memset(data, 0x5A, big);
        check(atomic_file_write(path, data, big) && GetFileAttributesExW(path, GetFileExInfoStandard, &info) &&
              info.nFileSizeLow == (DWORD)big, "A 40 MB file written whole");
        (void)size; free(data);
    }
    DeleteFileW(path);
}

/* ---------------- B ---------------- */
static const char defaults_text[] =
    "; MechAssault 2 settings\r\n[Display]\r\nWindowWidth=1280\r\nWindowHeight=720\r\nFullscreen=0\r\n\r\n[Input]\r\nKeyboard=1\r\n";

static void part_b(void)
{
    char ini[MAX_PATH], ref[MAX_PATH], bak[MAX_PATH], before[MAX_PATH];
    int ok;
    snprintf(ini, sizeof ini, "%s\\b.ini", dir);
    snprintf(ref, sizeof ref, "%s\\b-ref.ini", dir);
    snprintf(bak, sizeof bak, "%s\\b.ini.ma2bak", dir);
    snprintf(before, sizeof before, "%s\\b-before.ini", dir);
    put_text(ini, defaults_text, (long)strlen(defaults_text));
    put_text(ref, defaults_text, (long)strlen(defaults_text));

    /* one batch = the same bytes as the in-place writes */
    ma2_pc_ini_begin(ini);
    ma2_pc_ini_put(ini, "Display", "WindowWidth", "2560");
    ma2_pc_ini_put(ini, "Display", "RenderScale", NULL);          /* delete a key that is not there */
    ma2_pc_ini_begin(ini);                                        /* nested (ma2_pc_ini_batch inside save_settings) */
    ma2_pc_ini_put(ini, "Bots", "Red", "3");
    ok = ma2_pc_ini_end(ini);
    check(ok, "B nested end reports success");
    {   char now[512]; long n = file_bytes(ini, now, sizeof now);
        check(n == (long)strlen(defaults_text) && !memcmp(now, defaults_text, n), "B nothing reaches the file before the outer end"); }
    ma2_pc_ini_put(ini, "Input", "Keyboard", "0");
    ok = ma2_pc_ini_end(ini);
    WritePrivateProfileStringA("Display", "WindowWidth", "2560", ref);
    WritePrivateProfileStringA("Display", "RenderScale", NULL, ref);
    WritePrivateProfileStringA("Bots", "Red", "3", ref);
    WritePrivateProfileStringA("Input", "Keyboard", "0", ref);
    check(ok && same_file(ini, ref), "B batch: the file is byte for byte what in-place writes give");
    check(same_file(ini, bak), "B the last good copy (.ma2bak) follows the file");
    check(temps_left() == 0, "B no temporary file left");

    /* a single put outside a batch */
    check(ma2_pc_ini_put(ini, "Display", "Fullscreen", "1") && GetPrivateProfileIntA("Display", "Fullscreen", 9, ini) == 1,
          "B single put written");
    WritePrivateProfileStringA("Display", "Fullscreen", "1", ref);

    /* disk full on the third key of a batch: none of the batch reaches the file */
    CopyFileA(ini, before, FALSE);
    g_ini_writes = 0; g_ini_write_fail_at = 2;
    ma2_pc_ini_begin(ini);
    ma2_pc_ini_put(ini, "Display", "WindowWidth", "111");
    ma2_pc_ini_put(ini, "Display", "WindowHeight", "222");
    check(!ma2_pc_ini_put(ini, "Display", "Fullscreen", "0"), "B disk full: the failing put reports it");
    ma2_pc_ini_put(ini, "Input", "Keyboard", "1");
    ok = ma2_pc_ini_end(ini);
    g_ini_write_fail_at = -1;
    check(!ok && GetLastError() == ERROR_DISK_FULL, "B disk full: end reports failure (ERROR_DISK_FULL)");
    check(same_file(ini, before), "B disk full: the file keeps every old setting");
    check(temps_left() == 0, "B disk full: no temporary file left");

    /* flush or rename failing: the file is unchanged */
    for (g_fault = 2; g_fault <= 3; g_fault++) {
        g_fault2 = g_fault == 3 ? 5 : 0;                 /* the rename and the in-place fallback both refused */
        check(!ma2_pc_ini_put(ini, "Display", "WindowWidth", "333") && same_file(ini, before),
              g_fault == 2 ? "B flush failure: file unchanged" : "B rename and in-place write refused: file unchanged");
    }
    g_fault = g_fault2 = 0;
    /* release review S1: the temporary copy cannot be reopened for its flush: the settings are still saved */
    g_fault = 4;
    check(ma2_pc_ini_put(ini, "Display", "WindowWidth", "444") && GetPrivateProfileIntA("Display", "WindowWidth", 0, ini) == 444,
          "B S1 no reopen: the settings are saved");
    g_fault = 0;
    ma2_pc_ini_put(ini, "Display", "WindowWidth", "1280");
    put_text(before, "", 0); CopyFileA(ini, before, FALSE);
    check(temps_left() == 0, "B faults: no temporary file left");

    /* a new file (no ini yet) is created by the first batch */
    DeleteFileA(ref);
    check(ma2_pc_ini_put(ref, "Display", "VSync", "1") && GetPrivateProfileIntA("Display", "VSync", 0, ref) == 1,
          "B a missing ini is created");
    DeleteFileA(ref); DeleteFileA(before);
    {   char refbak[MAX_PATH]; snprintf(refbak, sizeof refbak, "%s.ma2bak", ref); DeleteFileA(refbak); }
}

/* ---------------- C ---------------- */
#define C_KEYS 300
static int child(const char *ini, int atomic)
{
    for (int round = 1;; round++) {
        char value[16];
        snprintf(value, sizeof value, "%d", round);
        if (atomic) ma2_pc_ini_begin(ini);
        for (int k = 0; k < C_KEYS; k++) {
            char key[16]; snprintf(key, sizeof key, "Key%03d", k);
            if (atomic) ma2_pc_ini_put(ini, "Bindings", key, value);
            else WritePrivateProfileStringA("Bindings", key, value, ini);
        }
        if (atomic) ma2_pc_ini_end(ini);
    }
}
/* 1 = whole and from one save, 0 = whole but keys from different saves, -1 = damaged */
static int ini_consistent(const char *ini, int *round_out)
{
    wchar_t w[MAX_PATH]; int first = -2;
    MultiByteToWideChar(CP_ACP, 0, ini, -1, w, MAX_PATH);
    if (ma2_pc_ini_whole(w) != 1) return -1;
    for (int k = 0; k < C_KEYS; k++) {
        char key[16]; snprintf(key, sizeof key, "Key%03d", k);
        int v = (int)GetPrivateProfileIntA("Bindings", key, -1, ini);
        if (v < 0) return -1;
        if (first == -2) first = v; else if (v != first) return 0;
    }
    if (round_out) *round_out = first;
    return 1;
}
static void part_c(const char *self)
{
    for (int atomic = 1; atomic >= 0; atomic--) {
        char ini[MAX_PATH], cmd[MAX_PATH * 3];
        int whole = 0, mixed = 0, damaged = 0, newer = 0, rounds = 16;
        DWORD window = 2500;   /* kill within 40 ms .. window; widened below on a slow (loaded) machine */
        snprintf(ini, sizeof ini, "%s\\c%d.ini", dir, atomic);
        for (int r = 0; r < rounds; r++) {
            STARTUPINFOA si; PROCESS_INFORMATION pi; int round = 0, state;
            DWORD t0 = GetTickCount();
            put_text(ini, defaults_text, (long)strlen(defaults_text));
            {   /* a first whole save, so a kill before the first commit still has keys to compare */
                ma2_pc_ini_begin(ini);
                for (int k = 0; k < C_KEYS; k++) { char key[16]; snprintf(key, sizeof key, "Key%03d", k); ma2_pc_ini_put(ini, "Bindings", key, "0"); }
                ma2_pc_ini_end(ini);
            }
            if (r == 0 && (GetTickCount() - t0) * 3 > window)   /* one save took this long here: leave room for saves */
                window = (GetTickCount() - t0) * 3;           /* to complete between kills (the check below) */
            memset(&si, 0, sizeof si); si.cb = sizeof si;
            snprintf(cmd, sizeof cmd, "\"%s\" child \"%s\" %d", self, ini, atomic);
            if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
                check(0, "C child starts"); return;
            }
            Sleep(40 + rand() % window);
            TerminateProcess(pi.hProcess, 9);                         /* this test's own child only */
            WaitForSingleObject(pi.hProcess, 5000);
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
            state = ini_consistent(ini, &round);
            if (state == 1) { whole++; if (round > 0) newer++; }
            else if (state == 0) mixed++;
            else damaged++;
            {   char pattern[MAX_PATH]; WIN32_FIND_DATAA e; HANDLE h;  /* a killed save leaves its temp: remove it */
                snprintf(pattern, sizeof pattern, "%s\\c%d.ini.*.tmp", dir, atomic);
                h = FindFirstFileA(pattern, &e);
                if (h != INVALID_HANDLE_VALUE) {
                    do { char p[MAX_PATH]; snprintf(p, sizeof p, "%s\\%s", dir, e.cFileName); DeleteFileA(p); } while (FindNextFileA(h, &e));
                    FindClose(h);
                }
            }
        }
        printf("C %s: %d kills (within %lu ms): %d whole from one save (%d of them a newer save), %d mixed saves, %d damaged\n",
               atomic ? "atomic" : "in place (before)", rounds, (unsigned long)(40 + window), whole, newer, mixed, damaged);
        if (atomic) {
            check(whole == rounds, "C atomic: every kill leaves a whole file from one save");
            check(newer > 0, "C atomic: saves did complete between kills");
        }
        {   char p[MAX_PATH]; DeleteFileA(ini); snprintf(p, sizeof p, "%s.ma2bak", ini); DeleteFileA(p); }
    }
}

/* ---------------- D ---------------- */
static void part_d(void)
{
    char ini[MAX_PATH], bak[MAX_PATH], aside[MAX_PATH], defaults[MAX_PATH], got[MAX_PATH], zeros[4096];
    wchar_t w[MAX_PATH];
    snprintf(ini, sizeof ini, "%s\\d.ini", dir);
    snprintf(bak, sizeof bak, "%s\\d.ini.ma2bak", dir);
    snprintf(aside, sizeof aside, "%s\\d.ini.damaged", dir);
    snprintf(defaults, sizeof defaults, "%s\\d-defaults.ini", dir);
    MultiByteToWideChar(CP_ACP, 0, ini, -1, w, MAX_PATH);
    memset(zeros, 0, sizeof zeros);

    check(ma2_pc_ini_whole(w) == -1 && !ma2_pc_ini_repair(ini), "D absent: left alone");
    put_text(ini, defaults_text, (long)strlen(defaults_text));
    check(ma2_pc_ini_whole(w) == 1 && !ma2_pc_ini_repair(ini) && GetPrivateProfileIntA("Display", "WindowWidth", 0, ini) == 1280,
          "D whole: left alone");
    {   /* release review S2: a pc_settings.ini written by 1.2.3 (in place, no .ma2bak yet: the first 1.2.4 start) that
         * cannot be read for a moment is left alone, never removed or replaced */
        static const char v123[] =
            "; MechAssault 2 first-launch settings.\r\n[Display]\r\nWindowWidth=2560\r\nWindowHeight=1440\r\nFullscreen=1\r\n"
            "VSync=0\r\nFrameLimit=240\r\n\r\n[Input]\r\nKeyboard=1\r\nKeyboardLayout=pc\r\nMouseSensitivity=73\r\nInvertY=1\r\n\r\n"
            "[Audio]\r\nEnabled=1\r\nVolume=64\r\n\r\n[Bindings]\r\nStart=13\r\nA=32\r\nMoveForward=87\r\n";
        char copy[MAX_PATH];
        HANDLE lock; OVERLAPPED ov;
        snprintf(copy, sizeof copy, "%s\\d-123.ini", dir);
        DeleteFileA(bak); DeleteFileA(aside);
        put_text(ini, v123, (long)strlen(v123)); put_text(copy, v123, (long)strlen(v123));
        g_read_fail = 1000;
        check(ma2_pc_ini_whole(w) == 1, "D S2 read error: not damaged");
        check(!ma2_pc_ini_repair(ini) && same_file(ini, copy), "D S2 read error: the 1.2.3 file is left as it is");
        g_read_fail = 3;
        check(ma2_pc_ini_whole(w) == 1 && g_read_fail == 0, "D S2 read refused 3 times, then read: whole");
        g_read_fail = 0;
        /* real: another program holds a byte-range lock while writing it (WritePrivateProfileString does) */
        lock = CreateFileA(ini, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        memset(&ov, 0, sizeof ov);
        check(lock != INVALID_HANDLE_VALUE && LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 0x10000, 0, &ov),
              "D S2 lock: another handle locks the ini");
        check(ma2_pc_ini_whole(w) == 1 && !ma2_pc_ini_repair(ini), "D S2 lock: not damaged, not repaired");
        UnlockFileEx(lock, 0, 0x10000, 0, &ov); CloseHandle(lock);
        check(same_file(ini, copy) && GetFileAttributesA(aside) == INVALID_FILE_ATTRIBUTES, "D S2 lock: the 1.2.3 file is left as it is");
        /* a sharing violation (opened with no sharing by another program) */
        lock = CreateFileA(ini, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        check(ma2_pc_ini_whole(w) == 1 && !ma2_pc_ini_repair(ini), "D S2 sharing violation: not damaged, not repaired");
        CloseHandle(lock);
        check(same_file(ini, copy), "D S2 sharing violation: the 1.2.3 file is left as it is");
        /* damage that cannot be kept aside is not removed (the .damaged name is taken by a folder) */
        put_text(ini, zeros, 100);
        CreateDirectoryA(aside, NULL);
        check(!ma2_pc_ini_repair(ini) && GetFileAttributesA(ini) != INVALID_FILE_ATTRIBUTES,
              "D S2 a damaged file that cannot be kept aside is not removed");
        RemoveDirectoryA(aside);
        DeleteFileA(copy);
    }
    put_text(ini, "\xEF\xBB\xBF[Display]\r\nVSync=1\r\n", 21);
    check(ma2_pc_ini_whole(w) == 1, "D UTF-8 BOM before the first section: whole");
    put_text(ini, "\xFF\xFE[\0D\0]\0", 8);
    check(ma2_pc_ini_whole(w) == 1, "D UTF-16 file: whole");
    /* parser-fuzz-1204: a BOM alone no longer makes a file whole; its UTF-16 text must be an ini */
    put_text(ini, "\xFF\xFE", 2);
    check(ma2_pc_ini_whole(w) == 0, "D UTF-16 BOM only: damaged");
    put_text(ini, "\xFF\xFEx\0=\0" "1\0", 8);
    check(ma2_pc_ini_whole(w) == 0, "D UTF-16 BOM, no section: damaged");
    put_text(ini, "\xFF\xFE[\0D\0]\0" "A", 9);
    check(ma2_pc_ini_whole(w) == 0, "D UTF-16 BOM, half a unit: damaged");
    put_text(ini, "\xFF\xFE[\0D\0]\0\0\0", 10);
    check(ma2_pc_ini_whole(w) == 0, "D UTF-16 BOM, a NUL unit: damaged");
    put_text(ini, "\xFF\xFE\r\0\n\0[\0D\0]\0", 12);
    check(ma2_pc_ini_whole(w) == 1, "D UTF-16 BOM, a blank line before the section: whole");
    {   /* fuzz2: Windows' profile functions take a file for Unicode by its contents (IsTextUnicode) and write their keys in
         * UTF-16 with no BOM. Such a file has NUL bytes but is whole: never removed or replaced (it was, on the next start) */
        static const wchar_t u16[] = L"[Display]\r\nWindowWidth=1600\r\nVSync=1\r\n\r\n[Input]\r\nInvertY=1\r\n";
        char copy[MAX_PATH];
        snprintf(copy, sizeof copy, "%s\d-u16.ini", dir);
        DeleteFileA(bak); DeleteFileA(aside);
        put_text(ini, (const char *)u16, (long)(sizeof u16 - sizeof(wchar_t)));
        WritePrivateProfileStringA("Display", "WindowHeight", "900", ini);   /* Windows writes this key in UTF-16 */
        check(file_bytes(ini, got, sizeof got) > 2 && got[1] == 0 && GetPrivateProfileIntA("Display", "WindowHeight", 0, ini) == 900,
              "D UTF-16 no BOM: Windows writes the key as UTF-16 (setup)");
        CopyFileA(ini, copy, FALSE);
        check(ma2_pc_ini_whole(w) == 1, "D UTF-16 no BOM: whole");
        check(!ma2_pc_ini_repair(ini) && same_file(ini, copy) && GetFileAttributesA(aside) == INVALID_FILE_ATTRIBUTES,
              "D UTF-16 no BOM: left as it is, not kept aside");
        ma2_pc_ini_put(ini, "Display", "VSync", "0");                       /* a settings save through the transaction */
        check(ma2_pc_ini_whole(w) == 1 && GetPrivateProfileIntA("Display", "VSync", 1, ini) == 0 &&
              GetPrivateProfileIntA("Display", "WindowWidth", 0, ini) == 1600, "D UTF-16 no BOM: a settings save keeps it whole");
        {   wchar_t wb[MAX_PATH]; MultiByteToWideChar(CP_ACP, 0, bak, -1, wb, MAX_PATH);
            check(ma2_pc_ini_whole(wb) == 1, "D UTF-16 no BOM: its .ma2bak is whole too"); }
        put_text(ini, zeros, 200);                                           /* even length, all NUL: still damaged */
        check(ma2_pc_ini_whole(w) == 0 && ma2_pc_ini_repair(ini) && GetPrivateProfileIntA("Display", "WindowWidth", 0, ini) == 1600,
              "D UTF-16 no BOM: a zero-filled file is still damaged and restored from the UTF-16 copy");
        DeleteFileA(copy); DeleteFileA(aside);
    }

    /* zero-filled (power cut after an unflushed in-place write) with a good copy */
    ma2_pc_ini_put(ini, "Display", "WindowWidth", "1");          /* creates a good .ma2bak */
    put_text(ini, defaults_text, (long)strlen(defaults_text));
    ma2_pc_ini_put(ini, "Display", "WindowWidth", "1920");
    put_text(ini, zeros, sizeof zeros);
    check(ma2_pc_ini_whole(w) == 0, "D zero-filled: damaged");
    check(ma2_pc_ini_repair(ini) && GetPrivateProfileIntA("Display", "WindowWidth", 0, ini) == 1920,
          "D zero-filled: restored from the last good copy");
    check(GetFileAttributesA(aside) != INVALID_FILE_ATTRIBUTES, "D the damaged file is kept aside");
    put_text(ini, "", 0);
    check(ma2_pc_ini_whole(w) == 0 && ma2_pc_ini_repair(ini) && GetPrivateProfileIntA("Display", "WindowWidth", 0, ini) == 1920,
          "D empty file: restored from the last good copy");
    put_text(ini, "WindowWidth=7\r\nVSync=1\r\n", 24);
    check(ma2_pc_ini_whole(w) == 0, "D text without a section: damaged");

    /* no good copy: removed, and ma2_pc_settings_path recreates it from the packaged defaults */
    DeleteFileA(bak);
    put_text(ini, zeros, 100);
    check(ma2_pc_ini_repair(ini) && GetFileAttributesA(ini) == INVALID_FILE_ATTRIBUTES, "D no good copy: the damaged file is removed");
    put_text(defaults, defaults_text, (long)strlen(defaults_text));
    put_text(ini, zeros, 100);
    _putenv_s("RECOMP_PC_SETTINGS_INI", ini);              /* getenv: the CRT environment */
    _putenv_s("RECOMP_FIRSTRUN_TEST", "1");
    _putenv_s("RECOMP_FIRSTRUN_HW", "vram=2048,ram=8192,cpus=8,battery=0,disk=ssd");
    check(ma2_pc_settings_path(defaults, got, sizeof got) && !strcmp(got, ini) &&
          GetPrivateProfileIntA("Display", "WindowHeight", 0, ini) > 0 && ma2_pc_ini_whole(w) == 1,
          "D through ma2_pc_settings_path: a damaged file with no copy is created again from the defaults");
    _putenv_s("RECOMP_PC_SETTINGS_INI", "");
    _putenv_s("RECOMP_FIRSTRUN_TEST", "");
    _putenv_s("RECOMP_FIRSTRUN_HW", "");
    DeleteFileA(ini); DeleteFileA(bak); DeleteFileA(aside); DeleteFileA(defaults);
}

/* ---------------- E ---------------- */
static void part_e(void)
{
    static const char graph[] =
        "[Params]\r\nNodes:\t  = 3\r\nQuadrants: = 0\r\n\r\n[Nodes]\r\n"
        " = 1 4 0 0.0 0.0 0.0 1 0\r\n = 2\r\n"
        " = 2 4 0 10.0 0.0 0.0 2 0\r\n = 1\r\n = 3\r\n"
        " = 3 4 0 20.0 0.0 0.0 1 0\r\n = 2\r\n\r\n[Quadrants]\r\n";
    wchar_t path[MAX_PATH]; char narrow[MAX_PATH], text[4096], before[4096];
    long n, m;
    Ma2Nav *nav = ma2_nav_load_text(graph, sizeof graph - 1), *again;
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\gen_00000000.map", wdir);
    snprintf(narrow, sizeof narrow, "%s\\gen_00000000.map", dir);
    check(nav && ma2_nav_node_count(nav) == 3, "E graph parsed");
    check(nav && ma2_nav_save_text(nav, path), "E graph saved");
    n = file_bytes(narrow, text, sizeof text - 1);
    if (n < 0) n = 0;
    text[n] = 0;
    again = ma2_nav_load_text(text, (size_t)n);
    check(again && ma2_nav_node_count(again) == 3, "E saved graph loads back whole");
    check(n > 15 && strstr(text, "\n[Quadrants]") && !strcmp(text + n - 13, "[Quadrants]\r\n"), "E [Quadrants] closes the file");
    check(temps_left() == 0, "E no temporary file left");
    {   /* a cut-short copy (as an older build could leave) lacks the closing [Quadrants] the loader checks */
        char cut[4096]; memcpy(cut, text, n / 2); cut[n / 2] = 0;
        check(!strstr(cut, "\n[Quadrants]"), "E a file cut short lacks [Quadrants]");
    }
    /* the file is read-only: the save fails and the old graph stays */
    memcpy(before, text, n); m = n;
    SetFileAttributesA(narrow, FILE_ATTRIBUTE_READONLY);
    check(!ma2_nav_save_text(nav, path), "E save over a read-only file reports failure");
    n = file_bytes(narrow, text, sizeof text);
    check(n == m && !memcmp(text, before, n) && temps_left() == 0, "E read-only: the old graph is intact, no temporary file");
    SetFileAttributesA(narrow, FILE_ATTRIBUTE_NORMAL);
    DeleteFileA(narrow);
    if (nav) ma2_nav_free(nav);
    if (again) ma2_nav_free(again);
}

int main(int argc, char **argv)
{
    char temp[MAX_PATH], self[MAX_PATH];
    if (argc == 4 && !strcmp(argv[1], "child")) return child(argv[2], atoi(argv[3]));
    GetTempPathA(sizeof temp, temp);
    snprintf(dir, sizeof dir, "%satomic_file_test_%lu", temp, GetCurrentProcessId());
    CreateDirectoryA(dir, NULL);
    MultiByteToWideChar(CP_ACP, 0, dir, -1, wdir, MAX_PATH);
    GetModuleFileNameA(NULL, self, sizeof self);
    srand(GetTickCount());
    part_a();
    part_b();
    part_c(self);
    part_d();
    part_e();
    RemoveDirectoryA(dir);
    printf("atomic_file_test: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
