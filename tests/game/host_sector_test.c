/* 1.2.2 dirty-disc fix (reports 6TYPEO / TB6ZJS): unbuffered Xbox file I/O on a host volume with large sectors.
 * Builds kit/source/runtime/src/kernel/kernel_file.c with stub path/log functions and reads/writes a temp file the
 * way the title's wave banks and cache copies do (FILE_NO_INTERMEDIATE_BUFFERING, 2048-byte pieces).
 * RECOMP_TEST_HOST_SECTOR=4096 makes the runtime act as if the volume had 4 KB sectors.
 *   host_sector_test ok    every read/write succeeds and the bytes match
 *   host_sector_test reads every read succeeds and the bytes match (writes not tried)
 *   host_sector_test fail  the first 2048-byte read fails with STATUS_INVALID_PARAMETER (the reported failure)
 * Run by tests/installer/test_disc_122.py. */
#define _CRT_SECURE_NO_WARNINGS
#include "kernel/kernel_file.c"

BOOL xbox_translate_path(const char *xbox_path, xbox_host_char *out, DWORD size)
{
    return MultiByteToWideChar(CP_ACP, 0, xbox_path, -1, out, (int)size) != 0;
}
BOOL xbox_path_is_partition_device(const char *p) { (void)p; return FALSE; }
void xbox_overlay_read_path(WCHAR *p, DWORD n) { (void)p; (void)n; }
void xbox_log(int level, const char *subsystem, const char *fmt, ...) { (void)level; (void)subsystem; (void)fmt; }
const char *xbox_log_path(const char *path, char *out, size_t size) { (void)out; (void)size; return path; }
const char *xbox_log_pathw(const wchar_t *path, char *out, size_t size) { (void)path; if (size) out[0] = 0; return out; }
void xbox_log_redact(char *text, size_t size) { (void)text; (void)size; }
const WCHAR *xbox_save_root(void) { return NULL; }   /* no save root: the atomic-save shadows stay off */

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

static NTSTATUS open_file(const char *path, ACCESS_MASK access, ULONG disposition, HANDLE *h)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    memset(&oa, 0, sizeof(oa));
    name.Buffer = (char *)path; name.Length = (USHORT)strlen(path); name.MaximumLength = name.Length + 1;
    oa.ObjectName = &name;
    return xbox_NtCreateFile(h, access, &oa, &ios, NULL, 0, FILE_SHARE_READ, disposition,
                             XBOX_FILE_NO_INTERMEDIATE_BUFFERING | XBOX_FILE_SYNCHRONOUS_IO_NONALERT);
}

static NTSTATUS rd(HANDLE h, void *buf, ULONG len, long long at, ULONG *got)
{
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER off; off.QuadPart = at;
    NTSTATUS s;
    memset(&ios, 0, sizeof(ios));
    s = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, len, at >= 0 ? &off : NULL);
    *got = (ULONG)ios.Information;
    return s;
}

static NTSTATUS wr(HANDLE h, const void *buf, ULONG len, long long at)
{
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER off; off.QuadPart = at;
    memset(&ios, 0, sizeof(ios));
    return xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, (PVOID)buf, len, at >= 0 ? &off : NULL);
}

int main(int argc, char **argv)
{
    int expect_fail = argc > 1 && !strcmp(argv[1], "fail");
    int reads_only = argc > 1 && !strcmp(argv[1], "reads");
    char dir[MAX_PATH], src[MAX_PATH], dst[MAX_PATH];
    static __declspec(align(4096)) unsigned char data[20480], buf[8192];
    HANDLE h = NULL;
    ULONG got = 0;
    NTSTATUS s;
    FILE *f;

    GetCurrentDirectoryA(MAX_PATH, dir);
    sprintf(src, "%s\\bank.xwb", dir);
    sprintf(dst, "%s\\copy.tmp", dir);
    for (unsigned i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i * 7 + (i >> 9));
    f = fopen(src, "wb"); fwrite(data, 1, 10000, f); fclose(f);   /* not a sector multiple, like the banks */

    s = open_file(src, GENERIC_READ, XBOX_FILE_OPEN, &h);
    check(s == 0 && h, "open the bank unbuffered");
    s = rd(h, buf, 2048, 0, &got);                                  /* the wave bank header read */
    if (expect_fail) {
        check(s == (NTSTATUS)0xC000000D && got == 0, "fault on: the 2048-byte header read fails like the report");
        xbox_NtClose(h);
        printf("%d checks, %d failures\n", checks, failures);
        return failures != 0;
    }
    check(s == 0 && got == 2048 && !memcmp(buf, data, 2048), "header read 2048 at 0");
    s = rd(h, buf, 4096, 2048, &got);
    check(s == 0 && got == 4096 && !memcmp(buf, data + 2048, 4096), "read 4096 at 2048");
    s = rd(h, buf, 8192, 6144, &got);                               /* past the end: what is there */
    check(s == 0 && got == 10000 - 6144 && !memcmp(buf, data + 6144, got), "tail read returns the real bytes");
    s = rd(h, buf, 2048, 12288, &got);
    check(s == (NTSTATUS)0xC0000011 && got == 0, "read past the end is still STATUS_END_OF_FILE");
    xbox_NtClose(h);

    s = open_file(src, GENERIC_READ, XBOX_FILE_OPEN, &h);           /* sequential reads keep the file position */
    check(s == 0 && h, "reopen");
    s = rd(h, buf, 2048, -1, &got);
    check(s == 0 && got == 2048 && !memcmp(buf, data, 2048), "sequential read 1");
    s = rd(h, buf, 2048, -1, &got);
    check(s == 0 && got == 2048 && !memcmp(buf, data + 2048, 2048), "sequential read 2 continues where 1 ended");
    xbox_NtClose(h);
    if (reads_only) goto done;

    s = open_file(dst, GENERIC_READ | GENERIC_WRITE, XBOX_FILE_OVERWRITE_IF, &h);   /* a cache copy */
    check(s == 0 && h, "create the copy unbuffered");
    check(wr(h, data, 2048, 0) == 0, "write 2048 at 0");
    check(wr(h, data + 2048, 2048, 2048) == 0, "write 2048 at 2048");
    s = rd(h, buf, 4096, 0, &got);
    check(s == 0 && got == 4096 && !memcmp(buf, data, 4096), "copy reads back");
    xbox_NtClose(h);

done:
    DeleteFileA(src); DeleteFileA(dst);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
