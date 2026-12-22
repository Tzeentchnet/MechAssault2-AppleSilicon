/* Kernel synchronization: events, waits and timeouts, mutants, semaphores,
 * timers, DPCs and guest threads, driven through the same bridges the title
 * calls (kernel_bridge.c) with stdcall arguments on a guest stack.
 *
 * White-box: includes the runtime sources so static helpers (timeout and
 * wait-status mapping, the DPC queue lock, the inline thread runner) can be
 * checked directly. */
#define RT_GUEST_MEMORY
#include "kernel/xbox_memory_layout.c"
#include "kernel/kernel_sync.c"
#include "kernel/kernel_bridge.c"
#include "rt_test.h"

#define ST_SUCCESS          0x00000000u
#define ST_WAIT_1           0x00000001u
#define ST_ABANDONED        0x00000080u
#define ST_USER_APC         0x000000C0u
#define ST_ALERTED          0x00000101u
#define ST_TIMEOUT          0x00000102u
#define ST_MUTANT_NOT_OWNED 0xC0000046u

#define GUEST_DPC_VA        0x00100000u
#define GUEST_THREAD_VA     0x00100100u
#define GUEST_THREAD_EXIT_VA 0x00100200u
#define GUEST_IO_APC_VA     0x00100300u

static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* ---- guest routines ------------------------------------------------------ */

static volatile LONG g_dpc_calls;
static volatile uint32_t g_dpc_seen_dpc, g_dpc_seen_ctx, g_dpc_seen_a1, g_dpc_seen_a2;

/* VOID DeferredRoutine(PKDPC, PVOID ctx, PVOID a1, PVOID a2), stdcall: the
 * callee pops the return address and 16 bytes of arguments. */
static void guest_dpc(void)
{
    g_dpc_seen_dpc = RT_MEM32(g_esp + 4);
    g_dpc_seen_ctx = RT_MEM32(g_esp + 8);
    g_dpc_seen_a1  = RT_MEM32(g_esp + 12);
    g_dpc_seen_a2  = RT_MEM32(g_esp + 16);
    InterlockedIncrement(&g_dpc_calls);
    g_esp += 20;
}

static volatile LONG g_thread_runs;
static volatile uint32_t g_thread_ctx1, g_thread_ctx2;

/* A start routine that returns (stdcall, 2 args: ret 8). */
static void guest_thread(void)
{
    g_thread_ctx1 = RT_MEM32(g_esp + 4);
    g_thread_ctx2 = RT_MEM32(g_esp + 8);
    InterlockedIncrement(&g_thread_runs);
    g_eax = 0;
    g_esp += 12;
}

/* A start routine that ends with PsTerminateSystemThread, as XAPI's does. */
static void guest_thread_exit(void)
{
    InterlockedIncrement(&g_thread_runs);
    RT_CALL(bridge_PsTerminateSystemThread, 0x1234u);
    /* not reached on a spawned thread */
    g_esp += 12;
}

/* ---- helpers --------------------------------------------------------------- */

static uint32_t new_event(uint32_t type, uint32_t initial)
{
    uint32_t slot = rt_galloc(4);
    uint32_t st = RT_CALL(bridge_NtCreateEvent, slot, 0, type, initial);
    CHECK(st == 0, "NtCreateEvent status 0x%08X", st);
    CHECK((RT_MEM32(slot) & 0xFF000000u) == BRIDGE_HANDLE_TAG, "event token 0x%08X untagged", RT_MEM32(slot));
    return RT_MEM32(slot);
}

static uint32_t wait1(uint32_t h, uint32_t alertable, uint32_t timeout_va)
{
    return RT_CALL(bridge_NtWaitForSingleObjectEx, h, 1, alertable, timeout_va);
}

static void close_handle(uint32_t token)
{
    uint32_t st = RT_CALL(bridge_NtClose, token);
    CHECK(st == 0, "NtClose 0x%08X -> 0x%08X", token, st);
}

struct thread_arg {
    int stack;
    uint32_t a, b, c;
    uint32_t result;
    double elapsed;
};

static HANDLE start_thread(LPTHREAD_START_ROUTINE fn, struct thread_arg *arg)
{
    HANDLE h = CreateThread(NULL, 0, fn, arg, 0, NULL);
    CHECK(h != NULL, "CreateThread failed");
    return h;
}

static void join(HANDLE h, DWORD ms, const char *what)
{
    DWORD r = WaitForSingleObject(h, ms);
    CHECK(r == WAIT_OBJECT_0, "%s did not finish in %lu ms", what, ms);
    if (r != WAIT_OBJECT_0) {
        printf("aborting: a test thread is stuck\n");
        fflush(stdout);
        ExitProcess(3);
    }
    CloseHandle(h);
}

static VOID CALLBACK host_apc(ULONG_PTR p) { InterlockedIncrement((volatile LONG *)p); }

/* ---- 1. timeout and wait-status mapping (kernel_sync.c helpers) ------------ */

/* 1 when the runtime clamps waits of 2^32 ms or more (rt-tests 1be93fe, 2.0); 0 on the 1.2.x runtime, which wraps
 * them to (n mod 2^32) ms as 1.2.3 did. Set by test_timeout_mapping, which runs first. */
static int g_wait_clamp = 1;

