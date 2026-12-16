#import <Foundation/Foundation.h>

#include "host_shell.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Held while the window is open. Without it macOS may App Nap the process
 * when its window is hidden or not frontmost, which coalesces timers and
 * throttles every thread, so frames stall and audio underruns. */
static id<NSObject> s_activity;

int ma2_host_activity_begin(void)
{
    if (s_activity) return 1;
    const char *allow = getenv("RECOMP_APP_NAP");
    if (allow && strcmp(allow, "1") == 0) {
        fprintf(stderr, "[HOST] App Nap: allowed (RECOMP_APP_NAP=1)\n");
        return 0;
    }
    @autoreleasepool {
        NSActivityOptions options = NSActivityUserInitiated | NSActivityLatencyCritical;
        s_activity = [[NSProcessInfo processInfo]
            beginActivityWithOptions:options reason:@"Running the game"];
    }
    fprintf(stderr, "[HOST] App Nap: %s (user-initiated, latency-critical activity)\n",
            s_activity ? "disabled" : "activity failed");
    return s_activity != nil;
}

void ma2_host_activity_end(void)
{
    if (!s_activity) return;
    @autoreleasepool {
        [[NSProcessInfo processInfo] endActivity:s_activity];
    }
    s_activity = nil;
}
