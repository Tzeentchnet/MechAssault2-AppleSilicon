/* File system and I/O: Xbox path translation (drive letters, device paths,
 * casing, separators, symbolic links, over-long paths), and NtCreateFile /
 * NtReadFile / NtWriteFile / NtQuery|SetInformationFile through the bridges,
 * including offsets past 4 GB on a sparse file and a handle closed while
 * another thread is reading from it.
 *
 * Works in %RT_TEST_DIR% (or %TEMP%)\file_test\{game,save}. */
#define RT_GUEST_MEMORY
#include "kernel/xbox_memory_layout.c"
#include "kernel/kernel_bridge.c"
#include "rt_test.h"
#include <wchar.h>
#ifndef FSCTL_SET_SPARSE
#define FSCTL_SET_SPARSE 0x000900C4
#endif

#define FILE_OPEN_          1
#define FILE_OPEN_IF_       3
#define FILE_OVERWRITE_IF_  5
#define SYNC_NONALERT       0x20u
#define NON_DIRECTORY       0x40u
#define ACCESS_RW           0xC0100000u     /* GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE */

static WCHAR g_game[MAX_PATH], g_save[MAX_PATH];
static volatile LONG g_invalid_parameter;

static void __cdecl on_invalid_parameter(const wchar_t *e, const wchar_t *f, const wchar_t *file,
                                         unsigned line, uintptr_t r)
{
    (void)e; (void)f; (void)file; (void)line; (void)r;
    InterlockedIncrement(&g_invalid_parameter);
}

/* ---- path translation ---------------------------------------------------- */

static void expect_path(const char *xbox, const WCHAR *base, const WCHAR *rest)
{
    WCHAR got[MAX_PATH], want[MAX_PATH * 2];
    BOOL ok = xbox_translate_path(xbox, got, MAX_PATH);
    if (rest && *rest)
        swprintf(want, MAX_PATH * 2, L"%s\\%s", base, rest);
    else
        swprintf(want, MAX_PATH * 2, L"%s", base);
    CHECK(ok, "%s did not translate", xbox);
    CHECK(ok && _wcsicmp(got, want) == 0, "%s -> %S (want %S)", xbox, ok ? got : L"", want);
}

