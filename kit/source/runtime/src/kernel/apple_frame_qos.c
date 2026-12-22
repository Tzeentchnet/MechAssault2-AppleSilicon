/* The game thread and the pushbuffer thread ran at default QoS on macOS. In a 180 s mission sample
 * (2026-12-22) both 37-43 ms frames had these two threads runnable for the whole interval with only
 * 7-17 ms of CPU each: other work on the Mac had the cores. User-interactive QoS puts them ahead of
 * default work, as it does for the APU and DSP threads (RECOMP_APU_QOS). RECOMP_FRAME_QOS=0 keeps
 * host default scheduling (A/B). */
#include "apple_frame_qos.h"

#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>

void apple_frame_thread_qos(const char *name)
{
    const char *setting = getenv("RECOMP_FRAME_QOS");
    int on = !(setting && *setting == '0');
    int error = on ? pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) : 0;
    fprintf(stderr, "[THREAD] macOS QoS for the %s thread: %s\n", name,
            !on ? "host default (RECOMP_FRAME_QOS=0)" : error ? "host default (request refused)" : "user-interactive");
}
