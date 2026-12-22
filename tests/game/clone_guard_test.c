/* 1.2.4 unit test: CloneGuard (kit/source/game/src/ma2_clone_guard.h, soak 1.2.4 Finding 3).
 * A model of MoeEntitySet_CloneProps (sub_000B7000) on a fake guest memory: with flag 0 it copies the source set's member
 * list (begin +0x64, end +0x68) with PtrVec_AssignRange (sub_002B32C0), which asks the heap for end - begin bytes.
 * Shows:
 *   - before: the source seen on Rush Hour (end 5064384 bytes before begin) makes the copy ask for -5064384 bytes
 *     (HeapAlloc's Verify failure, the freeze);
 *   - after: that copy and every other impossible list is skipped and this set keeps its members;
 *   - good lists (empty, one member, many) are copied as before, and the guard only reads.
 * Build from the repo root: cl /nologo /W3 /WX tests\game\clone_guard_test.c /Fe:clone_guard_test.exe
 * (tests/installer/test_clone_guard.py builds and runs it when the MSVC tools are found). */
#include <stdio.h>
#include <string.h>
#include "../../kit/source/game/src/ma2_clone_guard.h"

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

/* fake guest memory: 0x100000..0x140000 */
#define MBASE 0x100000u
#define MSIZE 0x40000u
static unsigned char mem[MSIZE];
static long reads;
static int f_ok(void *c, uint32_t va, uint32_t len) { (void)c; return va >= MBASE && len <= MSIZE && va - MBASE <= MSIZE - len; }
static uint32_t f_rd(void *c, uint32_t va) { uint32_t v; (void)c; reads++; memcpy(&v, mem + (va - MBASE), 4); return v; }
static void wr(uint32_t va, uint32_t v) { memcpy(mem + (va - MBASE), &v, 4); }
static uint32_t rd(uint32_t va) { uint32_t v; memcpy(&v, mem + (va - MBASE), 4); return v; }
static const ma2_cg_mem M = { 0, f_ok, f_rd };

#define DST 0x101000u
#define SRC 0x102000u
#define DST_LIST 0x110000u
#define SRC_LIST 0x120000u

static int32_t requested;            /* what the copy asked the heap for (signed, as Memory.cpp prints it) */
static int asked;

/* the game's copy: dst list := src list (PtrVec_AssignRange, reduced to the request and the result) */
static void game_assign(uint32_t dst, uint32_t src)
{
    uint32_t b = rd(src + 0x64), e = rd(src + 0x68), i;
    requested = (int32_t)(e - b); asked = 1;
    if (requested < 0 || !f_ok(0, b, e - b)) return;          /* the real game: Verify failure, frozen */
    for (i = 0; i < (e - b) / 4; i++) wr(DST_LIST + 4 * i, rd(b + 4 * i));
    wr(dst + 0x64, DST_LIST); wr(dst + 0x68, DST_LIST + (e - b));
}

/* CloneProps(this, src, 0), before (guard 0) and after (guard 1); returns 1 when the copy ran */
static int clone_props(uint32_t self, uint32_t src, int guard)
{
    uint32_t b, e;
    asked = 0;
    if (guard && ma2_clone_guard_check(&M, self, src, &b, &e) != MA2_CG_COPY) return 0;
    game_assign(self, src);
    return 1;
}

static void set_src(uint32_t b, uint32_t e) { wr(SRC + 0x64, b); wr(SRC + 0x68, e); }
static void set_dst3(void)
{
    wr(DST_LIST, 0x111); wr(DST_LIST + 4, 0x222); wr(DST_LIST + 8, 0x333);
    wr(DST, MA2_CG_SET_VT); wr(DST + 0x64, DST_LIST); wr(DST + 0x68, DST_LIST + 12);
}

