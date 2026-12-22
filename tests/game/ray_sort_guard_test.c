/* 1.2.3 unit test: RaySortGuard (kit/source/game/src/ma2_ray_sort_guard.h, crash report EWLMNY).
 * A model of the game's std::sort of a collision ray's colliders (sub_0008E250: introsort sub_0008E2C0 with median of three
 * sub_0008E430 and unguarded partition sub_0008E5F0, heap fallback sub_0008E770, then sub_0008E3B0: guarded insertion
 * sort of the first 16 (sub_0008E730/sub_0008E8A0) and the UNGUARDED insertion pass over the rest (sub_0008E980 ->
 * sub_0008EA20)), on a fake guest memory, with every array access bounds-checked. Shows:
 *   - before: a NaN distance makes the unguarded pass run off the front of the array (the player's crash), including the
 *     33-collider order the game's test hook RECOMP_TEST_RAY_SORT_NAN uses;
 *   - after: never, the finite colliders come out nearest first and the NaN ones last in their order;
 *   - with no NaN the guard reads only and the sort's result is the same; bad arrays are left alone.
 * Build from the repo root: cl /nologo /W3 /WX tests\game\ray_sort_guard_test.c /Fe:ray_sort_guard_test.exe
 * (tests/installer/test_ray_sort_guard.py builds and runs it when the MSVC tools are found). */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "../../kit/source/game/src/ma2_ray_sort_guard.h"

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

