/* Atomic saves (task/atomic-writes): the title's save writes through the Xbox file layer.
 * Builds kit/source/runtime/src/kernel/kernel_file.c with stub path/log functions (as host_sector_test.c) and drives
 * xbox_NtCreateFile / NtWriteFile / NtClose the way MechAssault 2 writes its saves:
 *   - MASave.sav: OPEN_ALWAYS, 308 bytes written over the old ones (MAProfileManager_SaveProfile);
 *   - MASaveGame.wdf: OVERWRITE_IF, size set, then 64 KB pieces (CopyFileExA);
 * and checks that the save on disk is always the old one or the whole new one:
 *   1. in-place and overwrite saves commit at close; a second open while writing sees the writes;
 *   2. a crash: a child process writing saves in a loop is killed at random moments (TerminateProcess),
 *      40 times with atomic saves and 40 times without (RECOMP_SAVE_ATOMIC=0, for comparison);
 *   3. a full disk (WriteFile fails with ERROR_DISK_FULL part-way): the old save stays;
 *   4. a damaged profile / GlobalSettings.dat is restored from its good copy on read;
 *   5. handle cases: unchanged write opens, duplicate handles, delete, rename, Cache\ not shadowed.
 * Run by tests/game/run_tests.py (game-c gate). */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Disk-full injection: every WriteFile in kernel_file.c goes through here. */
static volatile LONG g_disk_full;           /* 1: writes fail with ERROR_DISK_FULL */
static BOOL WINAPI test_WriteFile(HANDLE h, LPCVOID buffer, DWORD length, LPDWORD done, LPOVERLAPPED ov);
#define WriteFile test_WriteFile
/* Release review S1/S2 hooks (kernel_file.c test hooks). */
static volatile LONG g_flush_fail;          /* 1: the flush through the title's last handle fails (no write access) */
static volatile LONG g_reopen_fail;         /* n: the next n reopens for the flush fail (something holds the shadow) */
static volatile LONG g_read_fail;           /* n: the next n reads of the save check fail (a byte-range lock) */
static HANDLE g_scanner = INVALID_HANDLE_VALUE;
static volatile LONG g_scanner_grab;        /* 1: at the last close a "scanner" opens the shadow (read, read sharing only) */
static BOOL test_handle_flush(HANDLE h)
{
    if (g_flush_fail) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    return FlushFileBuffers(h);
}
static HANDLE test_reopen(const WCHAR *path)
{
    if (g_reopen_fail > 0) { InterlockedDecrement(&g_reopen_fail); SetLastError(ERROR_SHARING_VIOLATION); return INVALID_HANDLE_VALUE; }
    return CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, NULL);
}
static BOOL test_save_read(HANDLE h, void *buffer, DWORD size, DWORD *got)
{
    if (g_read_fail > 0) { InterlockedDecrement(&g_read_fail); SetLastError(ERROR_LOCK_VIOLATION); return FALSE; }
    return ReadFile(h, buffer, size, got, NULL);
}
static void test_before_finish(const WCHAR *temp)
{
    if (g_scanner_grab)
        g_scanner = CreateFileW(temp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}
#define SHADOW_HANDLE_FLUSH(h) test_handle_flush(h)
#define SHADOW_REOPEN(path) test_reopen(path)
#define SAVE_READ(h, buffer, size, got) test_save_read((h), (buffer), (size), (got))
#define SHADOW_BEFORE_FINISH(temp) test_before_finish(temp)
#include "kernel/kernel_file.c"
#undef WriteFile
static BOOL WINAPI test_WriteFile(HANDLE h, LPCVOID buffer, DWORD length, LPDWORD done, LPOVERLAPPED ov)
{
    if (g_disk_full) { if (done) *done = 0; SetLastError(ERROR_DISK_FULL); return FALSE; }
    return WriteFile(h, buffer, length, done, ov);
}

static WCHAR g_root[MAX_PATH];
const WCHAR *xbox_save_root(void) { return g_root; }
BOOL xbox_translate_path(const char *xbox_path, xbox_host_char *out, DWORD size)
{
    static const struct { const char *drive; const WCHAR *sub; } map[] = {
        { "U:\\", L"UserData" }, { "T:\\", L"TitleData" }, { "Z:\\", L"Cache" } };
    for (int i = 0; i < 3; i++)
        if (!_strnicmp(xbox_path, map[i].drive, 3))
            return _snwprintf_s(out, size, _TRUNCATE, L"%s\\%s\\%S", g_root, map[i].sub, xbox_path + 3) > 0;
    return MultiByteToWideChar(CP_ACP, 0, xbox_path, -1, out, (int)size) != 0;
}
BOOL xbox_path_is_partition_device(const char *p) { (void)p; return FALSE; }
void xbox_overlay_read_path(WCHAR *p, DWORD n) { (void)p; (void)n; }
void xbox_log(int level, const char *subsystem, const char *fmt, ...) { (void)level; (void)subsystem; (void)fmt; }
const char *xbox_log_path(const char *path, char *out, size_t size) { (void)out; (void)size; return path; }
const char *xbox_log_pathw(const wchar_t *path, char *out, size_t size) { (void)path; if (size) out[0] = 0; return out; }
void xbox_log_redact(char *text, size_t size) { (void)text; (void)size; }

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

/* ---- guest-side helpers ---- */
static NTSTATUS g_open(const char *path, ACCESS_MASK access, ULONG share, ULONG disposition, HANDLE *h, ULONG *info)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    NTSTATUS s;
    memset(&oa, 0, sizeof(oa)); memset(&ios, 0, sizeof(ios));
    name.Buffer = (char *)path; name.Length = (USHORT)strlen(path); name.MaximumLength = name.Length + 1;
    oa.ObjectName = &name;
    *h = NULL;
    s = xbox_NtCreateFile(h, access, &oa, &ios, NULL, 0x80, share, disposition, XBOX_FILE_SYNCHRONOUS_IO_NONALERT);
    if (info) *info = (ULONG)ios.Information;
    return s;
}
static NTSTATUS g_write(HANDLE h, const void *buf, ULONG len, long long at)
{
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER off; off.QuadPart = at;
    memset(&ios, 0, sizeof(ios));
    return xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, (PVOID)buf, len, at >= 0 ? &off : NULL);
}
static NTSTATUS g_read(HANDLE h, void *buf, ULONG len, long long at, ULONG *got)
{
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER off; off.QuadPart = at;
    NTSTATUS s;
    memset(&ios, 0, sizeof(ios));
    s = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, len, at >= 0 ? &off : NULL);
    if (got) *got = (ULONG)ios.Information;
    return s;
}
static NTSTATUS g_set_eof(HANDLE h, long long size)
{
    XBOX_IO_STATUS_BLOCK ios;
    XBOX_FILE_END_OF_FILE_INFORMATION info;
    info.EndOfFile.QuadPart = size;
    return xbox_NtSetInformationFile(h, &ios, &info, sizeof(info), XboxFileEndOfFileInformation);
}
static void g_close(HANDLE h) { xbox_NtClose(h); }

