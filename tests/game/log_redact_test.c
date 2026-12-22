/* 12-04 rt-tests-2: the log privacy scrub (kit/source/runtime/src/kernel/kernel_thunks.c, "Log privacy").
 * Players post their logs in public reports; every path the game logs goes through xbox_log_redact(). This test
 * runs the shipped functions (sliced out of kernel_thunks.c by run_tests.py into log_redact_test_slice.inc) against
 * a made-up profile: the three profile folders become %LOCALAPPDATA% / %APPDATA% / %USERPROFILE%, any other
 * X:\Users\<name> becomes X:\Users\<user>, and no user name is ever left in the text, even when the line is full.
 * Build: py -3.13 tests/game/run_tests.py --only log_redact_test */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "log_redact_test_slice.inc"

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

static void expect(const char *in, const char *want, const char *what)
{
    char buf[2048];
    snprintf(buf, sizeof buf, "%s", in);
    xbox_log_redact(buf, sizeof buf);
    if (strcmp(buf, want)) printf("  got  [%s]\n  want [%s]\n", buf, want);
    check(!strcmp(buf, want), what);
}

static void expectw(const wchar_t *in, const wchar_t *want, const char *what)
{
    wchar_t buf[512];
    swprintf(buf, 512, L"%ls", in);
    xbox_log_redactw(buf, 512);
    if (wcscmp(buf, want)) printf("  got  [%ls]\n  want [%ls]\n", buf, want);
    check(!wcscmp(buf, want), what);
}