static void test_timeout_mapping(void)
{
    LARGE_INTEGER t;

    CHECK(xbox_nt_timeout_to_ms(NULL) == INFINITE, "NULL timeout is not INFINITE");
    t.QuadPart = 0;
    CHECK(xbox_nt_timeout_to_ms(&t) == 0, "zero timeout is not 0 ms");
    t.QuadPart = -1;
    CHECK(xbox_nt_timeout_to_ms(&t) == 1, "100 ns relative must round to 1 ms");
    t.QuadPart = -10000 * 250LL;
    CHECK(xbox_nt_timeout_to_ms(&t) == 250, "250 ms relative -> %lu", xbox_nt_timeout_to_ms(&t));

    /* Longer than a DWORD of milliseconds: must not wrap to a short wait (2.0). The 1.2.x runtime wraps it, as 1.2.3
     * did: that exact answer is checked instead, so either runtime passes and any other answer fails. */
    t.QuadPart = -(((1LL << 32) + 5) * 10000LL);
    g_wait_clamp = xbox_nt_timeout_to_ms(&t) >= 0xFFFFFFF0u;
    if (!g_wait_clamp)
        printf("  note: this runtime wraps waits of 2^32 ms or more (1.2.x; the clamp is a 2.0 fix)\n");
    CHECK(g_wait_clamp || xbox_nt_timeout_to_ms(&t) == 5,
          "2^32+5 ms relative wrapped to %lu ms", xbox_nt_timeout_to_ms(&t));
    t.QuadPart = (LONGLONG)0x8000000000000000ull;   /* most negative: relative, ~29000 years */
    CHECK(xbox_nt_timeout_to_ms(&t) >= (g_wait_clamp ? 0xFFFFFFF0u : 86400000u),   /* 1.2.x: still over a day */
          "INT64_MIN relative -> %lu ms", xbox_nt_timeout_to_ms(&t));

    /* Absolute timeouts are in the guest's time base (KeQuerySystemTime). */
    {
        LARGE_INTEGER now;
        xbox_KeQuerySystemTime(&now);
        t.QuadPart = now.QuadPart - 10000000LL;          /* a second ago */
        CHECK(xbox_nt_timeout_to_ms(&t) == 0, "past absolute timeout -> %lu", xbox_nt_timeout_to_ms(&t));
        t.QuadPart = now.QuadPart + 2000000LL;           /* 200 ms ahead */
        DWORD ms = xbox_nt_timeout_to_ms(&t);
        CHECK(ms >= 150 && ms <= 200, "absolute +200 ms -> %lu ms", ms);
        t.QuadPart = now.QuadPart + ((1LL << 32) + 5) * 10000LL;
        CHECK(g_wait_clamp ? xbox_nt_timeout_to_ms(&t) >= 0xFFFFFFF0u
                           : xbox_nt_timeout_to_ms(&t) >= 4 && xbox_nt_timeout_to_ms(&t) <= 5,   /* 1.2.x: wraps */
              "absolute 2^32+5 ms ahead wrapped to %lu ms", xbox_nt_timeout_to_ms(&t));
    }

    CHECK(xbox_wait_result_to_ntstatus(WAIT_OBJECT_0, 1) == ST_SUCCESS, "WAIT_OBJECT_0");
    CHECK(xbox_wait_result_to_ntstatus(WAIT_OBJECT_0 + 3, 4) == 3, "WAIT_OBJECT_0+3");
    CHECK(xbox_wait_result_to_ntstatus(WAIT_TIMEOUT, 1) == ST_TIMEOUT, "WAIT_TIMEOUT");
    CHECK(xbox_wait_result_to_ntstatus(WAIT_ABANDONED_0, 1) == ST_ABANDONED, "WAIT_ABANDONED_0");
    CHECK((uint32_t)xbox_wait_result_to_ntstatus(WAIT_ABANDONED_0 + 2, 4) == ST_ABANDONED + 2,
          "WAIT_ABANDONED_0+2 -> 0x%08X (want 0x82)",
          (uint32_t)xbox_wait_result_to_ntstatus(WAIT_ABANDONED_0 + 2, 4));
    /* In this runtime the only host APC is KeAlertThread's no-op alert
     * (QueueUserAPC), so WAIT_IO_COMPLETION means "alerted" -> STATUS_ALERTED.
     * Guest APCs are delivered inline, never through a host APC. */
    CHECK((uint32_t)xbox_wait_result_to_ntstatus(WAIT_IO_COMPLETION, 1) == ST_ALERTED,
          "WAIT_IO_COMPLETION -> 0x%08X (want STATUS_ALERTED 0x101)",
          (uint32_t)xbox_wait_result_to_ntstatus(WAIT_IO_COMPLETION, 1));
    CHECK((int32_t)xbox_wait_result_to_ntstatus(WAIT_FAILED, 1) < 0, "WAIT_FAILED must be an error");
}

/* ---- 2. events and waits through the bridges ------------------------------ */

static DWORD WINAPI set_after(LPVOID p)
{
    struct thread_arg *a = (struct thread_arg *)p;
    g_esp = rt_thread_stack(a->stack);
    Sleep(a->b);
    a->result = RT_CALL(bridge_NtSetEvent, a->a, 0);
    return 0;
}

