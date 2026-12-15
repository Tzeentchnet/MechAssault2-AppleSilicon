#include "host_shell.h"

#include <stdlib.h>
#include <string.h>

/* A window extent in points from the environment, as the Windows build reads
 * RECOMP_WINDOW_WIDTH/HEIGHT; out of range or malformed keeps the default. */
static unsigned window_extent(const char *name, unsigned fallback, unsigned low, unsigned high)
{
    const char *text = getenv(name);
    if (!text || !*text) return fallback;
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    return *end || value < low || value > high ? fallback : (unsigned)value;
}

int ma2_host_parse_options(int argc, char *const argv[], Ma2HostSettings *settings)
{
    if (!settings || argc < 1 || !argv) return MA2_OPTIONS_ERROR;
    *settings = (Ma2HostSettings){
        window_extent("RECOMP_WINDOW_WIDTH", 960, 640, 7680),
        window_extent("RECOMP_WINDOW_HEIGHT", 540, 360, 4320), 0, 0, 0};
    int help = 0;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) return MA2_OPTIONS_ERROR;
        if (strcmp(argv[i], "--smoke") == 0) settings->smoke = 1;
        else if (strcmp(argv[i], "--safe-start") == 0) settings->safe_start = 1;
        else if (strcmp(argv[i], "--guest-init-only") == 0) settings->guest_init_only = 1;
        else if (strcmp(argv[i], "--help") == 0) help = 1;
        else return MA2_OPTIONS_ERROR;
    }
    return help ? MA2_OPTIONS_HELP : MA2_OPTIONS_RUN;
}
