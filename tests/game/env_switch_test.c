/* Unit test for kit/source/runtime/src/kernel/env_switch.h (reads an on/off RECOMP_* value; RECOMP_ASYNC_IO=0 is reported).
 * Build: cl /nologo /W3 /WX tests\game\env_switch_test.c */
#include <stdio.h>
#include "../../kit/source/runtime/src/kernel/env_switch.h"

static int checks, failed;
static void expect(const char *v, int want)
{
    int got = env_switch_on(v);
    checks++;
    if (got != want) { failed++; printf("FAIL: \"%s\" -> %d, want %d\n", v ? v : "(unset)", got, want); }
}

int main(void)
{
    expect(NULL, 0);
    expect("0", 0); expect(" 0 ", 0); expect("off", 0); expect("OFF", 0); expect("Off", 0);
    expect("false", 0); expect("FALSE", 0); expect("no", 0); expect("No", 0); expect("\t0", 0); expect("00", 0); expect("000 ", 0);
    expect("1", 1); expect("", 1); expect("on", 1); expect("yes", 1); expect("2", 1); expect("true", 1);
    expect("0x", 1); expect("o", 1); expect("of", 1); expect("offf", 1); expect("nope", 1); expect("0 1", 1);
    printf("env_switch_test: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
