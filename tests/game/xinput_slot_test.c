/* EW-B5: active host pad slot, empty-slot probing, pause on unplug, rumble routing,
 * hard-wired key vs binding conflicts, and the test-only fake XInput shim.
 *
 * It includes the real src/input/xinput_device.c (like regression/name_input_merge_test.c) and
 * substitutes only the physical XInput calls and the clock. Part A uses a hand-made mock of the
 * four host slots. Part B drives the same code through the shim (xinput_test_shim.h) with a
 * scripted pad in slot 2 only, replug, two pads, and unplug, on a manual clock.
 *
 * build (from the worktree root, VS developer prompt):
 *   cl /nologo /O1 /W3 /D_CRT_SECURE_NO_WARNINGS /I src tests\xinput_slot_test.c src\platform\pc_frontend.c xinput.lib user32.lib gdi32.lib /Fe:out\xinput_slot_test.exe
 */
#include <windows.h>
#include <xinput.h>
#include <stdio.h>
#include <string.h>

static ULONGLONG g_now = 100000;   /* manual clock, ms */
#define GetTickCount64() (g_now)
#define GetTickCount() ((DWORD)g_now)

static struct { int connected; XINPUT_STATE st; unsigned calls; } mock[4];
static unsigned mock_vib_slot = 99, mock_vib_left, mock_vib_calls;
static DWORD WINAPI test_GetState(DWORD port, XINPUT_STATE *s)
{
    if (port > 3) return ERROR_BAD_ARGUMENTS;
    mock[port].calls++;
    if (!mock[port].connected) return ERROR_DEVICE_NOT_CONNECTED;
    *s = mock[port].st;
    return ERROR_SUCCESS;
}
static DWORD WINAPI test_SetState(DWORD port, XINPUT_VIBRATION *v)
{
    if (port > 3 || !mock[port].connected) return ERROR_DEVICE_NOT_CONNECTED;
    mock_vib_slot = port; mock_vib_left = v->wLeftMotorSpeed; mock_vib_calls++;
    return ERROR_SUCCESS;
}
static DWORD WINAPI test_GetCaps(DWORD port, DWORD flags, XINPUT_CAPABILITIES *c)
{
    (void)flags;
    if (port > 3 || !mock[port].connected) return ERROR_DEVICE_NOT_CONNECTED;
    memset(c, 0, sizeof *c); c->Type = XINPUT_DEVTYPE_GAMEPAD; c->SubType = XINPUT_DEVSUBTYPE_GAMEPAD; c->Flags = (WORD)(0x100 + port);
    return ERROR_SUCCESS;
}
#define XInputGetState test_GetState
#define XInputSetState test_SetState
#define XInputGetCapabilities test_GetCaps
#include "input/xinput_device.c"
#undef XInputGetState
#undef XInputSetState
#undef XInputGetCapabilities

static unsigned char held[256];
int xbox_FramebufferKeyDown(int key) { return (unsigned)key < 256 && held[key]; }
void xbox_FramebufferAcknowledgeKey(int key) { (void)key; }
void xbox_FramebufferMouseDelta(int *x, int *y) { *x = *y = 0; }

static unsigned checks, failures;
static void check(int ok, const char *name) { checks++; if (!ok) { failures++; fprintf(stderr, "FAIL %s\n", name); } }

