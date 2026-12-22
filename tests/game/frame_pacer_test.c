/* 12-04 rt-tests-2: the frame limiter's wait (kit/source/runtime/src/kernel/nv2a_gpu_pacing.h, called once per
 * presented frame by nv2a_gpu_d3d11.c when Frame limit is on).
 *
 * The header runs on a fake clock: QueryPerformanceCounter, the waitable timer, Sleep and SwitchToThread are
 * replaced (macros before the include) by functions that advance a counter, so every check is exact and the test
 * takes no real time. Checks: a deadline in the past returns at once and makes no timer; a wait never returns
 * before its deadline and returns at most one yield after it, with the high-resolution timer and with Sleep; a
 * timer that fires early or late, and every timer failure (not made, set fails, wait times out) still ends on time
 * and falls back to Sleep for good; a long cadence keeps its total time. A spin guard fails the test instead of
 * hanging if the wait ever stops advancing; 1.2.5: the yield margin learns a timer that fires late (and decays
 * back, capped at 1.5 ms). One short wait on the real clock checks the real calls.
 * Build: py -3.13 tests/game/run_tests.py --only frame_pacer_test */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

#define FREQ 10000000LL                         /* fake QPC: 100 ns ticks */
#define MS(x) ((LONGLONG)((x) * FREQ / 1000.0))
static int fake = 1;                            /* 0: pass through to Windows (the real-clock part) */
static LONGLONG now_t, timer_due, timer_slack, early_once, sleep_slack, yield_cost = MS(0.02);
static int fail_create, fail_set, fail_wait, timer_armed;
static unsigned n_create, n_set, n_wait, n_close, n_sleep, n_yield;
static void spin_guard(void)
{
    if (n_set + n_sleep + n_yield > 1000000) { printf("FAIL the wait stopped advancing (spin guard)\n"); exit(2); }
}
static BOOL WINAPI t_QueryPerformanceCounter(LARGE_INTEGER *c)
{
    if (!fake) return QueryPerformanceCounter(c);
    c->QuadPart = now_t; return TRUE;
}
static HANDLE WINAPI t_CreateWaitableTimerExW(LPSECURITY_ATTRIBUTES a, LPCWSTR name, DWORD flags, DWORD access)
{
    n_create++;
    if (!fake) return CreateWaitableTimerExW(a, name, flags, access);
    return fail_create ? NULL : (HANDLE)(intptr_t)0x7E57;
}
static BOOL WINAPI t_SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, PTIMERAPCROUTINE f, LPVOID arg, BOOL resume)
{
    n_set++; spin_guard();
    if (due->QuadPart >= 0) { printf("FAIL relative due time expected, got %lld\n", due->QuadPart); failures++; }
    if (!fake) return SetWaitableTimer(h, due, period, f, arg, resume);
    timer_due = now_t + (-due->QuadPart) * FREQ / 10000000; timer_armed = 1;
    return !fail_set;
}
static DWORD WINAPI t_WaitForSingleObject(HANDLE h, DWORD ms)
{
    n_wait++;
    if (!fake) return WaitForSingleObject(h, ms);
    if (fail_wait || !timer_armed) { now_t += MS(ms); return WAIT_TIMEOUT; }   /* a timer that never fires */
    timer_armed = 0;
    if (early_once) { if (timer_due - early_once > now_t) now_t = timer_due - early_once; early_once = 0; return WAIT_OBJECT_0; }
    if (timer_due + timer_slack > now_t) now_t = timer_due + timer_slack;
    return WAIT_OBJECT_0;
}
static BOOL WINAPI t_CloseHandle(HANDLE h) { n_close++; return fake ? TRUE : CloseHandle(h); }
static void WINAPI t_Sleep(DWORD ms) { n_sleep++; spin_guard(); if (fake) now_t += MS(ms) + sleep_slack; else Sleep(ms); }
static BOOL WINAPI t_SwitchToThread(void) { n_yield++; spin_guard(); if (fake) now_t += yield_cost; else SwitchToThread(); return TRUE; }
#define QueryPerformanceCounter t_QueryPerformanceCounter
#define CreateWaitableTimerExW t_CreateWaitableTimerExW
#define SetWaitableTimer t_SetWaitableTimer
#define WaitForSingleObject t_WaitForSingleObject
#define CloseHandle t_CloseHandle
#define Sleep t_Sleep
#define SwitchToThread t_SwitchToThread
#include "kernel/nv2a_gpu_pacing.h"
#undef QueryPerformanceCounter
#undef CreateWaitableTimerExW
#undef SetWaitableTimer
#undef WaitForSingleObject
#undef CloseHandle
#undef Sleep
#undef SwitchToThread