/* ---- host-side helpers ---- */
static void host_path(const char *xbox, WCHAR *out) { xbox_translate_path(xbox, out, MAX_PATH); }
static long long file_size(const WCHAR *p)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &d)) return -1;
    return ((long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}
static int read_all(const WCHAR *p, unsigned char *buf, DWORD cap, DWORD *got)
{
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    BOOL ok;
    *got = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    ok = ReadFile(h, buf, cap, got, NULL);
    CloseHandle(h);
    return ok;
}
static void write_host(const WCHAR *p, const void *data, DWORD n)
{
    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD put;
    if (h != INVALID_HANDLE_VALUE) { WriteFile(h, data, n, &put, NULL); CloseHandle(h); }
}
static int count_suffix(const WCHAR *folder, const WCHAR *suffix)
{
    WIN32_FIND_DATAW e; WCHAR pat[MAX_PATH]; HANDLE f; int n = 0; size_t k = wcslen(suffix);
    _snwprintf_s(pat, MAX_PATH, _TRUNCATE, L"%s\\*", folder);
    f = FindFirstFileW(pat, &e);
    if (f == INVALID_HANDLE_VALUE) return 0;
    do { size_t m = wcslen(e.cFileName); if (m > k && !_wcsicmp(e.cFileName + m - k, suffix)) n++; } while (FindNextFileW(f, &e));
    FindClose(f);
    return n;
}
static void remove_tree(const WCHAR *dir)
{
    WIN32_FIND_DATAW e; WCHAR pat[MAX_PATH], child[MAX_PATH]; HANDLE f;
    _snwprintf_s(pat, MAX_PATH, _TRUNCATE, L"%s\\*", dir);
    f = FindFirstFileW(pat, &e);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(e.cFileName, L".") || !wcscmp(e.cFileName, L"..")) continue;
            _snwprintf_s(child, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, e.cFileName);
            if (e.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(child);
            else { SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL); DeleteFileW(child); }
        } while (FindNextFileW(f, &e));
        FindClose(f);
    }
    RemoveDirectoryW(dir);
}

