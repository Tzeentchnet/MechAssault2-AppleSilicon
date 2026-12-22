/* The macOS stall watch: role threads get names, a steady flip cadence writes no report, and an
 * interval over 50 ms writes one that charges the CPU to the thread that used it. */
#include "apple_stall_watch.h"
#include "../platform/pc_cpu_topo.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

static void sleep_ms(long ms)
{
    struct timespec pause = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&pause, NULL);
}

static uint64_t now_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static char role_name[64];

static void *role_thread(void *unused)
{
    (void)unused;
    pc_thread_role_enter(PC_ROLE_APU);
    pthread_getname_np(pthread_self(), role_name, sizeof role_name);
    return NULL;
}

static atomic_int busy_go;
static atomic_ullong busy_tid;

static void *busy_thread(void *unused)
{
    (void)unused;
    pc_thread_role_enter(PC_ROLE_EXECUTOR);
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    atomic_store(&busy_tid, tid);
    while (!atomic_load(&busy_go)) sleep_ms(1);
    /* Spin through the stall: 90 ms of CPU with no flip. */
    uint64_t end = now_ns() + 90000000ull;
    volatile uint64_t sink = 0;
    while (now_ns() < end) sink++;
    atomic_store(&busy_go, 2);
    /* Stay alive until the report is written: a thread gone by then has no CPU time to show. */
    while (atomic_load(&busy_go) != 3) sleep_ms(1);
    return NULL;
}

int main(void)
{
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, role_thread, NULL) == 0);
    pthread_join(thread, NULL);
    CHECK(strcmp(role_name, "ma2.apu") == 0);

    pthread_t busy;
    CHECK(pthread_create(&busy, NULL, busy_thread, NULL) == 0);
    while (!atomic_load(&busy_tid)) sleep_ms(1);

    /* 400 ms of 5 ms flips: snapshots fill the ring, and no interval reaches 50 ms. */
    for (int i = 0; i < 80; ++i) {
        apple_stall_watch_flip();
        sleep_ms(5);
    }
    CHECK(apple_stall_watch_reports() == 0);

    /* The stall: no flip while the busy thread spins. */
    atomic_store(&busy_go, 1);
    while (atomic_load(&busy_go) != 2) sleep_ms(1);
    apple_stall_watch_flip();
    uint64_t deadline = now_ns() + 1000000000ull;
    while (apple_stall_watch_reports() == 0 && now_ns() < deadline) sleep_ms(5);
    CHECK(apple_stall_watch_reports() == 1);
    double busy_ms = apple_stall_watch_last_cpu_ms(atomic_load(&busy_tid));
    fprintf(stderr, "busy thread cpu over the stall: %.1f ms\n", busy_ms);
    CHECK(busy_ms >= 60.0);
    uint64_t main_tid = 0;
    pthread_threadid_np(NULL, &main_tid);
    double main_ms = apple_stall_watch_last_cpu_ms(main_tid);
    CHECK(main_ms >= 0.0 && main_ms < 20.0);   /* main slept through it */
    atomic_store(&busy_go, 3);
    pthread_join(busy, NULL);

    /* Steady flips again: no new report. */
    for (int i = 0; i < 40; ++i) {
        apple_stall_watch_flip();
        sleep_ms(5);
    }
    CHECK(apple_stall_watch_reports() == 1);

    /* Intervals that end just past the limit are all reported; ones that are sampled but end within
     * it are not. */
    for (int i = 0; i < 16; ++i) {
        sleep_ms(i & 1 ? 30 : 45);   /* 5 ms have passed since the last flip */
        for (int flip = 0; flip < 4; ++flip) {
            apple_stall_watch_flip();
            sleep_ms(5);
        }
    }
    fprintf(stderr, "reports after 8 intervals just over the limit: %u\n", apple_stall_watch_reports() - 1);
    CHECK(apple_stall_watch_reports() == 9);
    puts("stall_watch: ok");
    return 0;
}
