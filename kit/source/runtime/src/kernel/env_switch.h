/* env_switch.h: reading an on/off RECOMP_* switch from its value, not from whether it is set.
 *
 * Several runtime switches were read as "on when the variable exists" (getenv(...) != NULL), so
 * RECOMP_ASYNC_IO=0 kept asynchronous I/O ON without a word (found 1.2.2, report TB6ZJS investigation; the
 * game hangs with it off, so kernel_bridge.c still keeps it on and uses this only to say the value is ignored). This
 * reads the value: unset, or "0" (any number of zeros), "off", "false", "no" (any case, surrounding spaces ignored) is off;
 * anything else, including an empty value, is on. Pure, no Windows calls (tests/game/env_switch_test.c). */
#ifndef ENV_SWITCH_H
#define ENV_SWITCH_H

static int env_switch_word(const char *v, const char *w)
{
    while (*v == ' ' || *v == '\t') v++;
    while (*w) {
        char c = *v;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != *w) return 0;
        v++; w++;
    }
    while (*v == ' ' || *v == '\t') v++;
    return *v == 0;
}

static int env_switch_zeros(const char *v)
{
    int n = 0;
    while (*v == ' ' || *v == '\t') v++;
    while (*v == '0') { v++; n++; }
    while (*v == ' ' || *v == '\t') v++;
    return n > 0 && *v == 0;
}

/* 1 = on. NULL (unset) = off; "0" (or "00"...) / "off" / "false" / "no" = off; any other value = on. */
static int env_switch_on(const char *v)
{
    if (!v) return 0;
    return !(env_switch_zeros(v) || env_switch_word(v, "off") || env_switch_word(v, "false") || env_switch_word(v, "no"));
}

#endif