/* fake guest memory: 0x100000..0x140000 */
#define MBASE 0x100000u
#define MSIZE 0x40000u
static uint8_t mem[MSIZE];
static long writes;
static int f_ok(void *c, uint32_t va, uint32_t len) { (void)c; return va >= MBASE && len <= MSIZE && va - MBASE <= MSIZE - len; }
static uint32_t f_rd(void *c, uint32_t va) { uint32_t v; (void)c; memcpy(&v, mem + (va - MBASE), 4); return v; }
static void f_wr(void *c, uint32_t va, uint32_t v) { (void)c; writes++; memcpy(mem + (va - MBASE), &v, 4); }
static const ma2_rsg_mem M = { 0, f_ok, f_rd, f_wr };
static uint32_t u(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

/* ---- the game's sort, modelled ---- */
static float OX, OY, OZ;
static uint32_t lo, hi;              /* the array the game was given: an access outside it is the crash */
static int overrun;
static uint32_t at(uint32_t p)
{
    if (p < lo || p >= hi) { overrun = 1; return 0; }
    return f_rd(0, p);
}
static void put(uint32_t p, uint32_t v) { if (p < lo || p >= hi) { overrun = 1; return; } f_wr(0, p, v); }
static float key(uint32_t e)
{
    if (!f_ok(0, e + 0xF0, 12)) return ma2_rsg_f(0x7FC00000u);           /* only after an overrun: the model stops there */
    float dx = OX - ma2_rsg_f(f_rd(0, e + 0xF0)), dy = OY - ma2_rsg_f(f_rd(0, e + 0xF4)), dz = OZ - ma2_rsg_f(f_rd(0, e + 0xF8));
    float k = dz * dz + dy * dy;
    return k + dx * dx;
}
static int lt(uint32_t a, uint32_t b) { return key(b) > key(a); }        /* comiss + ja: false when either is NaN */
static uint32_t median(uint32_t a, uint32_t b, uint32_t c)
{
    if (lt(a, b)) return lt(b, c) ? b : (lt(a, c) ? c : a);
    return lt(a, c) ? a : (lt(b, c) ? c : b);
}
static uint32_t upart(uint32_t first, uint32_t last, uint32_t pivot)
{
    for (;;) {
        while (!overrun && lt(at(first), pivot)) first += 4;
        last -= 4;
        while (!overrun && lt(pivot, at(last))) last -= 4;
        if (overrun || !(first < last)) return first;
        { uint32_t t = at(first); put(first, at(last)); put(last, t); }
        first += 4;
    }
}
static void sift(uint32_t base, int i, int n, uint32_t v)
{
    int top = i, c = 2 * i + 2;
    while (c < n) { if (lt(at(base + 4 * c), at(base + 4 * (c - 1)))) c--; put(base + 4 * i, at(base + 4 * c)); i = c; c = 2 * c + 2; }
    if (c == n) { put(base + 4 * i, at(base + 4 * (n - 1))); i = n - 1; }
    while (i > top) { int p = (i - 1) / 2; if (!lt(at(base + 4 * p), v)) break; put(base + 4 * i, at(base + 4 * p)); i = p; }
    put(base + 4 * i, v);
}
static void heapsort_(uint32_t first, uint32_t last)
{
    int n = (int)((last - first) / 4), i;
    for (i = n / 2 - 1; i >= 0; i--) sift(first, i, n, at(first + 4 * i));
    for (; n > 1; n--) { uint32_t v = at(first + 4 * (n - 1)); put(first + 4 * (n - 1), at(first)); sift(first, 0, n - 1, v); }
}
static void unguarded_insert(uint32_t p, uint32_t v)
{
    uint32_t q = p - 4;
    while (!overrun && lt(v, at(q))) { put(p, at(q)); p = q; q -= 4; }
    if (!overrun) put(p, v);
}
static void insertion(uint32_t first, uint32_t last)
{
    uint32_t i;
    if (first == last) return;
    for (i = first + 4; i != last && !overrun; i += 4) {
        uint32_t v = at(i);
        if (lt(v, at(first))) { memmove(mem + (first + 4 - MBASE), mem + (first - MBASE), i - first); put(first, v); }
        else unguarded_insert(i, v);
    }
}
static void introloop(uint32_t first, uint32_t last, int depth)
{
    while (!overrun && (int)((last - first) & ~3u) > 0x40) {
        uint32_t cut;
        if (depth == 0) { heapsort_(first, last); return; }
        depth--;
        cut = upart(first, last, median(at(first), at(first + ((last - first) / 4 / 2) * 4), at(last - 4)));
        introloop(cut, last, depth);
        last = cut;
    }
}
static void game_sort(uint32_t first, uint32_t last)
{
    uint32_t n = (last - first) / 4, d = 0;
    lo = first; hi = last; overrun = 0;
    if (first == last) return;
    while (n != 1) { n >>= 1; d++; }
    introloop(first, last, 2 * (int)d);
    if (overrun) return;
    if (last - first > 0x40) {
        uint32_t i;
        insertion(first, first + 0x40);
        for (i = first + 0x40; i != last && !overrun; i += 4) unguarded_insert(i, at(i));
    } else insertion(first, last);
}

/* ---- inputs ---- */
#define ARR (MBASE + 0x100u)
#define OBJ (MBASE + 0x10000u)        /* collider i: centre at OBJ + 16 i, pointer OBJ + 16 i - 0xF0 */
static unsigned rng = 2026u;
static unsigned rnd(void) { rng = rng * 1103515245u + 12345u; return (rng >> 8) & 0xFFFFFF; }
static void set_collider(int i, float x, float y, float z)
{
    f_wr(0, OBJ + 16 * i, u(x)); f_wr(0, OBJ + 16 * i + 4, u(y)); f_wr(0, OBJ + 16 * i + 8, u(z));
    f_wr(0, ARR + 4 * i, OBJ + 16 * i - 0xF0);
}
static void fill_random(int n, int nans)
{
    int i;
    for (i = 0; i < n; i++)
        set_collider(i, OX + (float)(rnd() % 4000) / 10.0f - 200.0f, OY + (float)(rnd() % 600) / 10.0f, OZ + (float)(rnd() % 4000) / 10.0f - 200.0f);
    for (i = 0; i < nans; i++) {
        int k = (int)(rnd() % (unsigned)n);
        f_wr(0, OBJ + 16 * k + 4 * (rnd() % 3), (rnd() & 1) ? 0x7FC00000u : 0xFFFFFFFFu);
    }
}
/* the guard's contract on the array that the game then sorts */
static int sorted_ok(uint32_t first, uint32_t end, uint32_t last)
{
    uint32_t p;
    for (p = first; p + 4 < end; p += 4) if (lt(f_rd(0, p + 4), f_rd(0, p))) return 0;
    for (p = first; p < end; p += 4) if (key(f_rd(0, p)) != key(f_rd(0, p))) return 0;
    for (p = end; p < last; p += 4) if (key(f_rd(0, p)) == key(f_rd(0, p))) return 0;
    return 1;
}

int main(void)
{
    int t, n, before = 0, after = 0, runs = 0;
    char what[160];
    OX = 1312.5f; OY = 41.25f; OZ = -877.75f;

    /* 1. random arrays with NaN centres, before and after */
    for (t = 0; t < 40000; t++) {
        uint32_t keep[128], moved, which, end, i, nn;
        int bad_order = 0;
        n = 17 + (int)(rnd() % 64);
        fill_random(n, 1 + (int)(rnd() % 2));
        for (i = 0; i < (uint32_t)n; i++) keep[i] = f_rd(0, ARR + 4 * i);
        game_sort(ARR, ARR + 4 * n);
        before += overrun;
        for (i = 0; i < (uint32_t)n; i++) f_wr(0, ARR + 4 * i, keep[i]);
        end = ma2_rsg_partition(&M, ARR, ARR + 4 * n, OX, OY, OZ, &moved, &which);
        nn = 0;
        for (i = 0; i < (uint32_t)n; i++) nn += key(keep[i]) != key(keep[i]);
        if (moved != nn || end != ARR + 4 * (n - nn)) bad_order = 1;
        for (i = 0, nn = 0; i < (uint32_t)n; i++)           /* the NaN ones, in their order, at the tail */
            if (key(keep[i]) != key(keep[i]) && f_rd(0, end + 4 * nn++) != keep[i]) bad_order = 1;
        game_sort(ARR, end);
        after += overrun;
        if (!sorted_ok(ARR, end, ARR + 4 * n)) bad_order = 1;
        runs++;
        if (bad_order) { snprintf(what, sizeof what, "guarded order, run %d (n=%d)", t, n); check(0, what); }
    }
    printf("random arrays of 17-80 colliders with 1-2 NaN centres: %d runs, off the front of the array %d before, %d after\n",
           runs, before, after);
    check(before > 0, "a NaN centre makes the game's sort run off the array (the report's crash)");
    check(after == 0, "with the guard the game's sort never leaves the array");

    /* 2. the test hook's order: 33 colliders, one NaN, distances along x */
    {
        static const int d[33] = { 31, 1, 11, 19, 2, 21, 24, 32, 14, 10, 13, 25, 16, 4, 17, 12, -1, 6, 29, 20, 15, 28, 27, 18,
                                   9, 7, 3, 30, 23, 8, 5, 26, 22 };
        uint32_t moved, which, end;
        int i;
        for (i = 0; i < 33; i++) set_collider(i, OX + (float)(d[i] < 0 ? 0 : d[i]), OY, d[i] < 0 ? ma2_rsg_f(0x7FC00000u) : OZ);
        game_sort(ARR, ARR + 4 * 33);
        check(overrun, "RECOMP_TEST_RAY_SORT_NAN's order runs off the front without the guard");
        for (i = 0; i < 33; i++) set_collider(i, OX + (float)(d[i] < 0 ? 0 : d[i]), OY, d[i] < 0 ? ma2_rsg_f(0x7FC00000u) : OZ);
        end = ma2_rsg_partition(&M, ARR, ARR + 4 * 33, OX, OY, OZ, &moved, &which);
        check(moved == 1 && which == OBJ + 16 * 16 - 0xF0 && end == ARR + 4 * 32, "the hook's NaN collider is the one moved");
        game_sort(ARR, end);
        check(!overrun && sorted_ok(ARR, end, ARR + 4 * 33), "the hook's order sorts with the guard");
        for (i = 0; i < 32; i++) check(ma2_rsg_f(f_rd(0, f_rd(0, ARR + 4 * i) + 0xF0)) == OX + (float)(i + 1), "nearest first");
    }

    /* 3. no NaN: the guard only reads, and the game's result is the same */
    for (t = 0; t < 2000; t++) {
        uint32_t keep[128], res[128], moved = 9, end, i;
        long w0;
        int same = 1;
        n = 1 + (int)(rnd() % 100);
        fill_random(n, 0);
        if (t % 7 == 0) f_wr(0, OBJ + 4, 0x7F800000u);                         /* +inf: not NaN, left alone */
        if (t % 11 == 0 && n > 3) set_collider(2, OX, OY, OZ);                   /* distance 0 */
        for (i = 0; i < (uint32_t)n; i++) keep[i] = f_rd(0, ARR + 4 * i);
        game_sort(ARR, ARR + 4 * n);
        for (i = 0; i < (uint32_t)n; i++) { res[i] = f_rd(0, ARR + 4 * i); f_wr(0, ARR + 4 * i, keep[i]); }
        w0 = writes;
        end = ma2_rsg_partition(&M, ARR, ARR + 4 * n, OX, OY, OZ, &moved, 0);
        if (writes != w0 || end != ARR + 4 * n || moved) same = 0;
        game_sort(ARR, end);
        for (i = 0; i < (uint32_t)n; i++) if (f_rd(0, ARR + 4 * i) != res[i]) same = 0;
        if (!same) { snprintf(what, sizeof what, "no NaN: no writes, same result (run %d, n=%d)", t, n); check(0, what); }
        else checks++;
    }

    /* 4. bad arrays and colliders: left alone, or the unreadable collider kept out of the sort */
    {
        uint32_t moved, which;
        long w0;
        fill_random(20, 1);
        w0 = writes;
        check(ma2_rsg_partition(&M, ARR + 8, ARR, OX, OY, OZ, &moved, &which) == ARR, "last < first: unchanged");
        check(ma2_rsg_partition(&M, ARR, ARR + 4 * 20 + 2, OX, OY, OZ, &moved, &which) == ARR + 4 * 20 + 2, "odd size: unchanged");
        check(ma2_rsg_partition(&M, ARR, ARR + 4, OX, OY, OZ, &moved, &which) == ARR + 4, "one collider: unchanged");
        check(ma2_rsg_partition(&M, 0x10u, 0x10u + 4 * 20, OX, OY, OZ, &moved, &which) == 0x10u + 4 * 20, "unreadable array: unchanged");
        check(ma2_rsg_partition(&M, ARR, ARR + 4 * (MA2_RSG_MAX + 1), OX, OY, OZ, &moved, &which) == ARR + 4 * (MA2_RSG_MAX + 1),
              "too many: unchanged");
        check(writes == w0, "bad arrays: no writes");
        fill_random(20, 0);
        f_wr(0, ARR + 4 * 5, 0x00000040u);                                    /* a collider pointer outside memory */
        check(ma2_rsg_partition(&M, ARR, ARR + 4 * 20, OX, OY, OZ, &moved, &which) == ARR + 4 * 19 && moved == 1 &&
              which == 0x40u && f_rd(0, ARR + 4 * 19) == 0x40u, "unreadable collider: kept, last, unsorted");
        fill_random(100, 0);
        { int i; for (i = 0; i < 100; i++) f_wr(0, OBJ + 16 * i + 8, 0xFFFFFFFFu); }    /* every key NaN */
        check(ma2_rsg_partition(&M, ARR, ARR + 400, OX, OY, OZ, &moved, &which) == ARR && moved == 100, "all NaN: nothing sorted");
        OX = ma2_rsg_f(0x7FC00000u);                                              /* a NaN ray origin */
        fill_random(30, 0);
        check(ma2_rsg_partition(&M, ARR, ARR + 120, OX, OY, OZ, &moved, &which) == ARR && moved == 30, "NaN origin: nothing sorted");
    }

    printf("ray_sort_guard_test: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
