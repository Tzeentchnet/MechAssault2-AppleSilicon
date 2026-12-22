/* Shared helpers for the runtime unit tests (tests/runtime).
 *
 * A white-box test is one C file that #includes the runtime sources it tests
 * (kernel/xbox_memory_layout.c and kernel/kernel_bridge.c for most of them), so
 * it can reach their static functions and state. The rest of the runtime comes
 * from xbox_kernel.lib, built by run_tests.py from kit/source/runtime with the
 * same compiler options (plus /fsanitize=address with --asan); rt_stubs.c stands
 * in for the few game-side symbols the runtime calls.
 *
 * Guest memory: rt_guest_init() reserves 0x84000000 bytes of host address space
 * and commits the two windows the runtime uses, guest RAM (0..64 MB) and the
 * contiguous window (0x80000000..+64 MB), then points the runtime's offsets at
 * it. Requires the including file to have #included xbox_memory_layout.c first.
 *
 * Calling a bridge: RT_CALL(bridge_X, arg0, arg1, ...) puts the stdcall
 * arguments on this thread's guest stack where STACK_ARG(n) reads them and
 * returns g_eax. Every thread that calls bridges needs its own guest stack:
 * rt_thread_stack(i).
 */
#ifndef RT_TEST_H
#define RT_TEST_H

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

static volatile LONG rt_checks, rt_failures;

#define CHECK(cond, ...) do {                                                   \
        InterlockedIncrement(&rt_checks);                                       \
        if (!(cond)) {                                                          \
            InterlockedIncrement(&rt_failures);                                 \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                         \
            printf(__VA_ARGS__);                                                \
            printf("\n");                                                       \
            fflush(stdout);                                                     \
        }                                                                       \
    } while (0)

static int rt_done(const char *name)
{
    printf("%s: %ld checks, %ld failures\n", name, rt_checks, rt_failures);
    fflush(stdout);
    return rt_failures ? 1 : 0;
}

/* Iteration count for stress loops: argv "--iters N", default `dflt`. */
static int rt_iters(int argc, char **argv, int dflt)
{
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--iters"))
            return atoi(argv[i + 1]);
    return dflt;
}

static int rt_has_arg(int argc, char **argv, const char *arg)
{
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], arg))
            return 1;
    return 0;
}

#ifdef RT_GUEST_MEMORY
/* ---- guest memory (needs xbox_memory_layout.c in the same file) ---------- */

#define RT_MEM32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define RT_MEM16(va) (*(volatile uint16_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define RT_MEM8(va)  (*(volatile uint8_t  *)((uintptr_t)(va) + g_xbox_mem_offset))
#define RT_HOST(va)  ((void *)((uintptr_t)(va) + g_xbox_mem_offset))

/* Guest memory the tests own, below the runtime's kernel data page
 * (0x00740000), its stack region (0x00780000) and its heap (0x00F80000):
 *   0x00400000..0x00600000  rt_galloc scratch
 *   0x00600000..0x00601000  TLS template for xbox_AllocThreadTib
 *   0x00610000..0x0073FF00  test thread stacks, 16 KB each, top down */
#define RT_SCRATCH      0x00400000u
#define RT_STACK_TOP0   0x0073FF00u
#define RT_STACK_SIZE   0x00004000u   /* 16 KB per thread; up to 72 threads */
#define RT_SCRATCH_END  0x00600000u
#define RT_MAX_THREADS  72

static uint8_t *rt_host_base;

static void rt_guest_init(void)
{
    rt_host_base = (uint8_t *)VirtualAlloc(NULL, 0x84000000ull, MEM_RESERVE, PAGE_NOACCESS);
    if (!rt_host_base ||
        !VirtualAlloc(rt_host_base, 0x04000000u, MEM_COMMIT, PAGE_READWRITE) ||
        !VirtualAlloc(rt_host_base + 0x80000000ull, 0x04000000u, MEM_COMMIT, PAGE_READWRITE)) {
        printf("FAIL cannot reserve guest memory (error %lu)\n", GetLastError());
        exit(2);
    }
    g_memory_base = rt_host_base + XBOX_MAP_START;
    g_memory_offset = (ptrdiff_t)(uintptr_t)rt_host_base;
    g_memory_size = g_xbox_total_ram;
    g_xbox_mem_offset = g_memory_offset;
    /* A TLS template, so xbox_AllocThreadTib (timer thread, spawned workers)
     * gives each thread a TIB instead of refusing. */
    g_tls_template_va = RT_SCRATCH_END;
    g_tls_total = 64;
    g_esp = RT_STACK_TOP0;
}

static uint32_t rt_thread_stack(int i)
{
    if (i < 0 || i >= RT_MAX_THREADS) {
        printf("FAIL test thread stack %d out of range\n", i);
        exit(2);
    }
    return RT_STACK_TOP0 - (uint32_t)i * RT_STACK_SIZE;
}

/* Bump allocator for test-owned guest structures (KTIMER, KDPC, buffers). */
static volatile LONG rt_scratch_next = RT_SCRATCH;
static uint32_t rt_galloc(uint32_t bytes)
{
    uint32_t size = (bytes + 15u) & ~15u;
    uint32_t va = (uint32_t)InterlockedExchangeAdd(&rt_scratch_next, (LONG)size);
    if (va + size > RT_SCRATCH_END) {
        printf("FAIL test scratch memory exhausted\n");
        exit(2);
    }
    memset(RT_HOST(va), 0, size);
    return va;
}

static uint32_t rt_call(void (*fn)(void), int n, const uint32_t *args)
{
    uint32_t saved = g_esp;
    g_esp -= 64;                      /* room the callee may use below its args */
    g_esp -= (uint32_t)n * 4u;
    for (int i = 0; i < n; i++)
        RT_MEM32(g_esp + (uint32_t)i * 4u) = args[i];
    {
        /* The thunk dispatcher pops the arguments; a bridge must leave esp
         * exactly where it found it. */
        uint32_t args_esp = g_esp;
        fn();
        CHECK(g_esp == args_esp, "bridge moved esp by %d", (int)(g_esp - args_esp));
    }
    g_esp = saved;
    return g_eax;
}
#define RT_NARGS(...) (sizeof((uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t))
#define RT_CALL(fn, ...) rt_call(fn, (int)RT_NARGS(__VA_ARGS__), (const uint32_t[]){__VA_ARGS__})
#define RT_CALL0(fn) rt_call(fn, 0, NULL)

/* Guest functions (DPC routines, thread start routines): rt_stubs.c resolves
 * recomp_lookup(va) through this table. */
typedef void (*rt_guest_fn)(void);
void rt_register_guest_fn(uint32_t va, rt_guest_fn fn);

/* An LARGE_INTEGER timeout in guest memory, for the Ke/Nt wait bridges. */
static uint32_t rt_timeout(long long value_100ns)
{
    uint32_t va = rt_galloc(8);
    RT_MEM32(va) = (uint32_t)(uint64_t)value_100ns;
    RT_MEM32(va + 4) = (uint32_t)((uint64_t)value_100ns >> 32);
    return va;
}
#endif /* RT_GUEST_MEMORY */

#endif /* RT_TEST_H */