static void test_events(void)
{
    uint32_t zero = rt_timeout(0);
    uint32_t n = new_event(0, 0);      /* notification, clear */
    uint32_t s = new_event(1, 0);      /* synchronization, clear */
    uint32_t prev = rt_galloc(4);

    CHECK(wait1(n, 0, zero) == ST_TIMEOUT, "clear notification event: timeout 0 must time out");
    CHECK(RT_CALL(bridge_NtSetEvent, n, prev) == 0, "NtSetEvent");
    CHECK(wait1(n, 0, zero) == ST_SUCCESS, "set notification event");
    CHECK(wait1(n, 0, zero) == ST_SUCCESS, "notification event stays set");
    CHECK(RT_CALL(bridge_NtClearEvent, n) == 0, "NtClearEvent");
    CHECK(wait1(n, 0, zero) == ST_TIMEOUT, "cleared notification event");

    RT_CALL(bridge_NtSetEvent, s, 0);
    CHECK(wait1(s, 0, zero) == ST_SUCCESS, "set synchronization event");
    CHECK(wait1(s, 0, zero) == ST_TIMEOUT, "synchronization event resets on a satisfied wait");

    /* NtPulseEvent with nobody waiting leaves it clear. */
    RT_CALL(bridge_NtPulseEvent, n);
    CHECK(wait1(n, 0, zero) == ST_TIMEOUT, "pulse with no waiter leaves the event clear");

    /* Infinite wait (NULL timeout), released by another thread. */
    {
        struct thread_arg a = { 1, n, 60, 0 };
        double t0 = now_ms();
        HANDLE th = start_thread(set_after, &a);
        uint32_t st = wait1(n, 0, 0);
        double dt = now_ms() - t0;
        join(th, 5000, "setter");
        CHECK(st == ST_SUCCESS, "infinite wait -> 0x%08X", st);
        CHECK(dt >= 40, "infinite wait returned after %.1f ms, before the set", dt);
        RT_CALL(bridge_NtClearEvent, n);
    }

    /* Relative timeouts. */
    {
        double t0 = now_ms();
        uint32_t st = wait1(n, 0, rt_timeout(-50 * 10000LL));
        double dt = now_ms() - t0;
        CHECK(st == ST_TIMEOUT, "50 ms wait -> 0x%08X", st);
        CHECK(dt >= 35 && dt < 2000, "50 ms wait took %.1f ms", dt);
        CHECK(wait1(n, 0, rt_timeout(-1)) == ST_TIMEOUT, "100 ns wait");
    }

    /* Absolute timeouts, in the guest's own time base. */
    {
        LARGE_INTEGER now;
        uint32_t st;
        double t0, dt;
        xbox_KeQuerySystemTime(&now);
        st = wait1(n, 0, rt_timeout(now.QuadPart - 1));
        CHECK(st == ST_TIMEOUT, "past absolute deadline -> 0x%08X", st);
        xbox_KeQuerySystemTime(&now);
        t0 = now_ms();
        st = wait1(n, 0, rt_timeout(now.QuadPart + 60 * 10000LL));
        dt = now_ms() - t0;
        CHECK(st == ST_TIMEOUT, "absolute +60 ms -> 0x%08X", st);
        CHECK(dt >= 40 && dt < 2000, "absolute +60 ms took %.1f ms", dt);
    }

    /* A relative timeout beyond 2^32 ms is "practically forever", not a few ms. */
    {
        struct thread_arg a = { 1, n, 150, 0 };
        double t0 = now_ms();
        HANDLE th = start_thread(set_after, &a);
        uint32_t st = wait1(n, 0, rt_timeout(-(((1LL << 32) + 2) * 10000LL)));
        double dt = now_ms() - t0;
        join(th, 5000, "setter");
        CHECK(g_wait_clamp ? st == ST_SUCCESS && dt >= 100 : st == ST_TIMEOUT,   /* 1.2.x: a 2 ms wait */
              "2^32+2 ms wait returned 0x%08X after %.1f ms (the timeout wrapped)", st, dt);
        RT_CALL(bridge_NtClearEvent, n);
    }

    /* Wait-all and wait-any. */
    {
        uint32_t arr = rt_galloc(8);
        uint32_t st;
        RT_MEM32(arr) = n;
        RT_MEM32(arr + 4) = s;
        RT_CALL(bridge_NtSetEvent, s, 0);
        st = RT_CALL(bridge_NtWaitForMultipleObjectsEx, 2, arr, 0 /* all */, 1, 0, zero);
        CHECK(st == ST_TIMEOUT, "wait-all with one of two set -> 0x%08X", st);
        /* the failed wait-all consumed nothing */
        st = RT_CALL(bridge_NtWaitForMultipleObjectsEx, 2, arr, 1 /* any */, 1, 0, zero);
        CHECK(st == ST_WAIT_1, "wait-any with the second set -> 0x%08X", st);
        RT_CALL(bridge_NtSetEvent, s, 0);
        RT_CALL(bridge_NtSetEvent, n, 0);
        st = RT_CALL(bridge_NtWaitForMultipleObjectsEx, 2, arr, 0, 1, 0, zero);
        CHECK(st == ST_SUCCESS, "wait-all with both set -> 0x%08X", st);
        CHECK(wait1(s, 0, zero) == ST_TIMEOUT, "wait-all consumed the synchronization event");
        CHECK(RT_CALL(bridge_NtWaitForMultipleObjectsEx, 0, arr, 1, 1, 0, zero) == 0xC000000Du,
              "zero-count wait must be STATUS_INVALID_PARAMETER");
        CHECK(RT_CALL(bridge_NtWaitForMultipleObjectsEx, 65, arr, 1, 1, 0, zero) == 0xC000000Du,
              "65-object wait must be STATUS_INVALID_PARAMETER");
        RT_CALL(bridge_NtClearEvent, n);
    }

    /* A closed token resolves to nothing; waiting on it fails instead of hanging. */
    {
        uint32_t e = new_event(0, 1);
        close_handle(e);
        CHECK((int32_t)wait1(e, 0, 0) < 0, "wait on a closed token must fail");
    }

    close_handle(n);
    close_handle(s);
}

/* ---- 3. alertable waits ---------------------------------------------------- */

static DWORD WINAPI alertable_waiter(LPVOID p)
{
    struct thread_arg *a = (struct thread_arg *)p;
    double t0 = now_ms();
    g_esp = rt_thread_stack(a->stack);
    if (a->c == 0)          /* NtWaitForSingleObjectEx, alertable, infinite */
        a->result = wait1(a->a, 1, 0);
    else if (a->c == 1)     /* KeDelayExecutionThread, alertable, interval in a */
        a->result = RT_CALL(bridge_KeDelayExecutionThread, 1, 1, a->a);
    else                    /* NtWaitForSingleObjectEx, NOT alertable, 200 ms */
        a->result = wait1(a->a, 0, rt_timeout(-200 * 10000LL));
    a->elapsed = now_ms() - t0;
    return 0;
}

/* Queue an APC after `after_ms`, and again every 100 ms while the thread is
 * alive: a thread that has not started its wait yet (a loaded machine) runs
 * the first APC at thread start-up and would otherwise wait forever. */