static void reset_resolver(void)
{
    memset(xi_slot, 0, sizeof xi_slot);
    xi_active_slot = 0; xi_switch_epoch = 0; xi_pause_tap_until = 0; xi_pause_taps = 0;
    memset(mock, 0, sizeof mock);
    mock_vib_slot = 99; mock_vib_calls = 0;
    memset(held, 0, sizeof held);
}
static void to_gamepad(void) { pc_input_note_gamepad(0, 0, 0, 0, 0, 0, 0); pc_input_note_gamepad(1, 0, 0, 0, 0, 0, 0); }
static void xs_events_reset(void)
{
    memset(xs_slots, 0, sizeof xs_slots);
    xs_event_count = xs_event_next = 0;
    free(xs_file_text); xs_file_text = NULL;
}
static ULONGLONG rel(void) { return g_now - xs_base; }
static DWORD poll(XBOX_INPUT_STATE *s) { return xbox_InputGetState(0, s); }
static void run_to(unsigned t) { XBOX_INPUT_STATE s; while (rel() < t) { g_now += 4; poll(&s); } }
static void plug(int slot) { mock[slot].connected = 1; mock[slot].st.dwPacketNumber = 1; }
static void unplug(int slot) { mock[slot].connected = 0; }
static void press(int slot, WORD buttons) { mock[slot].st.Gamepad.wButtons = buttons; mock[slot].st.dwPacketNumber++; }
static void advance(unsigned ms, unsigned step)   /* poll at 4 ms (250/s) while time passes */
{
    XBOX_INPUT_STATE s;
    for (unsigned t = 0; t < ms; t += step) { g_now += step; poll(&s); }
}

