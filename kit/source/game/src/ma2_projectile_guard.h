/* 1.2.6 ProjectileNanGuard: a bot match on Over Falls slowed to about 5 fps (report 194407, 2026-12-09).
 *
 * Root cause, from the report's [RAY-SORT] lines: one projectile's position became NaN (all three coordinates). Its
 * update (MAProjectile_Update, sub_000EE7FD) never retires it: the end-of-range test compares the distance flown with
 * the barrel's range, and a NaN distance is never greater, so the shot lives on. Each frame its sweep test
 * (maprojectile_sweep_hit_test, sub_000EEB49) casts rays from that NaN position; no broad-phase bound rejects a NaN,
 * so every ray was tested against every collider in the level (about 360) and sorted, more than 80,000 times. Frame
 * work went from about 10 ms to 20 ms and then to about 500 ms, until the match ended. Up to 1.2.2 the sort itself
 * could crash on the NaN (report EWLMNY; RaySortGuard, ma2_ray_sort_guard.h, has kept it from crashing since 1.2.3).
 *
 * The guard: right after the update reads the projectile's world position (macorporeal_get_world_pos), a position
 * with a coordinate that is not a finite number sends the update down the game's own end-of-range path without its
 * impact effect: MoeEntity_SetDeferredDeleteFlag(this, 1), then the rest of the update as usual. RECOMP_PROJECTILE_
 * NAN_GUARD=0 = 1.2.5. What made the position NaN is not known yet; the [PROJ-NAN] line names the projectile, its
 * class, kind, flags, barrel and start point so a later report can point at it.
 *
 * Pure logic (tests/game/projectile_guard_test.c). */
#ifndef MA2_PROJECTILE_GUARD_H
#define MA2_PROJECTILE_GUARD_H
#include <stdint.h>

/* 1 when a float's bits are NaN or an infinity (all exponent bits set) */
static int ma2_pg_not_finite(uint32_t bits) { return (bits & 0x7F800000u) == 0x7F800000u; }

/* 1 when any of the three coordinates is not a finite number */
static int ma2_pg_bad_pos(const uint32_t xyz[3])
{
    return ma2_pg_not_finite(xyz[0]) || ma2_pg_not_finite(xyz[1]) || ma2_pg_not_finite(xyz[2]);
}
#endif