static void apc_to(HANDLE th, volatile LONG *counter, DWORD after_ms)
{
    Sleep(after_ms);
    for (int i = 0; i < 40; i++) {
        if (!QueueUserAPC(host_apc, th, (ULONG_PTR)counter))
            break;                                  /* the thread has exited */
        if (WaitForSingleObject(th, 100) == WAIT_OBJECT_0)
            break;
    }
}

static void test_alertable(void)
{
    volatile LONG apcs = 0;
    uint32_t e = new_event(0, 0);

    {   /* an alert APC ends an alertable wait with STATUS_ALERTED */
        struct thread_arg a = { 2, e, 0, 0 };
        HANDLE th = start_thread(alertable_waiter, &a);
        apc_to(th, &apcs, 80);
        join(th, 5000, "alertable wait");
        CHECK(apcs >= 1, "APC did not run (%ld)", apcs);
        CHECK(a.result == ST_ALERTED, "alertable wait ended by an APC -> 0x%08X (want 0x101)", a.result);
    }
    {   /* a non-alertable wait does not run the APC and times out */
        struct thread_arg a = { 2, e, 0, 2 };
        apcs = 0;
        HANDLE th = start_thread(alertable_waiter, &a);
        apc_to(th, &apcs, 40);
        join(th, 5000, "non-alertable wait");
        CHECK(a.result == ST_TIMEOUT, "non-alertable wait -> 0x%08X", a.result);
        CHECK(a.elapsed >= 150, "non-alertable wait was cut short (%.1f ms)", a.elapsed);
    }
    {   /* KeDelayExecutionThread: alertable, interrupted */
        struct thread_arg a = { 2, rt_timeout(-5000 * 10000LL), 0, 1 };
        apcs = 0;
        HANDLE th = start_thread(alertable_waiter, &a);
        apc_to(th, &apcs, 60);
        join(th, 5000, "alertable delay");
        CHECK(a.result == ST_ALERTED, "alertable KeDelayExecutionThread + APC -> 0x%08X (want 0x101)", a.result);
        CHECK(a.elapsed < 4000, "alertable delay was not interrupted (%.1f ms)", a.elapsed);
    }
    {   /* KeDelayExecutionThread: more than 2^32 ms must not wrap to a short sleep */
        struct thread_arg a = { 2, rt_timeout(-(((1LL << 32) + 3) * 10000LL)), 0, 1 };
        apcs = 0;
        HANDLE th = start_thread(alertable_waiter, &a);
        apc_to(th, &apcs, 150);
        join(th, 5000, "long delay");
        CHECK(g_wait_clamp ? a.result == ST_ALERTED && a.elapsed >= 20 : a.result == 0,   /* 1.2.x: a 3 ms delay */
              "2^32+3 ms delay returned after %.1f ms (0x%08X): the interval wrapped", a.elapsed, a.result);
    }
    {   /* INT64_MIN interval: same */
        struct thread_arg a = { 2, rt_timeout((long long)0x8000000000000000ull), 0, 1 };
        apcs = 0;
        HANDLE th = start_thread(alertable_waiter, &a);
        apc_to(th, &apcs, 150);
        join(th, 5000, "INT64_MIN delay");
        CHECK(a.result == ST_ALERTED && a.elapsed >= 20, "INT64_MIN delay returned after %.1f ms (0x%08X)", a.elapsed, a.result);
    }
    {   /* plain delays */
        double t0 = now_ms();
        CHECK(RT_CALL(bridge_KeDelayExecutionThread, 1, 0, rt_timeout(-30 * 10000LL)) == 0, "30 ms delay");
        CHECK(now_ms() - t0 >= 20, "30 ms delay took %.1f ms", now_ms() - t0);
        CHECK(RT_CALL(bridge_KeDelayExecutionThread, 1, 0, rt_timeout(0)) == 0, "zero delay (yield)");
        CHECK(RT_CALL(bridge_KeDelayExecutionThread, 1, 0, 0) == 0xC000000Du, "NULL interval");
    }
    close_handle(e);
}

/* ---- 4. mutants and semaphores -------------------------------------------- */

static DWORD WINAPI mutant_owner_exits(LPVOID p)
{
    struct thread_arg *a = (struct thread_arg *)p;
    g_esp = rt_thread_stack(a->stack);
    a->result = wait1(a->a, 0, rt_timeout(-1000 * 10000LL));   /* take it, never release */
    return 0;
}

static DWORD WINAPI mutant_release_foreign(LPVOID p)
{
    struct thread_arg *a = (struct thread_arg *)p;
    g_esp = rt_thread_stack(a->stack);
    a->result = RT_CALL(bridge_NtReleaseMutant, a->a, 0);
    return 0;
}