static void test_paths(void)
{
    WCHAR td[MAX_PATH], ud[MAX_PATH], zd[MAX_PATH], got[MAX_PATH];
    swprintf(td, MAX_PATH, L"%s\\TitleData", g_save);
    swprintf(ud, MAX_PATH, L"%s\\UserData", g_save);
    swprintf(zd, MAX_PATH, L"%s\\Cache", g_save);

    expect_path("D:\\media\\a.bin", g_game, L"media\\a.bin");
    expect_path("d:\\MEDIA\\A.BIN", g_game, L"MEDIA\\A.BIN");          /* any case */
    expect_path("\\??\\D:\\media\\a.bin", g_game, L"media\\a.bin");
    expect_path("\\??\\d:\\media\\a.bin", g_game, L"media\\a.bin");
    expect_path("\\Device\\CdRom0\\media\\a.bin", g_game, L"media\\a.bin");
    expect_path("\\device\\cdrom0\\media\\a.bin", g_game, L"media\\a.bin");
    expect_path("D:\\media/sub/a.bin", g_game, L"media\\sub\\a.bin");   /* forward slashes after the drive */
    expect_path("D:\\\\media\\a.bin", g_game, L"media\\a.bin");          /* doubled separator */
    expect_path("D:\\", g_game, L"");                                   /* the root itself */
    expect_path("T:\\settings.dat", td, L"settings.dat");
    expect_path("\\??\\T:\\settings.dat", td, L"settings.dat");
    expect_path("U:\\save1\\meta.xbx", ud, L"save1\\meta.xbx");
    expect_path("Z:\\cache.bin", zd, L"cache.bin");
    expect_path("\\Device\\Harddisk0\\Partition1\\UDATA\\4d530064\\x", ud, L"4d530064\\x");
    expect_path("\\Device\\Harddisk0\\Partition1\\TDATA\\4d530064\\x", td, L"4d530064\\x");

    /* A prefix match must end at a separator: D:\media is not "Device". */
    CHECK(xbox_translate_path("\\Device\\CdRom0x\\a", got, MAX_PATH) == 0 ||
          _wcsnicmp(got, g_game, wcslen(g_game)) != 0, "\\Device\\CdRom0x matched the CdRom0 rule: %S", got);

    /* A drive letter the title linked for itself (IoCreateSymbolicLink). */
    {
        XBOX_ANSI_STRING link, dev;
        char l[] = "\\??\\W:", d[] = "\\Device\\Harddisk0\\Partition1\\TDATA\\4d530064";
        link.Buffer = l; link.Length = (USHORT)strlen(l); link.MaximumLength = link.Length + 1;
        dev.Buffer = d; dev.Length = (USHORT)strlen(d); dev.MaximumLength = dev.Length + 1;
        CHECK(xbox_IoCreateSymbolicLink(&link, &dev) == 0, "IoCreateSymbolicLink");
        expect_path("W:\\cfg\\a.ini", td, L"4d530064\\cfg\\a.ini");
        expect_path("w:\\cfg\\a.ini", td, L"4d530064\\cfg\\a.ini");
        expect_path("\\??\\W:\\cfg\\a.ini", td, L"4d530064\\cfg\\a.ini");
    }

    /* Over-long paths: no crash, no invalid-parameter abort, no unterminated
     * buffer. A path that cannot fit must fail rather than be truncated into
     * some other file's name. */
    {
        char longp[700];
        int n = sprintf(longp, "D:\\");
        while (n < 600) n += sprintf(longp + n, "abcdefghij\\");
        strcpy(longp + n, "f.bin");
        LONG before = g_invalid_parameter;
        wmemset(got, L'#', MAX_PATH);
        BOOL ok = xbox_translate_path(longp, got, MAX_PATH);
        CHECK(g_invalid_parameter == before, "a %d-char path raised the CRT invalid-parameter handler "
              "(the process would abort)", (int)strlen(longp));
        CHECK(!ok || wmemchr(got, 0, MAX_PATH), "a %d-char path left the output unterminated", (int)strlen(longp));
        CHECK(!ok, "a %d-char path that cannot fit MAX_PATH reported success", (int)strlen(longp));

        /* Remainder fits MAX_PATH on its own, but not after the game dir. */
        n = sprintf(longp, "T:\\");
        while (n < 240) n += sprintf(longp + n, "abcdefghij\\");
        strcpy(longp + n, "f.bin");
        before = g_invalid_parameter;
        ok = xbox_translate_path(longp, got, MAX_PATH);
        CHECK(g_invalid_parameter == before, "a T: path near MAX_PATH raised the invalid-parameter handler");
        CHECK(!ok || wcslen(got) < MAX_PATH, "translation overflowed");

        /* An unrecognised path that does not fit the buffer. */
        n = sprintf(longp, "Q:\\");
        while (n < 600) n += sprintf(longp + n, "abcdefghij\\");
        wmemset(got, L'#', MAX_PATH);
        ok = xbox_translate_path(longp, got, MAX_PATH);
        CHECK(!ok || wmemchr(got, 0, MAX_PATH), "an unrecognised long path left the output unterminated");
    }
}

/* ---- file I/O through the bridges ------------------------------------------ */

static uint32_t make_oa(const char *path)
{
    uint32_t len = (uint32_t)strlen(path);
    uint32_t buf = rt_galloc(len + 1), str = rt_galloc(8), oa = rt_galloc(12);
    memcpy(RT_HOST(buf), path, len + 1);
    RT_MEM16(str) = (uint16_t)len;
    RT_MEM16(str + 2) = (uint16_t)(len + 1);
    RT_MEM32(str + 4) = buf;
    RT_MEM32(oa) = 0;
    RT_MEM32(oa + 4) = str;
    RT_MEM32(oa + 8) = 0x40;     /* OBJ_CASE_INSENSITIVE */
    return oa;
}

