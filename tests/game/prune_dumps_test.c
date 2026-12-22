/* W-08 unit test: ma2_prune_dumps keeps the newest N crash/hang dumps by write time and touches nothing else.
 * build: cl /nologo /W3 /D_CRT_SECURE_NO_WARNINGS /I src tests\prune_dumps_test.c user32.lib /Fe:out\prune_dumps_test.exe */
#include "ma2_startup_policy.h"

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }
static void make(const char *dir, const char *name, int age_minutes)
{
    char path[MAX_PATH]; FILETIME ft; ULARGE_INTEGER u; HANDLE h;
    snprintf(path, sizeof path, "%s\\%s", dir, name);
    h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    GetSystemTimeAsFileTime(&ft); u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
    u.QuadPart -= (ULONGLONG)age_minutes * 60ull * 10000000ull;
    ft.dwLowDateTime = u.LowPart; ft.dwHighDateTime = u.HighPart;
    SetFileTime(h, NULL, NULL, &ft); CloseHandle(h);
}
static int exists(const char *dir, const char *name)
{
    char path[MAX_PATH]; snprintf(path, sizeof path, "%s\\%s", dir, name);
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}
int main(void)
{
    char dir[MAX_PATH], tmp[MAX_PATH];
    GetTempPathA(sizeof tmp, tmp);
    snprintf(dir, sizeof dir, "%sprune_dumps_test_%lu", tmp, GetCurrentProcessId());
    CreateDirectoryA(dir, NULL);
    /* seven dumps, ages 1..7 minutes (hang-3 is the newest-but-two); plus files that must survive */
    make(dir, "crash-101.dmp", 7); make(dir, "hang-102.dmp", 6); make(dir, "crash-103.dmp", 5);
    make(dir, "crash-104.dmp", 4); make(dir, "hang-105.dmp", 3); make(dir, "crash-106.dmp", 2); make(dir, "hang-107.dmp", 1);
    make(dir, "other.dmp", 99); make(dir, "20261110-101010-1.log", 99);
    check(ma2_prune_dumps(dir, 5) == 2, "two oldest deleted");
    check(!exists(dir, "crash-101.dmp") && !exists(dir, "hang-102.dmp"), "the two oldest are gone");
    check(exists(dir, "crash-103.dmp") && exists(dir, "hang-105.dmp") && exists(dir, "hang-107.dmp"), "the newest five stay");
    check(exists(dir, "other.dmp") && exists(dir, "20261110-101010-1.log"), "other files untouched");
    check(ma2_prune_dumps(dir, 5) == 0, "second pass deletes nothing");
    check(ma2_prune_dumps("Z:\\does\\not\\exist", 5) == 0, "missing folder is fine");
    {   /* clean up only what this test made */
        const char *names[] = { "crash-103.dmp", "crash-104.dmp", "hang-105.dmp", "crash-106.dmp", "hang-107.dmp", "other.dmp", "20261110-101010-1.log" };
        char path[MAX_PATH]; int i;
        for (i = 0; i < 7; i++) { snprintf(path, sizeof path, "%s\\%s", dir, names[i]); DeleteFileA(path); }
        RemoveDirectoryA(dir);
    }
    printf("prune_dumps_test: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
