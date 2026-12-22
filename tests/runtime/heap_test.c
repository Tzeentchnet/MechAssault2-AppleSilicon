/* Guest memory allocators at their limits: the general heap (both the default
 * mode and RECOMP_HEAP_RECLAIM -- run_tests.py runs this file once per mode),
 * the contiguous window, the thread-stack pool, and the extended-VMA page
 * tracker (guest_vmem.c). */
#define RT_GUEST_MEMORY
#include "kernel/xbox_memory_layout.c"
#include "rt_test.h"
#include "kernel/guest_vmem.h"

static int g_reclaim;

/* The heap proper, or (reclaim mode) the unused middle of the stack region
 * that heap_seed_stack_gap hands to it. */
static int in_heap(uint32_t va, uint32_t size)
{
    if (g_reclaim && va >= XBOX_WORKER_STACK_BASE + XBOX_WORKER_STACK_LIMIT * XBOX_WORKER_STACK_SIZE &&
        (uint64_t)va + size <= XBOX_STACK_BASE + XBOX_STACK_SIZE - XBOX_MAIN_STACK_RESERVE)
        return 1;
    return va >= XBOX_HEAP_BASE && (uint64_t)va + size <= XBOX_HEAP_TOP;
}

static int all_zero(uint32_t va, uint32_t size)
{
    const uint8_t *p = (const uint8_t *)RT_HOST(va);
    for (uint32_t i = 0; i < size; i++)
        if (p[i]) return 0;
    return 1;
}

/* ---- general heap ----------------------------------------------------------- */

static void test_heap_basic(void)
{
    uint32_t a = xbox_HeapAlloc(100, 16), b, c, d;
    CHECK(a && in_heap(a, 100) && (a & 15) == 0, "alloc 100/16 -> 0x%08X", a);
    CHECK(all_zero(a, 100), "fresh block not zeroed");
    CHECK(xbox_HeapBlockSize(a) >= 100, "block size %u", xbox_HeapBlockSize(a));
    CHECK(xbox_HeapBlockSize(a + 40) == xbox_HeapBlockSize(a) - 40, "interior block size");
    CHECK(xbox_HeapBlockSize(0x00001000) == 0, "size of an address the heap never gave out");
    memset(RT_HOST(a), 0xCC, 100);

    b = xbox_HeapAlloc(4096, 4096);
    CHECK(b && (b & 4095) == 0 && (b >= a + 100 || b + 4096 <= a), "alloc 4096/4096 -> 0x%08X", b);
    c = xbox_HeapAlloc(1, 65536);
    CHECK(c && (c & 0xFFFF) == 0, "alloc 1/64K -> 0x%08X", c);

    /* zero-size requests still get distinct, non-overlapping blocks */
    d = xbox_HeapAlloc(0, 4);
    {
        uint32_t e = xbox_HeapAlloc(0, 4);
        CHECK(d && e && d != e, "two zero-size allocations share 0x%08X", d);
        xbox_HeapFree(e);
    }

    /* freed memory comes back zeroed */
    xbox_HeapFree(a);
    {
        uint32_t a2 = xbox_HeapAlloc(100, 16);
        CHECK(a2 && all_zero(a2, 100), "reused block 0x%08X not zeroed", a2);
        if (g_reclaim)
            CHECK(a2 == a, "reclaim mode did not reuse the freed block (0x%08X, was 0x%08X)", a2, a);
        xbox_HeapFree(a2);
    }

    /* double free and stray frees are ignored */
    xbox_HeapFree(b);
    xbox_HeapFree(b);
    xbox_HeapFree(c + 16);       /* interior */
    xbox_HeapFree(0x00001234);   /* never allocated */
    {
        uint32_t x = xbox_HeapAlloc(4096, 4096), y = xbox_HeapAlloc(4096, 4096);
        CHECK(x && y && x != y, "after a double free two allocations got 0x%08X and 0x%08X", x, y);
        xbox_HeapFree(x);
        xbox_HeapFree(y);
    }
    xbox_HeapFree(c);
    xbox_HeapFree(d);
}