static void test_mutants(void)
{
    uint32_t zero = rt_timeout(0);
    uint32_t slot = rt_galloc(4), prev = rt_galloc(4);
    uint32_t m, st;

    CHECK(RT_CALL(bridge_NtCreateMutant, slot, 0, 1) == 0, "NtCreateMutant(owned)");
    m = RT_MEM32(slot);
    /* recursive acquire by the owner */
    CHECK(wait1(m, 0, zero) == 0, "owner re-acquires its mutant");
    RT_MEM32(prev) = 0xAAAAAAAAu;
    CHECK(RT_CALL(bridge_NtReleaseMutant, m, prev) == 0, "release 1 of 2");
    CHECK(RT_MEM32(prev) != 0xAAAAAAAAu, "PreviousCount left unwritten");
    CHECK(RT_CALL(bridge_NtReleaseMutant, m, 0) == 0, "release 2 of 2");
    CHECK(RT_CALL(bridge_NtReleaseMutant, m, 0) == ST_MUTANT_NOT_OWNED, "release of an unowned mutant");

    {   /* release by a thread that does not own it */
        struct thread_arg a = { 3, m, 0, 0 };
        CHECK(wait1(m, 0, zero) == 0, "acquire");
        HANDLE th = start_thread(mutant_release_foreign, &a);
        join(th, 5000, "foreign release");
        CHECK(a.result == ST_MUTANT_NOT_OWNED, "foreign release -> 0x%08X", a.result);
        RT_CALL(bridge_NtReleaseMutant, m, 0);
    }
    {   /* owner exits holding it: the next wait is abandoned */
        struct thread_arg a = { 3, m, 0, 0 };
        HANDLE th = start_thread(mutant_owner_exits, &a);
        join(th, 5000, "mutant owner");
        CHECK(a.result == 0, "owner thread could not take the mutant (0x%08X)", a.result);
        st = wait1(m, 0, zero);
        CHECK(st == ST_ABANDONED, "wait after the owner died -> 0x%08X (want 0x80)", st);
        RT_CALL(bridge_NtReleaseMutant, m, 0);
    }
    {   /* abandoned as the second object of a wait-any */
        struct thread_arg a = { 3, m, 0, 0 };
        uint32_t ev = new_event(0, 0), arr = rt_galloc(8);
        HANDLE th = start_thread(mutant_owner_exits, &a);
        join(th, 5000, "mutant owner");
        RT_MEM32(arr) = ev;
        RT_MEM32(arr + 4) = m;
        st = RT_CALL(bridge_NtWaitForMultipleObjectsEx, 2, arr, 1, 1, 0, zero);
        CHECK(st == ST_ABANDONED + 1, "wait-any, object 1 abandoned -> 0x%08X (want 0x81)", st);
        RT_CALL(bridge_NtReleaseMutant, m, 0);
        close_handle(ev);
    }
    close_handle(m);

    /* semaphores */
    CHECK(RT_CALL(bridge_NtCreateSemaphore, slot, 0, 0, 2) == 0, "NtCreateSemaphore");
    m = RT_MEM32(slot);
    CHECK(wait1(m, 0, zero) == ST_TIMEOUT, "empty semaphore");
    RT_MEM32(prev) = 0xAAAAAAAAu;
    CHECK(RT_CALL(bridge_NtReleaseSemaphore, m, 2, prev) == 0, "release 2");
    CHECK(RT_MEM32(prev) == 0, "previous count %u", RT_MEM32(prev));
    CHECK((int32_t)RT_CALL(bridge_NtReleaseSemaphore, m, 1, 0) < 0, "release past the maximum must fail");
    CHECK(wait1(m, 0, zero) == 0 && wait1(m, 0, zero) == 0, "two takes");
    CHECK(wait1(m, 0, zero) == ST_TIMEOUT, "third take");
    CHECK((int32_t)RT_CALL(bridge_NtCreateSemaphore, slot, 0, 3, 2) < 0, "initial > maximum must fail");
    close_handle(m);
}

/* ---- 5. DPCs ----------------------------------------------------------------- */

static int wait_for_count(volatile LONG *c, LONG want, DWORD ms)
{
    double t0 = now_ms();
    while (*c < want && now_ms() - t0 < ms)
        Sleep(1);
    return *c >= want;
}

static uint32_t set_timer(uint32_t t, long long due, long period, uint32_t dpc);

static void test_dpc_queue(void)
{
    enum { N = XBOX_MAX_PENDING_DPC + 4 };
    uint32_t dpcs[N];
    int i, ok;
    LONG before;

    /* A DPC queued before any timer was ever armed still runs. */
    dpcs[0] = rt_galloc(32);
    RT_CALL(bridge_KeInitializeDpc, dpcs[0], GUEST_DPC_VA, 0xC0FFEEu);
    CHECK(RT_MEM16(dpcs[0]) == 0x13 && RT_MEM32(dpcs[0] + 12) == GUEST_DPC_VA &&
          RT_MEM32(dpcs[0] + 16) == 0xC0FFEEu, "KeInitializeDpc layout");
    before = g_dpc_calls;
    CHECK(RT_CALL(bridge_KeInsertQueueDpc, dpcs[0], 0x11, 0x22) == 1, "insert");
    ok = wait_for_count(&g_dpc_calls, before + 1, 2000);
    if (!ok) {
        /* 1.2.x: only the timer thread drains the DPC queue, and it starts with the first KeSetTimer (4369772, which
         * starts it on the first KeInsertQueueDpc, is held back for 2.0: it also moves the vblank start at boot). So
         * here the DPC waits for the first armed timer, and it must run then. Both runtimes pass this test. */
        uint32_t t = rt_galloc(40);
        RT_CALL(bridge_KeInitializeTimerEx, t, 0);
        set_timer(t, -10000 * 10000LL, 0, 0);          /* 10 s out: only to start the dispatcher */
        ok = wait_for_count(&g_dpc_calls, before + 1, 2000);
        RT_CALL(bridge_KeCancelTimer, t);
    }
    CHECK(ok, "a DPC queued before the first timer never ran (not even once a timer was armed)");
    if (ok)
        CHECK(g_dpc_seen_dpc == dpcs[0] && g_dpc_seen_ctx == 0xC0FFEEu &&
              g_dpc_seen_a1 == 0x11 && g_dpc_seen_a2 == 0x22,
              "DPC arguments %08X %08X %08X %08X", g_dpc_seen_dpc, g_dpc_seen_ctx,
              g_dpc_seen_a1, g_dpc_seen_a2);
    else {
        CHECK(RT_CALL(bridge_KeRemoveQueueDpc, dpcs[0]) == 1, "remove the stranded DPC");
    }

    /* Queue bookkeeping, with the drain held off by owning the queue lock
     * (a CRITICAL_SECTION is re-entrant for this thread). */
    for (i = 0; i < N; i++) {
        dpcs[i] = rt_galloc(32);
        RT_CALL(bridge_KeInitializeDpc, dpcs[i], GUEST_DPC_VA, (uint32_t)i);
    }
    dpc_lock();
    for (i = 0; i < XBOX_MAX_PENDING_DPC - 1; i++)
        CHECK(RT_CALL(bridge_KeInsertQueueDpc, dpcs[i], i, 0) == 1, "insert %d", i);
    CHECK(RT_CALL(bridge_KeInsertQueueDpc, dpcs[XBOX_MAX_PENDING_DPC - 1], 0, 0) == 0,
          "insert into a full queue must fail");
    CHECK(RT_CALL(bridge_KeInsertQueueDpc, dpcs[3], 0, 0) == 0, "double insert must fail");
    CHECK(RT_CALL(bridge_KeRemoveQueueDpc, dpcs[5]) == 1, "remove queued");
    CHECK(RT_CALL(bridge_KeRemoveQueueDpc, dpcs[5]) == 0, "remove twice");
    CHECK(RT_CALL(bridge_KeRemoveQueueDpc, dpcs[XBOX_MAX_PENDING_DPC]) == 0, "remove never queued");
    CHECK(RT_CALL(bridge_KeInsertQueueDpc, 0, 0, 0) == 0, "insert NULL");
    before = g_dpc_calls;
    LeaveCriticalSection(&g_dpc_lock);

    /* Everything except the removed one runs exactly once. */
    ok = wait_for_count(&g_dpc_calls, before + XBOX_MAX_PENDING_DPC - 2, 3000);
    CHECK(ok, "queued DPCs ran %ld of %d", g_dpc_calls - before, XBOX_MAX_PENDING_DPC - 2);
    Sleep(30);
    CHECK(g_dpc_calls == before + XBOX_MAX_PENDING_DPC - 2,
          "DPC count %ld, want %d (a removed DPC ran, or one ran twice)",
          g_dpc_calls - before, XBOX_MAX_PENDING_DPC - 2);
    for (i = 0; i < XBOX_MAX_PENDING_DPC; i++)
        CHECK(RT_MEM8(dpcs[i] + 2) == 0, "DPC %d still marked queued", i);
}

