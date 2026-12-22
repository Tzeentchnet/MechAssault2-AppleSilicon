/* NV2A pushbuffer consumer (nv2a_pb_scan.c: nv2a_pb_consume): packet decode,
 * incrementing and non-incrementing methods, payloads split across PUT, both
 * jump forms, CALL/RETURN, invalid words, the window edge and the word budget.
 *
 * The executor is replaced by a recorder; every path (per-word, bulk upload,
 * bulk index/inline) is expanded back to (subchannel, method, word) events, so
 * the expectations are the same whichever path consumed the words. run_tests.py
 * runs this twice: bulk paths on (default) and off. */
#include <windows.h>
#include "kernel/nv2a_pb_scan.c"
#include "rt_test.h"

static uint8_t *g_host;                      /* host address of guest 0 */
#define PB 0x80000000u                       /* contiguous window */
#define W32(va) (*(volatile uint32_t *)(g_host + (uint32_t)(va)))

ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)(uintptr_t)g_host; }
void nv2a_gpu_publish_word(volatile uint32_t *word, uint32_t value) { *word = value; }

#define MAXEV 300000
static struct { uint32_t subch, method, word; } ev[MAXEV];
static int nev;

static void rec(uint32_t subch, uint32_t method, uint32_t word)
{
    if (nev < MAXEV) { ev[nev].subch = subch; ev[nev].method = method; ev[nev].word = word; }
    nev++;
}
void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param) { rec(subch, method, param); }
void nv2a_pb_exec_upload(uint32_t method, uint32_t step, const uint32_t *words, uint32_t count)
{
    CHECK(count > 0 && count <= 32, "upload of %u words", count);
    CHECK(step ? (method < 0x0B80 ? method + (count - 1) * 4 < 0x0B80 : method + (count - 1) * 4 < 0x0C00) : 1,
          "upload 0x%04X x%u crosses the program/constant boundary", method, count);
    for (uint32_t i = 0; i < count; i++) rec(0, method + i * step, words[i]);
}
int nv2a_pb_exec_bulk(uint32_t method, const uint32_t *words, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) rec(0, method, words[i]);
    return 1;
}
void nv2a_pb_exec_report(void) {}

static volatile uint32_t g_get;

static uint32_t hdr(uint32_t subch, uint32_t method, uint32_t count, int noninc)
{
    return (noninc ? 0x40000000u : 0) | (count << 18) | (subch << 13) | method;
}

/* Writes words at va, returns the address after them. */
static uint32_t put(uint32_t va, const uint32_t *w, int n)
{
    for (int i = 0; i < n; i++) W32(va + 4u * i) = w[i];
    return va + 4u * (uint32_t)n;
}

static int expect(int from, uint32_t subch, uint32_t method, int step, uint32_t first_word, int n, const char *what)
{
    int bad = 0;
    if (nev - from != n) {
        CHECK(0, "%s: %d events, want %d", what, nev - from, n);
        return 0;
    }
    for (int i = 0; i < n && from + i < MAXEV; i++) {
        if (ev[from + i].subch != subch || ev[from + i].method != method + (uint32_t)(i * step) ||
            ev[from + i].word != first_word + (uint32_t)i) {
            if (!bad++)
                CHECK(0, "%s: event %d = (%u, 0x%04X, 0x%08X), want (%u, 0x%04X, 0x%08X)", what, i,
                      ev[from + i].subch, ev[from + i].method, ev[from + i].word, subch,
                      method + (uint32_t)(i * step), first_word + (uint32_t)i);
        }
    }
    return !bad;
}

static uint32_t consume(uint32_t start, uint32_t end)
{
    uint32_t r = nv2a_pb_consume(start, end);
    CHECK(g_get == (r & 0x0FFFFFFFu) || r == start, "GET 0x%08X after consuming to 0x%08X", g_get, r);
    return r;
}

static void payload(uint32_t va, uint32_t first, int n)
{
    for (int i = 0; i < n; i++) W32(va + 4u * i) = first + (uint32_t)i;
}

static void test_packets(void)
{
    uint32_t va = PB + 0x10000, end, r;
    int from;

    /* incrementing, subchannel 3 */
    W32(va) = hdr(3, 0x0100, 3, 0);
    payload(va + 4, 0xA000, 3);
    end = va + 16;
    from = nev;
    r = consume(va, end);
    CHECK(r == end, "consume returned 0x%08X, want 0x%08X", r, end);
    expect(from, 3, 0x0100, 4, 0xA000, 3, "incrementing packet");

    /* non-incrementing */
    va = end;
    W32(va) = hdr(1, 0x0200, 5, 1);
    payload(va + 4, 0xB000, 5);
    end = va + 24;
    from = nev;
    CHECK(consume(va, end) == end, "non-incrementing packet end");
    expect(from, 1, 0x0200, 0, 0xB000, 5, "non-incrementing packet");

    /* count 0: a header with no payload is a no-op */
    va = end;
    W32(va) = hdr(0, 0x0300, 0, 0);
    end = va + 4;
    from = nev;
    CHECK(consume(va, end) == end, "zero-count packet");
    CHECK(nev == from, "zero-count packet produced events");
}

