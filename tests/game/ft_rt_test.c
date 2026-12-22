/* FT-RT unit tests: (A) first-run defaults decision table, (B) keyboard diagonal stick magnitude through
 * the real src/input/xinput_device.c, (C) stale cache namespace cleanup and first-run INI creation in
 * pc_storage.c, on a scratch folder under %TEMP%.
 *
 * Like xinput_slot_test.c it includes xinput_device.c and substitutes the physical XInput calls (no pad is
 * connected, so the keyboard path answers).
 *
 * build (from the worktree root, VS developer prompt):
 *   cl /nologo /O1 /W3 /D_CRT_SECURE_NO_WARNINGS /I src tests\ft_rt_test.c src\pc_storage.c src\platform\pc_frontend.c xinput.lib user32.lib gdi32.lib shell32.lib ole32.lib /Fe:out\ft_rt_test.exe
 * run: out\ft_rt_test.exe        (runs the normalise-on part, then re-runs itself with "off")
 */
#include <windows.h>
#include <xinput.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <direct.h>

static DWORD WINAPI test_GetState(DWORD port, XINPUT_STATE *s) { (void)port; (void)s; return ERROR_DEVICE_NOT_CONNECTED; }
static DWORD WINAPI test_SetState(DWORD port, XINPUT_VIBRATION *v) { (void)port; (void)v; return ERROR_DEVICE_NOT_CONNECTED; }
static DWORD WINAPI test_GetCaps(DWORD port, DWORD flags, XINPUT_CAPABILITIES *c) { (void)port; (void)flags; (void)c; return ERROR_DEVICE_NOT_CONNECTED; }
#define XInputGetState test_GetState
#define XInputSetState test_SetState
#define XInputGetCapabilities test_GetCaps
#include "input/xinput_device.c"
#undef XInputGetState
#undef XInputSetState
#undef XInputGetCapabilities

#include "pc_firstrun.h"
#include "pc_storage.h"

static unsigned char held[256];
int xbox_FramebufferKeyDown(int key) { return (unsigned)key < 256 && held[key]; }
void xbox_FramebufferAcknowledgeKey(int key) { (void)key; }
void xbox_FramebufferMouseDelta(int *x, int *y) { *x = *y = 0; }
void xbox_path_init(const char *a, const char *b) { (void)a; (void)b; }

static unsigned checks, failures;
static void check(int ok, const char *name) { checks++; if (!ok) { failures++; fprintf(stderr, "FAIL %s\n", name); } }

