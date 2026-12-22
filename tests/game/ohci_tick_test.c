/* 12-04 rt-tests-2: the USB controller's frame clock (kit/source/runtime/src/usb/ohci_tick_timer.h). The OHCI thread
 * waits 4 ms a pass and advances the controller's frame number by the milliseconds really elapsed.
 *
 * Runs on a fake clock (QPC, the waitable timer and Sleep replaced by macros before the include) so every check is
 * exact and takes no real time. Checks: the QPC-to-ms conversion keeps its remainder (no drift over an hour at odd
 * QPC frequencies); a clock that does not move or goes back adds nothing; passes are 4 ms with the timer and with
 * Sleep; a late timer does not shift the cadence; a stall is reported once and the missed slots collapse (no burst
 * of zero-length passes); every timer failure falls back to Sleep for good; RECOMP_USB_HIGH_RES_POLLING=0 makes no
 * timer. A spin guard fails the test instead of hanging. One pass on the real clock checks the real calls.
 * Build: py -3.13 tests/game/run_tests.py --only ohci_tick_test */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

static int fake = 1;
static LONGLONG freq = 10000000, now_t = 777777777, timer_due, timer_slack, sleep_slack_ms;
static int fail_set, fail_wait, armed;
static unsigned n_create, n_set, n_wait, n_close, n_sleep;
static void spin_guard(void) { if (n_set + n_sleep > 1000000) { printf("FAIL spin guard\n"); exit(2); } }
static BOOL WINAPI t_QPC(LARGE_INTEGER *c) { if (!fake) return QueryPerformanceCounter(c); c->QuadPart = now_t; return TRUE; }
static BOOL WINAPI t_QPF(LARGE_INTEGER *f) { if (!fake) return QueryPerformanceFrequency(f); f->QuadPart = freq; return TRUE; }
static HANDLE WINAPI t_CreateWaitableTimerExW(LPSECURITY_ATTRIBUTES a, LPCWSTR name, DWORD flags, DWORD access)
{
    n_create++;
    return fake ? (HANDLE)(intptr_t)0x7E57 : CreateWaitableTimerExW(a, name, flags, access);
}
static BOOL WINAPI t_SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, PTIMERAPCROUTINE f, LPVOID arg, BOOL resume)
{
    n_set++; spin_guard();
    if (due->QuadPart >= 0) { printf("FAIL relative due time expected, got %lld\n", due->QuadPart); failures++; }
    if (!fake) return SetWaitableTimer(h, due, period, f, arg, resume);
    timer_due = now_t + ((-due->QuadPart) * freq + 9999999) / 10000000; armed = 1;   /* fires at or after due */
    return !fail_set;
}
static DWORD WINAPI t_WaitForSingleObject(HANDLE h, DWORD ms)
{
    n_wait++;
    if (!fake) return WaitForSingleObject(h, ms);
    if (fail_wait || !armed) { now_t += freq * ms / 1000; return WAIT_TIMEOUT; }
    armed = 0;
    if (timer_due + timer_slack > now_t) now_t = timer_due + timer_slack;
    return WAIT_OBJECT_0;
}
static BOOL WINAPI t_CloseHandle(HANDLE h) { n_close++; return fake ? TRUE : CloseHandle(h); }
static void WINAPI t_Sleep(DWORD ms) { n_sleep++; spin_guard(); if (fake) now_t += freq * (ms + sleep_slack_ms) / 1000; else Sleep(ms); }
#define QueryPerformanceCounter t_QPC
#define QueryPerformanceFrequency t_QPF
#define CreateWaitableTimerExW t_CreateWaitableTimerExW
#define SetWaitableTimer t_SetWaitableTimer
#define WaitForSingleObject t_WaitForSingleObject
#define CloseHandle t_CloseHandle
#define Sleep t_Sleep
#include "usb/ohci_tick_timer.h"
#undef QueryPerformanceCounter
#undef QueryPerformanceFrequency
#undef CreateWaitableTimerExW
#undef SetWaitableTimer
#undef WaitForSingleObject
#undef CloseHandle
#undef Sleep

static void reset_counts(void) { n_create = n_set = n_wait = n_close = n_sleep = 0; }
/* passes of 4 ms: the sum of reported ms; *zero = passes that reported 0; *span_ms = the fake time they took */
static unsigned run(OhciTickTimer *c, unsigned passes, unsigned *zero, double *span_ms)
{
    LONGLONG t0 = now_t;
    unsigned sum = 0, i, e;
    *zero = 0;
    for (i = 0; i < passes; i++) { e = ohci_tick_timer_wait(c, 4); sum += e; if (!e) ++*zero; }
    *span_ms = (double)(now_t - t0) * 1000.0 / (double)freq;
    return sum;
}