int main(void)
{
    uint32_t b, e, i;
    int why;

    /* the Rush Hour source: end 5064384 bytes before begin (the log's request, esi = FFB2B940) */
    set_dst3();
    set_src(SRC_LIST + 5064384u, SRC_LIST);
    clone_props(DST, SRC, 0);
    check(asked && requested == -5064384, "before: the bad list asks the heap for -5064384 bytes");
    printf("before: CloneProps asked HeapAlloc for %ld bytes\n", (long)requested);
    set_dst3();
    check(!clone_props(DST, SRC, 1) && !asked, "after: the bad copy is skipped");
    check(rd(DST + 0x64) == DST_LIST && rd(DST + 0x68) == DST_LIST + 12 && rd(DST_LIST + 8) == 0x333,
          "after: this set keeps its three members");
    why = ma2_clone_guard_check(&M, DST, SRC, &b, &e);
    check(why == MA2_CG_REVERSED && b == SRC_LIST + 5064384u && e == SRC_LIST, "reason: end before begin, range reported");
    printf("after: skipped (%s)\n", ma2_clone_guard_why(why));

    /* other impossible lists */
    set_src(SRC_LIST, SRC_LIST + 6);
    check(ma2_clone_guard_check(&M, DST, SRC, &b, &e) == MA2_CG_RAGGED, "a length that is not whole pointers");
    set_src(SRC_LIST, SRC_LIST + MA2_CG_MAX_BYTES + 4);
    check(ma2_clone_guard_check(&M, DST, SRC, &b, &e) == MA2_CG_HUGE, "more than the maximum");
    set_src(0x00400000u, 0x00400010u);
    check(ma2_clone_guard_check(&M, DST, SRC, &b, &e) == MA2_CG_OUTSIDE, "a list outside guest memory");
    check(ma2_clone_guard_check(&M, DST, 0x00500000u, &b, &e) == MA2_CG_NO_SOURCE, "a source outside guest memory");
    check(ma2_clone_guard_check(&M, DST, MBASE + MSIZE - 0x66u, &b, &e) == MA2_CG_NO_SOURCE, "a source whose list words run off the end");

    /* good lists are copied as before */
    set_src(0, 0);
    set_dst3();
    check(clone_props(DST, SRC, 1) && requested == 0, "an empty list (0, 0) is copied");
    set_src(SRC_LIST, SRC_LIST);
    check(clone_props(DST, SRC, 1) && requested == 0, "an empty list is copied");
    wr(SRC_LIST, 0xAAA);
    set_src(SRC_LIST, SRC_LIST + 4);
    check(clone_props(DST, SRC, 1) && requested == 4 && rd(DST_LIST) == 0xAAA, "one member is copied");
    for (i = 0; i < 1000; i++) wr(SRC_LIST + 4 * i, 0x5000 + i);
    set_src(SRC_LIST, SRC_LIST + 4000);
    check(clone_props(DST, SRC, 1) && requested == 4000 && rd(DST_LIST + 4 * 999) == 0x5000 + 999, "1000 members are copied");
    for (i = 0; i < 1000; i++) if (rd(SRC_LIST + 4 * i) != 0x5000 + i) break;
    check(i == 1000, "the guard leaves the source as it was");
    reads = 0;
    ma2_clone_guard_check(&M, DST, SRC, &b, &e);
    check(reads == 3, "the guard reads three words (vtable, begin, end) and writes nothing");

    /* the call that froze: a destroyed unit (MoeEntity_Dtor's vtable) reached CloneProps through its health read */
    wr(DST, MA2_CG_DEAD_VT);
    set_src(SRC_LIST, SRC_LIST + 4);
    why = ma2_clone_guard_check(&M, DST, SRC, &b, &e);
    check(why == MA2_CG_NOT_A_SET, "a destroyed MoeEntity is not an entity set: the whole call is skipped");
    check(ma2_dead_unit_check(&M, DST), "the dead-unit check sees MoeEntity_Dtor's vtable");
    wr(DST, MA2_CG_SET_VT);
    check(!ma2_dead_unit_check(&M, DST), "a live entity set is not a dead unit");
    check(!ma2_dead_unit_check(&M, 0x00500000u), "an unreadable entity is not reported dead (the game's own walk decides)");
    printf("destroyed unit: CloneProps skipped (%s)\n", ma2_clone_guard_why(why));

    printf("clone_guard_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
