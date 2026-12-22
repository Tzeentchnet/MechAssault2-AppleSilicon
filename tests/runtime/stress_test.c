/* Stress harness for the runtime's shared kernel state: many host threads at
 * once on the handle table, the async-handle list, events and mutants, the DPC
 * queue, kernel timers, the thread-stack pool and the guest heap.
 *
 *   stress_test [--iters N] [--threads T]
 *
 * Each round checks an invariant that a lost update or a torn slot breaks
 * (a token resolving to another thread's handle, a count that drifts, two live
 * heap blocks overlapping), so races show up as FAIL lines rather than only as
 * crashes. Build with /fsanitize=address (run_tests.py does) for host memory
 * errors too. */
#define RT_GUEST_MEMORY
#include "kernel/xbox_memory_layout.c"
#include "kernel/kernel_bridge.c"
#include "rt_test.h"

#define GUEST_DPC_VA 0x00100000u
#define ST_TIMEOUT   0x00000102u

static int g_iters = 2000;
static int g_threads = 16;

static volatile LONG g_dpc_runs;
static void guest_dpc(void)
{
    uint32_t ctx = RT_MEM32(g_esp + 8);
    if (ctx)
        InterlockedIncrement((volatile LONG *)RT_HOST(ctx));
    InterlockedIncrement(&g_dpc_runs);
    g_esp += 20;
}

typedef DWORD (WINAPI *worker_fn)(LPVOID);
struct worker { int index; worker_fn fn; volatile LONG *go; LONG failures; uint64_t ops; };

static DWORD WINAPI worker_main(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    g_esp = rt_thread_stack(w->index + 1);
    while (!*w->go)
        YieldProcessor();
    return w->fn(p);
}

/* Run fn on g_threads threads that start together. */
static void run_workers(const char *name, worker_fn fn)
{
    struct worker *w = calloc((size_t)g_threads, sizeof(*w));
    HANDLE *th = calloc((size_t)g_threads, sizeof(*th));
    volatile LONG go = 0;
    LARGE_INTEGER f, t0, t1;
    LONG fails = 0;
    uint64_t ops = 0;

    QueryPerformanceFrequency(&f);
    for (int i = 0; i < g_threads; i++) {
        w[i].index = i;
        w[i].fn = fn;
        w[i].go = &go;
        th[i] = CreateThread(NULL, 0, worker_main, &w[i], 0, NULL);
    }
    QueryPerformanceCounter(&t0);
    InterlockedExchange(&go, 1);
    for (int i = 0; i < g_threads; i++) {
        if (WaitForSingleObject(th[i], 600000) != WAIT_OBJECT_0) {
            printf("FAIL %s: worker %d stuck for 10 minutes\n", name, i);
            ExitProcess(3);
        }
        CloseHandle(th[i]);
        fails += w[i].failures;
        ops += w[i].ops;
    }
    QueryPerformanceCounter(&t1);
    printf("  %-14s %2d threads %9llu ops %7.2f s  %s\n", name, g_threads, (unsigned long long)ops,
           (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart, fails ? "FAILED" : "ok");
    CHECK(fails == 0, "%s: %ld invariant failures", name, fails);
    free(w);
    free(th);
}

#define WCHECK(w, cond, ...) do { if (!(cond)) { if (InterlockedIncrement(&(w)->failures) <= 3) { \
    printf("FAIL %s:%d [t%d]: ", __FILE__, __LINE__, (w)->index); printf(__VA_ARGS__); printf("\n"); } } } while (0)

/* ---- handle table: every token resolves to the handle it was made for ---- */

static DWORD WINAPI w_handle_table(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    enum { LIVE = 64 };
    uint32_t tok[LIVE];
    for (int it = 0; it < g_iters; it++) {
        for (int k = 0; k < LIVE; k++) {
            /* Unique fake handle values: never closed, only mapped. */
            HANDLE h = (HANDLE)(uintptr_t)(0x100000000ull + ((uint64_t)w->index << 24) + ((uint64_t)k << 4));
            tok[k] = bridge_handle_token(h);
            WCHECK(w, tok[k] != 0, "table full");
        }
        for (int k = 0; k < LIVE; k++) {
            HANDLE want = (HANDLE)(uintptr_t)(0x100000000ull + ((uint64_t)w->index << 24) + ((uint64_t)k << 4));
            HANDLE got = bridge_resolve_handle(tok[k]);
            WCHECK(w, got == want, "token 0x%08X resolves to %p, made for %p", tok[k], got, want);
            got = bridge_take_handle(tok[k]);
            WCHECK(w, got == want, "take 0x%08X returned %p, made for %p", tok[k], got, want);
        }
        w->ops += LIVE;
    }
    return 0;
}