static void reset_counts(void) { n_create = n_set = n_wait = n_close = n_sleep = n_yield = 0; }
/* one wait for a deadline ahead_ms from now: returns how late it returned, in ms (negative = early) */
static double wait_for(Nv2aFramePacer *p, double ahead_ms, int high_res)
{
    LONGLONG target = now_t + MS(ahead_ms);
    nv2a_frame_pacer_wait(p, FREQ, target, high_res);
    return (double)(now_t - target) * 1000.0 / FREQ;
}
static int on_time(double late) { return late >= 0.0 && late <= 0.02 + 1e-9; }    /* within one yield */

int main(void)
{
    Nv2aFramePacer p = {0};
    double late;
    int i, early;
    now_t = 1000000000;

    /* a deadline already passed */
    nv2a_frame_pacer_wait(&p, FREQ, now_t - MS(5), 1);
    check(!p.initialized && !n_create && !n_yield && !n_sleep, "deadline in the past: returns at once, nothing made");
    nv2a_frame_pacer_wait(&p, FREQ, now_t, 1);
    check(!p.initialized && !n_yield, "deadline now: returns at once");

    /* high-resolution timer: one timed wait to 0.25 ms before, then yields */
    late = wait_for(&p, 8.0, 1);
    check(on_time(late), "high-res 8 ms: on time");
    check(n_create == 1 && n_set == 1 && n_wait == 1 && p.timer, "high-res 8 ms: one timer, one timed wait");
    check(n_yield >= 10 && n_yield <= 15 && !n_sleep, "high-res 8 ms: the last 0.25 ms yields, no Sleep");
    reset_counts();
    late = wait_for(&p, 3.0, 1);
    check(on_time(late) && !n_create && n_set == 1, "high-res: the timer is reused");
    /* a timer that fires 2 ms late: one late return, no extra waits */
    reset_counts(); timer_slack = MS(2);
    late = wait_for(&p, 8.0, 1);
    check(late > 1.7 && late < 1.8 && n_set == 1 && !n_yield, "timer 2 ms late: returns 1.75 ms late, nothing more");
    /* a timer that fires 3 ms early (once): waits again, never early */
    reset_counts(); timer_slack = 0; early_once = MS(3);
    late = wait_for(&p, 8.0, 1);
    check(on_time(late) && n_set == 2, "timer 3 ms early: a second timed wait, on time");
    /* 0.4 ms: below the timer's 0.5 ms floor, yields only */
    reset_counts();
    late = wait_for(&p, 0.4, 1);
    check(on_time(late) && !n_set && n_yield == 20, "0.4 ms: yields only");

    /* a 144 Hz cadence over a minute: the deadline advances by a period, so the total is exact */
    {
        LONGLONG period = FREQ / 144, deadline = now_t + FREQ / 144, t0 = now_t;
        reset_counts();
        for (i = 0, early = 0; i < 144 * 60; i++) {
            now_t += MS(2.5) + (i % 5) * MS(0.3);          /* the frame's own work */
            nv2a_frame_pacer_wait(&p, FREQ, deadline, 1);
            if (now_t < deadline) early++;
            deadline += period;
        }
        check(!early, "144 Hz cadence: no frame early");
        late = (double)(now_t - t0 - (deadline - period - t0)) * 1000.0 / FREQ;
        check(late >= 0 && late <= 0.02 + 1e-9, "144 Hz cadence: a minute of frames ends on the last deadline");
        check(n_set == 144 * 60, "144 Hz cadence: one timed wait a frame");
    }
    nv2a_frame_pacer_close(&p);
    check(!p.timer && !p.initialized && n_close == 1, "close: handle closed, reset");
    nv2a_frame_pacer_close(&p);
    check(n_close == 1, "close twice: no second close");

    /* high resolution off: Sleep to 0.5 ms before, then yields */
    reset_counts();
    late = wait_for(&p, 8.0, 0);
    check(on_time(late) && !n_create && !p.timer && n_sleep == 1, "Sleep path 8 ms: one Sleep, on time");
    /* Sleep at the default 15.6 ms timer resolution oversleeps: one late return, not a second Sleep */
    reset_counts(); sleep_slack = MS(8.5);
    late = wait_for(&p, 8.0, 0);
    check(late > 7 && late < 8 && n_sleep == 1, "Sleep oversleeps: returns late once");
    sleep_slack = 0;
    reset_counts();
    late = wait_for(&p, 1.4, 0);
    check(on_time(late) && !n_sleep, "Sleep path 1.4 ms: yields only (below 1.5 ms)");
    nv2a_frame_pacer_close(&p);

    /* no high-resolution timer (Windows before 1803) */
    reset_counts(); fail_create = 1;
    late = wait_for(&p, 8.0, 1);
    check(on_time(late) && n_create == 1 && !p.timer && n_sleep == 1, "timer not made: Sleep path, on time");
    late = wait_for(&p, 8.0, 1);
    check(on_time(late) && n_create == 1, "timer not made: not asked for again every frame");
    fail_create = 0; nv2a_frame_pacer_close(&p);

    /* SetWaitableTimer fails: closed once, Sleep for good */
    reset_counts(); fail_set = 1;
    late = wait_for(&p, 8.0, 1);
    check(on_time(late) && n_set == 1 && n_close == 1 && !p.timer, "set fails: on time, timer closed");
    late = wait_for(&p, 8.0, 1);
    check(on_time(late) && n_set == 1 && n_sleep == 2, "set fails: not tried again");
    fail_set = 0; nv2a_frame_pacer_close(&p);
    check(n_close == 1, "set fails: no double close");

    /* the timer never fires: one 1 s timeout, then closed, Sleep for good (no 1 s stall every frame) */
    reset_counts(); fail_wait = 1;
    late = wait_for(&p, 8.0, 1);
    check(n_wait == 1 && n_close == 1 && !p.timer, "wait times out: timer closed after one timeout");
    check(late > 990 && late < 1000, "wait times out: that frame is late by the 1 s timeout");
    late = wait_for(&p, 8.0, 1);
    check(on_time(late) && n_wait == 1, "wait times out: next frame on time, no second timeout");
    fail_wait = 0; nv2a_frame_pacer_close(&p);

    /* a far deadline (the slowest limit, 1 fps) is one timed wait, not a long spin */
    reset_counts();
    late = wait_for(&p, 1000.0, 1);
    check(on_time(late) && n_set == 1 && n_yield <= 15, "1 s deadline: one timed wait");
    nv2a_frame_pacer_close(&p);

    /* 1.2.5 issue #5: a timer that fires 0.4 ms late every time (past the 0.25 ms margin). The first wait is late
     * once; the margin then covers the lateness, so every later wait is on time; when the timer is precise again
     * the margin decays back to 0.25 ms, and one very late wake cannot push it past 1.5 ms. */
    {
        int late_n = 0;
        reset_counts(); timer_slack = MS(0.4);
        late = wait_for(&p, 6.0, 1);
        check(late > 0.1 && late < 0.2, "timer 0.4 ms late: the first wait returns 0.15 ms late");
        check(p.margin_ms > 0.49 && p.margin_ms < 0.51, "timer 0.4 ms late: the margin becomes 0.5 ms");
        for (i = 0; i < 1000; i++) { late = wait_for(&p, 4.0, 1); if (!on_time(late)) late_n++; }
        check(!late_n, "timer 0.4 ms late: every later wait on time");
        timer_slack = 0;
        for (i = 0; i < 300; i++) wait_for(&p, 4.0, 1);
        check(p.margin_ms < 0.26, "precise timer again: the margin decays back to 0.25 ms");
        reset_counts(); late = wait_for(&p, 4.0, 1);
        check(on_time(late) && n_set == 1 && n_yield <= 15, "precise timer again: yields only the last 0.25 ms");
        timer_slack = MS(5); wait_for(&p, 4.0, 1); timer_slack = 0;
        check(p.margin_ms <= 1.5 + 1e-9, "a 5 ms late wake: the margin stops at 1.5 ms");
        reset_counts(); late = wait_for(&p, 4.0, 1);
        check(on_time(late) && n_set == 1, "after the 5 ms wake: the next wait is on time, one timed wait");
        nv2a_frame_pacer_close(&p);
        check(p.margin_ms == 0.0, "close: the margin is reset");
    }

    /* the real calls, once: not early, and back within a second */
    {
        LARGE_INTEGER f, a, b;
        Nv2aFramePacer real = {0};
        fake = 0;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        nv2a_frame_pacer_wait(&real, f.QuadPart, a.QuadPart + f.QuadPart / 200, 1);   /* 5 ms */
        QueryPerformanceCounter(&b);
        check(b.QuadPart >= a.QuadPart + f.QuadPart / 200, "real clock: not early");
        check(b.QuadPart - a.QuadPart < f.QuadPart, "real clock: back within a second");
        nv2a_frame_pacer_close(&real);
    }
    printf("frame_pacer_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