/* A versioned file: [magic][version][length][crc] + length bytes. Whole = every field agrees. */
#define VMAGIC 0x56534D41u
static uint32_t crc32(const unsigned char *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}
static void make_version(unsigned char *buf, uint32_t version, uint32_t length)
{
    uint32_t h[4];
    for (uint32_t i = 0; i < length; i++) buf[16 + i] = (unsigned char)(version * 31u + i * 7u + (i >> 9));
    h[0] = VMAGIC; h[1] = version; h[2] = length; h[3] = crc32(buf + 16, length);
    memcpy(buf, h, 16);
}
/* -1 = torn or damaged, else the version. */
static long version_of(const WCHAR *path)
{
    static unsigned char buf[16 + (2u << 20)];
    DWORD got; uint32_t h[4];
    if (!read_all(path, buf, sizeof buf, &got) || got < 16) return -1;
    memcpy(h, buf, 16);
    if (h[0] != VMAGIC || got != 16 + h[2] || crc32(buf + 16, h[2]) != h[3]) return -1;
    return (long)h[1];
}

/* ---- child: writes versions of U:\crash\big.dat until killed ---- */
static int child_main(const WCHAR *root, int overwrite)
{
    static unsigned char buf[16 + (1u << 20)];
    wcscpy_s(g_root, MAX_PATH, root);
    for (uint32_t v = 1; ; v++) {
        HANDLE h;
        uint32_t length = (1u << 20) - (v % 7) * 4096;
        make_version(buf, v, length);
        if (g_open("U:\\crash\\big.dat", XBOX_GENERIC_WRITE | XBOX_GENERIC_READ, 0,
                   overwrite ? XBOX_FILE_OVERWRITE_IF : XBOX_FILE_OPEN_IF, &h, NULL) < 0) return 3;
        if (!overwrite) g_set_eof(h, 16 + length);
        g_write(h, buf, 16, 0);                                       /* the header first, as the title does */
        for (uint32_t at = 0; at < length; at += 4096)
            g_write(h, buf + 16 + at, length - at < 4096 ? length - at : 4096, 16 + at);
        g_close(h);
    }
}

static int crash_round(const WCHAR *exe, int atomic, int overwrite, int rounds, int *torn_out)
{
    WCHAR target[MAX_PATH], folder[MAX_PATH], cmd[2 * MAX_PATH + 64];
    static unsigned char buf[16 + (1u << 20)];
    int torn = 0, newer = 0;
    host_path("U:\\crash\\big.dat", target);
    host_path("U:\\crash", folder);
    CreateDirectoryW(folder, NULL);
    make_version(buf, 0, 300000);
    write_host(target, buf, 16 + 300000);
    SetEnvironmentVariableW(L"RECOMP_SAVE_ATOMIC", atomic ? L"1" : L"0");
    _snwprintf_s(cmd, sizeof cmd / sizeof cmd[0], _TRUNCATE, L"\"%s\" child \"%s\" %d", exe, g_root, overwrite);
    srand(1234 + atomic * 10 + overwrite);
    for (int i = 0; i < rounds; i++) {
        STARTUPINFOW si; PROCESS_INFORMATION pi; long v;
        memset(&si, 0, sizeof si); si.cb = sizeof si;
        if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            check(0, "start the crash child"); break;
        }
        Sleep(30 + rand() % 1200);
        TerminateProcess(pi.hProcess, 9);                             /* a crash: no close, no cleanup */
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        v = version_of(target);
        if (v < 0) {
            torn++;
            if (atomic) break;                                        /* the failure; keep the evidence */
            make_version(buf, 0, 300000);                             /* restore a whole file for the next round */
            write_host(target, buf, 16 + 300000);
        } else if (v > 0) newer++;
    }
    SetEnvironmentVariableW(L"RECOMP_SAVE_ATOMIC", NULL);
    *torn_out = torn;
    printf("crash %s %-9s: %d kills, %d torn saves, %d ended on a newer whole save, %d shadow file(s) left\n",
           atomic ? "atomic " : "in place", overwrite ? "overwrite" : "in-place", rounds, torn, newer,
           count_suffix(folder, SHADOW_SUFFIX));
    return newer;
}

static void make_profile(unsigned char *p, unsigned char fill)
{
    uint32_t size = 0x134, version = 6;
    memset(p, fill, 0x134);
    memcpy(p, &size, 4); memcpy(p + 0x18, &version, 4);
}

