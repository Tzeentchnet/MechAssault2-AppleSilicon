/* Controllers that XInput does not see (PlayStation, Switch and generic pads), read through SDL3.
 *
 * 1.2.2 (report MA2-PUHRR7, owner decision 11-26): the game reads Xbox pads through XInput exactly as
 * before. SDL3.dll, shipped next to the game, adds every other pad. xinput_device.c shows them to the
 * rest of the game as host slots 4-7 (XInput owns 0-3), so the active-pad hop, split screen, the
 * native settings pages and the report screen take them like any other pad.
 *
 * SDL3.dll is loaded at run time from the game's own folder. When it is missing, does not load, or
 * [Input] SdlPads=0 (env RECOMP_SDL_PADS=0), every call here says "no pad" and the game reads XInput
 * only, as in 1.2.1.
 *
 * A pad XInput already reads is never opened here (no pad is read twice): SDL's own XInput, Raw
 * Input, Windows.Gaming.Input, GameInput and HIDAPI-Xbox paths are off, and a pad whose device path
 * marks it as an XInput device ("IG_"), whose type is Xbox, or whose vendor is Microsoft is skipped.
 *
 * Test only: RECOMP_TEST_SDL_SCRIPT / RECOMP_TEST_SDL_FILE attach simulated pads (SDL virtual
 * gamepads: DualSense, DualShock 4, Switch Pro, generic, Xbox), see sdl_pads_test.h. */
#ifndef MA2_SDL_PADS_H
#define MA2_SDL_PADS_H

#include <windows.h>
#include <xinput.h>

#define SDLP_SLOTS 4            /* host slots 4..7 in xinput_device.c */

enum SdlpPadType { SDLP_NONE = 0, SDLP_XBOX = 1, SDLP_PLAYSTATION = 2, SDLP_OTHER = 3 };

/* Pad `index` (0-3): the same contract as XInputGetState / XInputSetState / XInputGetCapabilities. */
DWORD sdlp_get_state(DWORD index, XINPUT_STATE *state);
DWORD sdlp_set_state(DWORD index, XINPUT_VIBRATION *vibration);
DWORD sdlp_get_caps(DWORD index, DWORD flags, XINPUT_CAPABILITIES *caps);
/* What kind of pad sits in `index` (SDLP_NONE when empty). */
int sdlp_pad_type(DWORD index);
/* 1 when SDL3 loaded and is reading pads. */
int sdlp_available(void);

#endif
