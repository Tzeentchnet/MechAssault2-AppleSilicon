/* See guest_stop.h. Saves are written in place on POSIX hosts (the atomic saves in kernel_file.c are
 * Windows-only), so a stop between a save's truncation and its last write would leave it damaged: that is
 * what the wait in xbox_GuestStopDue prevents. */
#include "guest_stop.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

enum {
    SAVE_WAIT_LIMIT_MS = 2000,  /* the host gives the whole shutdown five seconds */
    SAVE_QUIET_MS = 250         /* a save is several files, opened one after the other */
};

static atomic_uint_least64_t s_requested_ms;    /* 0 = no stop requested */
static atomic_uint_least64_t s_save_closed_ms;  /* 0 = no save written yet */
static atomic_int s_saves_open;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_worker_left = PTHREAD_COND_INITIALIZER;
static unsigned s_workers;
static int s_workers_closed;

static uint64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u + 1u;   /* never 0 */
}

void xbox_GuestStopRequest(void)
{
    uint_least64_t none = 0;
    atomic_compare_exchange_strong(&s_requested_ms, &none, now_ms());
}

int xbox_GuestStopRequested(void)
{
    return atomic_load_explicit(&s_requested_ms, memory_order_acquire) != 0;
}

int xbox_GuestStopDue(void)
{
    uint64_t requested = atomic_load_explicit(&s_requested_ms, memory_order_acquire);
    if (!requested) return 0;
    int open = atomic_load(&s_saves_open);
    uint64_t closed = atomic_load(&s_save_closed_ms);
    uint64_t now = now_ms();
    if (now >= requested + SAVE_WAIT_LIMIT_MS) return 1;
    return open <= 0 && (!closed || now >= closed + SAVE_QUIET_MS);
}

void xbox_GuestSaveOpened(void)
{
    atomic_fetch_add(&s_saves_open, 1);
}

void xbox_GuestSaveClosed(void)
{
    /* The time first: a reader that sees no open save must also see when the last one closed. */
    atomic_store(&s_save_closed_ms, now_ms());
    atomic_fetch_sub(&s_saves_open, 1);
}

int xbox_GuestWorkerEnter(void)
{
    pthread_mutex_lock(&s_lock);
    int open = !s_workers_closed;
    if (open) ++s_workers;
    pthread_mutex_unlock(&s_lock);
    return open;
}

void xbox_GuestWorkerLeave(void)
{
    pthread_mutex_lock(&s_lock);
    if (s_workers && --s_workers == 0) pthread_cond_broadcast(&s_worker_left);
    pthread_mutex_unlock(&s_lock);
}

int xbox_GuestStopJoinWorkers(unsigned timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000u;
    until.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { ++until.tv_sec; until.tv_nsec -= 1000000000L; }

    pthread_mutex_lock(&s_lock);
    int result = 0;
    while (s_workers && result == 0)
        result = pthread_cond_timedwait(&s_worker_left, &s_lock, &until);
    int joined = s_workers == 0;
    if (joined) s_workers_closed = 1;
    pthread_mutex_unlock(&s_lock);
    return joined;
}
