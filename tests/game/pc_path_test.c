/*
 * 1.2.4: host paths as UTF-8 (pc_path.h) and the storage code on Japanese + emoji folders.
 *
 * Linked with the game's own app.manifest (run_tests.py), so this process runs with the game's code page: UTF-8.
 *   A  pc_path_narrow / pc_path_widen: ASCII byte for byte, Japanese + emoji exact, refusals (too small, lone surrogate,
 *      bad UTF-8), and PC_PATH_BYTES holds the longest path Windows takes (259 UTF-16 units of 3-byte or 4-byte text).
 *   B  The 1.2.3 failure, reproduced: a copy of this exe in a Japanese folder whose path is over 259 UTF-8 bytes (but
 *      well inside Windows' 259 UTF-16 units). There GetModuleFileNameA into MAX_PATH bytes cuts the path (what 1.2.3's
 *      configure_pc did); pc_exe_directory gives the whole folder, the A calls enter it and find pc_assets\common.mgf.
 *   C  pc_storage.c on long Japanese + emoji folders: settings path override, save folder override (handed to the runtime
 *      byte for byte), copying old saves (ma2_pc_copy_missing) and pruning cache folders.
 *   D  pc_local_appdata is Windows' %LOCALAPPDATA% shell folder (as SHGetFolderPathA gives it for an ASCII profile).
 */
#include <windows.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include "pc_path.h"
#include "pc_storage.h"

static unsigned checks, failures;
static void check(int ok, const char *name) { checks++; if (!ok) { failures++; fprintf(stderr, "FAIL %s\n", name); } }

/* pc_storage.c's runtime hooks: the save folder is recorded, log paths printed as they are. */
static char g_init_save[PC_PATH_BYTES];
void xbox_path_init(const char *game, const char *save) { (void)game; snprintf(g_init_save, sizeof g_init_save, "%s", save ? save : ""); }
const char *xbox_log_path(const char *path, char *out, size_t size) { snprintf(out, size, "%s", path ? path : ""); return out; }

#define JA_EMOJI L"\u30b2\u30fc\u30e0 \U0001F3AE \u30c6\u30b9\u30c8"   /* ゲーム 🎮 テスト */
#define LONG_CHAR L'\u9577'                                            /* 長: 1 UTF-16 unit, 3 UTF-8 bytes */

static size_t utf8_bytes(const wchar_t *w) { return (size_t)WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL) - 1; }

/* ---------------- A ---------------- */
static void part_a(void)
{
    char out[PC_PATH_BYTES], tiny[8];
    wchar_t back[MAX_PATH * 2], worst[MAX_PATH];
    int i;
    check(GetACP() == CP_UTF8, "A: the game manifest makes the code page UTF-8");

    check(pc_path_narrow(L"C:\\Games\\MechAssault 2 Expanded", out, sizeof out) == 31 &&
          !strcmp(out, "C:\\Games\\MechAssault 2 Expanded"), "A: ASCII byte for byte");
    check(pc_path_narrow(L"\u30b2\U0001F3AE", out, sizeof out) == 7 && !strcmp(out, "\xE3\x82\xB2\xF0\x9F\x8E\xAE"),
          "A: Japanese + emoji as UTF-8");
    check(pc_path_narrow(L"D:\\" JA_EMOJI L"\\\u8a2d\u5b9a.ini", out, sizeof out) > 0 &&
          pc_path_widen(out, back, sizeof back / sizeof back[0]) > 0 && !wcscmp(back, L"D:\\" JA_EMOJI L"\\\u8a2d\u5b9a.ini"),
          "A: round trip");
    strcpy(tiny, "x");
    check(pc_path_narrow(L"\u30b2\u30fc\u30e0", tiny, sizeof tiny) == 0 && tiny[0] == 0, "A: too small: refused, empty");
    check(pc_path_narrow(L"a\xD800" L"b", out, sizeof out) == 0 && out[0] == 0, "A: lone surrogate refused");
    check(pc_path_narrow(L"", out, sizeof out) == 0, "A: empty");
    check(pc_path_widen("\xFF\xFE", back, 8) == 0 && back[0] == 0, "A: invalid UTF-8 refused");
    check(pc_path_widen("abc", back, 3) == 0, "A: widen too small refused");

    for (i = 0; i < MAX_PATH - 1; i++) worst[i] = LONG_CHAR;
    worst[MAX_PATH - 1] = 0;
    check(pc_path_narrow(worst, out, sizeof out) == 3 * (MAX_PATH - 1), "A: 259 units of 3-byte text fit PC_PATH_BYTES");
    check(pc_path_narrow(worst, out, MAX_PATH) == 0, "A: ... and not MAX_PATH bytes");
    for (i = 0; i + 1 < MAX_PATH - 1; i += 2) { worst[i] = 0xD83C; worst[i + 1] = 0xDFAE; }   /* 🎮 x 129 */
    worst[MAX_PATH - 2] = LONG_CHAR; worst[MAX_PATH - 1] = 0;
    check(pc_path_narrow(worst, out, sizeof out) == 129 * 4 + 3, "A: 259 units of emoji fit PC_PATH_BYTES");
}