/* ---- 6. timers ------------------------------------------------------------------ */

static uint32_t set_timer(uint32_t t, long long due, long period, uint32_t dpc)
{
    if (period)
        return RT_CALL(bridge_KeSetTimerEx, t, (uint32_t)due, (uint32_t)((uint64_t)due >> 32),
                       (uint32_t)period, dpc);
    return RT_CALL(bridge_KeSetTimer, t, (uint32_t)due, (uint32_t)((uint64_t)due >> 32), dpc);
}

static uint32_t ke_wait(uint32_t obj, uint32_t timeout_va)
{
    return RT_CALL(bridge_KeWaitForSingleObject, obj, 0, 0, 0, timeout_va);
}

static void test_timers(void)
{
    uint32_t zero = rt_timeout(0), second = rt_timeout(-2000 * 10000LL);
    uint32_t t = rt_galloc(40), t2 = rt_galloc(40), dpc = rt_galloc(32);
    uint32_t st;
    LONG before;
    double t0, dt;

    RT_CALL(bridge_KeInitializeTimerEx, t, 0);
    RT_CALL(bridge_KeInitializeDpc, dpc, GUEST_DPC_VA, 0x7777u);
    CHECK(RT_MEM8(t) == 0x08 && RT_MEM8(t + 2) == 40, "KeInitializeTimerEx header");
    CHECK(ke_wait(t, zero) == ST_TIMEOUT, "an unarmed timer is not signalled");

    /* one-shot with a DPC */
    before = g_dpc_calls;
    t0 = now_ms();
    CHECK(set_timer(t, -20 * 10000LL, 0, dpc) == 0, "first arm reports not-set");
    st = ke_wait(t, second);
    dt = now_ms() - t0;
    CHECK(st == 0, "wait on a 20 ms timer -> 0x%08X", st);
    CHECK(dt >= 15 && dt < 1500, "20 ms timer fired after %.1f ms", dt);
    CHECK(wait_for_count(&g_dpc_calls, before + 1, 1000), "timer DPC did not run");
    CHECK(g_dpc_seen_dpc == dpc && g_dpc_seen_ctx == 0x7777u, "timer DPC arguments");
    CHECK(RT_MEM32(t + 4) == 1, "SignalState after expiry = %u", RT_MEM32(t + 4));
    CHECK(ke_wait(t, zero) == 0, "a notification timer stays signalled");

    /* re-arm, cancel */
    CHECK(set_timer(t, -5000 * 10000LL, 0, 0) == 0, "arm after expiry reports not-set");
    CHECK(ke_wait(t, zero) == ST_TIMEOUT, "arming clears the signal");
    CHECK(set_timer(t, -5000 * 10000LL, 0, 0) == 1, "re-arm reports set");
    CHECK(RT_CALL(bridge_KeCancelTimer, t) == 1, "cancel an armed timer");
    CHECK(RT_CALL(bridge_KeCancelTimer, t) == 0, "cancel twice");

    /* periodic */
    before = g_dpc_calls;
    set_timer(t, -5 * 10000LL, 5, dpc);
    CHECK(wait_for_count(&g_dpc_calls, before + 8, 3000), "periodic timer: %ld DPCs", g_dpc_calls - before);
    CHECK(RT_CALL(bridge_KeCancelTimer, t) == 1, "cancel periodic");
    Sleep(5);
    before = g_dpc_calls;
    Sleep(60);
    CHECK(g_dpc_calls - before == 0, "cancelled periodic timer still fires (%ld)", g_dpc_calls - before);

    /* synchronization timer: a satisfied wait consumes the signal */
    RT_CALL(bridge_KeInitializeTimerEx, t2, 1);
    CHECK(RT_MEM8(t2) == 0x09, "synchronization timer type");
    set_timer(t2, -5 * 10000LL, 0, 0);
    CHECK(ke_wait(t2, second) == 0, "synchronization timer fires");
    CHECK(ke_wait(t2, zero) == ST_TIMEOUT, "synchronization timer auto-resets");

    /* due time 0 and an absolute due time in the guest's time base */
    t0 = now_ms();
    set_timer(t2, 0, 0, 0);
    CHECK(ke_wait(t2, second) == 0 && now_ms() - t0 < 1000, "due time 0");
    {
        LARGE_INTEGER now;
        xbox_KeQuerySystemTime(&now);
        t0 = now_ms();
        set_timer(t2, now.QuadPart + 40 * 10000LL, 0, 0);
        st = ke_wait(t2, second);
        dt = now_ms() - t0;
        CHECK(st == 0 && dt >= 25 && dt < 1500, "absolute +40 ms timer: 0x%08X after %.1f ms", st, dt);
    }

    /* KeWaitForMultipleObjects on kernel timers (dispatcher objects, not handles). 1.2.x answers STATUS_UNSUCCESSFUL:
     * the multi-object wait resolves handle tokens only (fecc8e7, which looks in the Ke shadow table first, is held back
     * for 2.0; MA2's only caller is XNet). Either answer passes; anything else fails. */
    {
        uint32_t arr = rt_galloc(8);
        RT_MEM32(arr) = t;
        RT_MEM32(arr + 4) = t2;
        set_timer(t, -10 * 10000LL, 0, 0);
        set_timer(t2, -20 * 10000LL, 0, 0);
        st = RT_CALL(bridge_KeWaitForMultipleObjects, 2, arr, 0 /* all */, 0, 0, 0, second, 0);
        CHECK(st == 0 || st == 0xC0000001u, "KeWaitForMultipleObjects(all) on two timers -> 0x%08X", st);
        set_timer(t, -5000 * 10000LL, 0, 0);
        set_timer(t2, -10 * 10000LL, 0, 0);
        st = RT_CALL(bridge_KeWaitForMultipleObjects, 2, arr, 1 /* any */, 0, 0, 0, second, 0);
        CHECK(st == 1 || st == 0xC0000001u, "KeWaitForMultipleObjects(any) on two timers -> 0x%08X", st);
        RT_CALL(bridge_KeCancelTimer, t);
    }

    /* KeCancelTimer must not read the guest KTIMER as the host's XBOX_KTIMER:
     * guest bytes at +24 (TimerListEntry) are not a host "Inserted" flag, and
     * bytes 0..7 (the dispatcher header) are not a host timer handle. */
    {
        uint32_t t3 = rt_galloc(40);
        uint8_t before_bytes[40];
        RT_CALL(bridge_KeInitializeTimerEx, t3, 0);
        RT_MEM32(t3 + 24) = t3 + 24;           /* a list entry pointing at itself */
        RT_MEM32(t3 + 28) = t3 + 24;
        memcpy(before_bytes, RT_HOST(t3), 40);
        st = RT_CALL(bridge_KeCancelTimer, t3);
        CHECK(st == 0, "KeCancelTimer on an unarmed timer -> %u", st);
        CHECK(memcmp(before_bytes, RT_HOST(t3), 40) == 0,
              "KeCancelTimer rewrote the guest KTIMER (header now %08X %08X)",
              RT_MEM32(t3), RT_MEM32(t3 + 4));
    }
}

