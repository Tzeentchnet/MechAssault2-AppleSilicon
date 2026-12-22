/* 12-04 rt-tests-2: the Draw distance setting's camera math (kit/source/game/src/pc_draw_distance.c): far plane, fog,
 * LOD distance and the terrain lightmap's coverage, fed from the camera object in guest memory. A bad value here
 * gives a degenerate projection (far at or below near, inf, NaN) for every draw. Checks the 0-100 scale (50 = the
 * authored scene, 0 = half, 100 = double, out-of-range clamped), that far stays above near and finite, that NaN/inf/
 * reversed inputs pass through untouched, that orthographic cameras (shadow maps) keep their volume, that overflow
 * falls back to the authored value, and the seed-harvest LOD sweep. The guest memory is a local array; the setting
 * and the harvest switch are stubs. Build: py -3.13 tests/game/run_tests.py --only draw_distance_test */
#include <math.h>
#include <float.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "pc_draw_distance.h"
#include "platform/pc_frontend.h"

static unsigned char guest[0x4000];
ptrdiff_t g_xbox_mem_offset;
static int setting = 50, harvest;
int pc_setting_get(enum PcSetting s, int fallback) { return s == PC_DRAW_DISTANCE ? setting : fallback; }
int ma2_seed_drawall(void) { return harvest; }

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }
static int near_eq(double a, double b) { return fabs(a - b) <= 1e-5 * fmax(1.0, fabs(b)); }
#define CAM 0x1000u
static float *f32(uint32_t a) { return (float *)(guest + a); }
static void camera(float near_plane, float far_plane, float px, float py, int ortho)
{
    memset(guest + CAM, 0, 0x400);
    *f32(CAM + 0x7C) = near_plane; *f32(CAM + 0x80) = far_plane;
    *f32(CAM + 0x194) = px; *f32(CAM + 0x1A8) = py; *f32(CAM + 0x1C0) = 1.f;
    guest[CAM + 0x88] = (unsigned char)ortho;
}

