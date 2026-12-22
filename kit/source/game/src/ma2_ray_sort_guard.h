/* 1.2.3 RaySortGuard: a collision ray never sorts a collider whose distance is NaN (crash report EWLMNY).
 *
 * CollisionSpace_RaycastClosest (sub_0008DF50) collects the colliders near a ray and, for a sorted query, orders them
 * nearest first with std::sort (sub_0008E250: introsort sub_0008E2C0, then insertion sort sub_0008E3B0). The key is the
 * squared distance from the ray origin to the collider's centre at +0xF0/+0xF4/+0xF8. The final insertion pass is the
 * UNGUARDED one (sub_0008E980 -> sub_0008EA20): it walks back while the element before is farther, trusting that the
 * nearest collider is already in the first 16. A NaN key breaks that (NaN compares false both ways, so the introsort's
 * partitions no longer bound anything) and the walk runs off the front of the array, reads the word before it as a
 * collider pointer and faults at +0xF4. The player's dump: sub_0008EA20 read 0xED5BE8A0 + 0xF4 from the HUD target
 * scan (sub_0016F5D0 -> 0x1AF3CC -> sub_0008DF50), at an Atlas's death in a CTF bot match.
 *
 * The guard runs at the entry of sub_0008E250 (its only caller is sub_0008DF50): when some collider's key is NaN, those
 * colliders move, in their order, behind the others and the game sorts only the rest. The query still tests every
 * collider (sorted queries test all of them and keep the nearest hit), so the result is the game's own. With no NaN key
 * nothing is read twice or moved: the game's sort runs as before. RECOMP_RAY_SORT_GUARD=0 = up to 1.2.2.
 *
 * Pure logic over a small memory interface (recomp_manual.c gives it the guest memory; tests/game/ray_sort_guard_test.c
 * gives it a fake one). */
#ifndef MA2_RAY_SORT_GUARD_H
#define MA2_RAY_SORT_GUARD_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MA2_RSG_MAX 0x4000u          /* more colliders than this: leave the array alone */

typedef struct ma2_rsg_mem {
    void *ctx;
    int (*ok)(void *ctx, uint32_t va, uint32_t len);       /* readable and writable guest range */
    uint32_t (*rd)(void *ctx, uint32_t va);
    void (*wr)(void *ctx, uint32_t va, uint32_t v);
} ma2_rsg_mem;

static float ma2_rsg_f(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }

/* The game's key for collider e (sub_0008EA20: dz*dz + dy*dy, then + dx*dx, in float). An unreadable collider counts
 * as NaN, so the sort never touches it either. */
static int ma2_rsg_nan_key(const ma2_rsg_mem *m, uint32_t e, float ox, float oy, float oz)
{
    if (!m->ok(m->ctx, e + 0xF0u, 12)) return 1;
    float dx = ox - ma2_rsg_f(m->rd(m->ctx, e + 0xF0u));
    float dy = oy - ma2_rsg_f(m->rd(m->ctx, e + 0xF4u));
    float dz = oz - ma2_rsg_f(m->rd(m->ctx, e + 0xF8u));
    float k = dz * dz + dy * dy;
    k = k + dx * dx;
    return k != k;
}

/* [first, last) = the guest array of collider pointers, origin = the sort's functor. Returns the end the game should
 * sort to (last when nothing is NaN or the array looks wrong). *moved = how many went to the tail, *which = the first. */
static uint32_t ma2_rsg_partition(const ma2_rsg_mem *m, uint32_t first, uint32_t last, float ox, float oy, float oz,
                                  uint32_t *moved, uint32_t *which)
{
    uint32_t n, i, bad = 0, w, stackbuf[64], *tail;
    if (moved) *moved = 0;
    if (which) *which = 0;
    if (last <= first || ((last - first) & 3u)) return last;
    n = (last - first) / 4u;
    if (n < 2 || n > MA2_RSG_MAX || !m->ok(m->ctx, first, n * 4u)) return last;
    for (i = 0; i < n; i++)
        if (ma2_rsg_nan_key(m, m->rd(m->ctx, first + i * 4u), ox, oy, oz)) {
            if (!bad && which) *which = m->rd(m->ctx, first + i * 4u);
            bad++;
        }
    if (!bad) return last;
    tail = bad <= 64 ? stackbuf : (uint32_t *)malloc(bad * sizeof(uint32_t));
    if (!tail) return last;
    for (i = 0, w = 0, bad = 0; i < n; i++) {
        uint32_t e = m->rd(m->ctx, first + i * 4u);
        if (ma2_rsg_nan_key(m, e, ox, oy, oz)) tail[bad++] = e;
        else m->wr(m->ctx, first + (w++) * 4u, e);
    }
    for (i = 0; i < bad; i++) m->wr(m->ctx, first + (w + i) * 4u, tail[i]);
    if (tail != stackbuf) free(tail);
    if (moved) *moved = bad;
    return first + w * 4u;
}

#endif
