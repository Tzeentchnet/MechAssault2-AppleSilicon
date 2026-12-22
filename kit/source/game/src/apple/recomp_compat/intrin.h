#ifndef MA2_APPLE_RECOMP_INTRIN_H
#define MA2_APPLE_RECOMP_INTRIN_H

/* MSVC's compiler barrier, used by the game-side environment cache. */
#define _ReadWriteBarrier() __asm__ __volatile__("" ::: "memory")

/* RECOMP_TEST_FRAMECPU (recomp_manual.c) compares the calling thread's CPU time with a clock in the
 * same unit: nanoseconds for both here, TSC cycles on Windows. */
#include <stdint.h>
#include <time.h>
#define __rdtsc() ((uint64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
static inline int ma2_apple_thread_cpu_ns(uint64_t *time)
{
    *time = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    return *time != 0;
}
/* The calling thread only, as the one caller uses it. */
#define QueryThreadCycleTime(thread, time) ((void)(thread), ma2_apple_thread_cpu_ns((uint64_t *)(time)))

#endif
