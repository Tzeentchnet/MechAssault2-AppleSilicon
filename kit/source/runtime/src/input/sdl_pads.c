/* Controllers that XInput does not see, through SDL3 (see sdl_pads.h). Windows only. */
#include "sdl_pads.h"
#include "sdl3_min.h"
#include "../platform/pc_switch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define X(ret, name, args) typedef ret (SDLCALL *name##_fn) args; static name##_fn p##name;
SDL3_FUNCTIONS(X)
#undef X

typedef struct {
    SDL_JoystickID id;          /* 0: empty */
    SDL_Gamepad *pad;
    int type;                   /* SdlpPadType */
    XINPUT_STATE state;         /* the last state, as XInput would report it */
    XINPUT_VIBRATION motors;    /* what the game asked for */
    ULONGLONG rumble_tick;      /* GetTickCount64 of the last rumble sent with a motor on */
} SdlpSlot;

static SRWLOCK sdlp_lock = SRWLOCK_INIT;
static volatile LONG sdlp_mode = -1;     /* -1 starting, 0 off (XInput only), 1 reading pads */
static INIT_ONCE sdlp_once = INIT_ONCE_STATIC_INIT;
static HMODULE sdlp_dll;
static SdlpSlot sdlp_slot[SDLP_SLOTS];
static LONGLONG sdlp_qpf, sdlp_last_update, sdlp_last_scan;
static SDL_JoystickID sdlp_skipped[16];  /* XInput pads seen and left to XInput (logged once) */
static int sdlp_skipped_count;
static int sdlp_test;                    /* simulated pads only (sdl_pads_test.h) */

#define SDLP_UPDATE_US 1000              /* SDL's own pad reads, at most once a millisecond */
#define SDLP_SCAN_US 250000              /* new pads are looked for four times a second */
#define SDLP_RUMBLE_MS 60000             /* SDL rumble lasts this long; it is renewed while the game keeps it on */

static LONGLONG sdlp_us(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return sdlp_qpf ? t.QuadPart * 1000000 / sdlp_qpf : 0;
}

#include "sdl_pads_test.h"

/* ---- loading -------------------------------------------------------------------------------------- */

static int sdlp_load(void)
{
    wchar_t path[MAX_PATH + 16];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    wchar_t *slash;
    if (!n || n >= MAX_PATH) return 0;
    slash = wcsrchr(path, L'\\');
    if (!slash) return 0;
    wcscpy_s(slash + 1, (size_t)(path + MAX_PATH + 16 - (slash + 1)), L"SDL3.dll");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "[PC-INPUT] SDL3.dll is not in the game folder: Xbox (XInput) controllers only\n");
        return 0;
    }
    /* The full path, and only the game folder plus the system for its own imports: never a DLL from the PATH. */
    sdlp_dll = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!sdlp_dll) {
        fprintf(stderr, "[PC-INPUT] SDL3.dll did not load (error %lu): Xbox (XInput) controllers only\n", GetLastError());
        return 0;
    }
#define X(ret, name, args) \
    p##name = (name##_fn)(void (*)(void))GetProcAddress(sdlp_dll, #name); \
    if (!p##name) { \
        fprintf(stderr, "[PC-INPUT] SDL3.dll has no %s (too old?): Xbox (XInput) controllers only\n", #name); \
        FreeLibrary(sdlp_dll); sdlp_dll = NULL; return 0; \
    }
    SDL3_FUNCTIONS(X)
#undef X
    return 1;
}

static int sdlp_start_sdl(void)
{
    int v;
    if (!sdlp_load()) return 0;
    sdlp_test = sdlt_wanted();
    /* XInput owns every pad it can see: SDL's XInput-capable paths stay off (no pad is read twice). */
    pSDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    pSDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    pSDL_SetHint(SDL_HINT_JOYSTICK_WGI, "0");
    pSDL_SetHint(SDL_HINT_JOYSTICK_GAMEINPUT, "0");
    pSDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0");
    /* Device arrival is handled on SDL's own thread; pads read while the window is in the background,
     * exactly as XInput does (the game pauses itself on focus loss). */
    pSDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    pSDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (sdlp_test) {   /* simulated pads only: a real pad on the test PC must not take part */
        pSDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");
        pSDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    }
    if (!pSDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "[PC-INPUT] SDL3 did not start (%s): Xbox (XInput) controllers only\n", pSDL_GetError());
        return 0;
    }
    /* No event queue: the pads are read by polling (sdlp_refresh). */
    pSDL_SetGamepadEventsEnabled(false);
    pSDL_SetJoystickEventsEnabled(false);
    v = pSDL_GetVersion();
    fprintf(stderr, "[PC-INPUT] SDL3 %d.%d.%d: PlayStation and other controllers that XInput does not see are read (host slots 4-7)\n",
            v / 1000000, v / 1000 % 1000, v % 1000);
    if (sdlp_test) sdlt_announce();
    return 1;
}