static uint32_t open_file(const char *path, uint32_t disposition, uint32_t *status)
{
    uint32_t slot = rt_galloc(4), ios = rt_galloc(8);
    *status = RT_CALL(bridge_NtCreateFile, slot, ACCESS_RW, make_oa(path), ios, 0, 0x80, 7,
                      disposition, SYNC_NONALERT | NON_DIRECTORY);
    return *status ? 0 : RT_MEM32(slot);
}

static uint32_t g_ios, g_off;

static uint32_t rw(void (*fn)(void), uint32_t h, uint32_t buf, uint32_t len, long long off, uint32_t *got)
{
    uint32_t st;
    RT_MEM32(g_off) = (uint32_t)off;
    RT_MEM32(g_off + 4) = (uint32_t)((uint64_t)off >> 32);
    RT_MEM32(g_ios) = 0xDEADBEEFu;
    RT_MEM32(g_ios + 4) = 0xDEADBEEFu;
    st = RT_CALL(fn, h, 0, 0, 0, g_ios, buf, len, off < 0 ? 0 : g_off);
    if (got) *got = RT_MEM32(g_ios + 4);
    CHECK(RT_MEM32(g_ios) == st, "IO_STATUS_BLOCK status 0x%08X, call returned 0x%08X", RT_MEM32(g_ios), st);
    return st;
}