int main(void)
{
    XBOX_INPUT_STATE s;
    _putenv_s("RECOMP_KEYBOARD_LAYOUT", "pc");
    pc_setting_set(PC_KEYBOARD, 0);
    pc_input_set_context(PC_INPUT_GAMEPLAY);

    /* ---- A1: no pad at all: empty slots are probed about once a second, not 250 times a second ---- */
    reset_resolver();
    advance(5000, 4);
    unsigned total = mock[0].calls + mock[1].calls + mock[2].calls + mock[3].calls;
    check(poll(&s) == ERROR_DEVICE_NOT_CONNECTED, "A1 no pad: not connected (keyboard off)");
    check(mock[0].calls <= 7 && mock[3].calls <= 7, "A1 an empty slot is probed at most about once a second (5 s -> <= 7 probes)");
    check(total >= 4, "A1 empty slots are still probed");
    printf("  A1: 5 s of 250 Hz polling made %u XInputGetState calls over 4 empty slots (was %u)\n", total, 4u * 1250u);

    /* ---- A2: a pad only in slot 2 works; found within 1 s of plugging in ---- */
    reset_resolver();
    advance(1100, 4);
    plug(2); mock[2].st.Gamepad.sThumbLX = 1234; mock[2].st.Gamepad.wButtons = XINPUT_GAMEPAD_A;
    check(poll(&s) == ERROR_DEVICE_NOT_CONNECTED || poll(&s) == ERROR_SUCCESS, "A2 call is safe right after plug");
    advance(1000, 4);
    check(poll(&s) == ERROR_SUCCESS, "A2 pad only in slot 2: reads succeed within 1 s of plugging in");
    check(xbox_InputActiveSlot() == 2, "A2 active slot is 2");
    check(s.Gamepad.sThumbLX == 1234 && s.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255, "A2 slot 2 state reaches the guest report");
    XBOX_INPUT_CAPABILITIES caps;
    check(xbox_InputGetCapabilities(0, 0, &caps) == ERROR_SUCCESS && caps.Flags == 0x102, "A2 capabilities come from slot 2");
    XINPUT_STATE raw;
    check(xbox_InputPollHostState(&raw) == ERROR_SUCCESS && raw.Gamepad.sThumbLX == 1234, "A2 settings-page read sees slot 2");
    check(xbox_InputAnyPadConnected(), "A2 any-pad check sees slot 2");
    to_gamepad();
    XBOX_VIBRATION vib = { 40000, 20000 };
    check(xbox_InputSetState(0, &vib) == ERROR_SUCCESS && mock_vib_slot == 2 && mock_vib_left == 40000, "A2 guest rumble goes to host slot 2");

    /* ---- A3: two pads: slot 0 first; a new press (not a stick move) on slot 1 takes over ---- */
    reset_resolver();
    plug(0); plug(1);
    poll(&s);
    check(xbox_InputActiveSlot() == 0, "A3 slot 0 is the default");
    mock[1].st.Gamepad.sThumbLX = 30000; mock[1].st.Gamepad.sThumbRY = -30000; mock[1].st.dwPacketNumber++;
    g_now += 4; poll(&s);
    check(xbox_InputActiveSlot() == 0, "A3 a stick move on slot 1 does not take over (drift safe)");
    press(1, XINPUT_GAMEPAD_B);
    g_now += 4; poll(&s);
    check(xbox_InputActiveSlot() == 1, "A3 a new button press on slot 1 takes over");
    check(s.Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 255 && s.Gamepad.sThumbLX == 30000, "A3 the report now carries slot 1");
    DWORD packet_after_switch = s.dwPacketNumber;
    g_now += 4; poll(&s);
    check(s.dwPacketNumber == packet_after_switch, "A3 packet number is stable while nothing changes");
    press(0, XINPUT_GAMEPAD_X);
    g_now += 4; poll(&s);
    check(xbox_InputActiveSlot() == 0 && s.Gamepad.bAnalogButtons[XBOX_BUTTON_X] == 255, "A3 pad 0 pressing a button takes back over");
    check(s.dwPacketNumber != packet_after_switch, "A3 packet number moves across a switch");
    mock[1].st.Gamepad.bLeftTrigger = 200; mock[1].st.dwPacketNumber++;
    g_now += 4; poll(&s);
    check(xbox_InputActiveSlot() == 1, "A3 a trigger press counts as a press");
    {   /* a button already held when a pad is plugged in is not a new press */
        reset_resolver(); plug(0); poll(&s);
        mock[3].connected = 1; mock[3].st.Gamepad.wButtons = XINPUT_GAMEPAD_A;
        advance(1100, 4);
        check(xbox_InputActiveSlot() == 0, "A3 a pad plugged in already holding a button does not steal the slot");
    }

    /* ---- A4: unplug while playing on a gamepad: START tap pauses; falls back to another pad ---- */
    reset_resolver(); plug(0); plug(1); poll(&s); to_gamepad();
    press(1, XINPUT_GAMEPAD_Y); g_now += 4; poll(&s);
    check(xbox_InputActiveSlot() == 1, "A4 setup: playing on slot 1");
    unplug(1); g_now += 4;
    check(poll(&s) == ERROR_SUCCESS && (s.Gamepad.wButtons & XBOX_GAMEPAD_START), "A4 unplug during play: START is reported");
    check(xbox_InputActiveSlot() == 0, "A4 falls back to slot 0");
    g_now += 100; poll(&s);
    check(s.Gamepad.wButtons & XBOX_GAMEPAD_START, "A4 START is held for the tap window");
    g_now += 150; poll(&s);
    check(!(s.Gamepad.wButtons & XBOX_GAMEPAD_START), "A4 START is released after about 200 ms");
    check(xi_pause_taps == 1, "A4 exactly one tap");
    {   /* the only pad is unplugged: still reports a START tap (success), then not connected */
        reset_resolver(); plug(2); advance(1100, 4); to_gamepad(); press(2, XINPUT_GAMEPAD_A); g_now += 4; poll(&s);
        check(xbox_InputActiveSlot() == 2, "A4b setup: only pad in slot 2");
        unplug(2); g_now += 4;
        check(poll(&s) == ERROR_SUCCESS && (s.Gamepad.wButtons & XBOX_GAMEPAD_START) && !s.Gamepad.sThumbLX, "A4b only pad unplugged: neutral report with START");
        g_now += 300;
        check(poll(&s) == ERROR_DEVICE_NOT_CONNECTED, "A4b after the tap the port reports not connected (keyboard off)");
        /* replug in the same slot: seen within 1 s */
        plug(2); advance(1100, 4);
        check(poll(&s) == ERROR_SUCCESS && xbox_InputActiveSlot() == 2, "A4b replug in slot 2 works");
        check(!(s.Gamepad.wButtons & XBOX_GAMEPAD_START), "A4b no stray START after replug");
        /* replug in another slot */
        unplug(2); g_now += 300; poll(&s); plug(1); advance(1100, 4);
        check(poll(&s) == ERROR_SUCCESS && xbox_InputActiveSlot() == 1, "A4b replug in a different slot (1) works");
    }
    {   /* no tap in a menu, or while the keyboard/mouse is the input device */
        reset_resolver(); plug(0); poll(&s); to_gamepad();
        pc_input_set_context(PC_INPUT_MENU);
        unplug(0); g_now += 4; poll(&s); g_now += 4; poll(&s);
        check(xi_pause_taps == 0, "A4c no pause tap in a menu");
        pc_input_set_context(PC_INPUT_GAMEPLAY);
        reset_resolver(); plug(0); poll(&s); pc_input_note_keyboard();
        unplug(0); g_now += 4; poll(&s);
        check(xi_pause_taps == 0 && pc_input_device() == PC_INPUT_KEYBOARD_MOUSE, "A4c no pause tap while the keyboard and mouse is the input device");
    }
    {   /* keyboard on, no pad at all: nothing to pause, keyboard fallback unchanged */
        reset_resolver(); pc_setting_set(PC_KEYBOARD, 1); to_gamepad();
        held[VK_RETURN] = 1;
        check(poll(&s) == ERROR_SUCCESS, "A5 keyboard fallback with no pad still succeeds");
        check(xi_pause_taps == 0, "A5 no pad ever present: no pause tap");
        pc_setting_set(PC_KEYBOARD, 0);
    }

    /* ---- A6: hard-wired arrows / IJKL step aside for user bindings in play ---- */
    reset_resolver();
    pc_binding_set(PC_X, VK_UP); pc_binding_set(PC_Y, 'I');
    held[VK_UP] = 1; held['I'] = 1; held['K'] = 1; held['J'] = 1;
    pc_input_set_context(PC_INPUT_GAMEPLAY);
    keyboard_state(&s);
    check(!(s.Gamepad.wButtons & XBOX_GAMEPAD_DPAD_UP), "A6 Up bound to an action: no D-pad up in play");
    check(s.Gamepad.bAnalogButtons[XBOX_BUTTON_X] == 255 && s.Gamepad.bAnalogButtons[XBOX_BUTTON_Y] == 255, "A6 the bound actions still fire");
    check(s.Gamepad.sThumbRY == -32767 && s.Gamepad.sThumbRX == -32767, "A6 I (bound) adds no stick, K and J still steer");
    pc_input_set_context(PC_INPUT_MENU);
    keyboard_state(&s);
    check(s.Gamepad.wButtons & XBOX_GAMEPAD_DPAD_UP, "A6 in a menu the arrow is still the D-pad");
    pc_input_set_context(PC_INPUT_GAMEPLAY);
    pc_binding_set(PC_X, 'R'); pc_binding_set(PC_Y, 'Q');
    keyboard_state(&s);
    check((s.Gamepad.wButtons & XBOX_GAMEPAD_DPAD_UP) && s.Gamepad.sThumbRY == 0, "A6 unbound: arrows and IJKL behave as before (I and K cancel)");

    /* ======= Part B: the same behaviour through the test-only fake XInput shim ======= */
    check(!xs_enabled(), "B0 the shim is OFF unless an env var enables it (none set in this process)");
    printf("  B0: shim off in a normal run: xs_enabled()=%d\n", xs_enabled());
    reset_resolver();
    xs_events_reset();
    pc_input_set_context(PC_INPUT_GAMEPLAY);
    to_gamepad();
    xs_enable("0:2:on;1500:2:btn=0x1000,lx=777;1700:2:btn=0,lx=0;5000:2:off;6000:2:on;6200:2:btn=0x1000;7000:2:btn=0;"
              "9000:1:on;9100:1:btn=0x2000;9300:2:btn=0x4000;12000:2:off");
    check(xs_enabled(), "B0 enabled by an explicit script");
    run_to(100);
    check(poll(&s) == ERROR_SUCCESS && xbox_InputActiveSlot() == 2, "B1 scripted pad only in slot 2 is found and active");
    run_to(1600);
    check(poll(&s) == ERROR_SUCCESS && s.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255 && s.Gamepad.sThumbLX == 777, "B1 scripted A press and stick reach the guest report");
    run_to(1800);
    check(poll(&s) == ERROR_SUCCESS && !s.Gamepad.bAnalogButtons[XBOX_BUTTON_A] && !s.Gamepad.sThumbLX, "B1 release is seen");
    {   /* unplug at t=5000: the START tap pauses */
        int saw_start = 0, saw_gone = 0;
        run_to(4990);
        while (rel() < 5500) {
            g_now += 4;
            DWORD r = poll(&s);
            if (r == ERROR_SUCCESS && (s.Gamepad.wButtons & XBOX_GAMEPAD_START)) saw_start = 1;
            if (r == ERROR_DEVICE_NOT_CONNECTED) saw_gone = 1;
        }
        check(saw_start, "B2 shim unplug during play: the game gets a START tap (pause)");
        check(saw_gone, "B2 and then the port reports not connected");
        check(xi_pause_taps == 1, "B2 exactly one pause tap");
    }
    {   /* replug at t=6000: seen within the 1 s probe interval */
        run_to(7100);
        check(poll(&s) == ERROR_SUCCESS && xbox_InputActiveSlot() == 2, "B3 replug of the scripted pad in slot 2 works");
        check(!(s.Gamepad.wButtons & XBOX_GAMEPAD_START), "B3 no stray START after the replug");
        check(xi_pause_taps == 1, "B3 replug does not pause");
    }
    {   /* two pads: slot 1 joins at 9000 (idle, no takeover), presses B at 9100 (takeover), slot 2 presses X at 9300 (takes back) */
        run_to(9050);
        check(xbox_InputActiveSlot() == 2, "B4 pad 1 connecting does not take over");
        run_to(9200);
        check(xbox_InputActiveSlot() == 1, "B4 pad 1 pressing B takes over");
        poll(&s); check(s.Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 255, "B4 report carries pad 1");
        run_to(9400);
        check(xbox_InputActiveSlot() == 2, "B4 pad 2 pressing X takes back over");
        poll(&s); check(s.Gamepad.bAnalogButtons[XBOX_BUTTON_X] == 255, "B4 report carries pad 2");
        unsigned taps = (unsigned)xi_pause_taps;
        run_to(12500);                       /* slot 2 unplugs at 12000 */
        check(xbox_InputActiveSlot() == 1 && xi_pause_taps == taps + 1, "B4 unplugging pad 2 falls back to pad 1 and pauses once");
    }
    {   /* live command file */
        char path[MAX_PATH], tmp[MAX_PATH];
        FILE *f;
        GetTempPathA(MAX_PATH, tmp);
        snprintf(path, sizeof path, "%sxinput_shim_live_%lu.txt", tmp, GetCurrentProcessId());
        reset_resolver(); xs_events_reset(); xs_base = g_now; xs_file_path = path; xs_file_check = 0;
        f = fopen(path, "wb"); fputs("0:3:on", f); fclose(f);
        run_to(300);
        check(xbox_InputActiveSlot() == 3 && poll(&s) == ERROR_SUCCESS, "B5 live file: slot 3 connected by a command file");
        f = fopen(path, "wb"); fputs("0:3:btn=0x8000 #1", f); fclose(f);
        run_to(700);
        check(poll(&s) == ERROR_SUCCESS && s.Gamepad.bAnalogButtons[XBOX_BUTTON_Y] == 255, "B5 live file: a rewritten file is applied");
        xs_file_path = NULL; remove(path);
    }
    {   /* bad scripts are rejected, not crashed on */
        xs_events_reset();
        check(xs_parse("garbage", 0) == 0 && xs_parse("0:9:on", 0) == 0 && xs_parse("0:1:frobnicate", 0) == 0, "B6 malformed script entries are ignored");
    }

    printf("xinput slot test: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