static void test_heap_limits(void)
{
    enum { MAXB = 256 };
    static uint32_t blk[MAXB];
    uint32_t heap = XBOX_HEAP_TOP - XBOX_HEAP_BASE, n = 0, big;

    /* requests the heap can never satisfy return 0 -- never a block that
     * wrapped around to a small size */
    CHECK(xbox_HeapAlloc(0xFFFFFFFFu, 16) == 0, "4 GB - 1 allocation succeeded");
    CHECK(xbox_HeapAlloc(0xFFFFFFF8u, 16) == 0, "4 GB - 8 allocation succeeded");
    CHECK(xbox_HeapAlloc(0xFFFFFFF1u, 4096) == 0, "4 GB - 15 allocation succeeded");
    CHECK(xbox_HeapAlloc(heap + 4096, 16) == 0, "an allocation larger than the heap succeeded");
    {
        uint32_t ok = xbox_HeapAlloc(64, 16);
        CHECK(ok != 0, "small allocation fails after refused big ones");
        xbox_HeapFree(ok);
    }

    /* exhaust it with 1 MB blocks, check none overlap, free everything */
    while (n < MAXB && (blk[n] = xbox_HeapAlloc(1024 * 1024, 4096)) != 0) {
        RT_MEM32(blk[n]) = blk[n];
        RT_MEM32(blk[n] + 1024 * 1024 - 4) = blk[n];
        n++;
    }
    CHECK(n > 20 && n < MAXB, "%u 1 MB blocks from a %u MB heap", n, heap >> 20);
    for (uint32_t i = 0; i < n; i++)
        CHECK(RT_MEM32(blk[i]) == blk[i] && RT_MEM32(blk[i] + 1024 * 1024 - 4) == blk[i],
              "1 MB block %u overlapped by another", i);
    CHECK(xbox_HeapAlloc(1024 * 1024, 4096) == 0, "allocation after exhaustion succeeded");
    for (uint32_t i = 0; i < n; i += 2)
        xbox_HeapFree(blk[i]);
    for (uint32_t i = 1; i < n; i += 2)
        xbox_HeapFree(blk[i]);
    /* Reclaim mode coalesces everything: the whole heap fits in one block
     * again. (The default mode hands a freed block whole to the next request
     * and merges only direct neighbours, by design; see
     * xbox_HeapReclaimEnabled. Only its correctness is checked.) */
    if (g_reclaim) {
        big = xbox_HeapAlloc(heap - 1024 * 1024, 4096);
        CHECK(big != 0, "a %u MB block does not fit after freeing everything (no coalescing)",
              (heap >> 20) - 1);
        xbox_HeapFree(big);
    }

    /* many small churned blocks: the table (65536 entries) handles it */
    if (g_reclaim) {
        static uint32_t small[20000];
        int got = 0;
        for (int i = 0; i < 20000; i++) {
            small[i] = xbox_HeapAlloc(32 + (i % 7) * 16, 16);
            got += small[i] != 0;
        }
        CHECK(got == 20000, "only %d of 20000 small blocks", got);
        for (int i = 0; i < 20000; i += 3) xbox_HeapFree(small[i]);
        for (int i = 1; i < 20000; i += 3) xbox_HeapFree(small[i]);
        for (int i = 2; i < 20000; i += 3) xbox_HeapFree(small[i]);
        big = xbox_HeapAlloc(heap - 1024 * 1024, 4096);
        CHECK(big != 0, "whole-heap block after small-block churn");
        xbox_HeapFree(big);
    }
}

/* ---- contiguous window ------------------------------------------------------ */