/* ---- async-handle list: a noted token stays noted until forgotten ---- */

static DWORD WINAPI w_async_handles(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    uint32_t a = BRIDGE_HANDLE_TAG | (uint32_t)(0x1000 + w->index * 2);
    uint32_t b = a + 1;
    for (int it = 0; it < g_iters * 20; it++) {
        bridge_note_async_handle(a);
        bridge_note_async_handle(b);
        WCHECK(w, bridge_handle_is_async(a) && bridge_handle_is_async(b), "a noted async handle was lost");
        bridge_forget_async_handle(a);
        WCHECK(w, !bridge_handle_is_async(a), "a forgotten async handle is still listed");
        bridge_forget_async_handle(b);
        w->ops += 2;
    }
    return 0;
}

/* ---- events through the bridges: create, signal, wait, close ---- */

static DWORD WINAPI w_events(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    uint32_t slot = rt_galloc(4), zero = rt_galloc(8);
    for (int it = 0; it < g_iters; it++) {
        uint32_t st = RT_CALL(bridge_NtCreateEvent, slot, 0, 0, 0), e = RT_MEM32(slot);
        WCHECK(w, st == 0 && e, "NtCreateEvent 0x%08X", st);
        st = RT_CALL(bridge_NtWaitForSingleObjectEx, e, 1, 0, zero);
        WCHECK(w, st == ST_TIMEOUT, "new event signalled (0x%08X): another thread's event behind this token", st);
        RT_CALL(bridge_NtSetEvent, e, 0);
        st = RT_CALL(bridge_NtWaitForSingleObjectEx, e, 1, 0, zero);
        WCHECK(w, st == 0, "set event not signalled (0x%08X)", st);
        RT_CALL(bridge_NtClose, e);
        w->ops++;
    }
    return 0;
}

/* ---- a mutant guarding a plain counter ---- */

static uint32_t g_mutant;
static volatile LONG g_mutant_counter;

static DWORD WINAPI w_mutant(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    for (int it = 0; it < g_iters * 5; it++) {
        uint32_t st = RT_CALL(bridge_NtWaitForSingleObjectEx, g_mutant, 1, 0, 0);
        WCHECK(w, st == 0, "mutant wait 0x%08X", st);
        LONG v = g_mutant_counter;      /* deliberately non-atomic: the mutant protects it */
        YieldProcessor();
        g_mutant_counter = v + 1;
        st = RT_CALL(bridge_NtReleaseMutant, g_mutant, 0);
        WCHECK(w, st == 0, "mutant release 0x%08X", st);
        w->ops++;
    }
    return 0;
}

/* ---- DPC queue: every successful insert runs exactly once, unless removed ---- */

static volatile LONG g_dpc_inserted, g_dpc_removed;

static DWORD WINAPI w_dpcs(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    enum { N = 4 };
    uint32_t dpc[N], ctr = rt_galloc(4 * N);
    for (int k = 0; k < N; k++) {
        dpc[k] = rt_galloc(32);
        RT_CALL(bridge_KeInitializeDpc, dpc[k], GUEST_DPC_VA, ctr + 4u * k);
    }
    for (int it = 0; it < g_iters * 2; it++) {
        int k = it % N;
        if (RT_CALL(bridge_KeInsertQueueDpc, dpc[k], it, w->index))
            InterlockedIncrement(&g_dpc_inserted);
        if ((it % 7) == 3 && RT_CALL(bridge_KeRemoveQueueDpc, dpc[(k + 1) % N]))
            InterlockedIncrement(&g_dpc_removed);
        if ((it & 15) == 0)
            Sleep(0);
        w->ops++;
    }
    return 0;
}

/* ---- timers: arm, re-arm and cancel from many threads ---- */

static DWORD WINAPI w_timers(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    uint32_t t = rt_galloc(40), dpc = rt_galloc(32), ctr = rt_galloc(4);
    int iters = g_iters / 4 > 50 ? g_iters / 4 : 50;
    RT_CALL(bridge_KeInitializeTimerEx, t, w->index & 1);
    RT_CALL(bridge_KeInitializeDpc, dpc, GUEST_DPC_VA, ctr);
    for (int it = 0; it < iters; it++) {
        long long due = -(long long)((it % 3) * 10000);       /* 0, 1 or 2 ms */
        RT_CALL(bridge_KeSetTimerEx, t, (uint32_t)due, (uint32_t)((uint64_t)due >> 32),
                (it % 5) == 0 ? 1u : 0u, dpc);
        if (it & 1)
            RT_CALL(bridge_KeCancelTimer, t);
        else
            Sleep(it % 3);
        w->ops++;
    }
    RT_CALL(bridge_KeCancelTimer, t);
    return 0;
}

