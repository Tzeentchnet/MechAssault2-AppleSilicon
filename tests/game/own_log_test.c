/* 1.2.5 unit test: stderr_in_own_logs (main.c) is true only when stderr is a file directly in
 * %LOCALAPPDATA%\MechAssault2\Logs (RecompLauncher's mechassault2-pc-recomp.log, report 64G4GA); a pipe or a file
 * anywhere else (release.py's audio check, scripts) keeps following the redirect. Built by run_tests.py with a
 * slice of main.c. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "own_log_test_slice.inc"

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

static int with_stderr(HANDLE h)
{
    HANDLE old = GetStdHandle(STD_ERROR_HANDLE);
    SetStdHandle(STD_ERROR_HANDLE, h);
    int r = stderr_in_own_logs();
    SetStdHandle(STD_ERROR_HANDLE, old);
    return r;
}
static HANDLE file(const wchar_t *path)
{
    return CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
}
int main(void)
{
    wchar_t tmp[MAX_PATH], lad[MAX_PATH], logs[MAX_PATH], path[MAX_PATH], upper[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    _snwprintf(lad, MAX_PATH, L"%sown_log_test_%lu", tmp, GetCurrentProcessId());
    CreateDirectoryW(lad, NULL);
    SetEnvironmentVariableW(L"LOCALAPPDATA", lad);

    /* no Logs folder yet: never true */
    _snwprintf(path, MAX_PATH, L"%s\\early.log", lad);
    HANDLE h = file(path);
    check(h != INVALID_HANDLE_VALUE && !with_stderr(h), "no Logs folder: follow the redirect");
    CloseHandle(h);

    _snwprintf(logs, MAX_PATH, L"%s\\MechAssault2", lad); CreateDirectoryW(logs, NULL);
    _snwprintf(logs, MAX_PATH, L"%s\\MechAssault2\\Logs", lad); CreateDirectoryW(logs, NULL);

    _snwprintf(path, MAX_PATH, L"%s\\mechassault2-pc-recomp.log", logs);
    h = file(path);
    check(h != INVALID_HANDLE_VALUE && with_stderr(h), "launcher's file in the Logs folder: own log");
    CloseHandle(h);

    /* the same folder spelled in upper case (LOCALAPPDATA as some launchers pass it) */
    wcscpy(upper, lad); _wcsupr(upper);
    SetEnvironmentVariableW(L"LOCALAPPDATA", upper);
    h = file(path);
    check(h != INVALID_HANDLE_VALUE && with_stderr(h), "upper-case LOCALAPPDATA: own log");
    CloseHandle(h);
    SetEnvironmentVariableW(L"LOCALAPPDATA", lad);

    _snwprintf(path, MAX_PATH, L"%s\\audio-native.txt", lad);
    h = file(path);
    check(h != INVALID_HANDLE_VALUE && !with_stderr(h), "file outside the Logs folder: follow the redirect");
    CloseHandle(h);

    _snwprintf(path, MAX_PATH, L"%s\\sub", logs); CreateDirectoryW(path, NULL);
    _snwprintf(path, MAX_PATH, L"%s\\sub\\x.log", logs);
    h = file(path);
    check(h != INVALID_HANDLE_VALUE && !with_stderr(h), "file in a folder under Logs: follow the redirect");
    CloseHandle(h);

    HANDLE r, w;
    check(CreatePipe(&r, &w, NULL, 0) && !with_stderr(w), "pipe: follow the redirect");
    CloseHandle(r); CloseHandle(w);

    SetEnvironmentVariableW(L"LOCALAPPDATA", NULL);
    _snwprintf(path, MAX_PATH, L"%s\\mechassault2-pc-recomp.log", logs);
    h = file(path);
    check(h != INVALID_HANDLE_VALUE && !with_stderr(h), "no LOCALAPPDATA: follow the redirect");
    CloseHandle(h);

    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
