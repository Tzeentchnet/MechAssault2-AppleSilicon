/* recomp-install.json as the game reads it (the installer writes it beside the exe; a damaged or hand-edited copy is
 * outside data): main.c log_build_identity (json_field, the low_memory_build block), pc_update_check.h
 * ma2_update_own_version and pc_messages.h ma2_managed_by_launcher. The exe path is redirected to a scratch folder
 * holding the input as recomp-install.json. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include "fuzz_common.h"
#include "ma2_release.h"

static char g_dir[MAX_PATH];
static DWORD fuzz_module_a(HMODULE m, char *out, DWORD n) { (void)m; return (DWORD)snprintf(out, n, "%s\\MechAssault 2.exe", g_dir); }
static DWORD fuzz_module_w(HMODULE m, wchar_t *out, DWORD n) { (void)m; return (DWORD)_snwprintf(out, n, L"%hs\\MechAssault 2.exe", g_dir); }
#define GetModuleFileNameA fuzz_module_a
#define GetModuleFileNameW fuzz_module_w
#include "pc_update_check.h"
#include "pc_messages.h"
#include "pc_path.h"          /* main.c sizes paths with PC_PATH_BYTES and reads its own path with pc_module_path (unicode-paths) */
#include "slice0.inc"

static int fuzz_one(const uint8_t *data, size_t size)
{
    if (!g_dir[0]) {
        const char *d = getenv("FUZZ_TEMP");
        snprintf(g_dir, sizeof g_dir, "%s\\install_%lu", d && *d ? d : ".", (unsigned long)_getpid());
        CreateDirectoryA(g_dir, NULL);
    }
    char path[MAX_PATH + 32];
    snprintf(path, sizeof path, "%s\\recomp-install.json", g_dir);
    FILE *f = fopen(path, "wb");
    if (!f) abort();
    fwrite(data, 1, size, f); fclose(f);
    log_build_identity();
    char own[32];
    ma2_update_own_version(own, sizeof own, "1.2.3");
    if (strlen(own) >= sizeof own) abort();
    char *text = (char *)malloc(size + 1);
    memcpy(text, data, size); text[size] = 0;
    ma2_managed_by_launcher(text, 0); ma2_managed_by_launcher(text, 1);
    char v[8]; json_field(text, "version", v, sizeof v); json_field(text, "kit_id", v, 1);
    free(text);
    return 0;
}