/* ---- thread-stack pool: the live count returns to where it started ---- */

static DWORD WINAPI w_stacks(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    for (int it = 0; it < g_iters * 2; it++) {
        uint32_t s = xbox_AllocThreadStack();
        if (s) {
            RT_MEM32(s - 4) = (uint32_t)w->index;
            YieldProcessor();
            WCHECK(w, RT_MEM32(s - 4) == (uint32_t)w->index, "two threads got the same stack");
            xbox_FreeThreadStack(s);
        }
        w->ops++;
    }
    return 0;
}

/* ---- guest heap: live blocks never overlap ---- */

static DWORD WINAPI w_heap(LPVOID p)
{
    struct worker *w = (struct worker *)p;
    enum { LIVE = 32 };
    uint32_t va[LIVE] = {0}, sz[LIVE] = {0};
    uint32_t seed = 0x9E3779B9u * (uint32_t)(w->index + 1);
    for (int it = 0; it < g_iters * 4; it++) {
        int k;
        seed = seed * 1664525u + 1013904223u;
        k = (int)(seed >> 8) % LIVE;
        if (va[k]) {
            uint32_t tag = va[k] ^ 0xA5A5A5A5u;
            WCHECK(w, RT_MEM32(va[k]) == tag && RT_MEM32(va[k] + sz[k] - 4) == tag,
                   "heap block 0x%08X (%u bytes) overwritten by another block", va[k], sz[k]);
            xbox_HeapFree(va[k]);
            va[k] = 0;
        } else {
            sz[k] = 16u + ((seed >> 4) % 4096u) * 4u;
            va[k] = xbox_HeapAlloc(sz[k], 16);
            if (va[k]) {
                uint32_t tag = va[k] ^ 0xA5A5A5A5u;
                RT_MEM32(va[k]) = tag;
                RT_MEM32(va[k] + sz[k] - 4) = tag;
                WCHECK(w, xbox_HeapBlockSize(va[k]) >= sz[k], "block size %u < %u",
                       xbox_HeapBlockSize(va[k]), sz[k]);
            }
        }
        w->ops++;
    }
    for (int k = 0; k < LIVE; k++)
        if (va[k]) xbox_HeapFree(va[k]);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    g_iters = rt_iters(argc, argv, 2000);
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--threads")) g_threads = atoi(argv[i + 1]);
    if (g_threads < 2) g_threads = 2;
    if (g_threads > RT_MAX_THREADS - 2) g_threads = RT_MAX_THREADS - 2;
    printf("stress_test: %d iterations, %d threads\n", g_iters, g_threads);

    rt_guest_init();
    rt_register_guest_fn(GUEST_DPC_VA, guest_dpc);

    run_workers("handle table", w_handle_table);
    run_workers("async handles", w_async_handles);
    run_workers("events", w_events);
    {
        uint32_t slot = rt_galloc(4);
        RT_CALL(bridge_NtCreateMutant, slot, 0, 0);
        g_mutant = RT_MEM32(slot);
        run_workers("mutant", w_mutant);
        CHECK(g_mutant_counter == (LONG)g_threads * g_iters * 5, "mutant-guarded counter %ld, want %ld",
              g_mutant_counter, (LONG)g_threads * g_iters * 5);
        RT_CALL(bridge_NtClose, g_mutant);
    }
    {
        /* The DPC dispatcher may not be running until a timer is armed. */
        uint32_t t = rt_galloc(40);
        RT_CALL(bridge_KeInitializeTimerEx, t, 0);
        RT_CALL(bridge_KeSetTimer, t, (uint32_t)-10000, 0xFFFFFFFFu, 0);
        run_workers("DPC queue", w_dpcs);
        for (int i = 0; i < 3000 && g_dpc_runs < g_dpc_inserted - g_dpc_removed; i++)
            Sleep(1);
        Sleep(20);
        CHECK(g_dpc_runs == g_dpc_inserted - g_dpc_removed, "DPCs ran %ld times; %ld inserted, %ld removed",
              g_dpc_runs, g_dpc_inserted, g_dpc_removed);
    }
    run_workers("timers", w_timers);
    {
        int before = g_thread_stacks_used;
        run_workers("thread stacks", w_stacks);
        CHECK(g_thread_stacks_used == before, "thread-stack pool count %d after balanced alloc/free, want %d",
              g_thread_stacks_used, before);
    }
    run_workers("guest heap", w_heap);
    return rt_done("stress_test");
}