int main(void)
{
    float s, e, r;
    volatile float vf, vh;
    g_xbox_mem_offset = (ptrdiff_t)guest;

    /* the scale */
    check(ma2_draw_distance_scale(50) == 1.f, "scale 50 = 1");
    check(ma2_draw_distance_scale(0) == .5f && ma2_draw_distance_scale(100) == 2.f, "scale 0 = 0.5, 100 = 2");
    check(ma2_draw_distance_scale(-40) == .5f && ma2_draw_distance_scale(1000) == 2.f, "scale clamped to 0-100");
    check(near_eq(ma2_draw_distance_scale(75), sqrt(2.0)), "scale 75 = sqrt 2");
    {
        int v, mono = 1;
        for (v = 1; v <= 100; v++) mono &= ma2_draw_distance_scale(v) > ma2_draw_distance_scale(v - 1);
        check(mono, "scale rises with the setting");
    }
    /* the far plane */
    check(ma2_draw_distance_far(.5f, 1000.f, 50) == 1000.f, "far: 50 unchanged");
    check(ma2_draw_distance_far(.5f, 1000.f, 100) == 2000.f && ma2_draw_distance_far(.5f, 1000.f, 0) == 500.f, "far: doubled / halved");
    r = ma2_draw_distance_far(1.f, 1.5f, 0);
    check(r > 1.f && r == nextafterf(1.f, FLT_MAX), "far: never at or below near");
    check(ma2_draw_distance_far(NAN, 1000.f, 100) == 1000.f, "far: NaN near passes through");
    check(isnan(ma2_draw_distance_far(.5f, NAN, 100)), "far: NaN far passes through");
    check(ma2_draw_distance_far(.5f, INFINITY, 100) == INFINITY, "far: inf far passes through");
    check(ma2_draw_distance_far(0.f, 1000.f, 100) == 1000.f && ma2_draw_distance_far(-1.f, 1000.f, 100) == 1000.f, "far: near <= 0 passes through");
    check(ma2_draw_distance_far(10.f, 5.f, 100) == 5.f && ma2_draw_distance_far(5.f, 5.f, 0) == 5.f, "far: far <= near passes through");
    check(ma2_draw_distance_far(1.f, 3e38f, 100) == 3e38f, "far: overflow keeps the authored far");
    check(isfinite(ma2_draw_distance_far(1.f, 1.6e38f, 100)), "far: just under the limit stays finite");
    /* fog */
    s = 10.f; e = 100.f; ma2_draw_distance_fog(&s, &e, 100);
    check(s == 20.f && e == 200.f, "fog: doubled");
    s = -10.f; e = 100.f; ma2_draw_distance_fog(&s, &e, 0);
    check(s == -5.f && e == 50.f, "fog: a start before the camera scales too");
    s = 10.f; e = 100.f; ma2_draw_distance_fog(&s, &e, 50);
    check(s == 10.f && e == 100.f, "fog: 50 unchanged");
    s = 100.f; e = 10.f; ma2_draw_distance_fog(&s, &e, 100);
    check(s == 100.f && e == 10.f, "fog: reversed range untouched");
    s = 0.f; e = -1.f; ma2_draw_distance_fog(&s, &e, 100);
    check(s == 0.f && e == -1.f, "fog: end <= 0 untouched");
    s = NAN; e = 100.f; ma2_draw_distance_fog(&s, &e, 100);
    check(isnan(s) && e == 100.f, "fog: NaN untouched");
    s = 1.f; e = 3e38f; ma2_draw_distance_fog(&s, &e, 100);
    check(s == 1.f && e == 3e38f, "fog: overflow untouched");
    /* LOD distance (squared): scaled by 1/scale^2, cached per setting */
    setting = 50; check(ma2_pc_lod_distance_squared(400.f) == 400.f, "lod: 50 unchanged");
    setting = 100; check(ma2_pc_lod_distance_squared(400.f) == 100.f, "lod: 100 = a quarter (twice the distance)");
    setting = 0; check(ma2_pc_lod_distance_squared(400.f) == 1600.f, "lod: 0 = four times (the cache follows the setting)");
    check(ma2_pc_lod_distance_squared(1e38f) == 1e38f, "lod: overflow keeps the input");
    check(isnan(ma2_pc_lod_distance_squared(NAN)) && ma2_pc_lod_distance_squared(-4.f) == -4.f, "lod: NaN / negative pass through");
    harvest = 1;
    r = ma2_pc_lod_distance_squared(400.f);
    check(r == 0.f || r == 25.f || r == 100.f || r == 400.f || r == 1600.f || r == 6400.f || r == 25600.f || r == 1e6f || r == 1e12f,
          "lod: seed harvest steps through the LOD distances");
    harvest = 0;
    /* the camera's far plane: scaled in place, authored value returned; orthographic untouched */
    setting = 100; camera(.5f, 800.f, 1.f, 1.f, 0);
    check(ma2_pc_camera_distance(CAM, 0x1234) == 800.f && *f32(CAM + 0x80) == 1600.f, "camera: far doubled, authored returned");
    camera(.5f, 800.f, 1.f, 1.f, 1);
    check(ma2_pc_camera_distance(CAM, 0) == 800.f && *f32(CAM + 0x80) == 800.f, "camera: orthographic (shadow map) untouched");
    setting = 0; camera(700.f, 800.f, 1.f, 1.f, 0);
    ma2_pc_camera_distance(CAM, 0);
    check(*f32(CAM + 0x80) > 700.f, "camera: halved far stays beyond near");
    /* fog through the environment call */
    setting = 0; vf = 40.f; vh = 400.f;
    ma2_pc_fog_distance(0x2000, &vf, &vh);
    check(vf == 20.f && vh == 200.f, "environment fog: halved");
    /* lightmap parameters: far follows the setting, FOV widened to the rendered one */
    setting = 100; camera(1.f, 500.f, 1.f, 1.f, 0);
    vf = 500.f; vh = 60.f;
    ma2_pc_lightmap_parameters(CAM, &vf, &vh);
    check(vf == 1000.f && near_eq(vh, 90.0), "lightmap: far doubled, FOV widened to 90");
    vf = 500.f; vh = 120.f;
    ma2_pc_lightmap_parameters(CAM, &vf, &vh);
    check(vh == 120.f, "lightmap: a wider authored FOV is kept");
    vf = 500.f; vh = NAN;
    ma2_pc_lightmap_parameters(CAM, &vf, &vh);
    check(isnan(vh), "lightmap: NaN FOV untouched");
    camera(1.f, 500.f, 1.f, 1.f, 1); vf = 500.f; vh = 60.f;
    ma2_pc_lightmap_parameters(CAM, &vf, &vh);
    check(vf == 500.f && vh == 60.f, "lightmap: orthographic untouched");
    /* lightmap extent: the frustum's diameter, never below the authored one; bad cameras keep the authored */
    camera(1.f, 1000.f, 1.f, 1.f, 0);
    r = ma2_pc_lightmap_extent(CAM, 1000.f, 50.f);
    {
        double slope2 = 2.0, depth = 999.0, sum = 1001.0;
        double want = fmax(2.0 * 1000.0 * sqrt(slope2), sqrt(depth * depth + sum * sum * slope2));
        check(near_eq(r, want), "lightmap extent: frustum diameter");
    }
    check(ma2_pc_lightmap_extent(CAM, 10.f, 5000.f) == 5000.f, "lightmap extent: never below the authored");
    camera(1.f, 1000.f, NAN, 1.f, 0);
    check(ma2_pc_lightmap_extent(CAM, 1000.f, 50.f) == 50.f, "lightmap extent: NaN projection keeps the authored");
    camera(1.f, 1000.f, 0.f, 1.f, 0);
    check(ma2_pc_lightmap_extent(CAM, 1000.f, 50.f) == 50.f, "lightmap extent: zero projection keeps the authored");
    camera(1.f, 1000.f, 1.f, 1.f, 0);
    check(ma2_pc_lightmap_extent(CAM, .5f, 50.f) == 50.f, "lightmap extent: far below near keeps the authored");
    check(ma2_pc_lightmap_extent(CAM, 3e38f, 50.f) == 50.f, "lightmap extent: overflow keeps the authored");
    camera(1.f, 1000.f, 1e-36f, 1e-36f, 0);
    check(ma2_pc_lightmap_extent(CAM, 1000.f, 50.f) == 50.f, "lightmap extent: a projection so wide it overflows keeps the authored");
    *f32(CAM + 0x1C0) = 0.f;
    check(ma2_pc_lightmap_extent(CAM, 1000.f, 50.f) == 50.f, "lightmap extent: not a perspective camera keeps the authored");
    printf("draw_distance_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