static DWORD WINAPI sdlp_thread(LPVOID unused)
{
    int on;
    (void)unused;
    on = sdlp_start_sdl();
    AcquireSRWLockExclusive(&sdlp_lock);
    InterlockedExchange(&sdlp_mode, on ? 1 : 0);
    ReleaseSRWLockExclusive(&sdlp_lock);
    fflush(stderr);
    return 0;
}

/* Start SDL once, on its own thread, so the first pad poll never waits for device enumeration. */
static BOOL CALLBACK sdlp_begin(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
    LARGE_INTEGER f;
    HANDLE t;
    (void)once; (void)parameter; (void)context;
    QueryPerformanceFrequency(&f);
    sdlp_qpf = f.QuadPart;
    if (!pc_switch("RECOMP_SDL_PADS", "Input", "SdlPads", 1)) {
        fprintf(stderr, "[PC-INPUT] SDL3 controllers off ([Input] SdlPads=0): Xbox (XInput) controllers only\n");
        InterlockedExchange(&sdlp_mode, 0);
        return TRUE;
    }
    /* Wine and Proton already hand every controller to the game as an XInput pad; SDL would only add a second copy
     * of the same pad. There SDL3 is used only when asked for by name (RECOMP_SDL_PADS=1). */
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const char *forced = getenv("RECOMP_SDL_PADS");
        if (ntdll && GetProcAddress(ntdll, "wine_get_version") && !(forced && !strcmp(forced, "1"))) {
            fprintf(stderr, "[PC-INPUT] Wine/Proton: controllers come through Wine's XInput; SDL3 is not used (RECOMP_SDL_PADS=1 uses it)\n");
            InterlockedExchange(&sdlp_mode, 0);
            return TRUE;
        }
    }
    t = CreateThread(NULL, 0, sdlp_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else InterlockedExchange(&sdlp_mode, 0);
    return TRUE;
}

static int sdlp_on(void)
{
    InitOnceExecuteOnce(&sdlp_once, sdlp_begin, NULL, NULL);
    return InterlockedCompareExchange(&sdlp_mode, -1, -1) > 0;
}

int sdlp_available(void) { return sdlp_on(); }

/* ---- which pads ------------------------------------------------------------------------------------ */

static int sdlp_classify(SDL_JoystickID id)
{
    SDL_GamepadType t = pSDL_GetRealGamepadTypeForID(id);
    if (t == SDL_GAMEPAD_TYPE_UNKNOWN || t == SDL_GAMEPAD_TYPE_STANDARD) t = pSDL_GetGamepadTypeForID(id);
    switch (t) {
    case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5: return SDLP_PLAYSTATION;
    case SDL_GAMEPAD_TYPE_XBOX360: case SDL_GAMEPAD_TYPE_XBOXONE: return SDLP_XBOX;
    default: return SDLP_OTHER;
    }
}

/* A pad that XInput reads: SDL leaves it alone. */
static int sdlp_is_xinput_pad(SDL_JoystickID id)
{
    const char *path = pSDL_GetGamepadPathForID(id);
    SDL_GamepadType t = pSDL_GetRealGamepadTypeForID(id);
    if (path) {
        const char *p;
        for (p = path; p[0] && p[1] && p[2]; p++)
            if ((p[0] == 'I' || p[0] == 'i') && (p[1] == 'G' || p[1] == 'g') && p[2] == '_') return 1;
    }
    return t == SDL_GAMEPAD_TYPE_XBOX360 || t == SDL_GAMEPAD_TYPE_XBOXONE || pSDL_GetGamepadVendorForID(id) == 0x045E;
}

static const char *sdlp_type_name(int type)
{
    return type == SDLP_PLAYSTATION ? "PlayStation" : type == SDLP_XBOX ? "Xbox" : "other";
}

