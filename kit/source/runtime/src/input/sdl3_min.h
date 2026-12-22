/* The small part of the SDL3 API that sdl_pads.c uses, for loading SDL3.dll at run time.
 *
 * The types, constants and the SDL_VirtualJoystickDesc layout are copied from the official SDL 3.4.20
 * headers (SDL_init.h, SDL_hints.h, SDL_joystick.h, SDL_gamepad.h; Copyright (C) 1997-2026 Sam Lantinga,
 * zlib licence, see Licenses\SDL3-LICENSE.txt). SDL keeps its ABI stable across every SDL 3.x release,
 * so these values hold for any SDL3.dll; the game ships 3.4.20 (tools/deps.lock.json).
 *
 * No SDL header or import library is needed: every function is looked up with GetProcAddress, and the
 * game runs on XInput alone when SDL3.dll is missing. */
#ifndef MA2_SDL3_MIN_H
#define MA2_SDL3_MIN_H

#include <stdint.h>
#include <stdbool.h>

#define SDLCALL __cdecl

typedef uint32_t SDL_InitFlags;
#define SDL_INIT_JOYSTICK 0x00000200u
#define SDL_INIT_GAMEPAD  0x00002000u

typedef uint32_t SDL_JoystickID;
typedef struct SDL_Gamepad SDL_Gamepad;
typedef struct SDL_Joystick SDL_Joystick;

typedef enum SDL_GamepadType {
    SDL_GAMEPAD_TYPE_UNKNOWN = 0,
    SDL_GAMEPAD_TYPE_STANDARD,
    SDL_GAMEPAD_TYPE_XBOX360,
    SDL_GAMEPAD_TYPE_XBOXONE,
    SDL_GAMEPAD_TYPE_PS3,
    SDL_GAMEPAD_TYPE_PS4,
    SDL_GAMEPAD_TYPE_PS5,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR,
    SDL_GAMEPAD_TYPE_GAMECUBE,
    SDL_GAMEPAD_TYPE_STEAM,
    SDL_GAMEPAD_TYPE_COUNT
} SDL_GamepadType;

typedef enum SDL_GamepadButton {
    SDL_GAMEPAD_BUTTON_INVALID = -1,
    SDL_GAMEPAD_BUTTON_SOUTH,           /* Cross on a PlayStation pad, A on an Xbox pad */
    SDL_GAMEPAD_BUTTON_EAST,            /* Circle / B */
    SDL_GAMEPAD_BUTTON_WEST,            /* Square / X */
    SDL_GAMEPAD_BUTTON_NORTH,           /* Triangle / Y */
    SDL_GAMEPAD_BUTTON_BACK,            /* Share / Create / View */
    SDL_GAMEPAD_BUTTON_GUIDE,
    SDL_GAMEPAD_BUTTON_START,           /* Options / Menu */
    SDL_GAMEPAD_BUTTON_LEFT_STICK,
    SDL_GAMEPAD_BUTTON_RIGHT_STICK,
    SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
    SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
    SDL_GAMEPAD_BUTTON_DPAD_UP,
    SDL_GAMEPAD_BUTTON_DPAD_DOWN,
    SDL_GAMEPAD_BUTTON_DPAD_LEFT,
    SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
    SDL_GAMEPAD_BUTTON_MISC1,
    SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1,
    SDL_GAMEPAD_BUTTON_LEFT_PADDLE1,
    SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2,
    SDL_GAMEPAD_BUTTON_LEFT_PADDLE2,
    SDL_GAMEPAD_BUTTON_TOUCHPAD,        /* PS4/PS5 touchpad click */
    SDL_GAMEPAD_BUTTON_MISC2,
    SDL_GAMEPAD_BUTTON_MISC3,
    SDL_GAMEPAD_BUTTON_MISC4,
    SDL_GAMEPAD_BUTTON_MISC5,
    SDL_GAMEPAD_BUTTON_MISC6,
    SDL_GAMEPAD_BUTTON_COUNT
} SDL_GamepadButton;

typedef enum SDL_GamepadAxis {
    SDL_GAMEPAD_AXIS_INVALID = -1,
    SDL_GAMEPAD_AXIS_LEFTX,
    SDL_GAMEPAD_AXIS_LEFTY,
    SDL_GAMEPAD_AXIS_RIGHTX,
    SDL_GAMEPAD_AXIS_RIGHTY,
    SDL_GAMEPAD_AXIS_LEFT_TRIGGER,      /* 0..32767 */
    SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,
    SDL_GAMEPAD_AXIS_COUNT
} SDL_GamepadAxis;

/* SDL_JoystickType: only the gamepad value is used (virtual test pads). */
#define SDL_JOYSTICK_TYPE_GAMEPAD 1