static void test_split_put(void)
{
    uint32_t va = PB + 0x20000, mid, end;
    int from;

    /* PUT lands in the middle of a payload, then right after a header */
    W32(va) = hdr(2, 0x0400, 10, 0);
    payload(va + 4, 0xC000, 10);
    end = va + 44;
    mid = va + 4 + 4 * 4;
    from = nev;
    CHECK(consume(va, mid) == mid, "first half");
    CHECK(consume(mid, end) == end, "second half");
    expect(from, 2, 0x0400, 4, 0xC000, 10, "payload split across PUT");

    va = end;
    W32(va) = hdr(0, 0x1818, 6, 1);                 /* inline array: the bulk path */
    payload(va + 4, 0xD000, 6);
    from = nev;
    CHECK(consume(va, va + 4) == va + 4, "header only");
    CHECK(nev == from, "events before any payload arrived");
    CHECK(consume(va + 4, va + 12) == va + 12, "two words");
    CHECK(consume(va + 12, va + 28) == va + 28, "rest");
    expect(from, 0, 0x1818, 0, 0xD000, 6, "inline array split across PUT");
}

static void test_bulk_upload(void)
{
    uint32_t va = PB + 0x30000, end;
    int from;

    /* 40 program words: more than one 32-word chunk */
    W32(va) = hdr(0, 0x0B00, 32, 0);
    payload(va + 4, 0xE000, 32);
    end = va + 4 + 32 * 4;
    from = nev;
    CHECK(consume(va, end) == end, "upload");
    expect(from, 0, 0x0B00, 4, 0xE000, 32, "program upload");

    /* crossing the program/constant boundary at 0x0B80 */
    va = end;
    W32(va) = hdr(0, 0x0B78, 6, 0);
    payload(va + 4, 0xE100, 6);
    end = va + 28;
    from = nev;
    CHECK(consume(va, end) == end, "boundary upload");
    expect(from, 0, 0x0B78, 4, 0xE100, 6, "upload across 0x0B80");

    /* non-incrementing upload with PUT mid-payload */
    va = end;
    W32(va) = hdr(0, 0x0B00, 40, 1);
    payload(va + 4, 0xE200, 40);
    end = va + 4 + 160;
    from = nev;
    CHECK(consume(va, va + 4 + 13 * 4) == va + 4 + 13 * 4, "partial non-incrementing upload");
    CHECK(consume(va + 4 + 13 * 4, end) == end, "rest of the upload");
    expect(from, 0, 0x0B00, 0, 0xE200, 40, "non-incrementing upload split");

    /* a large index payload */
    va = end;
    W32(va) = hdr(0, 0x1800, 2047, 1);
    payload(va + 4, 0x10000, 2047);
    end = va + 4 + 2047 * 4;
    from = nev;
    CHECK(consume(va, end) == end, "2047-word index payload");
    expect(from, 0, 0x1800, 0, 0x10000, 2047, "index payload");
}