static void test_contiguous(void)
{
    uint32_t a = xbox_ContiguousAlloc(100, 0), b, c;
    CHECK(a >= XBOX_CONTIG_BASE + 0x1000 && (a & 4095) == 0, "contiguous alloc -> 0x%08X", a);
    CHECK(all_zero(a, 100), "contiguous block not zeroed");
    RT_MEM32(a) = 0x12345678u;
    b = xbox_ContiguousAlloc(8192, 65536);
    CHECK(b && (b & 0xFFFF) == 0, "64K-aligned contiguous -> 0x%08X", b);
    CHECK(RT_MEM32(a) == 0x12345678u, "second allocation overlapped the first");
    CHECK(xbox_ContiguousAlloc(0, 0) == 0, "zero-size contiguous allocation succeeded");
    CHECK(xbox_ContiguousAlloc(64, 3000) == 0, "non-power-of-two alignment accepted");
    CHECK(xbox_ContiguousAlloc(XBOX_CONTIG_SIZE + 1, 0) == 0, "larger-than-window allocation succeeded");
    CHECK(xbox_ContiguousAlloc(0xFFFFFFFFu, 0) == 0, "4 GB contiguous allocation succeeded");
    if (g_reclaim) {
        CHECK(xbox_ContiguousBlockSize(a) == 4096, "contiguous block size %u", xbox_ContiguousBlockSize(a));
        CHECK(xbox_ContiguousFree(a) == 1, "contiguous free");
        CHECK(xbox_ContiguousFree(a) == 0, "contiguous double free");
        c = xbox_ContiguousAlloc(100, 0);
        CHECK(c == a && all_zero(c, 4096), "freed contiguous block not reused/zeroed (0x%08X)", c);
        xbox_ContiguousFree(c);
        xbox_ContiguousFree(b);
    } else {
        CHECK(xbox_ContiguousFree(a) == 0, "default mode never frees contiguous memory");
    }
}

/* Contiguous allocations from several threads never share an address. */
#define CT_THREADS 8
#define CT_EACH 64
static uint32_t g_ct[CT_THREADS][CT_EACH];
static volatile LONG g_ct_go;