/* Virtual joysticks (SDL_joystick.h), for the test-only simulated pads. */
typedef enum SDL_SensorType { SDL_SENSOR_INVALID = -1 } SDL_SensorType;
typedef struct SDL_VirtualJoystickTouchpadDesc { uint16_t nfingers; uint16_t padding[3]; } SDL_VirtualJoystickTouchpadDesc;
typedef struct SDL_VirtualJoystickSensorDesc { SDL_SensorType type; float rate; } SDL_VirtualJoystickSensorDesc;
typedef struct SDL_VirtualJoystickDesc {
    uint32_t version;     /* sizeof(SDL_VirtualJoystickDesc) */
    uint16_t type;
    uint16_t padding;
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t naxes;
    uint16_t nbuttons;
    uint16_t nballs;
    uint16_t nhats;
    uint16_t ntouchpads;
    uint16_t nsensors;
    uint16_t padding2[2];
    uint32_t button_mask;
    uint32_t axis_mask;
    const char *name;
    const SDL_VirtualJoystickTouchpadDesc *touchpads;
    const SDL_VirtualJoystickSensorDesc *sensors;
    void *userdata;
    void (SDLCALL *Update)(void *userdata);
    void (SDLCALL *SetPlayerIndex)(void *userdata, int player_index);
    bool (SDLCALL *Rumble)(void *userdata, uint16_t low_frequency_rumble, uint16_t high_frequency_rumble);
    bool (SDLCALL *RumbleTriggers)(void *userdata, uint16_t left_rumble, uint16_t right_rumble);
    bool (SDLCALL *SetLED)(void *userdata, uint8_t red, uint8_t green, uint8_t blue);
    bool (SDLCALL *SendEffect)(void *userdata, const void *data, int size);
    bool (SDLCALL *SetSensorsEnabled)(void *userdata, bool enabled);
    void (SDLCALL *Cleanup)(void *userdata);
} SDL_VirtualJoystickDesc;
/* SDL's own compile-time check of the layout (SDL_joystick.h). */
typedef char sdl3_min_virtual_desc_size[(sizeof(void *) == 8 && sizeof(SDL_VirtualJoystickDesc) == 136) ||
                                        (sizeof(void *) == 4 && sizeof(SDL_VirtualJoystickDesc) == 84) ? 1 : -1];

/* Hints (SDL_hints.h). */
#define SDL_HINT_JOYSTICK_THREAD          "SDL_JOYSTICK_THREAD"
#define SDL_HINT_XINPUT_ENABLED           "SDL_XINPUT_ENABLED"
#define SDL_HINT_JOYSTICK_RAWINPUT        "SDL_JOYSTICK_RAWINPUT"
#define SDL_HINT_JOYSTICK_WGI             "SDL_JOYSTICK_WGI"
#define SDL_HINT_JOYSTICK_GAMEINPUT       "SDL_JOYSTICK_GAMEINPUT"
#define SDL_HINT_JOYSTICK_HIDAPI          "SDL_JOYSTICK_HIDAPI"
#define SDL_HINT_JOYSTICK_HIDAPI_XBOX     "SDL_JOYSTICK_HIDAPI_XBOX"
#define SDL_HINT_JOYSTICK_DIRECTINPUT     "SDL_JOYSTICK_DIRECTINPUT"
#define SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS "SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS"

/* The functions, in the order sdl_pads.c loads them. */
#define SDL3_FUNCTIONS(X) \
    X(bool,              SDL_SetHint, (const char *name, const char *value)) \
    X(bool,              SDL_InitSubSystem, (SDL_InitFlags flags)) \
    X(void,              SDL_QuitSubSystem, (SDL_InitFlags flags)) \
    X(int,               SDL_GetVersion, (void)) \
    X(const char *,      SDL_GetError, (void)) \
    X(void,              SDL_free, (void *mem)) \
    X(void,              SDL_SetJoystickEventsEnabled, (bool enabled)) \
    X(void,              SDL_SetGamepadEventsEnabled, (bool enabled)) \
    X(void,              SDL_UpdateGamepads, (void)) \
    X(SDL_JoystickID *,  SDL_GetGamepads, (int *count)) \
    X(SDL_Gamepad *,     SDL_OpenGamepad, (SDL_JoystickID instance_id)) \
    X(void,              SDL_CloseGamepad, (SDL_Gamepad *gamepad)) \
    X(bool,              SDL_GamepadConnected, (SDL_Gamepad *gamepad)) \
    X(const char *,      SDL_GetGamepadNameForID, (SDL_JoystickID instance_id)) \
    X(const char *,      SDL_GetGamepadPathForID, (SDL_JoystickID instance_id)) \
    X(SDL_GamepadType,   SDL_GetGamepadTypeForID, (SDL_JoystickID instance_id)) \
    X(SDL_GamepadType,   SDL_GetRealGamepadTypeForID, (SDL_JoystickID instance_id)) \
    X(uint16_t,          SDL_GetGamepadVendorForID, (SDL_JoystickID instance_id)) \
    X(uint16_t,          SDL_GetGamepadProductForID, (SDL_JoystickID instance_id)) \
    X(bool,              SDL_GetGamepadButton, (SDL_Gamepad *gamepad, SDL_GamepadButton button)) \
    X(int16_t,           SDL_GetGamepadAxis, (SDL_Gamepad *gamepad, SDL_GamepadAxis axis)) \
    X(bool,              SDL_RumbleGamepad, (SDL_Gamepad *gamepad, uint16_t low, uint16_t high, uint32_t duration_ms)) \
    X(SDL_JoystickID,    SDL_AttachVirtualJoystick, (const SDL_VirtualJoystickDesc *desc)) \
    X(bool,              SDL_DetachVirtualJoystick, (SDL_JoystickID instance_id)) \
    X(SDL_Joystick *,    SDL_OpenJoystick, (SDL_JoystickID instance_id)) \
    X(void,              SDL_CloseJoystick, (SDL_Joystick *joystick)) \
    X(bool,              SDL_SetJoystickVirtualAxis, (SDL_Joystick *joystick, int axis, int16_t value)) \
    X(bool,              SDL_SetJoystickVirtualButton, (SDL_Joystick *joystick, int button, bool down))

#endif