/* Close pads that went away; open pads that arrived. sdlp_lock held. */
static void sdlp_scan_locked(void)
{
    int i, j, count = 0;
    SDL_JoystickID *ids;
    for (i = 0; i < SDLP_SLOTS; i++) {
        SdlpSlot *s = &sdlp_slot[i];
        if (s->pad && !pSDL_GamepadConnected(s->pad)) {
            fprintf(stderr, "[PC-INPUT] SDL3 controller left host slot %d\n", 4 + i);
            pSDL_CloseGamepad(s->pad);
            memset(s, 0, sizeof *s);
        }
    }
    ids = pSDL_GetGamepads(&count);
    if (!ids) return;
    for (j = 0; j < count; j++) {
        SDL_JoystickID id = ids[j];
        int known = 0, free_slot = -1, type;
        for (i = 0; i < SDLP_SLOTS; i++) {
            if (sdlp_slot[i].id == id) known = 1;
            else if (!sdlp_slot[i].id && free_slot < 0) free_slot = i;
        }
        for (i = 0; i < sdlp_skipped_count; i++) if (sdlp_skipped[i] == id) known = 1;
        if (known) continue;
        if (sdlp_is_xinput_pad(id)) {
            const char *name = pSDL_GetGamepadNameForID(id);
            fprintf(stderr, "[PC-INPUT] SDL3 leaves \"%s\" to XInput (an XInput pad)\n", name ? name : "controller");
            if (sdlp_skipped_count < (int)(sizeof sdlp_skipped / sizeof sdlp_skipped[0])) sdlp_skipped[sdlp_skipped_count++] = id;
            continue;
        }
        if (free_slot < 0) continue;            /* four SDL pads already; the fifth waits for a free slot */
        type = sdlp_classify(id);
        {
            SdlpSlot *s = &sdlp_slot[free_slot];
            const char *name = pSDL_GetGamepadNameForID(id);
            s->pad = pSDL_OpenGamepad(id);
            if (!s->pad) {
                fprintf(stderr, "[PC-INPUT] SDL3 could not open \"%s\" (%s)\n", name ? name : "controller", pSDL_GetError());
                continue;
            }
            s->id = id;
            s->type = type;
            s->state.dwPacketNumber = 1;
            fprintf(stderr, "[PC-INPUT] SDL3 controller in host slot %d: \"%s\" (%s, %04X:%04X)\n", 4 + free_slot,
                    name ? name : "controller", sdlp_type_name(type),
                    pSDL_GetGamepadVendorForID(id), pSDL_GetGamepadProductForID(id));
        }
    }
    pSDL_free(ids);
}

static SHORT sdlp_flip(int v)   /* SDL's Y axes point down, XInput's up */
{
    v = -v;
    return (SHORT)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}
static BYTE sdlp_trigger(int v)  /* 0..32767 -> 0..255 */
{
    if (v <= 0) return 0;
    v = (v * 255 + 16383) / 32767;
    return (BYTE)(v > 255 ? 255 : v);
}

