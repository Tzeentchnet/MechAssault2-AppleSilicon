/* TEST-ONLY simulated pads for sdl_pads.c: SDL3 virtual gamepads (no driver, no hardware).
 *
 * OFF unless one of these environment variables is set to something non-empty:
 *
 *   RECOMP_TEST_SDL_SCRIPT   inline script, applied once, times relative to SDL's start
 *   RECOMP_TEST_SDL_FILE     path of a live command file, re-read whenever its bytes change (times relative to
 *                            the moment the change was seen); add a "#n" comment to resend the same commands
 *
 * While active, SDL's HIDAPI and DirectInput paths are off, so a real pad on the test PC cannot take part
 * (Xbox pads still go through XInput, or through the XInput test shim, RECOMP_TEST_XINPUT_*).
 *
 * The grammar is the XInput shim's (xinput_test_shim.h), so the same lines drive either kind of pad:
 *   AT_MS:PAD:CMD[,CMD...]      entries separated by ';' or newlines, '#' to the end of the line is a comment
 *   PAD                         0-3, the simulated pad (not the host slot it lands in)
 *   on[=ps5|ps4|switch|generic|xbox]   attach a pad (default ps5: a DualSense); xbox proves the XInput filter
 *   off                         detach it (hot-unplug)
 *   btn=<mask>                  XInput wButtons (0x1000 = A = Cross, 0x0010 = START = Options, ...)
 *   lt= rt=                     triggers 0-255
 *   lx= ly= rx= ry=             sticks -32768..32767, Y up (XInput convention)
 *   touch=0/1                   the touchpad click
 * Example: "0:0:on=ps5;1500:0:btn=0x1000;1700:0:btn=0;4000:0:off"
 *
 * Every applied command logs "[TEST-SDL] ...", and so does every rumble the game sends to a simulated pad. */

enum { SDLT_ON = 1, SDLT_OFF, SDLT_BTN, SDLT_LT, SDLT_RT, SDLT_LX, SDLT_LY, SDLT_RX, SDLT_RY, SDLT_TOUCH };
typedef struct { LONGLONG at; int pad, op, value; } SdltEvent;
typedef struct { SDL_JoystickID id; SDL_Joystick *joy; uint16_t low, high; } SdltPad;
#define SDLT_MAX_EVENTS 512
static SdltEvent sdlt_events[SDLT_MAX_EVENTS];
static int sdlt_count, sdlt_next;
static SdltPad sdlt_pads[4];
static LONGLONG sdlt_base, sdlt_file_check;
static const char *sdlt_file;
static char *sdlt_file_text;
static unsigned sdlt_log_lines;

static const struct { const char *name; uint16_t vendor, product; const char *label; } sdlt_kinds[] = {
    { "ps5", 0x054C, 0x0CE6, "Test DualSense" }, { "ps4", 0x054C, 0x09CC, "Test DualShock 4" },
    { "switch", 0x057E, 0x2009, "Test Switch Pro" }, { "generic", 0x1209, 0x0001, "Test generic pad" },
    { "xbox", 0x045E, 0x0B12, "Test Xbox pad" } };

static void sdlt_log(const char *what, int pad, long value)
{
    if (sdlt_log_lines >= 600) return;
    sdlt_log_lines++;
    fprintf(stderr, "[TEST-SDL] t=%lld pad=%d %s %ld\n", (long long)((sdlp_us() - sdlt_base) / 1000), pad, what, value);
}

static int sdlt_wanted(void)
{
    const char *s = getenv("RECOMP_TEST_SDL_SCRIPT"), *f = getenv("RECOMP_TEST_SDL_FILE");
    return (s && *s) || (f && *f);
}