/* ---------------- A: decision table ---------------- */
static PcFirstRun decide(int known, unsigned vram, unsigned ram, unsigned cpus, int battery, int disk)
{
    PcHardware hw; PcFirstRun r;
    memset(&hw, 0, sizeof(hw));
    hw.gpu_known = known; hw.vram_mb = vram; hw.ram_mb = ram; hw.logical = cpus; hw.battery = battery; hw.disk = disk;
    pc_firstrun_decide(&hw, &r);
    return r;
}
static void part_a(void)
{
    PcFirstRun r;
    /* Iris Xe laptop, 8 GB, 8 logical CPUs, SSD, battery */
    r = decide(1, 128, 7800, 8, 1, PC_DISK_SSD);
    check(!strcmp(r.gpu_class, "igpu") && r.texture_quality == 0 && r.frame_limit == 60 && r.preload_shaders == 1, "A iGPU laptop: TQ0 FL60 preload");
    check(r.audio_threads && !strcmp(r.audio_threads, "low"), "A iGPU laptop with 8 logical CPUs on battery hardware: Threads low");
    r = decide(1, 256, 7800, 8, 0, PC_DISK_HDD);
    check(r.texture_quality == 0 && r.frame_limit == 60 && r.audio_threads == NULL, "A iGPU desktop, 8 cpus: TQ0 FL60, Threads untouched");
    r = decide(1, 256, 7800, 4, 0, PC_DISK_HDD);
    check(r.audio_threads && !strcmp(r.audio_threads, "low"), "A 4 logical CPUs: Threads low");
    r = decide(1, 256, 7800, 12, 1, PC_DISK_SSD);
    check(r.audio_threads == NULL, "A 12 logical CPUs on a laptop: Threads untouched");
    /* GTX 1050 / RX 560 2 GB */
    r = decide(1, 2048, 8000, 8, 1, PC_DISK_SSD);
    check(!strcmp(r.gpu_class, "mid") && r.texture_quality == 1 && r.frame_limit == 60, "A 2 GB dGPU laptop SSD: TQ1 FL60");
    r = decide(1, 2048, 8000, 8, 1, PC_DISK_HDD);
    check(r.texture_quality == 0, "A 2 GB dGPU laptop HDD: TQ0");
    r = decide(1, 2048, 8000, 8, 0, PC_DISK_UNKNOWN);
    check(r.texture_quality == 0 && r.frame_limit == 144, "A 2 GB dGPU desktop unknown disk: TQ0 FL144");
    r = decide(1, 3072, 16000, 8, 0, PC_DISK_SSD);
    check(!strcmp(r.gpu_class, "mid") && r.texture_quality == 1, "A 3 GB card is mid");
    /* 4 GB and up */
    r = decide(1, 4096, 16000, 12, 0, PC_DISK_SSD);
    check(!strcmp(r.gpu_class, "high") && r.texture_quality == 1 && r.frame_limit == 144 && r.audio_threads == NULL, "A 4 GB dGPU SSD: TQ1 FL144");
    r = decide(1, 6144, 16000, 12, 0, PC_DISK_SSD);
    check(r.texture_quality == 2, "A 6 GB dGPU SSD: TQ2");
    r = decide(1, 6144, 16000, 12, 0, PC_DISK_HDD);
    check(r.texture_quality == 1, "A 6 GB dGPU HDD: TQ1");
    r = decide(1, 8192, 16000, 16, 0, PC_DISK_UNKNOWN);
    check(r.texture_quality == 1, "A 8 GB dGPU unknown disk: TQ1 (4x needs a known SSD)");
    r = decide(1, 4096, 5000, 8, 0, PC_DISK_SSD);
    check(r.texture_quality == 0, "A RAM under 6000 MB caps TQ at 0");
    r = decide(1, 4096, 0, 8, 0, PC_DISK_SSD);
    check(r.texture_quality == 1, "A unknown RAM does not cap");
    /* no GPU info: only the audio rule may fire */
    r = decide(0, 0, 8000, 4, 1, PC_DISK_SSD);
    check(r.texture_quality == -1 && r.frame_limit == -1 && r.preload_shaders == -1 && r.audio_threads, "A no DXGI info: GPU values untouched");
    r = decide(0, 0, 8000, 16, 0, PC_DISK_SSD);
    check(r.texture_quality == -1 && r.audio_threads == NULL, "A no DXGI info, 16 cpus: nothing to write");
    r = decide(1, 4096, 16000, 0, 0, PC_DISK_SSD);
    check(r.audio_threads == NULL, "A unknown cpu count leaves Threads alone");
    check(r.fullscreen == -1 && r.window_w == -1 && r.window_h == -1, "A unknown desktop: display keys untouched");
    /* W-03 display defaults: borderless fullscreen at the desktop size; iGPU capped at 1080 lines */
    {
        PcHardware hw; memset(&hw, 0, sizeof(hw));
        hw.gpu_known = 1; hw.vram_mb = 8192; hw.ram_mb = 16000; hw.logical = 16; hw.disk = PC_DISK_SSD;
        hw.desktop_w = 3840; hw.desktop_h = 1600;
        pc_firstrun_decide(&hw, &r);
        check(r.fullscreen == 1 && r.window_w == 3840 && r.window_h == 1600, "A dGPU 3840x1600: fullscreen at desktop size");
        hw.vram_mb = 128;
        pc_firstrun_decide(&hw, &r);
        check(r.fullscreen == 1 && r.window_w == 2592 && r.window_h == 1080, "A iGPU 3840x1600: 2592x1080");
        hw.desktop_w = 1920; hw.desktop_h = 1080;
        pc_firstrun_decide(&hw, &r);
        check(r.window_w == 1920 && r.window_h == 1080, "A iGPU 1920x1080 unchanged");
        hw.gpu_known = 0; hw.desktop_w = 2560; hw.desktop_h = 1440;
        pc_firstrun_decide(&hw, &r);
        check(r.fullscreen == 1 && r.window_w == 2560 && r.window_h == 1440, "A unknown GPU: desktop size, no cap");
    }
    printf("  A: decision table walked\n");
}