int main(void)
{
    static const int64_t freqs[] = {10000000, 3579545, 2343750, 1000, 14318180};
    unsigned i, sum, zero;
    double span;

    /* conversion: exact over an hour of 4.x ms steps at odd frequencies */
    for (i = 0; i < sizeof freqs / sizeof freqs[0]; i++) {
        OhciTickTimer c = {0};
        int64_t t = 123456789, f = freqs[i], start = t, total = 0;
        unsigned k;
        c.frequency = f; c.last = t;
        for (k = 0; k < 900000; k++) {
            t += f * 4 / 1000 + (k % 7);
            total += ohci_tick_elapsed(&c, t);
        }
        check(total == (t - start) * 1000 / f, "conversion: the sum equals the whole span (no drift)");
        check(c.remainder >= 0 && c.remainder < f, "conversion: remainder below one ms");
    }
    {
        OhciTickTimer c = {0};
        c.frequency = 10000000; c.last = 5000;
        check(ohci_tick_elapsed(&c, 5000) == 0, "no time passed: 0");
        check(ohci_tick_elapsed(&c, 4000) == 0 && c.last == 4000, "clock went back: 0");
        check(ohci_tick_elapsed(&c, 14000) == 1, "1 ms later: 1");
        check(ohci_tick_elapsed(&c, 23999) == 0, "0.9999 ms: 0 (carried)");
        check(ohci_tick_elapsed(&c, 24000) == 1, "the carried part completes a ms");
        check(ohci_tick_elapsed(&c, 24000 + 10000000LL * 3600) == 3600000, "an hour at once");
    }

    /* the timer path: 1000 passes = 4000 ms, every pass 4 */
    _putenv("RECOMP_USB_HIGH_RES_POLLING=");
    {
        OhciTickTimer c = {0};
        reset_counts();
        sum = run(&c, 1000, &zero, &span);
        check(n_create == 1 && c.timer && !n_sleep, "timer path: one timer, no Sleep");
        check(span == 4000.0 && sum == 4000 && !zero, "timer path: 1000 passes of exactly 4 ms");
        /* a timer that fires 0.3 ms late keeps the 4 ms cadence (deadlines do not drift) */
        timer_slack = freq * 3 / 10000;
        sum = run(&c, 1000, &zero, &span);
        check(span > 3999.0 && span < 4001.0 && !zero, "late timer: cadence kept");
        check(sum + 1 >= (unsigned)span && sum <= (unsigned)span + 1, "late timer: counted = elapsed");
        timer_slack = 0;
        /* a stall of 60 ms: reported once, then 4 ms passes, no catch-up burst */
        now_t += freq * 60 / 1000;
        {
            unsigned e = ohci_tick_timer_wait(&c, 4);
            check(e >= 60 && e <= 64, "stall: the lost time is reported in one pass");
            check(c.deadline > now_t, "stall: the next deadline is ahead of now");
            sum = run(&c, 100, &zero, &span);
            check(!zero && span <= 400.0 + 4.0 && span >= 396.0, "after a stall: 4 ms passes, no zero-length burst");
        }
        ohci_tick_timer_close(&c);
        check(!c.timer && !c.initialized && n_close == 1, "close: closed and reset");
        ohci_tick_timer_close(&c);
        check(n_close == 1, "close twice: one close");
    }
    /* odd QPC frequency: the cadence and the count stay exact */
    {
        OhciTickTimer c = {0};
        freq = 3579545;
        sum = run(&c, 2500, &zero, &span);
        check(!zero && sum + 1 >= (unsigned)span && sum <= (unsigned)span + 1, "3.58 MHz QPC: counted = elapsed");
        check(span > 9990.0 && span < 10001.0, "3.58 MHz QPC: 2500 passes take 10 s");
        ohci_tick_timer_close(&c);
        freq = 10000000;
    }
    /* switch off: Sleep, rounded up so a pass is never short */
    _putenv("RECOMP_USB_HIGH_RES_POLLING=0");
    {
        OhciTickTimer c = {0};
        reset_counts();
        sum = run(&c, 100, &zero, &span);
        check(!n_create && !c.timer && n_sleep >= 99, "switch off: no timer, Sleep");
        check(span >= 400.0 && span <= 404.0 && sum >= 399 && sum <= 401, "switch off: 4 ms passes");
        /* Sleep at the default 15.6 ms resolution: passes stretch, the count follows the real time */
        sleep_slack_ms = 11;
        sum = run(&c, 100, &zero, &span);
        check(sum + 1 >= (unsigned)span && sum <= (unsigned)span + 1 && !zero, "coarse Sleep: counted = elapsed, no zero passes");
        sleep_slack_ms = 0;
        ohci_tick_timer_close(&c);
    }
    _putenv("RECOMP_USB_HIGH_RES_POLLING=");
    /* SetWaitableTimer fails: closed once, Sleep for good */
    {
        OhciTickTimer c = {0};
        reset_counts(); fail_set = 1;
        sum = run(&c, 100, &zero, &span);
        check(n_set == 1 && n_close == 1 && !c.timer, "set fails: closed after one failure, not retried");
        check(span >= 400.0 && span <= 404.0 && !zero, "set fails: still 4 ms passes");
        fail_set = 0; ohci_tick_timer_close(&c);
        check(n_close == 1, "set fails: no double close");
    }
    /* the timer never fires: one 1 s timeout, closed, Sleep for good */
    {
        OhciTickTimer c = {0};
        unsigned e, e2;
        reset_counts(); fail_wait = 1;
        e = ohci_tick_timer_wait(&c, 4);
        e2 = ohci_tick_timer_wait(&c, 4);
        check(n_wait == 1 && n_close == 1 && !c.timer, "wait times out: closed after one timeout");
        check(e >= 1000 && e <= 1004, "wait times out: that pass reports the 1 s it lost");
        check(e2 >= 1 && e2 <= 4, "wait times out: the next pass is a normal one");
        sum = run(&c, 100, &zero, &span);
        check(n_wait == 1 && !zero && span >= 400.0 && span <= 404.0, "wait times out: then 4 ms passes on Sleep");
        fail_wait = 0; ohci_tick_timer_close(&c);
    }
    /* the real calls, once */
    {
        OhciTickTimer c = {0};
        LARGE_INTEGER a, b, f;
        fake = 0;
        QueryPerformanceFrequency(&f);
        ohci_tick_timer_wait(&c, 4);
        QueryPerformanceCounter(&a);
        ohci_tick_timer_wait(&c, 4);
        QueryPerformanceCounter(&b);
        check(b.QuadPart - a.QuadPart < f.QuadPart, "real clock: a pass returns within a second");
        ohci_tick_timer_close(&c);
    }
    printf("ohci_tick_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