static int sdlt_parse(const char *text, LONGLONG base_us)
{
    int added = 0;
    const char *p = text;
    while (p && *p) {
        char *end;
        unsigned long at;
        long pad;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ';') p++;
        if (*p == '#') { while (*p && *p != '\n') p++; continue; }
        if (!*p) break;
        at = strtoul(p, &end, 10);
        if (end == p || *end != ':') { fprintf(stderr, "[TEST-SDL] bad script near: %.24s\n", p); break; }
        p = end + 1;
        pad = strtol(p, &end, 10);
        if (end == p || *end != ':' || pad < 0 || pad > 3) { fprintf(stderr, "[TEST-SDL] bad pad near: %.24s\n", p); break; }
        p = end + 1;
        for (;;) {
            int op = 0;
            long value = 0;
            if (!strncmp(p, "off", 3)) { op = SDLT_OFF; p += 3; }
            else if (!strncmp(p, "on", 2)) {
                op = SDLT_ON; p += 2;
                if (*p == '=') {
                    size_t k;
                    p++;
                    for (k = 0; k < sizeof sdlt_kinds / sizeof sdlt_kinds[0]; k++) {
                        size_t n = strlen(sdlt_kinds[k].name);
                        if (!strncmp(p, sdlt_kinds[k].name, n)) { value = (long)k; p += n; break; }
                    }
                }
            } else {
                static const struct { const char *name; int op; } names[] = {
                    { "btn=", SDLT_BTN }, { "lt=", SDLT_LT }, { "rt=", SDLT_RT }, { "lx=", SDLT_LX }, { "ly=", SDLT_LY },
                    { "rx=", SDLT_RX }, { "ry=", SDLT_RY }, { "touch=", SDLT_TOUCH } };
                size_t k;
                for (k = 0; k < sizeof names / sizeof names[0]; k++) {
                    size_t n = strlen(names[k].name);
                    if (!strncmp(p, names[k].name, n)) { op = names[k].op; value = strtol(p + n, &end, 0); p = end; break; }
                }
            }
            if (!op) { fprintf(stderr, "[TEST-SDL] bad command near: %.24s\n", p); return added; }
            if (sdlt_count < SDLT_MAX_EVENTS) {
                SdltEvent *e = &sdlt_events[sdlt_count++];
                e->at = base_us + (LONGLONG)at * 1000; e->pad = (int)pad; e->op = op; e->value = (int)value;
                added++;
            }
            if (*p == ',') { p++; continue; }
            break;
        }
    }
    {   /* keep time order (stable insertion sort) */
        int i;
        for (i = sdlt_next + 1; i < sdlt_count; i++) {
            SdltEvent e = sdlt_events[i];
            int j = i - 1;
            while (j >= sdlt_next && sdlt_events[j].at > e.at) { sdlt_events[j + 1] = sdlt_events[j]; j--; }
            sdlt_events[j + 1] = e;
        }
    }
    return added;
}

static bool SDLCALL sdlt_rumble(void *userdata, uint16_t low, uint16_t high)
{
    SdltPad *t = (SdltPad *)userdata;
    if (t->low != low || t->high != high) {
        t->low = low; t->high = high;
        if (sdlt_log_lines < 600) {
            sdlt_log_lines++;
            fprintf(stderr, "[TEST-SDL] t=%lld pad=%d rumble %u/%u\n", (long long)((sdlp_us() - sdlt_base) / 1000),
                    (int)(t - sdlt_pads), low, high);
        }
    }
    return true;
}