/* ---------------- B: keyboard diagonal ---------------- */
static double stick_magnitude(const XBOX_INPUT_STATE *s)
{
    return sqrt((double)s->Gamepad.sThumbLX * s->Gamepad.sThumbLX + (double)s->Gamepad.sThumbLY * s->Gamepad.sThumbLY);
}
static double poll_keys(const char *keys, SHORT *lx, SHORT *ly)
{
    XBOX_INPUT_STATE s;
    memset(held, 0, sizeof held);
    for (; *keys; keys++) held[(unsigned char)*keys] = 1;
    memset(&s, 0, sizeof s);
    check(xbox_InputGetState(0, &s) == ERROR_SUCCESS, "B poll succeeds through the keyboard path");
    *lx = s.Gamepad.sThumbLX; *ly = s.Gamepad.sThumbLY;
    return stick_magnitude(&s);
}
static void part_b(int expect_normalised)
{
    SHORT lx, ly;
    double w, wd, wa, sa, sd;
    _putenv_s("RECOMP_KEYBOARD_LAYOUT", "pc");
    pc_setting_set(PC_KEYBOARD, 1);
    pc_input_set_context(PC_INPUT_GAMEPLAY);
    w = poll_keys("W", &lx, &ly);
    check(lx == 0 && ly == 32767, "B W alone is (0, 32767)");
    wd = poll_keys("WD", &lx, &ly);
    wa = poll_keys("WA", &lx, &ly);
    sa = poll_keys("SA", &lx, &ly);
    sd = poll_keys("SD", &lx, &ly);
    printf("  B (%s): |W|=%.0f  |W+D|=%.0f (%.3f x)  |W+A|=%.0f  |S+A|=%.0f  |S+D|=%.0f\n",
           expect_normalised ? "DiagonalNormalise=1" : "DiagonalNormalise=0", w, wd, wd / w, wa, sa, sd);
    if (expect_normalised) {
        check(fabs(wd - w) < 2.0 && fabs(wa - w) < 2.0 && fabs(sa - w) < 2.0 && fabs(sd - w) < 2.0, "B on: every diagonal has the magnitude of W alone");
        poll_keys("WD", &lx, &ly);
        check(lx == 23170 && ly == 23170, "B on: W+D is (23170, 23170)");
        poll_keys("SA", &lx, &ly);
        check(lx == -23170 && ly == -23170, "B on: S+A is (-23170, -23170)");
        poll_keys("A", &lx, &ly);
        check(lx == -32767 && ly == 0, "B on: A alone keeps full deflection");
        poll_keys("WS", &lx, &ly);
        check(lx == 0 && ly == 0, "B on: opposite keys still cancel");
        poll_keys("WAD", &lx, &ly);
        check(lx == 0 && ly == 32767, "B on: W+A+D is W");
    } else {
        check(fabs(wd / w - 1.41421356) < 0.001, "B off: W+D is the old 1.414 x W");
    }
    /* the legacy numpad layout shares the helper */
    _putenv_s("RECOMP_KEYBOARD_LAYOUT", "legacy");
    poll_keys("\x68\x66", &lx, &ly);   /* VK_NUMPAD8 + VK_NUMPAD6 */
    printf("  B legacy numpad 8+6 -> (%d, %d)\n", lx, ly);
    check(expect_normalised ? (lx == 23170 && ly == 23170) : (lx == 32767 && ly == 32767), "B legacy numpad diagonal follows the switch");
    memset(held, 0, sizeof held);
}