static DWORD WINAPI kevent_setter(LPVOID p)
{
    g_esp = rt_thread_stack(4);
    Sleep(50);
    RT_CALL(bridge_KeSetEvent, (uint32_t)(uintptr_t)p, 0, 0);
    return 0;
}

/* ---- 7. guest threads -------------------------------------------------------- */

static void test_threads(void)
{
    uint32_t hslot = rt_galloc(4), tid = rt_galloc(4);
    uint32_t st;
    LONG before;

    xbox_SetThreadMode(XBOX_THREAD_MODE_SPAWN);

    /* create, run, return */
    before = g_thread_runs;
    st = RT_CALL(bridge_PsCreateSystemThreadEx, hslot, 0, 0x4000, 0, tid, 0xAAAA0001u, 0xBBBB0002u,
                 0, 0, GUEST_THREAD_VA);
    CHECK(st == 0, "PsCreateSystemThreadEx -> 0x%08X", st);
    CHECK((RT_MEM32(hslot) & 0xFF000000u) == BRIDGE_HANDLE_TAG, "thread handle token 0x%08X", RT_MEM32(hslot));
    CHECK(RT_MEM32(tid) != 0, "thread id not written");
    st = wait1(RT_MEM32(hslot), 0, rt_timeout(-3000 * 10000LL));
    CHECK(st == 0, "wait for the thread to end -> 0x%08X", st);
    CHECK(g_thread_runs == before + 1, "start routine ran %ld times", g_thread_runs - before);
    CHECK(g_thread_ctx1 == 0xAAAA0001u && g_thread_ctx2 == 0xBBBB0002u, "start contexts");
    close_handle(RT_MEM32(hslot));

    /* created suspended: does not run until resumed */
    before = g_thread_runs;
    st = RT_CALL(bridge_PsCreateSystemThreadEx, hslot, 0, 0x4000, 0, 0, 1, 2, 1, 0, GUEST_THREAD_VA);
    CHECK(st == 0, "create suspended");
    Sleep(50);
    CHECK(g_thread_runs == before, "a suspended thread ran");
    ResumeThread(bridge_resolve_handle(RT_MEM32(hslot)));
    CHECK(wait1(RT_MEM32(hslot), 0, rt_timeout(-3000 * 10000LL)) == 0, "resumed thread ends");
    close_handle(RT_MEM32(hslot));

    /* PsTerminateSystemThread ends the thread and gives its stack back;
     * many create/exit rounds must not exhaust the stack pool. */
    before = g_thread_runs;
    for (int i = 0; i < 40; i++) {
        uint32_t used_before = (uint32_t)g_thread_stacks_used;
        st = RT_CALL(bridge_PsCreateSystemThreadEx, hslot, 0, 0x4000, 0, 0, 0, 0, 0, 0, GUEST_THREAD_EXIT_VA);
        CHECK(st == 0, "create %d", i);
        CHECK(wait1(RT_MEM32(hslot), 0, rt_timeout(-3000 * 10000LL)) == 0, "thread %d ends", i);
        {
            DWORD code = 0;
            GetExitCodeThread(bridge_resolve_handle(RT_MEM32(hslot)), &code);
            CHECK(code == 0x1234u, "exit status 0x%08lX", code);
        }
        close_handle(RT_MEM32(hslot));
        CHECK((uint32_t)g_thread_stacks_used == used_before, "stack pool count drifted %u -> %d",
              used_before, g_thread_stacks_used);
    }
    CHECK(g_thread_runs == before + 40, "terminate loop ran %ld", g_thread_runs - before);

    /* Inline runner (RECOMP_WORKERS=inline, out-of-stacks fallback): a stdcall
     * start routine pops its own return address and arguments; the caller's
     * stack pointer must come back unchanged. */
    {
        uint32_t esp0 = g_esp;
        bridge_run_thread_inline(guest_thread, 5, 6);
        CHECK(g_esp == esp0, "inline thread run moved esp by %d", (int)(g_esp - esp0));
        g_esp = esp0;
    }
}