static void test_large_file(void)
{
    uint32_t st, got, h;
    uint32_t buf = rt_galloc(65536), info = rt_galloc(64);
    const long long big = 5LL * 1024 * 1024 * 1024 + 4096 + 123;    /* 5 GB + change */

    h = open_file("T:\\big.bin", FILE_OVERWRITE_IF_, &st);
    CHECK(h && st == 0, "create T:\\big.bin -> 0x%08X", st);
    if (!h) return;
    {   /* sparse, so 5 GB costs nothing */
        DWORD ret;
        CHECK(DeviceIoControl(bridge_resolve_handle(h), FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL),
              "FSCTL_SET_SPARSE failed (%lu)", GetLastError());
    }
    for (uint32_t i = 0; i < 4096; i++)
        RT_MEM8(buf + i) = (uint8_t)(i * 7 + 3);
    st = rw(bridge_NtWriteFile, h, buf, 4096, big, &got);
    CHECK(st == 0 && got == 4096, "write 4096 at 5 GB -> 0x%08X, %u", st, got);

    memset(RT_HOST(buf), 0, 8192);
    st = rw(bridge_NtReadFile, h, buf, 8192, big, &got);
    CHECK(st == 0 && got == 4096, "read 8192 at 5 GB -> 0x%08X, %u (want 4096: short read at EOF)", st, got);
    {
        int bad = 0;
        for (uint32_t i = 0; i < 4096; i++)
            bad += RT_MEM8(buf + i) != (uint8_t)(i * 7 + 3);
        CHECK(bad == 0, "%d bytes read back wrong at 5 GB (offset high part lost?)", bad);
    }
    /* the same bytes must NOT appear at the low 32 bits of the offset */
    st = rw(bridge_NtReadFile, h, buf, 4096, big & 0xFFFFFFFFLL, &got);
    CHECK(st == 0 && got == 4096, "read at the low 32 bits -> 0x%08X", st);
    CHECK(RT_MEM32(buf) == 0 && RT_MEM32(buf + 2048) == 0, "data landed at offset mod 4 GB");

    st = rw(bridge_NtReadFile, h, buf, 4096, big + 4096, &got);
    CHECK(st == 0xC0000011u && got == 0, "read at EOF -> 0x%08X, %u (want STATUS_END_OF_FILE)", st, got);
    st = rw(bridge_NtReadFile, h, buf, 4096, 4LL * 1024 * 1024 * 1024, &got);
    CHECK(st == 0 && got == 4096 && RT_MEM32(buf) == 0, "read in the sparse hole at 4 GB -> 0x%08X", st);

    /* sizes and positions past 4 GB */
    st = RT_CALL(bridge_NtQueryInformationFile, h, g_ios, info, 24, 5 /* Standard */);
    CHECK(st == 0, "FileStandardInformation -> 0x%08X", st);
    {
        uint64_t eof = (uint64_t)RT_MEM32(info + 8) | ((uint64_t)RT_MEM32(info + 12) << 32);
        CHECK(eof == (uint64_t)big + 4096, "EndOfFile %llu (want %llu)", (unsigned long long)eof,
              (unsigned long long)(big + 4096));
    }
    RT_MEM32(info) = (uint32_t)(big - 100);
    RT_MEM32(info + 4) = (uint32_t)((uint64_t)(big - 100) >> 32);
    st = RT_CALL(bridge_NtSetInformationFile, h, g_ios, info, 8, 14 /* Position */);
    CHECK(st == 0, "set FilePositionInformation past 4 GB -> 0x%08X", st);
    st = rw(bridge_NtReadFile, h, buf, 200, -1, &got);     /* at the file pointer */
    CHECK(st == 0 && got == 200 && RT_MEM8(buf + 100) == 3, "sequential read after seek -> 0x%08X %u", st, got);
    RT_MEM32(info) = RT_MEM32(info + 4) = 0;
    st = RT_CALL(bridge_NtQueryInformationFile, h, g_ios, info, 8, 14);
    CHECK(st == 0 && ((uint64_t)RT_MEM32(info) | ((uint64_t)RT_MEM32(info + 4) << 32)) == (uint64_t)big + 100,
          "FilePositionInformation -> 0x%08X %08X%08X", st, RT_MEM32(info + 4), RT_MEM32(info));

    /* a buffer shorter than the class: STATUS_INFO_LENGTH_MISMATCH, and the
     * bytes after the caller's buffer stay untouched */
    memset(RT_HOST(info), 0x5A, 64);
    st = RT_CALL(bridge_NtQueryInformationFile, h, g_ios, info, 8, 5);
    CHECK(st == 0xC0000004u, "FileStandardInformation into 8 bytes -> 0x%08X (want 0xC0000004)", st);
    CHECK(RT_MEM32(info + 8) == 0x5A5A5A5Au && RT_MEM32(info + 16) == 0x5A5A5A5Au,
          "NtQueryInformationFile wrote past an 8-byte guest buffer");

    /* truncate back below 4 GB */
    RT_MEM32(info) = 4096;
    RT_MEM32(info + 4) = 0;
    st = RT_CALL(bridge_NtSetInformationFile, h, g_ios, info, 8, 20 /* EndOfFile */);
    CHECK(st == 0, "set EndOfFile -> 0x%08X", st);
    st = rw(bridge_NtReadFile, h, buf, 16, big, &got);
    CHECK(st == 0xC0000011u, "read past the new EOF -> 0x%08X", st);

    CHECK(RT_CALL(bridge_NtClose, h) == 0, "close");
    st = rw(bridge_NtReadFile, h, buf, 16, 0, &got);
    CHECK((int32_t)st < 0, "read on a closed token -> 0x%08X", st);
}

/* ---- closing a handle while another thread reads it ----------------------- */

struct reader { uint32_t h; int stack; volatile LONG stop; LONG reads, errors; uint32_t buf, ios, off; };

