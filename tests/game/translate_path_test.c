/* Static-analysis fix (MSVC C28199 / clang-tidy): xbox_translate_path with a path that does not fit.
 * Builds kit/source/runtime/src/kernel/kernel_path.c with stub log functions. Before the fix a joined host path
 * longer than the buffer ended the process (swprintf_s invalid parameter: fast fail), and a guest path longer than
 * MAX_PATH left the wide copy unterminated. Now both return FALSE with an empty buffer; normal paths are unchanged.
 * Run by tests/game/run_tests.py. */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "kernel/kernel_path.c"

void xbox_log(int level, const char *subsystem, const char *fmt, ...) { (void)level; (void)subsystem; (void)fmt; }
const char *xbox_LookupSymbolicLink(const char *link) { (void)link; return NULL; }
void xbox_file_shadow_sweep(void) { }   /* kernel_file.c (atomic saves): nothing to sweep in this test */

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

int main(void)
{
    char game[MAX_PATH], save[MAX_PATH], deep[400], guest[600];
    WCHAR out[MAX_PATH];
    DWORD n = GetTempPathA(MAX_PATH, game);
    if (!n || n >= MAX_PATH - 40) { printf("translate_path_test: no temp folder\n"); return 1; }
    snprintf(save, sizeof save, "%sma2-tp-save", game);
    strcat(game, "ma2-tp-game");

    /* A short install: an ordinary disc path joins as before. */
    xbox_path_init(game, save);
    check(xbox_translate_path("D:\\Media\\Levels\\a.mgf", out, MAX_PATH), "short path translates");
    check(wcsstr(out, L"ma2-tp-game\\Media\\Levels\\a.mgf") != NULL, "short path joined under the game folder");

    /* A guest path longer than MAX_PATH: FALSE, empty buffer (was an unterminated wide copy). */
    memset(guest, 'a', sizeof guest - 1); guest[sizeof guest - 1] = 0;
    memcpy(guest, "D:\\", 3);
    out[0] = L'x';
    check(!xbox_translate_path(guest, out, MAX_PATH), "over-long guest path fails");
    check(out[0] == 0, "over-long guest path leaves an empty buffer");

    /* A deep install folder: the join does not fit. FALSE instead of ending the process. */
    memset(deep, 'd', sizeof deep - 1); deep[sizeof deep - 1] = 0;
    memcpy(deep, "C:\\", 3);
    deep[240] = 0;                       /* 240 characters: the join with any file name passes MAX_PATH */
    xbox_path_init(deep, save);
    out[0] = L'x';
    check(!xbox_translate_path("D:\\Media\\Levels\\some_level_file_name.mgf", out, MAX_PATH), "join past MAX_PATH fails");
    check(out[0] == 0, "join past MAX_PATH leaves an empty buffer");

    /* An unrecognised path that does not fit the caller's buffer. */
    out[0] = L'x';
    check(!xbox_translate_path("Q:\\0123456789", out, 4), "unrecognised path too long for the buffer fails");
    check(xbox_translate_path("Q:\\a", out, MAX_PATH) && !wcscmp(out, L"Q:\\a"), "unrecognised short path copied as before");

    RemoveDirectoryA(save);
    printf("translate_path_test: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
