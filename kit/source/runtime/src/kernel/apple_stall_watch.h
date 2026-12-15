#pragma once
/* macOS stall watch: which thread held up a frame interval over 50 ms (apple_stall_watch.c). */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Each presented frame, from perf_frame under RECOMP_PERF. The first call starts the watcher
 * thread unless RECOMP_STALL_WATCH=0. */
void apple_stall_watch_flip(void);
/* [STALL] reports written so far. */
unsigned apple_stall_watch_reports(void);
/* CPU ms the thread (pthread_threadid_np id) used over the last report's interval, or -1. */
double apple_stall_watch_last_cpu_ms(uint64_t thread_id);

#ifdef __cplusplus
}
#endif