/* A folder under `base` named JA_EMOJI + 長..., so that `base\name\tail` is at least `bytes` UTF-8 bytes. Returns 0 when
 * it would pass 250 UTF-16 units (a TEMP folder that long: the part is skipped). */
static int long_folder(const wchar_t *base, const wchar_t *tail, size_t bytes, wchar_t *out, size_t count)
{
    wchar_t probe[MAX_PATH * 2];
    size_t n;
    _snwprintf_s(out, count, _TRUNCATE, L"%s\\" JA_EMOJI, base);
    for (;;) {
        _snwprintf_s(probe, MAX_PATH * 2, _TRUNCATE, L"%s%s", out, tail);
        if (utf8_bytes(probe) >= bytes) break;
        n = wcslen(out);
        if (n + 2 >= count) return 0;
        out[n] = LONG_CHAR; out[n + 1] = 0;
    }
    return wcslen(probe) <= 250;
}

static void make_file(const wchar_t *path)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w;
    if (h != INVALID_HANDLE_VALUE) { WriteFile(h, "x", 1, &w, NULL); CloseHandle(h); }
}

static void remove_tree(const wchar_t *dir)
{
    wchar_t pattern[MAX_PATH * 2], child[MAX_PATH * 2];
    WIN32_FIND_DATAW f;
    HANDLE h;
    _snwprintf_s(pattern, MAX_PATH * 2, _TRUNCATE, L"%s\\*", dir);
    h = FindFirstFileW(pattern, &f);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L"..")) continue;
            _snwprintf_s(child, MAX_PATH * 2, _TRUNCATE, L"%s\\%s", dir, f.cFileName);
            if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(child); else DeleteFileW(child);
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

/* ---------------- B ---------------- */
/* In the copy: what 1.2.3 did, and what 1.2.4 does. One line to `result`. */
static int child(const wchar_t *result)
{
    char old_way[MAX_PATH], dir[PC_PATH_BYTES], line[PC_PATH_BYTES + 64];
    DWORD n;
    int cut, entered, assets;
    size_t len;
    FILE *f;
    SetLastError(0);
    n = GetModuleFileNameA(NULL, old_way, sizeof old_way);
    cut = n == sizeof old_way && GetLastError() == ERROR_INSUFFICIENT_BUFFER;
    len = pc_exe_directory(dir, sizeof dir);
    entered = len && SetCurrentDirectoryA(dir);
    assets = entered && GetFileAttributesA("pc_assets\\common.mgf") != INVALID_FILE_ATTRIBUTES;
    snprintf(line, sizeof line, "old_cut=%d new_len=%u entered=%d assets=%d dir=%s", cut, (unsigned)len, entered, assets, dir);
    if (_wfopen_s(&f, result, L"wb") || !f) return 2;
    fputs(line, f);
    fclose(f);
    return 0;
}