/* ---------------- C: pc_storage.c ---------------- */
static char root[MAX_PATH];
static void make_dir(const char *path) { char cmd[MAX_PATH + 32]; snprintf(cmd, sizeof cmd, "mkdir \"%s\" >nul 2>nul", path); system(cmd); }
static void touch(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (f) { fputs(text, f); fclose(f); }
}
static int exists(const char *path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }
static void set_age(const char *path, int days_ago)
{
    HANDLE h = CreateFileA(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    FILETIME ft; ULARGE_INTEGER u;
    GetSystemTimeAsFileTime(&ft);
    u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
    u.QuadPart -= (ULONGLONG)days_ago * 86400ull * 10000000ull;
    ft.dwLowDateTime = u.LowPart; ft.dwHighDateTime = u.HighPart;
    if (h != INVALID_HANDLE_VALUE) { SetFileTime(h, NULL, NULL, &ft); CloseHandle(h); }
}
static void make_ns(const char *cache, const char *name, int days_ago)
{
    char p[MAX_PATH], q[MAX_PATH];
    snprintf(p, sizeof p, "%s\\%s", cache, name); make_dir(p);
    snprintf(q, sizeof q, "%s\\Missions", p); make_dir(q);
    snprintf(q, sizeof q, "%s\\Missions\\MASaveGame.wdf", p); touch(q, "wdf");
    snprintf(q, sizeof q, "%s\\x.cache", p); touch(q, "cache");
    set_age(p, days_ago);
    snprintf(q, sizeof q, "%s\\Missions\\MASaveGame.wdf", p); set_age(q, days_ago);
}
static void part_c(void)
{
    char cache[MAX_PATH], save[MAX_PATH], p[MAX_PATH], q[MAX_PATH], precious[MAX_PATH], cmd[2 * MAX_PATH + 64];
    int removed;
    snprintf(root, sizeof root, "%s\\ft_rt_test_%lu", getenv("TEMP") ? getenv("TEMP") : ".", GetCurrentProcessId());
    make_dir(root);
    snprintf(save, sizeof save, "%s\\Saved Games", root); make_dir(save);
    snprintf(cache, sizeof cache, "%s\\Cache", save); make_dir(cache);
    snprintf(p, sizeof p, "%s\\UserData", save); make_dir(p);
    snprintf(q, sizeof q, "%s\\UserData\\MASave.sav", save); touch(q, "profile");
    snprintf(precious, sizeof precious, "%s\\precious", root); make_dir(precious);
    snprintf(q, sizeof q, "%s\\keep.txt", precious); touch(q, "precious");
    make_ns(cache, "PC2-current0000000a", 1);
    make_ns(cache, "PC2-aaaaaaaaaaaaaa01", 50);
    make_ns(cache, "PC2-bbbbbbbbbbbbbb02", 40);
    make_ns(cache, "PC2-cccccccccccccc03", 30);   /* newest stale */
    make_ns(cache, "PC2-dddddddddddddd04", 20);   /* second newest stale */
    make_ns(cache, "PC3-future", 90);            /* not a PC2 namespace */
    snprintf(p, sizeof p, "%s\\old.cache", cache); touch(p, "root-level cache file");
    /* a junction inside the oldest stale namespace must not be followed */
    snprintf(cmd, sizeof cmd, "mklink /J \"%s\\PC2-aaaaaaaaaaaaaa01\\link\" \"%s\" >nul 2>nul", cache, precious);
    system(cmd);
    snprintf(p, sizeof p, "%s\\PC2-aaaaaaaaaaaaaa01\\link", cache);
    check(exists(p), "C junction created");
    snprintf(p, sizeof p, "%s\\PC2-aaaaaaaaaaaaaa01", cache);
    set_age(p, 50);   /* creating the link touched the folder */

    removed = ma2_pc_prune_cache_namespaces(cache, "PC2-current0000000a", 2);
    check(removed == 2, "C removed the two oldest stale namespaces");
    snprintf(p, sizeof p, "%s\\PC2-aaaaaaaaaaaaaa01", cache); check(!exists(p), "C oldest stale removed");
    snprintf(p, sizeof p, "%s\\PC2-bbbbbbbbbbbbbb02", cache); check(!exists(p), "C second oldest stale removed");
    snprintf(p, sizeof p, "%s\\PC2-cccccccccccccc03", cache); check(exists(p), "C newest stale kept");
    snprintf(p, sizeof p, "%s\\PC2-dddddddddddddd04", cache); check(exists(p), "C second newest stale kept");
    snprintf(p, sizeof p, "%s\\PC2-current0000000a", cache); check(exists(p), "C current namespace kept");
    snprintf(p, sizeof p, "%s\\PC2-current0000000a\\Missions\\MASaveGame.wdf", cache); check(exists(p), "C current checkpoint kept");
    snprintf(p, sizeof p, "%s\\PC3-future", cache); check(exists(p), "C non-PC2 folder untouched");
    snprintf(p, sizeof p, "%s\\old.cache", cache); check(exists(p), "C root-level file untouched");
    snprintf(p, sizeof p, "%s\\UserData\\MASave.sav", save); check(exists(p), "C UserData save untouched");
    snprintf(p, sizeof p, "%s\\keep.txt", precious); check(exists(p), "C junction target survives (reparse point not followed)");
    removed = ma2_pc_prune_cache_namespaces(cache, "PC2-current0000000a", 2);
    check(removed == 0, "C second pass removes nothing");
    removed = ma2_pc_prune_cache_namespaces(cache, "PC2-cccccccccccccc03", 2);
    check(removed == 0, "C with another current, only 2 stale remain (current0, dddd): nothing removed");
    removed = ma2_pc_prune_cache_namespaces(cache, "", 2);
    check(removed == 0, "C empty current namespace: no cleanup");
    removed = ma2_pc_prune_cache_namespaces("Z:\\does\\not\\exist", "PC2-x", 2);
    check(removed == 0, "C missing Cache folder is fine");

    /* first-run INI creation: the hook creates a missing file, never touches an existing one */
    {
        char defaults[MAX_PATH], ini[MAX_PATH], buf[64];
        snprintf(defaults, sizeof defaults, "%s\\pc_settings.defaults.ini", root);
        touch(defaults, "[Display]\r\nTextureQuality=0\r\nFrameLimit=0\r\nPreloadShaders=0\r\n[Audio]\r\nVolume=100\r\n");
        snprintf(ini, sizeof ini, "%s\\fresh.ini", root);
        _putenv_s("RECOMP_PC_SETTINGS_INI", ini);
        _putenv_s("RECOMP_FIRSTRUN_TEST", "1");
        _putenv_s("RECOMP_FIRSTRUN_HW", "vram=2048,ram=8192,cpus=8,battery=1,disk=ssd,desktop=2560x1440");
        /* W-03: only the 2x pack is installed, so TQ 1 stays 1 (and 2 would clamp to 1) */
        snprintf(q, sizeof q, "%s\\packs", root); _mkdir(q);
        snprintf(q, sizeof q, "%s\\packs\\2x", root); _mkdir(q);
        snprintf(q, sizeof q, "%s\\packs\\2x\\index.json", root); touch(q, "{}");
        snprintf(q, sizeof q, "%s\\packs", root); _putenv_s("RECOMP_TEXTURE_PACK_DIR", q);
        check(ma2_pc_settings_path(defaults, p, sizeof p) && !strcmp(p, ini), "C settings path returns the override");
        GetPrivateProfileStringA("Display", "TextureQuality", "?", buf, sizeof buf, ini); check(!strcmp(buf, "1"), "C first run: TextureQuality=1 (2 GB dGPU laptop SSD)");
        GetPrivateProfileStringA("Display", "FrameLimit", "?", buf, sizeof buf, ini); check(!strcmp(buf, "60"), "C first run: FrameLimit=60");
        GetPrivateProfileStringA("Display", "PreloadShaders", "?", buf, sizeof buf, ini); check(!strcmp(buf, "1"), "C first run: PreloadShaders=1");
        GetPrivateProfileStringA("Audio", "Threads", "?", buf, sizeof buf, ini); check(!strcmp(buf, "low"), "C first run: Audio Threads=low (laptop, 8 cpus)");
        GetPrivateProfileStringA("Audio", "Volume", "?", buf, sizeof buf, ini); check(!strcmp(buf, "100"), "C first run: other packaged values kept");
        GetPrivateProfileStringA("Display", "Fullscreen", "?", buf, sizeof buf, ini); check(!strcmp(buf, "1"), "C first run: Fullscreen=1");
        GetPrivateProfileStringA("Display", "WindowWidth", "?", buf, sizeof buf, ini); check(!strcmp(buf, "2560"), "C first run: WindowWidth=desktop");
        GetPrivateProfileStringA("Display", "WindowHeight", "?", buf, sizeof buf, ini); check(!strcmp(buf, "1440"), "C first run: WindowHeight=desktop");
        /* no pack installed at all: TQ clamps to 0 */
        {
            char ini2[MAX_PATH];
            snprintf(ini2, sizeof ini2, "%s\\fresh2.ini", root);
            snprintf(q, sizeof q, "%s\\nopacks", root); _putenv_s("RECOMP_TEXTURE_PACK_DIR", q);
            _putenv_s("RECOMP_PC_SETTINGS_INI", ini2);
            ma2_pc_settings_path(defaults, p, sizeof p);
            GetPrivateProfileStringA("Display", "TextureQuality", "?", buf, sizeof buf, ini2); check(!strcmp(buf, "0"), "C first run, no pack installed: TextureQuality clamped to 0");
            _putenv_s("RECOMP_PC_SETTINGS_INI", ini);
            _putenv_s("RECOMP_TEXTURE_PACK_DIR", "");
        }
        /* user edits, then a second start: nothing is rewritten */
        WritePrivateProfileStringA("Display", "TextureQuality", "2", ini);
        WritePrivateProfileStringA("Display", "FrameLimit", "144", ini);
        _putenv_s("RECOMP_FIRSTRUN_HW", "vram=128,ram=4000,cpus=4,battery=1,disk=hdd");
        ma2_pc_settings_path(defaults, p, sizeof p);
        GetPrivateProfileStringA("Display", "TextureQuality", "?", buf, sizeof buf, ini); check(!strcmp(buf, "2"), "C existing file: TextureQuality untouched");
        GetPrivateProfileStringA("Display", "FrameLimit", "?", buf, sizeof buf, ini); check(!strcmp(buf, "144"), "C existing file: FrameLimit untouched");
        /* without the test switch an override path never creates a file */
        _putenv_s("RECOMP_FIRSTRUN_TEST", "0");
        snprintf(q, sizeof q, "%s\\missing.ini", root);
        _putenv_s("RECOMP_PC_SETTINGS_INI", q);
        ma2_pc_settings_path(defaults, p, sizeof p);
        check(!exists(q), "C override path without RECOMP_FIRSTRUN_TEST=1: no file created");
        _putenv_s("RECOMP_PC_SETTINGS_INI", "");
        _putenv_s("RECOMP_FIRSTRUN_HW", "");
    }
    snprintf(cmd, sizeof cmd, "rmdir /s /q \"%s\" >nul 2>nul", root);
    /* remove the junction first so rmdir cannot reach its target through it */
    snprintf(p, sizeof p, "%s\\PC2-aaaaaaaaaaaaaa01\\link", cache); RemoveDirectoryA(p);
    system(cmd);
    printf("  C: cleanup and first-run INI checked on %s\n", root);
}

/* pc_storage.c logs paths through the runtime's privacy-safe formatter (kernel layer); the test prints them as is. */
const char *xbox_log_path(const char *path, char *out, size_t size)
{
    snprintf(out, size, "%s", path ? path : "");
    return out;
}

int main(int argc, char **argv)
{
    int off = argc > 1 && !strcmp(argv[1], "off");
    if (off) _putenv_s("RECOMP_KEY_DIAG_NORM", "0");
    else _putenv_s("RECOMP_KEY_DIAG_NORM", "");
    if (!off) { part_a(); part_c(); }
    part_b(!off);
    printf("%s: %u checks, %u failures\n", off ? "ft_rt_test (off)" : "ft_rt_test", checks, failures);
    if (!off && !failures) {
        char cmd[MAX_PATH + 8];
        snprintf(cmd, sizeof cmd, "\"%s\" off", argv[0]);
        if (system(cmd)) failures++;
    }
    return failures ? 1 : 0;
}