static void sdlt_button(SdltPad *t, SDL_GamepadButton b, int down) { pSDL_SetJoystickVirtualButton(t->joy, (int)b, down != 0); }
static void sdlt_axis(SdltPad *t, SDL_GamepadAxis a, int v)
{
    pSDL_SetJoystickVirtualAxis(t->joy, (int)a, (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
}
static int sdlt_trigger(int v)   /* 0-255 -> a virtual gamepad trigger axis (-32768 = released) */
{
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return -32768 + v * 65535 / 255;
}

static void sdlt_apply(const SdltEvent *e)
{
    SdltPad *t = &sdlt_pads[e->pad];
    static const struct { WORD xinput; SDL_GamepadButton sdl; } map[] = {
        { XINPUT_GAMEPAD_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_UP }, { XINPUT_GAMEPAD_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN },
        { XINPUT_GAMEPAD_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT }, { XINPUT_GAMEPAD_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT },
        { XINPUT_GAMEPAD_START, SDL_GAMEPAD_BUTTON_START }, { XINPUT_GAMEPAD_BACK, SDL_GAMEPAD_BUTTON_BACK },
        { XINPUT_GAMEPAD_LEFT_THUMB, SDL_GAMEPAD_BUTTON_LEFT_STICK }, { XINPUT_GAMEPAD_RIGHT_THUMB, SDL_GAMEPAD_BUTTON_RIGHT_STICK },
        { XINPUT_GAMEPAD_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER },
        { XINPUT_GAMEPAD_A, SDL_GAMEPAD_BUTTON_SOUTH }, { XINPUT_GAMEPAD_B, SDL_GAMEPAD_BUTTON_EAST },
        { XINPUT_GAMEPAD_X, SDL_GAMEPAD_BUTTON_WEST }, { XINPUT_GAMEPAD_Y, SDL_GAMEPAD_BUTTON_NORTH } };
    size_t i;
    if (e->op == SDLT_ON) {
        SDL_VirtualJoystickDesc d;
        if (t->id) return;
        memset(&d, 0, sizeof d);
        d.version = (uint32_t)sizeof d;
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.vendor_id = sdlt_kinds[e->value].vendor;
        d.product_id = sdlt_kinds[e->value].product;
        d.naxes = SDL_GAMEPAD_AXIS_COUNT;
        d.nbuttons = SDL_GAMEPAD_BUTTON_TOUCHPAD + 1;
        d.button_mask = (1u << (SDL_GAMEPAD_BUTTON_TOUCHPAD + 1)) - 1u;
        d.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
        d.name = sdlt_kinds[e->value].label;
        d.userdata = t;
        d.Rumble = sdlt_rumble;
        t->id = pSDL_AttachVirtualJoystick(&d);
        t->joy = t->id ? pSDL_OpenJoystick(t->id) : NULL;
        if (!t->joy) {
            fprintf(stderr, "[TEST-SDL] could not attach a %s (%s)\n", sdlt_kinds[e->value].name, pSDL_GetError());
            if (t->id) pSDL_DetachVirtualJoystick(t->id);
            t->id = 0;
            return;
        }
        sdlt_axis(t, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, sdlt_trigger(0));
        sdlt_axis(t, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, sdlt_trigger(0));
        fprintf(stderr, "[TEST-SDL] t=%lld pad=%d on (%s)\n", (long long)((sdlp_us() - sdlt_base) / 1000), e->pad, sdlt_kinds[e->value].label);
        return;
    }
    if (!t->id) { sdlt_log("ignored (pad not on)", e->pad, e->op); return; }
    switch (e->op) {
    case SDLT_OFF:
        pSDL_CloseJoystick(t->joy);
        pSDL_DetachVirtualJoystick(t->id);
        memset(t, 0, sizeof *t);
        sdlt_log("off", e->pad, 0);
        sdlp_last_scan = 0;
        return;
    case SDLT_BTN:
        for (i = 0; i < sizeof map / sizeof map[0]; i++) sdlt_button(t, map[i].sdl, (e->value & map[i].xinput) != 0);
        sdlt_log("btn", e->pad, e->value);
        return;
    case SDLT_TOUCH: sdlt_button(t, SDL_GAMEPAD_BUTTON_TOUCHPAD, e->value); sdlt_log("touch", e->pad, e->value); return;
    case SDLT_LT: sdlt_axis(t, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, sdlt_trigger(e->value)); sdlt_log("lt", e->pad, e->value); return;
    case SDLT_RT: sdlt_axis(t, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, sdlt_trigger(e->value)); sdlt_log("rt", e->pad, e->value); return;
    case SDLT_LX: sdlt_axis(t, SDL_GAMEPAD_AXIS_LEFTX, e->value); sdlt_log("lx", e->pad, e->value); return;
    case SDLT_LY: sdlt_axis(t, SDL_GAMEPAD_AXIS_LEFTY, -e->value); sdlt_log("ly", e->pad, e->value); return;
    case SDLT_RX: sdlt_axis(t, SDL_GAMEPAD_AXIS_RIGHTX, e->value); sdlt_log("rx", e->pad, e->value); return;
    case SDLT_RY: sdlt_axis(t, SDL_GAMEPAD_AXIS_RIGHTY, -e->value); sdlt_log("ry", e->pad, e->value); return;
    }
}

static void sdlt_announce(void)
{
    const char *s = getenv("RECOMP_TEST_SDL_SCRIPT");
    sdlt_file = getenv("RECOMP_TEST_SDL_FILE");
    if (sdlt_file && !*sdlt_file) sdlt_file = NULL;
    sdlt_base = sdlp_us();
    if (s && *s) sdlt_parse(s, sdlt_base);
    fprintf(stderr, "[TEST-SDL] *** SIMULATED SDL PADS ACTIVE (test only; real non-XInput pads ignored) script=%s file=%s ***\n",
            s && *s ? "yes" : "-", sdlt_file ? "yes" : "-");
}

/* Apply due commands; re-read the live file. sdlp_lock held. */
static void sdlt_pump_locked(void)
{
    LONGLONG now = sdlp_us();
    if (sdlt_file && now - sdlt_file_check >= 10000) {
        FILE *f;
        sdlt_file_check = now;
        if (!fopen_s(&f, sdlt_file, "rb") && f) {
            char buf[8192];
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[n] = 0;
            if (!sdlt_file_text || strcmp(sdlt_file_text, buf)) {
                free(sdlt_file_text);
                sdlt_file_text = _strdup(buf);
                sdlt_parse(buf, now);
            }
        }
    }
    while (sdlt_next < sdlt_count && sdlt_events[sdlt_next].at <= now) sdlt_apply(&sdlt_events[sdlt_next++]);
    if (sdlt_next == sdlt_count) sdlt_next = sdlt_count = 0;   /* room for the next file */
}