static void part_b(const wchar_t *root)
{
    wchar_t self[MAX_PATH], folder[MAX_PATH * 2], exe[MAX_PATH * 2], assets[MAX_PATH * 2], result[MAX_PATH * 2], cmd[MAX_PATH * 4];
    char expected[PC_PATH_BYTES], got[PC_PATH_BYTES + 64];
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    DWORD code = 99;
    FILE *f;
    if (!long_folder(root, L"\\MechAssault 2 Expanded\\pc_path_test.exe", 300, folder, MAX_PATH * 2)) {
        printf("  B: skipped (the test folder's path is too long for this check)\n");
        return;
    }
    wcscat_s(folder, MAX_PATH * 2, L"\\MechAssault 2 Expanded");
    _snwprintf_s(exe, MAX_PATH * 2, _TRUNCATE, L"%s\\pc_path_test.exe", folder);
    _snwprintf_s(assets, MAX_PATH * 2, _TRUNCATE, L"%s\\pc_assets", folder);
    _snwprintf_s(result, MAX_PATH * 2, _TRUNCATE, L"%s\\child-result.txt", root);
    SHCreateDirectoryExW(NULL, assets, NULL);
    wcscat_s(assets, MAX_PATH * 2, L"\\common.mgf");
    make_file(assets);
    GetModuleFileNameW(NULL, self, MAX_PATH);
    check(CopyFileW(self, exe, FALSE), "B: copy of the test exe in the long Japanese folder");
    printf("  B: exe path %u UTF-16 units, %u UTF-8 bytes\n", (unsigned)wcslen(exe), (unsigned)utf8_bytes(exe));
    check(utf8_bytes(exe) >= 300 && wcslen(exe) < MAX_PATH, "B: over MAX_PATH bytes, inside MAX_PATH units");
    _snwprintf_s(cmd, MAX_PATH * 4, _TRUNCATE, L"\"%s\" child \"%s\"", exe, result);
    DeleteFileW(result);
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, root, &si, &pi)) {   /* started from elsewhere */
        WaitForSingleObject(pi.hProcess, 60000);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
    check(code == 0, "B: child ran");
    got[0] = 0;
    if (!_wfopen_s(&f, result, L"rb") && f) { size_t n = fread(got, 1, sizeof got - 1, f); got[n] = 0; fclose(f); }
    pc_path_narrow(folder, expected, sizeof expected);
    check(strstr(got, "old_cut=1 ") != NULL, "B: GetModuleFileNameA into MAX_PATH bytes cuts the path (the 1.2.3 failure)");
    check(strstr(got, " entered=1 assets=1 ") != NULL, "B: pc_exe_directory: the folder is entered, pc_assets found");
    check(strstr(got, " dir=") && !strcmp(strstr(got, " dir=") + 5, expected), "B: pc_exe_directory is the whole folder");
    if (failures) printf("  B: child said: %s\n", got);
    DeleteFileW(result);
}

/* ---------------- C ---------------- */
static int exists(const wchar_t *path) { return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES; }