static DWORD WINAPI contig_thread(LPVOID p)
{
    int t = (int)(intptr_t)p;
    while (!g_ct_go) YieldProcessor();
    for (int i = 0; i < CT_EACH; i++)
        g_ct[t][i] = xbox_ContiguousAlloc(4096, 4096);
    return 0;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static void test_contiguous_threads(void)
{
    HANDLE th[CT_THREADS];
    uint32_t all[CT_THREADS * CT_EACH];
    int dup = 0, zero = 0;
    for (int round = 0; round < 4; round++) {
        g_ct_go = 0;
        for (int t = 0; t < CT_THREADS; t++)
            th[t] = CreateThread(NULL, 0, contig_thread, (LPVOID)(intptr_t)t, 0, NULL);
        Sleep(5);
        g_ct_go = 1;
        for (int t = 0; t < CT_THREADS; t++) {
            WaitForSingleObject(th[t], INFINITE);
            CloseHandle(th[t]);
        }
        memcpy(all, g_ct, sizeof all);
        qsort(all, CT_THREADS * CT_EACH, sizeof all[0], cmp_u32);
        for (int i = 0; i < CT_THREADS * CT_EACH; i++) {
            zero += all[i] == 0;
            if (i && all[i] && all[i] == all[i - 1]) dup++;
        }
        for (int i = 0; i < CT_THREADS * CT_EACH; i++)
            if (all[i]) xbox_ContiguousFree(all[i]);
    }
    CHECK(zero == 0, "%d concurrent contiguous allocations failed", zero);
    CHECK(dup == 0, "%d contiguous addresses handed to two threads at once", dup);
}

/* ---- thread-stack pool -------------------------------------------------------- */

static void test_thread_stacks(void)
{
    uint32_t s[XBOX_MAX_THREAD_STACKS + 1];
    int used0 = g_thread_stacks_used;
    for (int i = 0; i < XBOX_MAX_THREAD_STACKS; i++) {
        s[i] = xbox_AllocThreadStack();
        CHECK(s[i] && (s[i] & 15) == 0 && in_heap(s[i] + 16 - XBOX_THREAD_STACK_SIZE, XBOX_THREAD_STACK_SIZE),
              "thread stack %d -> 0x%08X", i, s[i]);
        for (int j = 0; j < i; j++)
            CHECK(s[i] > s[j] + 16 - 1 || s[i] + XBOX_THREAD_STACK_SIZE <= s[j],
                  "stacks %d and %d overlap", i, j);
    }
    s[XBOX_MAX_THREAD_STACKS] = xbox_AllocThreadStack();
    CHECK(s[XBOX_MAX_THREAD_STACKS] == 0, "a ninth thread stack was handed out");
    for (int i = 0; i < XBOX_MAX_THREAD_STACKS; i++)
        xbox_FreeThreadStack(s[i]);
    xbox_FreeThreadStack(0);
    CHECK(g_thread_stacks_used == used0, "stack pool count %d after freeing all (want %d)",
          g_thread_stacks_used, used0);
    s[0] = xbox_AllocThreadStack();
    CHECK(s[0] != 0, "no stack after freeing the pool");
    xbox_FreeThreadStack(s[0]);

    /* A TIB per thread: distinct, initialised from the template. */
    {
        uint32_t t1 = xbox_AllocThreadTib(), t2 = xbox_AllocThreadTib();
        CHECK(t1 && t2 && t1 != t2, "thread TIBs 0x%08X 0x%08X", t1, t2);
        CHECK(RT_MEM32(t1) == 0xFFFFFFFFu, "TIB SEH head 0x%08X", RT_MEM32(t1));
        CHECK(RT_MEM32(t1 + 4) == t1 + 0x40 + g_tls_total, "TIB fs:[4] 0x%08X", RT_MEM32(t1 + 4));
        CHECK(RT_MEM32(t1 + 0x40) == t1 + 0x40 + g_tls_total, "TLS slot 0 -> 0x%08X", RT_MEM32(t1 + 0x40));
    }
}

/* ---- extended VMA page tracker ------------------------------------------------- */

#define VM_COMMIT  0x1000u
#define VM_RESERVE 0x2000u
#define VM_DECOMMIT 0x4000u
#define VM_RELEASE 0x8000u

static void test_guest_vmem(void)
{
    const uint32_t lo = 0x7F000000u;          /* "top of the mirrors" for this test */
    uint8_t *host;
    ptrdiff_t offset;
    uint32_t base, size, st, info[7];

    /* A host range nobody uses, and the offset that puts guest `lo` on it. */
    host = (uint8_t *)VirtualAlloc(NULL, GUEST_VMEM_TOP - lo, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(host != NULL, "no host range for the VMA test");
    if (!host) return;
    VirtualFree(host, 0, MEM_RELEASE);
    offset = (ptrdiff_t)((uintptr_t)host - lo);
    _putenv("RECOMP_EXT_VMA=1");
    CHECK(guest_vmem_init(offset, 0x04000000u, lo) == 1, "guest_vmem_init");
    if (!guest_vmem_active()) return;
#define VHOST(va) ((uint8_t *)((uintptr_t)(va) + (uintptr_t)offset))

    base = 0x00100000u; size = 4096;
    CHECK(guest_vmem_allocate(&base, &size, VM_RESERVE, 4, &st) == 0, "below the mirrors is the heap's");
    base = 0x10000000u; size = 4096;
    CHECK(guest_vmem_allocate(&base, &size, VM_RESERVE, 4, &st) == 1 && st == 0xC0000018u,
          "inside the mirrors -> 0x%08X", st);

    base = lo + 0x12345u; size = 0x30000u;    /* reserve rounds down to 64 KB */
    CHECK(guest_vmem_allocate(&base, &size, VM_RESERVE, 4, &st) == 1 && st == 0, "reserve -> 0x%08X", st);
    CHECK(base == lo + 0x10000u && size == 0x33000u, "reserve base 0x%08X size 0x%X", base, size);
    {
        uint32_t rbase = base, rsize = size;
        uint32_t b2 = lo + 0x20000u, s2 = 0x1000u;
        CHECK(guest_vmem_allocate(&b2, &s2, VM_RESERVE, 4, &st) == 1 && st == 0xC0000018u,
              "overlapping reserve -> 0x%08X", st);
        b2 = rbase + 0x1000u; s2 = 0x2000u;
        CHECK(guest_vmem_allocate(&b2, &s2, VM_COMMIT, 4, &st) == 1 && st == 0, "commit -> 0x%08X", st);
        memset(VHOST(b2), 0xAB, 0x2000);
        CHECK(guest_vmem_query(b2, info) == 1 && info[0] == b2 && info[1] == rbase &&
              info[3] == 0x2000u && info[4] == VM_COMMIT && info[5] == 4, "query committed: %08X %08X %X %X %X",
              info[0], info[1], info[3], info[4], info[5]);
        CHECK(guest_vmem_query(rbase, info) == 1 && info[4] == VM_RESERVE && info[3] == 0x1000u,
              "query reserved head: state %X size %X", info[4], info[3]);
        b2 = lo + 0x00800000u; s2 = 0x1000u;
        CHECK(guest_vmem_allocate(&b2, &s2, VM_COMMIT, 4, &st) == 1 && st == 0xC0000018u,
              "commit outside any reservation -> 0x%08X", st);
        b2 = rbase + rsize - 0x1000u; s2 = 0x2000u;   /* runs past the reservation */
        CHECK(guest_vmem_allocate(&b2, &s2, VM_COMMIT, 4, &st) == 1 && st != 0,
              "commit across the reservation end succeeded");

        b2 = rbase + 0x1000u; s2 = 0x1000u;
        CHECK(guest_vmem_free(&b2, &s2, VM_DECOMMIT, &st) == 1 && st == 0, "decommit -> 0x%08X", st);
        CHECK(VHOST(rbase + 0x1000u)[0] == 0 && VHOST(rbase + 0x2000u)[0] == 0xAB, "decommit zeroed the wrong page");

        b2 = rbase; s2 = 0x1000u;
        CHECK(guest_vmem_free(&b2, &s2, VM_RELEASE, &st) == 1 && st != 0, "release with a size must fail");
        b2 = rbase + 0x1000u; s2 = 0;
        CHECK(guest_vmem_free(&b2, &s2, VM_RELEASE, &st) == 1 && st != 0, "release off the base must fail");
        b2 = rbase; s2 = 0;
        CHECK(guest_vmem_free(&b2, &s2, VM_RELEASE, &st) == 1 && st == 0 && s2 == rsize,
              "release -> 0x%08X size 0x%X", st, s2);
        CHECK(VHOST(rbase + 0x2000u)[0] == 0, "release left committed data behind");
        CHECK(guest_vmem_query(rbase, info) == 1 && info[4] == 0x10000u, "released range state %X", info[4]);
        b2 = rbase; s2 = 0;
        CHECK(guest_vmem_free(&b2, &s2, VM_RELEASE, &st) == 1 && st != 0, "double release must fail");
    }

    /* reserve + commit at once, at the very top; sizes that overflow */
    base = lo + 0x00100000u; size = 0x10000u;
    CHECK(guest_vmem_allocate(&base, &size, VM_RESERVE | VM_COMMIT, 4, &st) == 1 && st == 0, "reserve+commit");
    VHOST(base)[0x8000] = 1;
    base = lo + 0x00200000u; size = 0xFFFFFFFFu;
    CHECK(guest_vmem_allocate(&base, &size, VM_RESERVE, 4, &st) == 1 && st != 0, "4 GB reserve accepted");
    base = lo + 0x00200000u; size = 0;
    CHECK(guest_vmem_allocate(&base, &size, VM_RESERVE, 4, &st) == 1 && st != 0, "zero-size reserve accepted");
    base = lo + 0x00200000u; size = 0x1000u;
    CHECK(guest_vmem_allocate(&base, &size, 0, 4, &st) == 1 && st != 0, "neither reserve nor commit accepted");
    CHECK(guest_vmem_query(0x10000000u, info) == 1 && info[4] == VM_RESERVE, "the mirrors read as reserved");
    guest_vmem_shutdown();
#undef VHOST
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    rt_guest_init();
    g_reclaim = xbox_HeapReclaimEnabled();
    printf("heap_test: RECOMP_HEAP_RECLAIM %s\n", g_reclaim ? "on" : "off");
    test_heap_basic();
    test_heap_limits();
    test_contiguous();
    test_contiguous_threads();
    test_thread_stacks();
    test_guest_vmem();
    return rt_done(g_reclaim ? "heap_test (reclaim)" : "heap_test");
}