static DWORD WINAPI reader_thread(LPVOID p)
{
    struct reader *r = (struct reader *)p;
    uint32_t buf = r->buf, ios = r->ios, off = r->off;
    g_esp = rt_thread_stack(r->stack);
    while (!r->stop) {
        uint32_t st;
        RT_MEM32(off) = (uint32_t)((r->reads * 65536u) % (4u * 1024 * 1024));
        RT_MEM32(off + 4) = 0;
        st = RT_CALL(bridge_NtReadFile, r->h, 0, 0, 0, ios, buf, 65536, off);
        if (st == 0) r->reads++;
        else r->errors++;
    }
    return 0;
}

static void test_close_during_read(void)
{
    uint32_t st, h, buf = rt_galloc(65536), rbuf[4];
    for (int i = 0; i < 4; i++)
        rbuf[i] = rt_galloc(65536 + 16);
    h = open_file("T:\\stream.bin", FILE_OVERWRITE_IF_, &st);
    CHECK(h, "create stream.bin -> 0x%08X", st);
    if (!h) return;
    for (uint32_t i = 0; i < 65536; i += 4)
        RT_MEM32(buf + i) = i;
    for (int i = 0; i < 64; i++)
        rw(bridge_NtWriteFile, h, buf, 65536, (long long)i * 65536, NULL);

    for (int round = 0; round < 20; round++) {
        struct reader r[4];
        HANDLE th[4];
        if (round) {
            h = open_file("T:\\stream.bin", FILE_OPEN_, &st);
            CHECK(h, "reopen -> 0x%08X", st);
            if (!h) return;
        }
        for (int i = 0; i < 4; i++) {
            memset(&r[i], 0, sizeof(r[i]));
            r[i].h = h;
            r[i].stack = 10 + i;
            r[i].buf = rbuf[i];
            r[i].ios = rbuf[i] + 65536;
            r[i].off = rbuf[i] + 65536 + 8;
            th[i] = CreateThread(NULL, 0, reader_thread, &r[i], 0, NULL);
        }
        Sleep(2 + round % 5);
        CHECK(RT_CALL(bridge_NtClose, h) == 0, "close under readers");
        Sleep(5);
        for (int i = 0; i < 4; i++) {
            r[i].stop = 1;
            CHECK(WaitForSingleObject(th[i], 10000) == WAIT_OBJECT_0, "reader stuck after close");
            CloseHandle(th[i]);
        }
        /* After the close, reads on the stale token fail; they never succeed
         * against some other handle (none was opened meanwhile). */
        st = rw(bridge_NtReadFile, h, buf, 16, 0, NULL);
        CHECK((int32_t)st < 0, "read on the closed token succeeded (0x%08X)", st);
    }
}

/* ---- create dispositions ---------------------------------------------------- */

static void test_dispositions(void)
{
    uint32_t st, h;
    h = open_file("T:\\missing\\nope.bin", FILE_OPEN_, &st);
    CHECK(!h && (st == 0xC000003Au || st == 0xC0000034u), "open in a missing dir -> 0x%08X", st);
    h = open_file("T:\\nope.bin", FILE_OPEN_, &st);
    CHECK(!h && st == 0xC0000034u, "open a missing file -> 0x%08X (want OBJECT_NAME_NOT_FOUND)", st);
    h = open_file("T:\\new.bin", 2 /* FILE_CREATE */, &st);
    CHECK(h && st == 0, "FILE_CREATE -> 0x%08X", st);
    if (h) RT_CALL(bridge_NtClose, h);
    h = open_file("T:\\new.bin", 2, &st);
    CHECK(!h && st == 0xC0000035u, "FILE_CREATE on an existing file -> 0x%08X (want OBJECT_NAME_COLLISION)", st);
    h = open_file("t:\\NEW.BIN", FILE_OPEN_, &st);
    CHECK(h && st == 0, "open with other casing -> 0x%08X", st);
    if (h) RT_CALL(bridge_NtClose, h);
}