static void set_age(const wchar_t *path, int days)
{
    HANDLE h = CreateFileW(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    FILETIME ft; ULARGE_INTEGER t;
    GetSystemTimeAsFileTime(&ft);
    t.LowPart = ft.dwLowDateTime; t.HighPart = ft.dwHighDateTime;
    t.QuadPart -= (ULONGLONG)days * 864000000000ULL;
    ft.dwLowDateTime = t.LowPart; ft.dwHighDateTime = t.HighPart;
    if (h != INVALID_HANDLE_VALUE) { SetFileTime(h, NULL, NULL, &ft); CloseHandle(h); }
}

static void part_c(const wchar_t *root)
{
    wchar_t base[MAX_PATH * 2], w[MAX_PATH * 2];
    char nbase[PC_PATH_BYTES], src[PC_PATH_BYTES], dst[PC_PATH_BYTES], ini[PC_PATH_BYTES], path[PC_PATH_BYTES];
    if (!long_folder(root, L"\\UserData\\4d53006b\\\u30bb\u30fc\u30d6.dat", 320, base, MAX_PATH * 2)) {
        printf("  C: skipped (the test folder's path is too long for this check)\n");
        return;
    }
    check(pc_path_narrow(base, nbase, sizeof nbase) > MAX_PATH, "C: folder over MAX_PATH bytes");

    /* settings file named by the override (as RECOMP_PC_SETTINGS_INI / the harness do) */
    snprintf(ini, sizeof ini, "%s\\\xE8\xA8\xAD\xE5\xAE\x9A pc_settings.ini", nbase);   /* 設定 pc_settings.ini */
    _putenv_s("RECOMP_PC_SETTINGS_INI", ini);
    check(ma2_pc_settings_path("unused-defaults.ini", path, sizeof path) && !strcmp(path, ini), "C: settings path kept whole");
    _putenv_s("RECOMP_PC_SETTINGS_INI", "");
    SHCreateDirectoryExW(NULL, base, NULL);
    check(WritePrivateProfileStringA("Display", "Fullscreen", "0", ini), "C: settings written (WritePrivateProfileStringA)");
    _snwprintf_s(w, MAX_PATH * 2, _TRUNCATE, L"%s\\\u8a2d\u5b9a pc_settings.ini", base);
    check(exists(w) && GetPrivateProfileIntA("Display", "Fullscreen", 7, ini) == 0, "C: settings file there, read back");

    /* save folder override goes to the runtime byte for byte */
    _putenv_s("RECOMP_SAVE_DIR", nbase);
    _putenv_s("RECOMP_CACHE_NAMESPACE", "");
    ma2_pc_storage_initialize("game_files");
    check(!strcmp(g_init_save, nbase), "C: save folder handed to the runtime whole");
    _putenv_s("RECOMP_SAVE_DIR", "");

    /* old saves copied over (legacy UDATA migration) */
    _snwprintf_s(w, MAX_PATH * 2, _TRUNCATE, L"%s\\UDATA\\4d53006b", base);
    SHCreateDirectoryExW(NULL, w, NULL);
    wcscat_s(w, MAX_PATH * 2, L"\\\u30bb\u30fc\u30d6.dat");
    make_file(w);
    snprintf(src, sizeof src, "%s\\UDATA\\4d53006b", nbase);
    snprintf(dst, sizeof dst, "%s\\UserData\\4d53006b", nbase);
    check(ma2_pc_copy_missing(src, dst) == 1, "C: ma2_pc_copy_missing copies the save");
    _snwprintf_s(w, MAX_PATH * 2, _TRUNCATE, L"%s\\UserData\\4d53006b\\\u30bb\u30fc\u30d6.dat", base);
    check(exists(w), "C: copied save there");

    /* cache namespaces: the oldest of two goes, the current and the newest stay */
    {
        static const wchar_t *const names[3] = { L"PC2-current", L"PC2-old1", L"PC2-old2" };
        wchar_t ns[MAX_PATH * 2];
        char cache[PC_PATH_BYTES];
        int i, removed;
        for (i = 0; i < 3; i++) {
            _snwprintf_s(ns, MAX_PATH * 2, _TRUNCATE, L"%s\\Cache\\%s", base, names[i]);
            SHCreateDirectoryExW(NULL, ns, NULL);
            wcscat_s(ns, MAX_PATH * 2, L"\\x.cache");
            make_file(ns);
            _snwprintf_s(ns, MAX_PATH * 2, _TRUNCATE, L"%s\\Cache\\%s", base, names[i]);
            set_age(ns, i * 10);
        }
        snprintf(cache, sizeof cache, "%s\\Cache", nbase);
        removed = ma2_pc_prune_cache_namespaces(cache, "PC2-current", 1);
        _snwprintf_s(ns, MAX_PATH * 2, _TRUNCATE, L"%s\\Cache\\PC2-old2", base);
        check(removed == 1 && !exists(ns), "C: oldest cache folder removed");
        _snwprintf_s(ns, MAX_PATH * 2, _TRUNCATE, L"%s\\Cache\\PC2-old1", base);
        check(exists(ns), "C: newer cache folder kept");
        _snwprintf_s(ns, MAX_PATH * 2, _TRUNCATE, L"%s\\Cache\\PC2-current", base);
        check(exists(ns), "C: current cache folder kept");
    }
    remove_tree(base);
    check(!exists(base), "C: test folder removed");
}

/* ---------------- D ---------------- */
static void part_d(void)
{
    wchar_t wide[MAX_PATH];
    char ours[PC_PATH_BYTES], expected[PC_PATH_BYTES], ansi[MAX_PATH];
    size_t n = pc_local_appdata(ours, sizeof ours);
    check(n > 0 && SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, wide)) &&
          WideCharToMultiByte(CP_UTF8, 0, wide, -1, expected, sizeof expected, NULL, NULL) > 0 && !strcmp(ours, expected),
          "D: pc_local_appdata is the shell folder");
    if (SUCCEEDED(SHGetFolderPathA(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, ansi)))
        check(!strcmp(ours, ansi), "D: same string as SHGetFolderPathA (1.2.3)");
}

int main(int argc, char **argv)
{
    wchar_t root[MAX_PATH];
    DWORD n;
    if (argc == 3 && !strcmp(argv[1], "child")) {
        int wargc = 0;
        LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        return wargc == 3 ? child(wargv[2]) : 3;
    }
    n = GetTempPathW(MAX_PATH, root);
    if (!n || n >= MAX_PATH - 20) { printf("no TEMP\n"); return 1; }
    if (root[n - 1] == L'\\') root[n - 1] = 0;
    wcscat_s(root, MAX_PATH, L"\\pc_path_test");
    CreateDirectoryW(root, NULL);
    part_a();
    part_b(root);
    part_c(root);
    part_d();
    remove_tree(root);
    printf("pc_path_test: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
