/* 1.2.4 CloneGuard: Base War on Rush Hour froze on HeapAlloc of -5064384 bytes (soak 1.2.4, Finding 3).
 *
 * Root cause, caught in a game run with this guard (the [CLONE-GUARD] line names both objects and the caller):
 *  - The world tick reads player 0's health ratio every frame: MAPlayer_GetControlledUnitHealthRatio (sub_000C8BDC)
 *    takes the player's controlled unit from sub_000C8E6A, which walks the player's attached entities (player+0xC, next
 *    at +8) and returns the first one whose class passes the unit check (sub_000B3C50), then calls its vtable slots
 *    0x6C (max health), 0x80 and 0x74.
 *  - The player's list still held an entity that had been DESTROYED: MoeEntity_Dtor (sub_000B29C0) ends by setting the
 *    vtable to MoeEntity's own 0x004643A4 and clearing the links, but the player's link was not cleared. Its class field
 *    still says unit, so it passed the check.
 *  - MoeEntity's vtable is short: slot 0x6C of 0x004643A4 is 0x00464410, slot 0x40 of the next vtable (MoeEntitySet,
 *    0x004643D0), MoeEntitySet_CloneProps (sub_000B7000). So the health read ran CloneProps(this = the dead unit,
 *    src = whatever was on the stack: the world manager, flag = garbage). CloneProps copies src's member list
 *    (begin +0x64, end +0x68) with PtrVec_AssignRange and its tail sub_000B43B0 copies more, and src is not a set:
 *    end - begin = -5064384, Memory.cpp's Verify failed and the game froze for good.
 *
 * Two guards (each with its own off switch):
 *  - ma2_dead_unit_check: sub_000C8E6A stops at an attached entity whose vtable is 0x004643A4 (destroyed) and reports
 *    no unit, as it does when the player has none (the health read then gives 1.0). RECOMP_DEAD_UNIT_GUARD=0 = 1.2.3.
 *  - ma2_clone_guard_check: CloneProps does nothing (returns 0) when `this` is not a MoeEntitySet (its vtable is not
 *    0x004643D0, the only vtable that holds CloneProps) or when the source's member list cannot be a list of entity
 *    pointers. A real copy between sets runs the game's own code, unchanged. RECOMP_CLONE_GUARD=0 = 1.2.3.
 *
 * Pure logic over a small memory interface (recomp_manual.c gives it the guest memory; tests/game/clone_guard_test.c
 * gives it a fake one). */
#ifndef MA2_CLONE_GUARD_H
#define MA2_CLONE_GUARD_H
#include <stdint.h>

#define MA2_CG_SET_VT 0x004643D0u          /* MoeEntitySet: the one vtable with CloneProps (slot 0x40) */
#define MA2_CG_DEAD_VT 0x004643A4u         /* MoeEntity: what MoeEntity_Dtor leaves in a destroyed entity */
#define MA2_CG_BEGIN 0x64u                 /* the member list in a MoeEntitySet: begin, end (, capacity) */
#define MA2_CG_END 0x68u
#define MA2_CG_MAX_BYTES 0x400000u         /* 1 M members: far beyond any level (a whole map has a few thousand entities) */

typedef struct ma2_cg_mem {
    void *ctx;
    int (*ok)(void *ctx, uint32_t va, uint32_t len);       /* a readable guest range */
    uint32_t (*rd)(void *ctx, uint32_t va);
} ma2_cg_mem;

enum { MA2_CG_COPY = 0, MA2_CG_NOT_A_SET, MA2_CG_NO_SOURCE, MA2_CG_REVERSED, MA2_CG_RAGGED, MA2_CG_HUGE, MA2_CG_OUTSIDE };

/* CloneProps(self, src, flag): MA2_CG_COPY (a real set and a good list: let the game run it) or why it is skipped. */
static int ma2_clone_guard_check(const ma2_cg_mem *m, uint32_t self, uint32_t src, uint32_t *begin, uint32_t *end)
{
    uint32_t b, e;
    *begin = *end = 0;
    if (!m->ok(m->ctx, self, 4) || m->rd(m->ctx, self) != MA2_CG_SET_VT) return MA2_CG_NOT_A_SET;
    if (!m->ok(m->ctx, src + MA2_CG_BEGIN, 8)) return MA2_CG_NO_SOURCE;
    b = m->rd(m->ctx, src + MA2_CG_BEGIN);
    e = m->rd(m->ctx, src + MA2_CG_END);
    *begin = b; *end = e;
    if (e < b) return MA2_CG_REVERSED;
    if ((e - b) & 3u) return MA2_CG_RAGGED;
    if (e - b > MA2_CG_MAX_BYTES) return MA2_CG_HUGE;
    if (e != b && !m->ok(m->ctx, b, e - b)) return MA2_CG_OUTSIDE;
    return MA2_CG_COPY;
}

/* sub_000C8E6A's walk: 1 when this attached entity was destroyed (MoeEntity_Dtor's vtable), so it is not a unit. */
static int ma2_dead_unit_check(const ma2_cg_mem *m, uint32_t ent)
{
    return m->ok(m->ctx, ent, 4) && m->rd(m->ctx, ent) == MA2_CG_DEAD_VT;
}

static const char *ma2_clone_guard_why(int why)
{
    switch (why) {
    case MA2_CG_NOT_A_SET: return "not an entity set";
    case MA2_CG_NO_SOURCE: return "no source set";
    case MA2_CG_REVERSED: return "end before begin";
    case MA2_CG_RAGGED: return "not whole pointers";
    case MA2_CG_HUGE: return "too long";
    case MA2_CG_OUTSIDE: return "outside guest memory";
    default: return "ok";
    }
}
#endif
