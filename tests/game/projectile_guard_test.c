/* 1.2.6 unit test: ProjectileNanGuard (kit/source/game/src/ma2_projectile_guard.h, report 194407).
 * Shows:
 *   - before: the update's end-of-range test (range * 1.1 < distance flown) never retires a shot at a NaN position,
 *     so it lives on and casts rays every frame;
 *   - after: the guard finds the positions of the report (FFC00000 FFFF0000 FFC00000 and the others it logged), any
 *     NaN or infinity in one coordinate, and leaves every finite position alone (zero, negative zero, denormals, the
 *     largest float, ordinary map coordinates).
 * Build: py -3.13 tests/game/run_tests.py --only projectile_guard_test */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "../../kit/source/game/src/ma2_projectile_guard.h"

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

static uint32_t bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static float flt(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }

/* the game's end-of-range test for a kind-1 shot (MAProjectile_Update at 0x000EEA06..0x000EEA53) */
static int range_retires(float range, const uint32_t pos[3], const float start[3])
{
    float dx = flt(pos[0]) - start[0], dy = flt(pos[1]) - start[1], dz = flt(pos[2]) - start[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    return range * 1.1f < dist;
}

int main(void)
{
    static const uint32_t seen[][3] = {                       /* ray origins in the report's [RAY-SORT] lines */
        { 0xFFC00000u, 0xFFFF0000u, 0xFFC00000u },
        { 0xFFC00000u, 0xFFFF0100u, 0xFFC00000u },
        { 0xFFC00000u, 0xFFC00000u, 0xFFC00000u },
    };
    const float start[3] = { 1100.0f, -970.0f, 300.0f };
    unsigned i, k;

    for (i = 0; i < sizeof seen / sizeof seen[0]; i++) {
        check(!range_retires(150.0f, seen[i], start), "before: a NaN position is never past the end of the range");
        check(ma2_pg_bad_pos(seen[i]), "after: the report's NaN positions are caught");
    }
    {
        uint32_t far_pos[3] = { bits(1100.0f + 1000.0f), bits(-970.0f), bits(300.0f) };
        check(range_retires(150.0f, far_pos, start), "a finite shot past its range is retired by the game itself");
    }
    for (k = 0; k < 3; k++) {                                   /* one bad coordinate is enough */
        static const uint32_t bad[] = { 0x7FC00000u, 0xFFC00000u, 0x7F800001u, 0x7F800000u, 0xFF800000u, 0x7FFFFFFFu };
        unsigned j;
        for (j = 0; j < sizeof bad / sizeof bad[0]; j++) {
            uint32_t p[3] = { bits(10.0f), bits(-20.0f), bits(30.0f) };
            p[k] = bad[j];
            check(ma2_pg_bad_pos(p), "after: NaN or infinity in any one coordinate is caught");
        }
    }
    {
        static const uint32_t good[] = { 0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x7F7FFFFFu, 0xFF7FFFFFu,
                                         0x3F800000u, 0xC4713B01u, 0x4489DF5Bu, 0x43935B39u };
        for (i = 0; i < sizeof good / sizeof good[0]; i++)
            for (k = 0; k < sizeof good / sizeof good[0]; k++) {
                uint32_t p[3] = { good[i], good[k], good[(i + k) % (sizeof good / sizeof good[0])] };
                check(!ma2_pg_bad_pos(p), "after: finite positions are left alone");
            }
    }
    printf("projectile_guard_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