static void make_dirs(void)
{
    char base[MAX_PATH], game[MAX_PATH], save[MAX_PATH];
    const char *t = getenv("RT_TEST_DIR");
    if (!t) t = getenv("TEMP");
    snprintf(base, sizeof(base), "%s\\file_test", t ? t : ".");
    snprintf(game, sizeof(game), "%s\\game", base);
    snprintf(save, sizeof(save), "%s\\save", base);
    CreateDirectoryA(base, NULL);
    CreateDirectoryA(game, NULL);
    CreateDirectoryA(save, NULL);
    {   /* files a previous run left behind */
        char stale[MAX_PATH];
        snprintf(stale, sizeof(stale), "%s\\TitleData\\new.bin", save);
        DeleteFileA(stale);
    }
    xbox_path_init(game, save);
    {
        WCHAR tmp[MAX_PATH];
        MultiByteToWideChar(CP_ACP, 0, game, -1, tmp, MAX_PATH);
        GetFullPathNameW(tmp, MAX_PATH, g_game, NULL);
        MultiByteToWideChar(CP_ACP, 0, save, -1, tmp, MAX_PATH);
        GetFullPathNameW(tmp, MAX_PATH, g_save, NULL);
    }
}

/* ---- asynchronous handles (RECOMP_ASYNC_IO=1, MA2's setting) ---- */

static void test_async_io(void)
{
    uint32_t slot = rt_galloc(4), ios = rt_galloc(8), off = rt_galloc(8), buf = rt_galloc(4096);
    uint32_t st, h, sh;
    if (!getenv("RECOMP_ASYNC_IO"))
        return;
    /* no FILE_SYNCHRONOUS_IO_* option: an asynchronous handle */
    st = RT_CALL(bridge_NtCreateFile, slot, ACCESS_RW, make_oa("T:\\async.bin"), ios, 0, 0x80, 7,
                 FILE_OVERWRITE_IF_, NON_DIRECTORY);
    CHECK(st == 0, "async create -> 0x%08X", st);
    h = RT_MEM32(slot);
    RT_MEM32(off) = RT_MEM32(off + 4) = 0;
    memset(RT_HOST(buf), 0x42, 4096);
    st = RT_CALL(bridge_NtWriteFile, h, 0, 0, 0, ios, buf, 4096, off);
    CHECK(st == 0x103u && RT_MEM32(ios) == 0 && RT_MEM32(ios + 4) == 4096,
          "async write -> 0x%08X, iosb 0x%08X %u", st, RT_MEM32(ios), RT_MEM32(ios + 4));
    memset(RT_HOST(buf), 0, 4096);
    st = RT_CALL(bridge_NtReadFile, h, 0, 0, 0, ios, buf, 4096, off);
    CHECK(st == 0x103u && RT_MEM32(ios) == 0 && RT_MEM32(ios + 4) == 4096 && RT_MEM8(buf + 4095) == 0x42,
          "async read -> 0x%08X, iosb 0x%08X %u", st, RT_MEM32(ios), RT_MEM32(ios + 4));
    CHECK(RT_CALL(bridge_NtWaitForSingleObjectEx, h, 1, 0, rt_timeout(0)) == 0, "async handle is signalled");
    RT_CALL(bridge_NtClose, h);

    /* a synchronous handle that reuses the closed token is not asynchronous */
    sh = open_file("T:\\async.bin", FILE_OPEN_, &st);
    CHECK(sh == h, "token reuse (got 0x%08X, closed 0x%08X)", sh, h);
    st = RT_CALL(bridge_NtReadFile, sh, 0, 0, 0, ios, buf, 16, off);
    CHECK(st == 0, "read on a synchronous handle that reused an async token -> 0x%08X", st);
    RT_CALL(bridge_NtClose, sh);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    _set_invalid_parameter_handler(on_invalid_parameter);
    rt_guest_init();
    make_dirs();
    g_ios = rt_galloc(8);
    g_off = rt_galloc(8);

    test_paths();
    test_dispositions();
    test_large_file();
    test_close_during_read();
    test_async_io();
    return rt_done("file_test");
}