/* ---- 7b. file I/O completion APC (NtReadFile/NtWriteFile ApcRoutine) ------ */

static volatile LONG g_apc_calls;
static volatile uint32_t g_apc_ctx, g_apc_iosb;

/* VOID ApcRoutine(PVOID ctx, PIO_STATUS_BLOCK, ULONG): stdcall, ret 12. */
static void guest_io_apc(void)
{
    g_apc_ctx  = RT_MEM32(g_esp + 4);
    g_apc_iosb = RT_MEM32(g_esp + 8);
    InterlockedIncrement(&g_apc_calls);
    g_esp += 16;
}

static void test_io_apc(void)
{
    uint32_t esp0 = g_esp;
    LONG before = g_apc_calls;
    bridge_complete_file_io(0, GUEST_IO_APC_VA, 0xC0DE, 0x4440);
    CHECK(g_apc_calls == before + 1, "I/O APC did not run");
    CHECK(g_apc_ctx == 0xC0DE && g_apc_iosb == 0x4440, "I/O APC arguments 0x%08X 0x%08X",
          g_apc_ctx, g_apc_iosb);
    CHECK(g_esp == esp0, "I/O APC delivery moved esp by %d", (int)(g_esp - esp0));
    g_esp = esp0;
}

/* ---- 8. events the title builds itself (RECOMP_TITLE_KEVENTS=1, MA2's setting) ---- */

static void test_title_kevents(void)
{
    uint32_t zero = rt_timeout(0);
    uint32_t sync_ev = rt_galloc(16), note_ev = rt_galloc(16), st;

    if (!getenv("RECOMP_TITLE_KEVENTS"))
        return;
    RT_MEM32(sync_ev) = 1u | (4u << 16);          /* SynchronizationEvent, Size 4 dwords */
    RT_MEM32(note_ev) = 0u | (4u << 16);          /* NotificationEvent */

    CHECK(ke_wait(sync_ev, zero) == ST_TIMEOUT, "clear title event");
    CHECK(RT_CALL(bridge_KeSetEvent, sync_ev, 0, 0) == 0, "KeSetEvent previous state");
    CHECK(RT_MEM32(sync_ev + 4) == 1, "SignalState after KeSetEvent");
    CHECK(RT_CALL(bridge_KeSetEvent, sync_ev, 0, 0) == 1, "KeSetEvent on a set event returns 1");
    CHECK(ke_wait(sync_ev, zero) == 0, "set synchronization event");
    CHECK(RT_MEM32(sync_ev + 4) == 0, "a satisfied wait clears SignalState");
    CHECK(ke_wait(sync_ev, zero) == ST_TIMEOUT, "synchronization event consumed");

    RT_CALL(bridge_KeSetEvent, note_ev, 0, 0);
    CHECK(ke_wait(note_ev, zero) == 0 && ke_wait(note_ev, zero) == 0, "notification event stays set");
    RT_MEM32(note_ev + 4) = 0;                    /* XDK KeClearEvent: a plain store */
    CHECK(ke_wait(note_ev, zero) == ST_TIMEOUT, "guest store of 0 clears the event");
    RT_MEM32(note_ev + 4) = 1;                    /* and a store of 1 sets it */
    CHECK(ke_wait(note_ev, zero) == 0, "guest store of 1 sets the event");

    /* a waiter released by KeSetEvent from another thread */
    RT_MEM32(note_ev + 4) = 0;
    ke_wait(note_ev, zero);
    {
        struct thread_arg a = { 4, 0, 0, 0 };
        double t0 = now_ms();
        HANDLE th = CreateThread(NULL, 0, kevent_setter, (LPVOID)(uintptr_t)note_ev, 0, NULL);
        st = ke_wait(note_ev, rt_timeout(-3000 * 10000LL));
        CHECK(st == 0 && now_ms() - t0 >= 30, "title event wait released by KeSetEvent: 0x%08X", st);
        join(th, 5000, "kevent setter");
        (void)a;
    }
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    rt_guest_init();
    rt_register_guest_fn(GUEST_DPC_VA, guest_dpc);
    rt_register_guest_fn(GUEST_THREAD_VA, guest_thread);
    rt_register_guest_fn(GUEST_THREAD_EXIT_VA, guest_thread_exit);
    rt_register_guest_fn(GUEST_IO_APC_VA, guest_io_apc);

    test_timeout_mapping();
    test_events();
    test_alertable();
    test_mutants();
    test_dpc_queue();       /* before test_timers: covers "no timer armed yet" */
    test_timers();
    test_threads();
    test_io_apc();
    test_title_kevents();
    return rt_done("sync_test");
}
