/* 1.2.4: host paths in the game's narrow (char) code.
 *
 * app.manifest sets activeCodePage UTF-8, so the A calls (CreateFileA, FindFirstFileA, GetModuleFileNameA, ...) and the CRT
 * (fopen, getenv) take and give UTF-8: a Japanese or emoji install folder or Windows user name works through them (measured
 * 12-04: the 1.2.3 game installs, saves, loads a scenario and plays a bot match from such folders).
 *
 * What UTF-8 changes is the length. Windows' limit is MAX_PATH UTF-16 units; UTF-8 needs up to 3 bytes per unit (a
 * surrogate pair, 2 units, is 4 bytes). A char[MAX_PATH] holds 259 BYTES: the 1.2.3 game, reading a 124-character Japanese
 * install folder (261 bytes) into one, got a cut path, could not enter its folder and stopped ("pc_assets\common.mgf
 * missing"), where an ASCII folder of 200 characters runs. PC_PATH_BYTES holds every path Windows accepts.
 *
 * pc_path_narrow / pc_path_widen convert at the boundary with the wide calls (GetModuleFileNameW, SHGetFolderPathW) in the
 * code page the A calls use: UTF-8 under the manifest; on a Windows that ignores the manifest (before 10 1903) the ANSI code
 * page, as 1.2.3 did. They refuse (return 0, empty out) rather than cut a path or put '?' in it. ASCII paths come out
 * byte for byte as before. */
#ifndef PC_PATH_H
#define PC_PATH_H

#include <windows.h>
#include <shlobj.h>
#include <limits.h>
#include <string.h>
#include <wchar.h>

#define PC_PATH_BYTES (MAX_PATH * 3)

/* `wide` in the A calls' code page into out[size]. Returns its length; 0 (out empty) when it is empty, does not fit, or has
 * a character that code page cannot hold (or a lone surrogate). */
static __inline size_t pc_path_narrow(const wchar_t *wide, char *out, size_t size)
{
    UINT cp = GetACP();
    BOOL lost = FALSE;
    int n;
    if (!out || !size) return 0;
    out[0] = 0;
    if (!wide || !*wide || size > INT_MAX) return 0;
    /* UTF-8 takes no best-fit flag or default-character test (ERROR_INVALID_PARAMETER); WC_ERR_INVALID_CHARS refuses lone
     * surrogates instead. Other code pages: no best fit (a look-alike letter would name a different file), and any
     * character replaced by the default '?' fails the conversion. */
    if (cp == CP_UTF8) n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, out, (int)size, NULL, NULL);
    else n = WideCharToMultiByte(cp, WC_NO_BEST_FIT_CHARS, wide, -1, out, (int)size, NULL, &lost);
    if (n <= 0 || lost) { out[0] = 0; return 0; }
    return (size_t)n - 1;
}

/* `narrow` (the A calls' code page) into out[count] UTF-16 units. Returns its length; 0 (out empty) when it is empty,
 * does not fit or is not valid in that code page. */
static __inline size_t pc_path_widen(const char *narrow, wchar_t *out, size_t count)
{
    int n;
    if (!out || !count) return 0;
    out[0] = 0;
    if (!narrow || !*narrow || count > INT_MAX) return 0;
    n = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, narrow, -1, out, (int)count);
    if (n <= 0) { out[0] = 0; return 0; }
    return (size_t)n - 1;
}

/* The full path of a module (NULL: the game exe). GetModuleFileNameA cuts a path that does not fit its buffer without
 * failing; this returns 0 instead. */
static __inline size_t pc_module_path(HMODULE module, char *out, size_t size)
{
    wchar_t wide[4096];
    DWORD n;
    if (out && size) out[0] = 0;
    n = GetModuleFileNameW(module, wide, (DWORD)(sizeof wide / sizeof wide[0]));
    if (!n || n >= sizeof wide / sizeof wide[0]) return 0;
    return pc_path_narrow(wide, out, size);
}

/* The folder the game exe is in (no trailing backslash). 0 when it does not fit. */
static __inline size_t pc_exe_directory(char *out, size_t size)
{
    size_t n = pc_module_path(NULL, out, size);
    char *slash = n ? strrchr(out, '\\') : NULL;
    if (!slash) { if (out && size) out[0] = 0; return 0; }
    *slash = 0;
    return (size_t)(slash - out);
}

/* %LOCALAPPDATA% as Windows knows it (the shell folder, as SHGetFolderPathA gave it), in the A calls' code page. 0 when
 * Windows has none or it does not fit. */
static __inline size_t pc_local_appdata(char *out, size_t size)
{
    wchar_t wide[MAX_PATH];
    if (out && size) out[0] = 0;
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, wide))) return 0;
    return pc_path_narrow(wide, out, size);
}

#endif