static void sdlp_read_locked(SdlpSlot *s)
{
    static const struct { SDL_GamepadButton sdl; WORD xinput; } map[] = {
        { SDL_GAMEPAD_BUTTON_DPAD_UP, XINPUT_GAMEPAD_DPAD_UP }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_DOWN },
        { SDL_GAMEPAD_BUTTON_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_LEFT }, { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, XINPUT_GAMEPAD_DPAD_RIGHT },
        { SDL_GAMEPAD_BUTTON_START, XINPUT_GAMEPAD_START }, { SDL_GAMEPAD_BUTTON_BACK, XINPUT_GAMEPAD_BACK },
        { SDL_GAMEPAD_BUTTON_TOUCHPAD, XINPUT_GAMEPAD_BACK },    /* PlayStation: the touchpad click is Back too */
        { SDL_GAMEPAD_BUTTON_LEFT_STICK, XINPUT_GAMEPAD_LEFT_THUMB }, { SDL_GAMEPAD_BUTTON_RIGHT_STICK, XINPUT_GAMEPAD_RIGHT_THUMB },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, XINPUT_GAMEPAD_LEFT_SHOULDER }, { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER },
        /* By position: Cross = A, Circle = B, Square = X, Triangle = Y (SDL's south/east/west/north). */
        { SDL_GAMEPAD_BUTTON_SOUTH, XINPUT_GAMEPAD_A }, { SDL_GAMEPAD_BUTTON_EAST, XINPUT_GAMEPAD_B },
        { SDL_GAMEPAD_BUTTON_WEST, XINPUT_GAMEPAD_X }, { SDL_GAMEPAD_BUTTON_NORTH, XINPUT_GAMEPAD_Y } };
    XINPUT_GAMEPAD g;
    size_t i;
    memset(&g, 0, sizeof g);
    for (i = 0; i < sizeof map / sizeof map[0]; i++)
        if (pSDL_GetGamepadButton(s->pad, map[i].sdl)) g.wButtons |= map[i].xinput;
    g.bLeftTrigger = sdlp_trigger(pSDL_GetGamepadAxis(s->pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
    g.bRightTrigger = sdlp_trigger(pSDL_GetGamepadAxis(s->pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
    g.sThumbLX = pSDL_GetGamepadAxis(s->pad, SDL_GAMEPAD_AXIS_LEFTX);
    g.sThumbLY = sdlp_flip(pSDL_GetGamepadAxis(s->pad, SDL_GAMEPAD_AXIS_LEFTY));
    g.sThumbRX = pSDL_GetGamepadAxis(s->pad, SDL_GAMEPAD_AXIS_RIGHTX);
    g.sThumbRY = sdlp_flip(pSDL_GetGamepadAxis(s->pad, SDL_GAMEPAD_AXIS_RIGHTY));
    if (memcmp(&g, &s->state.Gamepad, sizeof g)) {   /* XInput moves the packet number only when the state changes */
        s->state.Gamepad = g;
        s->state.dwPacketNumber++;
    }
}

/* Pump SDL and read every open pad (at most once a millisecond). sdlp_lock held. */
static void sdlp_refresh_locked(void)
{
    LONGLONG now = sdlp_us();
    ULONGLONG tick;
    int i;
    if (sdlp_last_update && now - sdlp_last_update < SDLP_UPDATE_US) return;
    sdlp_last_update = now;
    if (sdlp_test) sdlt_pump_locked();
    pSDL_UpdateGamepads();
    if (!sdlp_last_scan || now - sdlp_last_scan >= SDLP_SCAN_US) {
        sdlp_last_scan = now;
        sdlp_scan_locked();
    }
    tick = GetTickCount64();
    for (i = 0; i < SDLP_SLOTS; i++) {
        SdlpSlot *s = &sdlp_slot[i];
        if (!s->pad) continue;
        if (!pSDL_GamepadConnected(s->pad)) { sdlp_last_scan = 0; continue; }   /* closed on the next refresh */
        sdlp_read_locked(s);
        if ((s->motors.wLeftMotorSpeed || s->motors.wRightMotorSpeed) && tick - s->rumble_tick > SDLP_RUMBLE_MS / 2) {
            pSDL_RumbleGamepad(s->pad, s->motors.wLeftMotorSpeed, s->motors.wRightMotorSpeed, SDLP_RUMBLE_MS);
            s->rumble_tick = tick;
        }
    }
}

/* ---- the XInput-shaped calls ---------------------------------------------------------------------- */

DWORD sdlp_get_state(DWORD index, XINPUT_STATE *state)
{
    DWORD result = ERROR_DEVICE_NOT_CONNECTED;
    if (index >= SDLP_SLOTS || !state || !sdlp_on()) return ERROR_DEVICE_NOT_CONNECTED;
    AcquireSRWLockExclusive(&sdlp_lock);
    sdlp_refresh_locked();
    if (sdlp_slot[index].pad && pSDL_GamepadConnected(sdlp_slot[index].pad)) {
        *state = sdlp_slot[index].state;
        result = ERROR_SUCCESS;
    }
    ReleaseSRWLockExclusive(&sdlp_lock);
    return result;
}

DWORD sdlp_set_state(DWORD index, XINPUT_VIBRATION *vibration)
{
    DWORD result = ERROR_DEVICE_NOT_CONNECTED;
    if (index >= SDLP_SLOTS || !vibration || !sdlp_on()) return ERROR_DEVICE_NOT_CONNECTED;
    AcquireSRWLockExclusive(&sdlp_lock);
    {
        SdlpSlot *s = &sdlp_slot[index];
        if (s->pad) {
            int on = vibration->wLeftMotorSpeed || vibration->wRightMotorSpeed;
            if (memcmp(&s->motors, vibration, sizeof *vibration)) {
                /* XInput's left motor is the heavy, low-frequency one, as SDL's first value. */
                pSDL_RumbleGamepad(s->pad, vibration->wLeftMotorSpeed, vibration->wRightMotorSpeed, on ? SDLP_RUMBLE_MS : 0);
                s->rumble_tick = GetTickCount64();
                s->motors = *vibration;
            }
            result = ERROR_SUCCESS;
        }
    }
    ReleaseSRWLockExclusive(&sdlp_lock);
    return result;
}

DWORD sdlp_get_caps(DWORD index, DWORD flags, XINPUT_CAPABILITIES *caps)
{
    XINPUT_STATE state;
    (void)flags;
    if (!caps || sdlp_get_state(index, &state) != ERROR_SUCCESS) return ERROR_DEVICE_NOT_CONNECTED;
    memset(caps, 0, sizeof *caps);
    caps->Type = XINPUT_DEVTYPE_GAMEPAD;
    caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->Gamepad.wButtons = 0xF3FF;
    caps->Gamepad.bLeftTrigger = caps->Gamepad.bRightTrigger = 255;
    caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = -64;
    caps->Vibration.wLeftMotorSpeed = caps->Vibration.wRightMotorSpeed = 0xFFFF;
    return ERROR_SUCCESS;
}

int sdlp_pad_type(DWORD index)
{
    int type;
    if (index >= SDLP_SLOTS || !sdlp_on()) return SDLP_NONE;
    AcquireSRWLockShared(&sdlp_lock);
    type = sdlp_slot[index].pad ? sdlp_slot[index].type : SDLP_NONE;
    ReleaseSRWLockShared(&sdlp_lock);
    return type;
}