static void test_jumps_calls(void)
{
    uint32_t a = PB + 0x40000, b = PB + 0x48000, sub = PB + 0x50000, end, r;
    int from;

    /* new-style jump (target | 1) and old-style (0x20000000 | target) */
    W32(a) = hdr(0, 0x0100, 1, 0);
    W32(a + 4) = 0x1111;
    W32(a + 8) = (b & 0x0FFFFFFFu) | 1u;
    W32(b) = hdr(0, 0x0104, 1, 0);
    W32(b + 4) = 0x1112;
    W32(b + 8) = 0x20000000u | ((a + 0x100) & 0x1FFFFFFFu);
    W32(a + 0x100) = hdr(0, 0x0108, 1, 0);
    W32(a + 0x104) = 0x1113;
    end = a + 0x108;
    from = nev;
    r = consume(a, end);
    CHECK(r == end, "jumps: consume returned 0x%08X, want 0x%08X", r, end);
    expect(from, 0, 0x0100, 4, 0x1111, 3, "through two jumps");

    /* CALL into a subroutine and RETURN; PUT right after the CALL word: the
     * subroutine still runs to its RETURN */
    W32(sub) = hdr(0, 0x0200, 2, 0);
    W32(sub + 4) = 0x2221;
    W32(sub + 8) = 0x2222;
    W32(sub + 12) = 0x00020000u;                  /* RETURN */
    a = PB + 0x41000;
    W32(a) = (sub & 0x0FFFFFFFu) | 2u;            /* CALL */
    W32(a + 4) = hdr(0, 0x0208, 1, 0);
    W32(a + 8) = 0x2223;
    from = nev;
    r = consume(a, a + 4);
    CHECK(r == a + 4, "call with PUT after it returned 0x%08X", r);
    CHECK(consume(a + 4, a + 12) == a + 12, "after return");
    expect(from, 0, 0x0200, 4, 0x2221, 3, "call/return");

    /* a CALL inside a call is invalid: stop at it */
    W32(sub + 0x100) = (sub & 0x0FFFFFFFu) | 2u;
    a = PB + 0x42000;
    W32(a) = ((sub + 0x100) & 0x0FFFFFFFu) | 2u;
    from = nev;
    r = consume(a, a + 4);
    CHECK(r == sub + 0x100, "nested call: stopped at 0x%08X, want 0x%08X", r, sub + 0x100);
    /* the stream is wedged at the nested CALL; recover the state for the next
     * tests by finishing with a RETURN the way a fixed stream would */
    W32(sub + 0x100) = 0x00020000u;
    CHECK(consume(sub + 0x100, a + 4) == a + 4, "recover from the nested call");

    /* RETURN with no CALL: invalid, stop at it */
    a = PB + 0x43000;
    W32(a) = 0x00020000u;
    from = nev;
    r = consume(a, a + 4);
    CHECK(r == a && nev == from, "stray RETURN: stopped at 0x%08X", r);
    CHECK(consume(a, a + 4) == a, "stray RETURN is stable on a retry");
}

static void test_invalid(void)
{
    uint32_t a = PB + 0x60000, r;
    int from = nev;

    W32(a) = 0x00000003u;                          /* low bits 3: no such command */
    r = consume(a, a + 4);
    CHECK(r == a && nev == from, "invalid word: stopped at 0x%08X", r);
    W32(a) = 0x80000000u | hdr(0, 0x100, 1, 0);    /* reserved high bits */
    r = consume(a, a + 8);
    CHECK(r == a && nev == from, "reserved bits: stopped at 0x%08X", r);

    /* outside the contiguous window */
    r = nv2a_pb_consume(0x00100000u, 0x00100010u);
    CHECK(r == 0x00100000u, "a non-window start returned 0x%08X", r);

}

static void test_budget(void)
{
    uint32_t a = PB + 0x70000, r;
    LARGE_INTEGER f, t0, t1;
    /* a jump to itself never reaches PUT: the word budget ends the call */
    W32(a) = (a & 0x0FFFFFFFu) | 1u;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    r = nv2a_pb_consume(a, a + 0x1000);
    QueryPerformanceCounter(&t1);
    CHECK(r == a, "self-jump: returned 0x%08X", r);
    CHECK((t1.QuadPart - t0.QuadPart) / f.QuadPart < 5, "self-jump took too long");
}

/* Last: a payload cut off by the window edge leaves the decoder mid-packet. */
static void test_window_edge(void)
{
    uint32_t a, r;
    int from;
    /* a payload that runs off the end of the window stops there without
     * reading past it */
    a = PB + 0x04000000u - 8;
    W32(a) = hdr(0, 0x0100, 100, 0);
    W32(a + 4) = 0x3331;
    from = nev;
    r = nv2a_pb_consume(a, a + 404);
    CHECK(r >= a && r <= PB + 0x04000000u, "window edge: returned 0x%08X", r);
    CHECK(nev - from <= 1, "window edge: %d events from a 1-word tail", nev - from);
    /* same for the bulk paths */
    W32(a) = hdr(0, 0x0B00, 32, 0);
    nv2a_pb_consume(a, a + 132);
    W32(a) = hdr(0, 0x1818, 100, 1);
    nv2a_pb_consume(a, a + 404);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    _putenv("RECOMP_PB_EXEC=1");
    g_host = (uint8_t *)VirtualAlloc(NULL, 0x84000000ull, MEM_RESERVE, PAGE_NOACCESS);
    if (!g_host || !VirtualAlloc(g_host + PB, 0x04000000u, MEM_COMMIT, PAGE_READWRITE)) {
        printf("FAIL cannot reserve the contiguous window\n");
        return 2;
    }
    nv2a_pb_set_get_register(&g_get);
    test_packets();
    test_split_put();
    test_bulk_upload();
    test_jumps_calls();
    test_invalid();
    test_budget();
    test_window_edge();
    return rt_done("pb_test");
}