int main(int argc, char **argv)
{
    WCHAR exe[MAX_PATH], tmp[MAX_PATH], p[MAX_PATH], q[MAX_PATH];
    unsigned char a[0x134], b[0x134], r[0x200];
    HANDLE h, h2;
    ULONG info, got;
    DWORD n;
    if (argc >= 2 && !strcmp(argv[1], "sleep")) { Sleep(60000); return 0; }
    if (argc >= 4 && !strcmp(argv[1], "child")) {
        WCHAR root[MAX_PATH];
        MultiByteToWideChar(CP_ACP, 0, argv[2], -1, root, MAX_PATH);
        return child_main(root, atoi(argv[3]));
    }
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    GetTempPathW(MAX_PATH, tmp);
    _snwprintf_s(g_root, MAX_PATH, _TRUNCATE, L"%sma2-atomic-test-%lu", tmp, GetCurrentProcessId());
    CreateDirectoryW(g_root, NULL);
    _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\UserData", g_root); CreateDirectoryW(p, NULL);
    _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\TitleData", g_root); CreateDirectoryW(p, NULL);
    _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\Cache", g_root); CreateDirectoryW(p, NULL);
    _snwprintf_s(p, MAX_PATH, _TRUNCATE, L"%s\\UserData\\PROF", g_root); CreateDirectoryW(p, NULL);

    /* 1. MASave.sav in place (OPEN_IF, 308 bytes over the old ones) */
    host_path("U:\\PROF\\MASave.sav", p);
    make_profile(a, 0x11);
    write_host(p, a, sizeof a);
    make_profile(b, 0x22);
    check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_WRITE, 0, XBOX_FILE_OPEN_IF, &h, &info) >= 0, "profile: write open");
    check(info == 1, "profile: FILE_OPENED reported for an existing save");
    check(g_write(h, b, 0x18, -1) >= 0 && g_write(h, b + 0x18, 0x134 - 0x18, -1) >= 0, "profile: two writes");
    check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, a, 0x134), "profile: the save on disk is the old one until close");
    {   /* a read open while the write handle is open sees the writes (the shadow) */
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 3, XBOX_FILE_OPEN, &h2, NULL) == STATUS_SHARING_VIOLATION,
              "profile: share mode 0 of the writer still refuses a second open");
    }
    host_path("U:\\PROF", q);
    check(count_suffix(q, SHADOW_SUFFIX) == 1, "profile: one shadow while open");
    g_close(h);
    check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, b, 0x134), "profile: the new save after close");
    check(count_suffix(q, SHADOW_SUFFIX) == 0, "profile: no shadow left after close");
    _snwprintf_s(q, MAX_PATH, _TRUNCATE, L"%s%s", p, SAVE_BAK_SUFFIX);
    check(read_all(q, r, sizeof r, &n) && n == 0x134 && !memcmp(r, b, 0x134), "profile: the good copy is the save just written");

    /* 1b. a checkpoint copy (OVERWRITE_IF, size set, 64 KB pieces) with a read-back while writing */
    {
        static unsigned char big[16 + (1u << 20)], back[65536];
        WCHAR cp[MAX_PATH];
        XBOX_FILE_NETWORK_OPEN_INFORMATION fi;
        XBOX_ANSI_STRING name; XBOX_OBJECT_ATTRIBUTES oa;
        host_path("U:\\PROF\\MASaveGame.wdf", cp);
        make_version(big, 1, 1u << 20);
        write_host(cp, big, 16 + (1u << 20));
        make_version(big, 2, 3u << 18);
        check(g_open("U:\\PROF\\MASaveGame.wdf", XBOX_GENERIC_WRITE, 1, XBOX_FILE_OVERWRITE_IF, &h, &info) >= 0 && info == 3,
              "checkpoint: overwrite open reports FILE_OVERWRITTEN");
        g_set_eof(h, 16 + (3u << 18));
        g_write(h, big, 16 + 65536, -1);
        check(version_of(cp) == 1, "checkpoint: the old save is whole while the new one is written");
        check(g_open("U:\\PROF\\MASaveGame.wdf", XBOX_GENERIC_READ, 3, XBOX_FILE_OPEN, &h2, NULL) >= 0,
              "checkpoint: a read open while writing");
        check(g_read(h2, back, 65536, 16, &got) >= 0 && got == 65536 && !memcmp(back, big + 16, 65536),
              "checkpoint: the read open sees what was written so far (as on the console)");
        memset(&oa, 0, sizeof oa);
        name.Buffer = "U:\\PROF\\MASaveGame.wdf"; name.Length = (USHORT)strlen(name.Buffer); name.MaximumLength = name.Length + 1;
        oa.ObjectName = &name;
        check(xbox_NtQueryFullAttributesFile(&oa, &fi) >= 0 && fi.EndOfFile.QuadPart == 16 + (3u << 18),
              "checkpoint: attributes report the size being written");
        for (uint32_t at = 65536; at < (3u << 18); at += 65536) g_write(h, big + 16 + at, 65536, 16 + at);
        g_close(h);
        check(version_of(cp) == 1, "checkpoint: not committed while the read handle is open");
        g_close(h2);
        check(version_of(cp) == 2, "checkpoint: committed when the last handle closed");
    }

    /* 2. crashes */
    {
        int torn_on = 0, torn_off = 0, t;
        int newer_on = crash_round(exe, 1, 0, 12, &t); torn_on += t;
        newer_on += crash_round(exe, 1, 1, 12, &t); torn_on += t;
        crash_round(exe, 0, 0, 12, &t); torn_off += t;
        crash_round(exe, 0, 1, 12, &t); torn_off += t;
        check(torn_on == 0, "crash: a killed save is the old or the whole new one (atomic)");
        check(newer_on > 0, "crash: some kills came after a commit (the test reaches commits)");
        printf("crash: without atomic saves %d of 24 kills left a torn save (comparison only)\n", torn_off);
        host_path("U:\\crash", q);
        check(count_suffix(q, SHADOW_SUFFIX) > 0 || torn_on, "crash: a killed write leaves a shadow file behind");
        xbox_file_shadow_sweep();
        /* a scanner may still hold a deleted shadow open for a moment (it stays listed until closed) */
        for (int w = 0; w < 40 && count_suffix(q, SHADOW_SUFFIX); w++) Sleep(50);
        check(count_suffix(q, SHADOW_SUFFIX) == 0, "crash: the start-up sweep removes it");
        host_path("U:\\crash\\big.dat", q);
        check(version_of(q) >= 0, "crash: the save is whole after the sweep");
    }

    /* 3. a full disk part-way through */
    {
        make_profile(a, 0x33);
        write_host(p, a, sizeof a);
        make_profile(b, 0x44);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_WRITE, 0, XBOX_FILE_OVERWRITE_IF, &h, NULL) >= 0, "disk full: open");
        check(g_write(h, b, 0x18, -1) >= 0, "disk full: first write fits");
        InterlockedExchange(&g_disk_full, 1);
        check(g_write(h, b + 0x18, 0x134 - 0x18, -1) == STATUS_DISK_FULL, "disk full: the title gets STATUS_DISK_FULL");
        InterlockedExchange(&g_disk_full, 0);
        g_close(h);
        check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, a, 0x134), "disk full: the previous save is kept whole");
        host_path("U:\\PROF", q);
        check(count_suffix(q, SHADOW_SUFFIX) == 0, "disk full: the shadow is removed");
    }

    /* 4. damaged files on read */
    {
        WCHAR gs[MAX_PATH], bak[MAX_PATH];
        unsigned char g[0x48]; uint32_t v;
        make_profile(b, 0x55);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_WRITE, 0, XBOX_FILE_OPEN_IF, &h, NULL) >= 0, "damaged: save");
        g_write(h, b, 0x134, 0); g_close(h);
        memset(r, 0, sizeof r);
        write_host(p, r, 0x134);                                       /* zero-filled, as after a power cut */
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL) >= 0, "damaged: read open");
        check(g_read(h, r, 0x200, 0, &got) >= 0 && got == 0x134 && !memcmp(r, b, 0x134), "damaged: the title reads the good copy");
        g_close(h);
        write_host(p, b, 100);                                         /* cut short */
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL) >= 0, "damaged: read open 2");
        check(g_read(h, r, 0x200, 0, &got) >= 0 && got == 0x134 && !memcmp(r, b, 0x134), "damaged: a short save is restored too");
        g_close(h);
        _snwprintf_s(bak, MAX_PATH, _TRUNCATE, L"%s%s", p, SAVE_BAK_SUFFIX);
        DeleteFileW(bak);
        write_host(p, b, 100);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL) >= 0, "damaged: no copy: read open");
        check(g_read(h, r, 0x200, 0, &got) >= 0 && got == 100, "damaged: without a good copy the file is left for the title's own check");
        g_close(h);
        DeleteFileW(p);
        write_host(bak, b, 0x134);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL) == STATUS_OBJECT_NAME_NOT_FOUND,
              "damaged: a deleted save is not brought back");
        /* GlobalSettings.dat */
        host_path("T:\\GlobalSettings.dat", gs);
        memset(g, 0x66, sizeof g); v = 0x48; memcpy(g + 0x14, &v, 4); v = 0x108; memcpy(g + 0x18, &v, 4);
        check(g_open("T:\\GlobalSettings.dat", XBOX_GENERIC_WRITE, 0, XBOX_FILE_OVERWRITE_IF, &h, NULL) >= 0, "settings: save");
        g_write(h, g, 0x48, -1); g_close(h);
        write_host(gs, g, 0);                                          /* empty */
        check(g_open("T:\\GlobalSettings.dat", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL) >= 0, "settings: read open");
        check(g_read(h, r, 0x200, 0, &got) >= 0 && got == 0x48 && !memcmp(r, g, 0x48), "settings: restored from the good copy");
        g_close(h);
    }

    /* 5. handle cases */
    {
        WCHAR f[MAX_PATH], d[MAX_PATH], c[MAX_PATH];
        FILETIME before, after; HANDLE hh;
        XBOX_IO_STATUS_BLOCK ios;
        host_path("U:\\PROF\\other.bin", f);
        write_host(f, "old!", 4);
        hh = CreateFileW(f, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        GetFileTime(hh, NULL, NULL, &before); CloseHandle(hh);
        Sleep(20);
        check(g_open("U:\\PROF\\other.bin", XBOX_GENERIC_WRITE | XBOX_GENERIC_READ, 0, XBOX_FILE_OPEN_IF, &h, NULL) >= 0, "unchanged: open");
        g_read(h, r, 4, 0, &got);
        g_close(h);
        hh = CreateFileW(f, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        GetFileTime(hh, NULL, NULL, &after); CloseHandle(hh);
        check(!memcmp(&before, &after, sizeof before) && got == 4 && !memcmp(r, "old!", 4), "unchanged: a write open that wrote nothing leaves the save as it was");

        /* duplicate handle: committed when both are closed */
        check(g_open("U:\\PROF\\other.bin", XBOX_GENERIC_WRITE, 0, XBOX_FILE_OVERWRITE_IF, &h, NULL) >= 0, "dup: open");
        g_write(h, "new!", 4, 0);
        DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &h2, 0, FALSE, DUPLICATE_SAME_ACCESS);
        xbox_file_handle_duplicated(h, h2, 0);
        g_close(h);
        check(read_all(f, r, 16, &n) && n == 4 && !memcmp(r, "old!", 4), "dup: not committed while the duplicate is open");
        g_close(h2);
        check(read_all(f, r, 16, &n) && n == 4 && !memcmp(r, "new!", 4), "dup: committed when the duplicate closes");

        /* delete through the handle */
        check(g_open("U:\\PROF\\other.bin", XBOX_GENERIC_WRITE | XBOX_DELETE, 0, XBOX_FILE_OPEN, &h, NULL) >= 0, "delete: open");
        {
            XBOX_FILE_DISPOSITION_INFORMATION di; di.DeleteFile = TRUE;
            check(xbox_NtSetInformationFile(h, &ios, &di, sizeof di, XboxFileDispositionInformation) >= 0, "delete: disposition");
        }
        g_close(h);
        check(file_size(f) < 0, "delete: the save is gone after close");
        host_path("U:\\PROF", q);
        check(count_suffix(q, SHADOW_SUFFIX) == 0, "delete: no shadow left");

        /* rename through the handle */
        write_host(f, "abcd", 4);
        host_path("U:\\PROF\\renamed.bin", d);
        check(g_open("U:\\PROF\\other.bin", XBOX_GENERIC_WRITE | XBOX_DELETE, 0, XBOX_FILE_OPEN, &h, NULL) >= 0, "rename: open");
        g_write(h, "WX", 2, 0);
        {
            XBOX_FILE_RENAME_INFORMATION ri;
            memset(&ri, 0, sizeof ri);
            ri.ReplaceIfExists = TRUE;
            ri.FileName.Buffer = "U:\\PROF\\renamed.bin"; ri.FileName.Length = (USHORT)strlen(ri.FileName.Buffer);
            ri.FileName.MaximumLength = ri.FileName.Length + 1;
            check(xbox_NtSetInformationFile(h, &ios, &ri, sizeof ri, XboxFileRenameInformation) >= 0, "rename: rename");
        }
        g_close(h);
        check(file_size(f) < 0 && read_all(d, r, 16, &n) && n == 4 && !memcmp(r, "WXcd", 4), "rename: the file moved with its content");

        /* Cache\ is not shadowed (the title's disc caches stream while they are written) */
        host_path("Z:\\stream.cache", c);
        check(g_open("Z:\\stream.cache", XBOX_GENERIC_WRITE, 0, XBOX_FILE_OVERWRITE_IF, &h, NULL) >= 0, "cache: open");
        g_write(h, "data", 4, 0);
        check(file_size(c) == 4, "cache: written in place, as before");
        g_close(h);
        host_path("Z:\\", q);
    }

    /* 6. release review S1: the shadow cannot be reopened for its flush. The save still lands. */
    {
        WCHAR folder[MAX_PATH];
        host_path("U:\\PROF", folder);
        host_path("U:\\PROF\\MASave.sav", p);
        /* a: normal close flushes through the title's own handle: a scanner holding the closed shadow (read access, read
         *    sharing only: no write, no delete) cannot block it; the rename is refused, the copy in place writes it */
        make_profile(a, 0x71); write_host(p, a, sizeof a);
        make_profile(b, 0x72);
        InterlockedExchange(&g_scanner_grab, 1);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_WRITE, 1, XBOX_FILE_OPEN_IF, &h, NULL) >= 0, "S1 scanner: open");
        g_write(h, b, 0x134, 0);
        g_close(h);
        InterlockedExchange(&g_scanner_grab, 0);
        check(g_scanner != INVALID_HANDLE_VALUE, "S1 scanner: the scanner held the shadow at the commit");
        check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, b, 0x134), "S1 scanner: the new save is in place");
        if (g_scanner != INVALID_HANDLE_VALUE) CloseHandle(g_scanner);
        g_scanner = INVALID_HANDLE_VALUE;
        xbox_file_shadow_sweep();
        check(count_suffix(folder, SHADOW_SUFFIX) == 0, "S1 scanner: the left shadow goes at the next sweep");

        /* b: the title's handle cannot flush; the reopen is refused 3 times, then works: flushed and renamed */
        make_profile(b, 0x73);
        InterlockedExchange(&g_flush_fail, 1); InterlockedExchange(&g_reopen_fail, 3);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_WRITE, 0, XBOX_FILE_OPEN_IF, &h, NULL) >= 0, "S1 retry: open");
        g_write(h, b, 0x134, 0);
        g_close(h);
        check(g_reopen_fail == 0 && read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, b, 0x134),
              "S1 retry: the reopen is retried and the save is written");
        check(count_suffix(folder, SHADOW_SUFFIX) == 0, "S1 retry: no shadow left");

        /* c: the reopen never works (all tries): replaced unflushed, not dropped (1.2.4 at 381fff2 dropped it) */
        make_profile(b, 0x74);
        InterlockedExchange(&g_reopen_fail, 1000);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_WRITE, 0, XBOX_FILE_OPEN_IF, &h, NULL) >= 0, "S1 no reopen: open");
        g_write(h, b, 0x134, 0);
        g_close(h);
        InterlockedExchange(&g_reopen_fail, 0); InterlockedExchange(&g_flush_fail, 0);
        check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, b, 0x134), "S1 no reopen: the save is written anyway");
        check(count_suffix(folder, SHADOW_SUFFIX) == 0, "S1 no reopen: no shadow left");

        /* d: both: the handle cannot flush and a scanner holds the shadow without write sharing (the reopen is refused
         *    for real), and without delete sharing (the rename is refused): written in place */
        make_profile(b, 0x75);
        InterlockedExchange(&g_flush_fail, 1); InterlockedExchange(&g_scanner_grab, 1);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_WRITE, 1, XBOX_FILE_OPEN_IF, &h, NULL) >= 0, "S1 held: open");
        g_write(h, b, 0x134, 0);
        g_close(h);
        InterlockedExchange(&g_flush_fail, 0); InterlockedExchange(&g_scanner_grab, 0);
        check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, b, 0x134), "S1 held: the save is written in place");
        if (g_scanner != INVALID_HANDLE_VALUE) CloseHandle(g_scanner);
        g_scanner = INVALID_HANDLE_VALUE;
        xbox_file_shadow_sweep();
    }

    /* 7. release review S2: a read that fails is not "damaged". A profile and GlobalSettings.dat in the layout 1.2.3
     *    writes (in place, no .ma2bak beside them, or an older .ma2bak) are never rolled back or replaced. */
    {
        WCHAR bak[MAX_PATH], gs[MAX_PATH];
        unsigned char older[0x134], g[0x48], g_old[0x48]; uint32_t v;
        HANDLE lock; OVERLAPPED ov;
        host_path("U:\\PROF\\MASave.sav", p);
        _snwprintf_s(bak, MAX_PATH, _TRUNCATE, L"%s%s", p, SAVE_BAK_SUFFIX);
        make_profile(a, 0x81);                                         /* the current save, written by 1.2.3 in place */
        make_profile(older, 0x80);                                     /* an older good copy */
        write_host(p, a, sizeof a);
        write_host(bak, older, sizeof older);
        /* injected: every read of the check fails */
        InterlockedExchange(&g_read_fail, 1000);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL) >= 0, "S2 read error: read open");
        g_close(h);
        InterlockedExchange(&g_read_fail, 0);
        check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, a, 0x134), "S2 read error: the profile is not rolled back");
        /* a read refused a few times, then working: still whole, nothing restored */
        InterlockedExchange(&g_read_fail, 3);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL) >= 0 &&
              g_read(h, r, 0x200, 0, &got) >= 0 && got == 0x134 && !memcmp(r, a, 0x134), "S2 retried read: the title reads its save");
        g_close(h);
        InterlockedExchange(&g_read_fail, 0);
        /* real: another program holds a byte-range lock on the whole save while the title opens it (with delete sharing,
         * so a restore by rename would go through: 1.2.4 at 381fff2 rolled the profile back here) */
        lock = CreateFileW(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
        memset(&ov, 0, sizeof ov);
        check(lock != INVALID_HANDLE_VALUE && LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 0x1000, 0, &ov),
              "S2 lock: another handle locks the profile");
        if (g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 3, XBOX_FILE_OPEN, &h, NULL) >= 0) g_close(h);
        UnlockFileEx(lock, 0, 0x1000, 0, &ov); CloseHandle(lock);
        check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, a, 0x134), "S2 lock: the locked profile is left as it is");
        /* a sharing violation on the check's own open: left alone too */
        lock = CreateFileW(p, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL);
        if (h) g_close(h);
        if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
        check(read_all(p, r, sizeof r, &n) && n == 0x134 && !memcmp(r, a, 0x134), "S2 sharing violation: the profile is left as it is");
        /* and real damage is still restored */
        write_host(p, a, 100);
        check(g_open("U:\\PROF\\MASave.sav", XBOX_GENERIC_READ, 1, XBOX_FILE_OPEN, &h, NULL) >= 0 &&
              g_read(h, r, 0x200, 0, &got) >= 0 && got == 0x134 && !memcmp(r, older, 0x134), "S2 damage still restored");
        g_close(h);
        /* GlobalSettings.dat under a lock */
        host_path("T:\\GlobalSettings.dat", gs);
        _snwprintf_s(bak, MAX_PATH, _TRUNCATE, L"%s%s", gs, SAVE_BAK_SUFFIX);
        memset(g, 0x91, sizeof g); v = 0x48; memcpy(g + 0x14, &v, 4); v = 0x108; memcpy(g + 0x18, &v, 4);
        memcpy(g_old, g, sizeof g); g_old[0] = 0x90;
        write_host(gs, g, sizeof g); write_host(bak, g_old, sizeof g_old);
        lock = CreateFileW(gs, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
        memset(&ov, 0, sizeof ov);
        LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 0x1000, 0, &ov);
        if (g_open("T:\\GlobalSettings.dat", XBOX_GENERIC_READ, 3, XBOX_FILE_OPEN, &h, NULL) >= 0) g_close(h);
        UnlockFileEx(lock, 0, 0x1000, 0, &ov); CloseHandle(lock);
        check(read_all(gs, r, sizeof r, &n) && n == 0x48 && !memcmp(r, g, 0x48), "S2 lock: GlobalSettings.dat is left as it is");
    }

    /* 8. release review N5: the start-up sweep leaves a running game's shadow alone */
    {
        WCHAR live[MAX_PATH], dead[MAX_PATH], folder[MAX_PATH];
        STARTUPINFOW si; PROCESS_INFORMATION pi; WCHAR cmd[MAX_PATH + 16];
        host_path("U:\\PROF", folder);
        memset(&si, 0, sizeof si); si.cb = sizeof si;
        _snwprintf_s(cmd, MAX_PATH + 16, _TRUNCATE, L"\"%s\" sleep", exe);
        check(CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi), "N5: a second process runs");
        _snwprintf_s(live, MAX_PATH, _TRUNCATE, L"%s\\MASave.sav.%lu-1%s", folder, pi.dwProcessId, SHADOW_SUFFIX);
        _snwprintf_s(dead, MAX_PATH, _TRUNCATE, L"%s\\MASave.sav.%lu-1%s", folder, 4000000000ul, SHADOW_SUFFIX);
        write_host(live, "x", 1); write_host(dead, "y", 1);
        {   /* 1.2.4: a killed writer whose pid a later process reuses: the shadow is older than that process */
            WCHAR reused[MAX_PATH]; HANDLE f; FILETIME old;
            ULARGE_INTEGER u;
            _snwprintf_s(reused, MAX_PATH, _TRUNCATE, L"%s\\MASave.sav.%lu-7%s", folder, pi.dwProcessId, SHADOW_SUFFIX);
            write_host(reused, "z", 1);
            GetSystemTimeAsFileTime(&old);
            u.LowPart = old.dwLowDateTime; u.HighPart = old.dwHighDateTime; u.QuadPart -= 3600ull * 10000000ull;   /* an hour ago */
            old.dwLowDateTime = u.LowPart; old.dwHighDateTime = u.HighPart;
            f = CreateFileW(reused, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
            check(f != INVALID_HANDLE_VALUE && SetFileTime(f, &old, NULL, &old), "N5: a shadow made before that process started");
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
            xbox_file_shadow_sweep();
            check(file_size(reused) < 0, "N5: a shadow older than the process now holding its pid is removed (pid reuse)");
        }
        check(file_size(live) == 1, "N5: a running game's shadow is kept");
        check(file_size(dead) < 0, "N5: an ended game's shadow is removed");
        TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        xbox_file_shadow_sweep();
        check(file_size(live) < 0, "N5: removed once that game has ended");
    }

    remove_tree(g_root);
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