int main(void)
{
    SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "Jane Doe");
    SetEnvironmentVariableW(L"APPDATA", L"C:" "\\Users\\" "Jane Doe\\AppData\\Roaming");
    SetEnvironmentVariableW(L"LOCALAPPDATA", L"C:" "\\Users\\" "Jane Doe\\AppData\\Local");

    /* the three profile folders */
    expect("C:" "\\Users\\" "Jane Doe\\AppData\\Local\\MechAssault2\\log.txt", "%LOCALAPPDATA%\\MechAssault2\\log.txt", "LOCALAPPDATA");
    expect("C:" "\\Users\\" "Jane Doe\\AppData\\Roaming\\x.ini", "%APPDATA%\\x.ini", "APPDATA");
    expect("C:" "\\Users\\" "Jane Doe\\Desktop\\MA2\\game.exe", "%USERPROFILE%\\Desktop\\MA2\\game.exe", "USERPROFILE");
    expect("C:" "\\Users\\" "Jane Doe", "%USERPROFILE%", "the profile folder alone");
    expect("c:" "\\USERS\\" "jane doe\\appdata\\local\\x", "%LOCALAPPDATA%\\x", "case-insensitive");
    expect("open \"C:" "\\Users\\" "Jane Doe\" failed", "open \"%USERPROFILE%\" failed", "quoted folder");
    expect("C:" "\\Users\\" "Jane Doe x", "%USERPROFILE% x", "folder then a space");
    expect("a=C:" "\\Users\\" "Jane Doe\\a b=C:" "\\Users\\" "Jane Doe\\AppData\\Local\\b",
           "a=%USERPROFILE%\\a b=%LOCALAPPDATA%\\b", "two in one line");
    /* a longer name that starts with the profile's is another account, not the profile */
    expect("C:" "\\Users\\" "Jane Doe2\\x", "C:" "\\Users\\" "<user>\\x", "a name that only starts with the profile's");
    /* other accounts, other drives, Public kept */
    expect("D:" "\\Users\\" "bob\\file.bin", "D:" "\\Users\\" "<user>\\file.bin", "another account");
    expect("C:" "\\Users\\" "Public\\Documents\\x", "C:" "\\Users\\" "Public\\Documents\\x", "Public is kept");
    expect("\\\\?\\E:" "\\Users\\" "al\\x", "\\\\?\\E:" "\\Users\\" "<user>\\x", "long-path prefix, short name");
    expect("\"E:" "\\Users\\" "al\"", "\"E:" "\\Users\\" "<user>\"", "quoted other account");
    expect("E:" "\\Users\\" "", "E:" "\\Users\\" "", "no name");
    expect("no path here", "no path here", "no backslash: unchanged");
    expect("T:\\scenarios\\a.ma2map", "T:\\scenarios\\a.ma2map", "a game path is unchanged");
    /* a trailing backslash on the variable */
    SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "Jane Doe\\");
    expect("C:" "\\Users\\" "Jane Doe\\Desktop", "%USERPROFILE%\\Desktop", "variable with a trailing backslash");
    SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "Jane Doe");
    /* a profile outside \Users (redirected): only the variable pass can find it */
    SetEnvironmentVariableW(L"LOCALAPPDATA", L"D:\\Profiles\\jd\\Local");
    expect("D:\\Profiles\\jd\\Local\\MechAssault2\\a", "%LOCALAPPDATA%\\MechAssault2\\a", "redirected LOCALAPPDATA");
    SetEnvironmentVariableW(L"LOCALAPPDATA", L"C:" "\\Users\\" "Jane Doe\\AppData\\Local");
    /* UTF-8 text (FFmpeg) keeps its encoding */
    SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "J\u00FCrgen");
    expect("C:" "\\Users\\" "J\xC3\xBCrgen\\a", "%USERPROFILE%\\a", "UTF-8 name");
    expect("x C:" "\\Users\\" "J\xC3\xBCrgen2\\a \xC3\xA9", "x C:" "\\Users\\" "<user>\\a \xC3\xA9", "UTF-8 other name, text kept");
    SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "Jane Doe");
    /* wide entry */
    expectw(L"C:" "\\Users\\" "Jane Doe\\AppData\\Local\\x", L"%LOCALAPPDATA%\\x", "wide: LOCALAPPDATA");
    expectw(L"F:" "\\Users\\" "\u65E5\u672C\\x", L"F:" "\\Users\\" "<user>\\x", "wide: other account");
    {   /* xbox_log_path / xbox_log_pathw */
        char out[64];
        check(!strcmp(xbox_log_path("C:" "\\Users\\" "bob\\x", out, sizeof out), "C:" "\\Users\\" "<user>\\x"), "log_path");
        check(!strcmp(xbox_log_path(NULL, out, sizeof out), "(null)"), "log_path NULL");
        check(!strcmp(xbox_log_path("x", NULL, 4), ""), "log_path no buffer");
        check(!strcmp(xbox_log_pathw(L"C:" "\\Users\\" "Jane Doe\\a", out, sizeof out), "%USERPROFILE%\\a"), "log_pathw");
        check(!strcmp(xbox_log_pathw(NULL, out, sizeof out), "(null)"), "log_pathw NULL");
    }
    {   /* a short buffer: the result does not fit, so the line is replaced rather than cut mid-name */
        char tiny[18] = "C:" "\\Users\\" "al\\abcd";       /* 16 chars: <user> needs 20 */
        xbox_log_redact(tiny, sizeof tiny);
        check(!strstr(tiny, "\\al\\"), "short narrow buffer: no name left");
    }
    {   /* a full line: there is no room to grow a short name into <user>; the name must still go */
        static char line[2048];
        static wchar_t wide[64];
        size_t i;
        const char *tail = " C:" "\\Users\\" "al\\x";
        for (i = 0; i < sizeof line - 1 - strlen(tail); i++) line[i] = 'a' + (char)(i % 26);
        strcpy(line + i, tail);                                /* 2047 chars: as long as xbox_log's message */
        xbox_log_redact(line, sizeof line);
        check(!strstr(line, "\\al\\") && !strstr(line, "\\al"), "full narrow line: no name left");
        check(strlen(line) < sizeof line, "full narrow line: terminated");
        SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "al");          /* 11 chars: %USERPROFILE% is 13 */
        for (i = 0; i < sizeof line - 1 - strlen("C:" "\\Users\\" "al\\x"); i++) line[i] = 'z';
        strcpy(line + i, "C:" "\\Users\\" "al\\x");
        xbox_log_redact(line, sizeof line);
        check(!strstr(line, "\\al"), "full line, short profile name at the end: no name left");
        for (i = 0; i < sizeof line - 1 - strlen("C:" "\\Users\\" "al\\x y"); i++) line[i] = 'z';
        strcpy(line + i, "C:" "\\Users\\" "al\\x y");
        xbox_log_redact(line, sizeof line);
        check(!strstr(line, "\\al"), "full line, short profile name near the end: no name left");
        SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "Jane Doe");
        wcscpy(wide, L"C:" "\\Users\\" "al\\x");                     /* wide, exactly full */
        xbox_log_redactw(wide, wcslen(wide) + 1);
        check(!wcsstr(wide, L"\\al"), "full wide buffer, other account: no name left");
        check(wcslen(wide) <= 13, "full wide buffer: still within its size");
        SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "al");
        wcscpy(wide, L"C:" "\\Users\\" "al\\x");
        xbox_log_redactw(wide, wcslen(wide) + 1);
        check(!wcsstr(wide, L"\\al"), "full wide buffer, profile: no name left");
        wcscpy(wide, L"x C:" "\\Users\\" "al");
        xbox_log_redactw(wide, wcslen(wide) + 2);                /* room for one more character only */
        check(!wcsstr(wide, L"\\al"), "nearly full wide buffer, profile at the end: no name left");
        SetEnvironmentVariableW(L"USERPROFILE", L"C:" "\\Users\\" "Jane Doe");
    }
    /* a forward slash after the name: the name and the rest of that path go (no Windows path the game logs is
     * written with '/' after the drive; those are not scrubbed, see RESULT.md) */
    expect("C:" "\\Users\\" "bob/AppData/x", "C:" "\\Users\\" "<user>", "mixed separators: name goes");
    {   /* many short replacements in one long line stay within the buffer */
        static char line[2048];
        size_t n = 0;
        while (n + 20 < sizeof line) n += (size_t)sprintf(line + n, "C:" "\\Users\\" "ab\\x ");
        xbox_log_redact(line, sizeof line);
        check(!strstr(line, "\\ab\\"), "many names in a full line: none left");
        check(strlen(line) < sizeof line, "many names: terminated");
    }
    printf("log_redact_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
