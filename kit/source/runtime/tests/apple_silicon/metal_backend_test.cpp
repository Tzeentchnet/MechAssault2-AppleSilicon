extern "C" {
#include "kernel/nv2a_combiner.h"
#include "kernel/nv2a_pb_objects.h"
#include "kernel/nv2a_texture.h"
#include "kernel/nv2a_vsh_interp.h"
}
#include "nv2a_metal.h"
#include "kernel/nv2a_backend_dispatch.h"
#include "kernel/xbox_memory_layout.h"
#include "video/framebuffer_host.h"
#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <limits>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" void nv2a_pb_exec_method(uint32_t, uint32_t, uint32_t);
extern "C" void *xbox_FramebufferWindowHandle(void);
extern "C" uint32_t xbox_ContiguousAllocatedBytes(void);

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #expr); \
        return false; \
    } \
} while (0)

enum : uint32_t {
    COLOR = 0x80020000u, DEPTH = 0x80040000u, DEPTH2 = 0x80060000u,
    OTHER = 0x80080000u, VERTICES = 0x800a0000u,
    FRAME_RENDER = 0x80100000u, FRAME_SCANOUT = 0x80300000u
};

/* The renderer keeps surfaces on the GPU. Like the executor around CPU
 * access, publish them before touching guest RAM and have the renderer
 * reload anything the test then writes. */
static uint8_t *memory(uint32_t va, size_t size)
{
    nv2a_dispatch_sync_all();
    for (uint32_t surface : {COLOR, DEPTH, DEPTH2, OTHER, FRAME_RENDER, FRAME_SCANOUT})
        nv2a_dispatch_invalidate(surface);
    return static_cast<uint8_t *>(xbox_TranslateMappedRam(va, size));
}

/* Submissions after completing everything encoded so far. */
static uint64_t submitted(Ma2MetalRenderer *renderer)
{
    nv2a_dispatch_sync_all();
    return ma2_metal_test_submission_count(renderer);
}

static uint32_t read32(uint32_t va, uint32_t pitch, unsigned x, unsigned y)
{
    uint32_t value = 0;
    std::memcpy(&value, memory(va, (size_t)(y + 1) * pitch) + (size_t)y * pitch + x * 4, 4);
    return value;
}

static uint16_t read16(uint32_t va, uint32_t pitch, unsigned x, unsigned y)
{
    uint16_t value = 0;
    std::memcpy(&value, memory(va, (size_t)(y + 1) * pitch) + (size_t)y * pitch + x * 2, 2);
    return value;
}

static Nv2aGpuState state()
{
    Nv2aGpuState s{};
    s.color_va = COLOR; s.pitch = 40; s.bpp = 4;
    s.depth_va = DEPTH; s.depth_pitch = 48;
    s.format = 0x128; s.clip_x = 2; s.clip_y = 1; s.clip_w = 5; s.clip_h = 4;
    s.color_mask = 0x01010101; s.depth_func = 0x201; s.depth_mask = 1;
    s.front_face = 0x900; s.cull_face = 0x405;
    return s;
}

static void make_triangle(Nv2aVshOutput (&v)[3], float z, float r, float g, float b, float a)
{
    std::memset(v, 0, sizeof(v));
    const float xy[3][2] = {{3, 2}, {13, 2}, {3, 10}};
    for (unsigned i = 0; i < 3; ++i) {
        v[i].pos[0] = xy[i][0]; v[i].pos[1] = xy[i][1];
        v[i].pos[2] = z; v[i].pos[3] = 1;
        v[i].d0[0] = r; v[i].d0[1] = g; v[i].d0[2] = b; v[i].d0[3] = a;
    }
}

static bool clear_tests()
{
    Nv2aGpuState s = state();
    std::memset(memory(COLOR, 40 * 8), 0x11, 40 * 8);
    std::memset(memory(DEPTH, 48 * 8), 0x77, 48 * 8);
    std::memset(memory(DEPTH2, 48 * 8), 0x44, 48 * 8);
    s.stencil_clear = 0x5a;
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xff123456, 12345));
    for (unsigned y = 0; y < 8; ++y) {
        for (unsigned x = 0; x < 10; ++x) {
            bool inside = x >= 2 && x < 7 && y >= 1 && y < 5;
            CHECK(read32(COLOR, 40, x, y) == (inside ? 0xff123456u : 0x11111111u));
            CHECK(read32(DEPTH, 48, x, y) == (inside ? (12345u << 8) | 0x5au : 0x77777777u));
        }
        CHECK(read32(DEPTH, 48, 10, y) == 0x77777777u);
        CHECK(read32(DEPTH, 48, 11, y) == 0x77777777u);
    }
    uint32_t w, h, pitch, bpp;
    CHECK(!nv2a_dispatch_surface_info(COLOR, &w, &h, &pitch, &bpp));

    s.clip_x = 3; s.clip_y = 2; s.clip_w = 2; s.clip_h = 2;
    CHECK(nv2a_dispatch_clear(&s, 0x50, 0xaabbccdd, 0));
    CHECK(read32(COLOR, 40, 3, 2) == 0xffbb34ddu);
    CHECK(read32(COLOR, 40, 2, 2) == 0xff123456u);
    CHECK(read32(DEPTH, 48, 3, 2) == ((12345u << 8) | 0x5au));
    CHECK(!nv2a_dispatch_surface_info(COLOR, &w, &h, &pitch, &bpp));

    s.depth_va = DEPTH2; s.stencil_clear = 0x39;
    CHECK(nv2a_dispatch_clear(&s, 3, 0, 900));
    CHECK(read32(DEPTH2, 48, 3, 2) == ((900u << 8) | 0x39u));
    CHECK(read32(DEPTH, 48, 3, 2) == ((12345u << 8) | 0x5au));
    CHECK(read32(COLOR, 40, 3, 2) == 0xffbb34ddu);

    s = state();
    s.color_va = OTHER; s.pitch = 24; s.bpp = 2; s.format = 0x113;
    s.clip_x = 1; s.clip_y = 1; s.clip_w = 3; s.clip_h = 2;
    std::memset(memory(OTHER, 24 * 5), 0x33, 24 * 5);
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xffff8000, 0));
    CHECK(read16(OTHER, 24, 1, 1) == 0xfc00u);
    CHECK(read16(OTHER, 24, 0, 1) == 0x3333u);
    CHECK(nv2a_dispatch_clear(&s, 0x20, 0xff00ff00, 0));
    CHECK(read16(OTHER, 24, 1, 1) == 0xffe0u);

    s = state();
    s.clip_x = 3; s.clip_y = 2; s.clip_w = 2; s.clip_h = 2;
    s.stencil_clear = 0xc3;
    CHECK(nv2a_dispatch_clear(&s, 2, 0, 0));
    CHECK(read32(DEPTH, 48, 3, 2) == ((12345u << 8) | 0xc3u));
    CHECK(nv2a_dispatch_clear(&s, 1, 0, 777));
    CHECK(read32(DEPTH, 48, 3, 2) == ((777u << 8) | 0xc3u));
    s.format = 0x118; s.depth_pitch = 24;
    CHECK(nv2a_dispatch_clear(&s, 1, 0, 40000));
    CHECK(read16(DEPTH, 24, 3, 2) == 40000);
    CHECK(nv2a_dispatch_clear(&s, 2, 0, 0));
    CHECK(read16(DEPTH, 24, 3, 2) == 40000);
    return true;
}

/* Stencil stays resident beside Z24S8 depth and round-trips through guest
 * RAM: mark a triangle with INCR_WRAP, then draw only where stencil == 1. */
static bool stencil_tests()
{
    Nv2aGpuState s = state();
    s.pitch = 80; s.depth_pitch = 96; s.clip_x = 2; s.clip_y = 1; s.clip_w = 12; s.clip_h = 10;
    s.stencil_clear = 0;
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xff000000, 16777215.0f));
    Nv2aVshOutput v[3];
    make_triangle(v, 1000, 1, 1, 1, 1);
    s.stencil_test = 1; s.stencil_func = 0x207; s.stencil_ref = 0;
    s.stencil_read_mask = s.stencil_write_mask = 0xff;
    s.stencil_fail = s.stencil_zfail = 0x1e00; s.stencil_zpass = 0x8507;
    s.color_mask = 0;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK((read32(DEPTH, 96, 4, 3) & 255u) == 1);
    CHECK((read32(DEPTH, 96, 12, 9) & 255u) == 0);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff000000u);

    Nv2aVshOutput quad[4];
    std::memset(quad, 0, sizeof(quad));
    const float corners[4][2] = {{2, 1}, {14, 1}, {14, 11}, {2, 11}};
    for (unsigned i = 0; i < 4; ++i) {
        quad[i].pos[0] = corners[i][0]; quad[i].pos[1] = corners[i][1]; quad[i].pos[3] = 1;
        quad[i].d0[0] = quad[i].d0[3] = 1;
    }
    s.color_mask = 0x01010101u;
    s.stencil_func = 0x202; s.stencil_ref = 1; s.stencil_zpass = 0x1e00;
    CHECK(nv2a_dispatch_draw(&s, quad, 4, 8, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    CHECK(read32(COLOR, 80, 12, 9) == 0xff000000u);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

/* The default depth path: the hardware writes interpolated depth, no
 * fragment function writes it, and depth testing and write-back still hold
 * to within one integer step of the guest format. */
static bool hardware_depth_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = state();
    s.pitch = 80; s.depth_pitch = 96; s.clip_x = 2; s.clip_y = 1; s.clip_w = 12; s.clip_h = 10;
    s.depth_test = 1; s.depth_func = 0x201; s.depth_mask = 1; s.stencil_clear = 0x5a;
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xff000000, 16777215.0f));
    Nv2aVshOutput v[3];
    make_triangle(v, 1000, 1, 0, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    uint32_t depth = read32(DEPTH, 96, 4, 3);
    CHECK((depth & 255u) == 0x5au);
    CHECK(std::abs((int)(depth >> 8) - 1000) <= 1);
    make_triangle(v, 2000, 0, 0, 1, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    s.depth_func = 0x204;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff0000ffu);
    CHECK(std::abs((int)(read32(DEPTH, 96, 4, 3) >> 8) - 2000) <= 1);
    // Drawn twice, the same geometry passes EQUAL: both fragments carry the
    // same hardware depth.
    s.depth_func = 0x202; s.depth_mask = 0;
    make_triangle(v, 2000, 0, 1, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff00ff00u);

    s.format = 0x118; s.depth_pitch = 48; s.depth_func = 0x201; s.depth_mask = 1;
    CHECK(nv2a_dispatch_clear(&s, 3, 0, 65535));
    make_triangle(v, 32768, 0, 1, 1, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff00ffffu);
    CHECK(std::abs((int)read16(DEPTH, 48, 4, 3) - 32768) <= 1);
    CHECK(ma2_metal_test_depth_write_pipelines(renderer) == 0);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

static bool draw_tests()
{
    Nv2aGpuState s = state();
    s.pitch = 80; s.depth_pitch = 96; s.clip_x = 2; s.clip_y = 1; s.clip_w = 12; s.clip_h = 10;
    s.depth_test = 1; s.stencil_clear = 0x5a;
    std::memset(memory(COLOR, 80 * 12), 0x17, 80 * 12);
    std::memset(memory(DEPTH, 96 * 12), 0x27, 96 * 12);
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xff102030, 16777215.0f));
    Nv2aVshOutput v[3];
    make_triangle(v, 1000, 1, 0, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    CHECK(read32(DEPTH, 96, 4, 3) == ((1000u << 8) | 0x5au));
    CHECK(read32(COLOR, 80, 1, 3) == 0x17171717u);
    CHECK(read32(DEPTH, 96, 14, 3) == 0x27272727u);

    make_triangle(v, 2000, 0, 0, 1, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    s.depth_func = 0x204;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff0000ffu);
    CHECK(read32(DEPTH, 96, 4, 3) == ((2000u << 8) | 0x5au));
    s.depth_mask = 0;
    make_triangle(v, 2500, 0, 1, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff00ff00u);
    CHECK(read32(DEPTH, 96, 4, 3) == ((2000u << 8) | 0x5au));

    s.depth_test = 0; s.color_mask = 0x00010000u;
    make_triangle(v, 0, 1, 0, 1, 0);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffffff00u);

    s.color_mask = 0x01010101u;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff0000ff, 0));
    s.blend_enable = 1; s.blend_src = 0x302; s.blend_dst = 0x303; s.blend_equation = 0x8006;
    make_triangle(v, 0, 1, 0, 0, 0.5f);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    uint32_t blended = read32(COLOR, 80, 4, 3);
    CHECK(std::abs((int)((blended >> 16) & 255) - 128) <= 1);
    CHECK(std::abs((int)(blended & 255) - 128) <= 1);
    CHECK(std::abs((int)(blended >> 24) - 191) <= 1);
    s.blend_enable = 0;

    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    s.blend_enable = 1; s.blend_src = 0x8001; s.blend_dst = 0x8002;
    s.blend_color = 0x80402080u;
    make_triangle(v, 0, 1, 1, 1, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    blended = read32(COLOR, 80, 4, 3);
    CHECK(std::abs((int)((blended >> 16) & 255) - 64) <= 1);
    CHECK(std::abs((int)((blended >> 8) & 255) - 32) <= 1);
    CHECK(std::abs((int)(blended & 255) - 128) <= 1);
    CHECK((blended >> 24) == 255);
    s.blend_src = s.blend_dst = 0;
    s.blend_equation = 0x8007;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff203040, 0));
    make_triangle(v, 0, 128.0f / 255, 96.0f / 255, 16.0f / 255, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff203010u);
    s.blend_equation = 0x8008;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff203040, 0));
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff806040u);
    s.blend_enable = 0;

    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    s.cull_enable = 1; s.front_face = 0x900; s.cull_face = 0x404;
    make_triangle(v, 0, 1, 0, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff000000u);
    s.cull_face = 0x405;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    s.front_face = 0x901; s.cull_face = 0x404;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    s.cull_enable = 0;

    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    make_triangle(v, 0, 0, 0, 0, 1);
    v[0].d0[0] = 1; v[1].d0[1] = 1; v[2].d0[2] = 1;
    v[1].pos[3] = 2; v[2].pos[3] = 4;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    uint32_t gradient = read32(COLOR, 80, 4, 3);
    CHECK(std::abs((int)((gradient >> 16) & 255) - 215) <= 2);
    CHECK(std::abs((int)((gradient >> 8) & 255) - 24) <= 2);
    CHECK(std::abs((int)(gradient & 255) - 15) <= 2);
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    make_triangle(v, 0, 0, 0, 0, 1);
    v[0].d0[0] = 2;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(std::abs((int)((read32(COLOR, 80, 4, 3) >> 16) & 255) - 169) <= 1);

    s.depth_test = 1; s.depth_func = 0x202; s.depth_mask = 0;
    for (uint32_t z : {1u, 32767u, 50000u, 0x800000u, 0xfffffdu}) {
        CHECK(nv2a_dispatch_clear(&s, 0xf1, 0xff000000, (float)z));
        make_triangle(v, (float)z, 1, 0, 0, 1);
        CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
        CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
        CHECK((read32(DEPTH, 96, 4, 3) >> 8) == z);
    }
    s.depth_func = 0x203;
    CHECK(nv2a_dispatch_clear(&s, 0xf1, 0xff000000, 1000));
    make_triangle(v, 1000.4f, 1, 0, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    make_triangle(v, 1000.6f, 0, 0, 1, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);

    s.format = 0x118; s.depth_pitch = 48; s.depth_test = 1; s.depth_func = 0x201; s.depth_mask = 1;
    CHECK(nv2a_dispatch_clear(&s, 3, 0, 65535));
    make_triangle(v, 32768, 0, 1, 1, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff00ffffu);
    CHECK(std::abs((int)read16(DEPTH, 48, 4, 3) - 32768) <= 1);

    s.format = 0x128; s.depth_va = DEPTH2; s.depth_pitch = 96;
    s.depth_test = 1; s.depth_func = 0x204; s.depth_mask = 1;
    s.z_clamp = 1; s.clip_min = 0; s.clip_max = 16777215.0f;
    uint32_t first_depth = read32(DEPTH, 96, 4, 3);
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xff102030, 0));
    s.color_mask = 0;
    make_triangle(v, 20000000, 1, 0, 1, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xff102030u);
    CHECK((read32(DEPTH2, 96, 4, 3) >> 8) == 0xffffffu);
    CHECK(read32(DEPTH, 96, 4, 3) == first_depth);
    s.color_mask = 0x01010101u; s.z_clamp = 0;

    s.depth_test = 0; s.format = 0x128; s.depth_pitch = 96;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    s.clip_x = 5; s.clip_y = 3; s.clip_w = 3; s.clip_h = 4;
    make_triangle(v, 0, 1, 0, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 5, 3) == 0xffff0000u);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff000000u);
    CHECK(read32(COLOR, 80, 8, 3) == 0xff000000u);

    s.clip_x = 2; s.clip_y = 1; s.clip_w = 12; s.clip_h = 10;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    make_triangle(v, 0, 1, 1, 0, 1);
    v[0].pos[0] = v[2].pos[0] = 4.51f;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffffff00u);

    for (uint32_t primitive : {6u, 7u, 8u, 9u, 10u}) {
        Nv2aVshOutput quad[4] = {};
        const bool strip = primitive == 6 || primitive == 9;
        const float xy[4][2] = {{4, 2}, {strip ? 4.0f : 12.0f, strip ? 8.0f : 2.0f},
                                {12, strip ? 2.0f : 8.0f}, {strip ? 12.0f : 4.0f, 8}};
        for (unsigned i = 0; i < 4; ++i) {
            quad[i].pos[0] = xy[i][0]; quad[i].pos[1] = xy[i][1]; quad[i].pos[3] = 1;
            quad[i].d0[1] = quad[i].d0[3] = 1;
        }
        CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
        CHECK(nv2a_dispatch_draw(&s, quad, 4, primitive, nullptr));
        CHECK(read32(COLOR, 80, 5, 3) == 0xff00ff00u);
        CHECK(read32(COLOR, 80, 10, 6) == 0xff00ff00u);
    }
    Nv2aVshOutput flat[4] = {};
    const float flat_xy[4][2] = {{4, 2}, {4, 8}, {12, 2}, {12, 8}};
    for (unsigned i = 0; i < 4; ++i) {
        flat[i].pos[0] = flat_xy[i][0]; flat[i].pos[1] = flat_xy[i][1]; flat[i].pos[3] = 1;
        flat[i].d0[3] = 1;
    }
    flat[0].d0[0] = 1; flat[1].d0[1] = 1;
    flat[2].d0[2] = 1; flat[3].d0[0] = flat[3].d0[1] = 1;
    s.legacy = 1;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    CHECK(nv2a_dispatch_draw(&s, flat, 4, 6, nullptr));
    CHECK(read32(COLOR, 80, 5, 3) == 0xffff0000u);
    CHECK(read32(COLOR, 80, 10, 6) == 0xff00ff00u);
    s.legacy = 0;
    uint32_t previous = read32(COLOR, 80, 5, 3);
    s.color_va = OTHER;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000000, 0));
    make_triangle(v, 0, 0, 0, 1, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(OTHER, 80, 4, 3) == 0xff0000ffu);
    CHECK(read32(COLOR, 80, 5, 3) == previous);
    return true;
}

/* Lines, line loops and line strips are drawn as the D3D11 backend draws
 * them: one-pixel segments, a loop closed on its first vertex, never culled.
 * The CPU rasterizer draws no lines, so every lit pixel is GPU work. */
static bool line_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = state();
    s.pitch = 80; s.clip_x = 2; s.clip_y = 1; s.clip_w = 12; s.clip_h = 10;
    auto lines = [&](uint32_t primitive, std::initializer_list<std::pair<float, float>> xy,
                     float r, float g, float b) {
        Nv2aVshOutput v[8] = {};
        uint32_t n = 0;
        for (auto [x, y] : xy) {
            v[n].pos[0] = x; v[n].pos[1] = y; v[n].pos[3] = 1;
            v[n].d0[0] = r; v[n].d0[1] = g; v[n].d0[2] = b; v[n].d0[3] = 1;
            ++n;
        }
        return nv2a_dispatch_draw(&s, v, n, primitive, nullptr);
    };
    const uint32_t black = 0xff000000u, green = 0xff00ff00u;
    uint64_t before = submitted(renderer);

    // Strip: a horizontal run along row 3 and a vertical run down column 10.
    CHECK(nv2a_dispatch_clear(&s, 0xf0, black, 0));
    CHECK(lines(4, {{3.5f, 3.5f}, {10.5f, 3.5f}, {10.5f, 9.5f}}, 0, 1, 0));
    for (unsigned x = 4; x < 10; ++x) CHECK(read32(COLOR, 80, x, 3) == green);
    for (unsigned y = 4; y < 9; ++y) CHECK(read32(COLOR, 80, 10, y) == green);
    CHECK(read32(COLOR, 80, 6, 2) == black && read32(COLOR, 80, 6, 4) == black);
    CHECK(read32(COLOR, 80, 9, 6) == black && read32(COLOR, 80, 11, 6) == black);

    // List: two separate segments, no diagonal between them.
    CHECK(nv2a_dispatch_clear(&s, 0xf0, black, 0));
    CHECK(lines(2, {{3.5f, 2.5f}, {10.5f, 2.5f}, {3.5f, 6.5f}, {10.5f, 6.5f}}, 0, 1, 0));
    CHECK(read32(COLOR, 80, 6, 2) == green && read32(COLOR, 80, 6, 6) == green);
    for (unsigned y = 3; y < 6; ++y)
        for (unsigned x = 2; x < 14; ++x) CHECK(read32(COLOR, 80, x, y) == black);

    // Loop: the closing edge runs back up column 3; a strip leaves it open.
    for (uint32_t primitive : {3u, 4u}) {
        CHECK(nv2a_dispatch_clear(&s, 0xf0, black, 0));
        CHECK(lines(primitive, {{3.5f, 2.5f}, {10.5f, 2.5f}, {3.5f, 8.5f}}, 0, 1, 0));
        CHECK(read32(COLOR, 80, 3, 5) == (primitive == 3 ? green : black));
        CHECK(read32(COLOR, 80, 7, 5) == green);
    }

    // Culling front and back faces removes triangles, never lines.
    s.cull_enable = 1; s.cull_face = 0x408;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, black, 0));
    CHECK(lines(4, {{3.5f, 3.5f}, {10.5f, 3.5f}}, 0, 1, 0));
    CHECK(read32(COLOR, 80, 6, 3) == green);
    s.cull_enable = 0;

    // Blended, as the game draws them: src alpha over the target.
    s.blend_enable = 1; s.blend_src = 0x302; s.blend_dst = 0x303; s.blend_equation = 0x8006;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, black, 0));
    Nv2aVshOutput half[2] = {};
    for (unsigned i = 0; i < 2; ++i) {
        half[i].pos[0] = i ? 10.5f : 3.5f; half[i].pos[1] = 3.5f; half[i].pos[3] = 1;
        half[i].d0[1] = 1; half[i].d0[3] = 0.5f;
    }
    CHECK(nv2a_dispatch_draw(&s, half, 2, 4, nullptr));
    CHECK(std::abs((int)((read32(COLOR, 80, 6, 3) >> 8) & 255) - 128) <= 1);
    s.blend_enable = 0;

    // Too few vertices for a segment: handled, nothing drawn.
    CHECK(nv2a_dispatch_clear(&s, 0xf0, black, 0));
    CHECK(lines(4, {{3.5f, 3.5f}}, 0, 1, 0));
    CHECK(read32(COLOR, 80, 3, 3) == black);
    CHECK(submitted(renderer) > before);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

static unsigned fixture_texel_calls[5];

static int fixture_texel(const Nv2aGpuTexture *texture, uint32_t face,
                         uint32_t x, uint32_t y, uint32_t z, uint32_t *argb)
{
    if (!texture || !argb || face || z || x >= texture->width || y >= texture->height ||
        texture->offset < 1 || texture->offset > 4)
        return 0;
    ++fixture_texel_calls[texture->offset];
    if (texture->offset == 1) {
        *argb = x == 1 && y == 1 ? 0xc04080c0u : 0xff102030u;
    } else {
        uint32_t blue = (texture->offset - 1) * 0x11;
        *argb = 0xff000000u | ((x * 64u) << 16) | ((y * 64u) << 8) | blue;
    }
    return 1;
}

static Nv2aGpuTexture fixture_texture(uint32_t id)
{
    Nv2aGpuTexture t{};
    t.offset = id; t.width = t.height = 4;
    t.color = 0x06; t.addr_u = t.addr_v = 3;
    t.levels = 1; t.filter = 0x01010000; t.dimensionality = 2; t.valid = 1;
    return t;
}

static int indexed_texel(const Nv2aGpuTexture *t, uint32_t face,
                         uint32_t x, uint32_t y, uint32_t z, uint32_t *argb)
{
    if (t && t->offset == 5 && t->width == 4096 && t->height == 1 &&
        !face && !z && !y && x < t->width && argb) {
        *argb = 0xff000055u | ((x >> 8) << 16) | ((x & 255) << 8);
        return 1;
    }
    return fixture_texel(t, face, x, y, z, argb);
}

static Nv2aGpuState fixture_state()
{
    Nv2aGpuState s = state();
    s.pitch = 80; s.clip_x = 2; s.clip_y = 1; s.clip_w = 12; s.clip_h = 10;
    s.use_rc = 1;
    for (unsigned i = 0; i < 4; ++i) s.textures[i] = fixture_texture(i + 1);
    /* LINEAR fog with px = py = 1 makes the factor equal oFog, so fixtures
     * can state the combiner's fog input directly. */
    s.fog_enable = 1; s.fog_mode = 0x2601;
    s.fog_params[0] = s.fog_params[1] = 1;
    return s;
}

static void fixture_vertices(Nv2aVshOutput (&v)[3])
{
    make_triangle(v, 0, 1, 0.5f, 0, 1);
    for (auto &vertex : v) {
        vertex.tex[0][0] = vertex.tex[0][1] = 0.5f;
        vertex.tex[0][3] = 2;
        vertex.tex[1][2] = 1;
        vertex.tex[2][0] = -1;
    }
}

static bool expect_texture_draw(Ma2MetalRenderer *renderer, Nv2aGpuState &s,
                                Nv2aVshOutput (&v)[3], Nv2aGpuTexel texel, uint32_t expected)
{
    uint64_t before = submitted(renderer);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, texel));
    CHECK(submitted(renderer) == before + 1);
    uint32_t actual = read32(COLOR, 80, 4, 3);
    if (actual != expected)
        std::fprintf(stderr, "pixel: got %08x, expected %08x\n", actual, expected);
    CHECK(actual == expected);
    return true;
}

static bool texture_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    std::memset(memory(COLOR, 80 * 12), 0, 80 * 12);
    std::memset(fixture_texel_calls, 0, sizeof(fixture_texel_calls));
    s.rc.stage_program = 0x02621;
    s.rc.other_stage_input = 0x11;
    s.rc.final0 = 0x0000000a;
    s.rc.final1 = 0x00001a00;
    uint64_t before = submitted(renderer);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    CHECK(submitted(renderer) == before + 1);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff808022u);
    CHECK(fixture_texel_calls[1] == 16 && fixture_texel_calls[2] == 0 &&
          fixture_texel_calls[3] == 16);

    s.rc = {};
    s.rc.stage_program = 0x001e1;
    s.rc.control = 1;
    s.rc.color_icw[0] = 0x09040000;
    s.rc.alpha_icw[0] = 0x19140000;
    s.rc.color_ocw[0] = s.rc.alpha_ocw[0] = 0xc0;
    std::memset(fixture_texel_calls, 0, sizeof(fixture_texel_calls));
    before = submitted(renderer);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    CHECK(submitted(renderer) == before + 1);
    CHECK(read32(COLOR, 80, 4, 3) == 0xffc02000u);
    /* Stage 0 reuses the first draw's texture: same descriptor, same guest
     * bytes. Stage 1 is new. */
    CHECK(fixture_texel_calls[1] == 0 && fixture_texel_calls[2] == 16 &&
          fixture_texel_calls[3] == 0);

    /* Changing the guest bytes behind a cached texture must decode again. */
    uint8_t *texture_bytes = memory(1, 64);
    CHECK(texture_bytes);
    texture_bytes[0] ^= 0xff;
    std::memset(fixture_texel_calls, 0, sizeof(fixture_texel_calls));
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    CHECK(read32(COLOR, 80, 4, 3) == 0xffc02000u);
    CHECK(fixture_texel_calls[1] == 16 && fixture_texel_calls[2] == 0);
    texture_bytes = memory(1, 64);
    texture_bytes[0] ^= 0xff;
    return true;
}

static bool texture_stage_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    s.rc.stage_program = 0x02621;
    s.rc.final0 = 0x0a;
    s.rc.final1 = 0x1a00;
    for (auto &vertex : v) {
        vertex.tex[1][2] = -1;
        vertex.tex[2][0] = 1;
    }
    const uint32_t mapped[] = {0xff004022u, 0xff000022u, 0xff408022u,
                               0xff808022u, 0xff00c022u};
    for (uint32_t mode = 0; mode <= 4; ++mode) {
        s.rc.other_stage_input = mode | (mode << 4);
        CHECK(expect_texture_draw(renderer, s, v, fixture_texel, mapped[mode]));
    }
    s.rc.other_stage_input = 0x55;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, mapped[0]));
    s.textures[2] = fixture_texture(5);
    s.textures[2].width = 4096; s.textures[2].height = 1;
    s.rc.other_stage_input = 4;
    for (auto &vertex : v) {
        vertex.tex[1][0] = 1; vertex.tex[1][2] = 0;
        vertex.tex[2][0] = 0;
    }
    CHECK(expect_texture_draw(renderer, s, v, indexed_texel, 0xff0c0455u));
    s.textures[2] = fixture_texture(3);

    for (auto &vertex : v) {
        vertex.tex[1][0] = 0;
        vertex.tex[1][2] = 1;
        vertex.tex[2][0] = -1;
    }
    s.rc.other_stage_input = 0x11;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff808022u));
    s.rc.other_stage_input |= 1u << 16;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff80c022u));
    s.rc.other_stage_input = 0x11 | (15u << 16);
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff80c022u));

    s.rc.stage_program = 0x22621;
    s.rc.other_stage_input = 0x11;
    s.rc.final0 = 0x0b;
    s.rc.final1 = 0x1b00;
    for (auto &vertex : v) {
        vertex.tex[3][0] = 2; vertex.tex[3][1] = -1;
        vertex.tex[3][2] = 0.5f; vertex.tex[3][3] = 0.25f;
    }
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0x40ff0080u));

    s.rc.stage_program = 1 | (4u << 5) | (4u << 10) | (15u << 15);
    for (auto &vertex : v) {
        vertex.tex[1][0] = 0.75f; vertex.tex[1][3] = 0.25f;
        vertex.tex[2][0] = 0.5f; vertex.tex[2][3] = 0.5f;
    }
    const uint32_t selected[] = {0xffc04033u, 0xff40c033u, 0xff808033u, 0xff808033u};
    const uint32_t selectors[] = {0, 1, 2, 15};
    for (unsigned i = 0; i < 4; ++i) {
        s.rc.other_stage_input = selectors[i] << 20;
        CHECK(expect_texture_draw(renderer, s, v, fixture_texel, selected[i]));
    }

    fixture_vertices(v);
    s.rc = {};
    s.rc.final0 = 9; s.rc.final1 = 0x1900;
    s.textures[1] = fixture_texture(3);
    s.bump_matrix[1][0] = 1;
    for (auto &vertex : v) {
        vertex.tex[1][0] = 0.75f; vertex.tex[1][1] = 0.25f;
    }
    s.rc.stage_program = 1 | (6u << 5);
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff004022u));
    s.rc.stage_program = 1 | (7u << 5);
    s.bump_offset[1] = 0.5f;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0x80002011u));
    s.bump_offset[1] = 0; s.bump_scale[1] = 0.5f;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0x20000804u));
    s.textures[1] = fixture_texture(2);
    s.rc.stage_program = 1 | (16u << 5);
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff80c011u));

    s.textures[0] = fixture_texture(3);
    s.rc = {};
    s.rc.stage_program = 3;
    s.rc.final0 = 8; s.rc.final1 = 0x1800;
    for (auto &vertex : v) {
        vertex.tex[0][0] = 1; vertex.tex[0][1] = 0.25f;
        vertex.tex[0][2] = -0.5f;
    }
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff804022u));
    s.textures[0] = fixture_texture(1);
    fixture_vertices(v);
    s.rc.stage_program = 2;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));

    s = fixture_state();
    fixture_vertices(v);
    s.rc.final0 = 11; s.rc.final1 = 0x1b00;
    for (auto &vertex : v) {
        vertex.tex[1][0] = 4; vertex.tex[1][2] = 0; vertex.tex[1][3] = 0;
        vertex.tex[2][0] = 0; vertex.tex[2][1] = 1.2f; vertex.tex[2][3] = 0;
        std::memset(vertex.tex[3], 0, sizeof(vertex.tex[3]));
        vertex.tex[3][3] = 1;
    }
    s.rc.stage_program = 1 | (17u << 5) | (17u << 10) | (13u << 15);
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xffc08033u));
    s.rc.stage_program = 1 | (17u << 5) | (10u << 10) | (14u << 15);
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff008033u));
    s.rc.stage_program = 1 | (17u << 5) | (17u << 10) | (12u << 15);
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff000033u));
    s.rc.stage_program = 1 | (17u << 5) | (17u << 10) | (18u << 15);
    s.eye_vector[2] = 1;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff000033u));
    s.rc.stage_program = 1 | (17u << 5) | (11u << 10) | (4u << 15);
    s.rc.final0 = 10; s.rc.final1 = 0x1a00;
    for (auto &vertex : v) vertex.tex[3][2] = -0.5f;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff408022u));
    s.rc.other_stage_input = 1u << 20;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff008022u));

    s = fixture_state();
    fixture_vertices(v);
    s.rc.stage_program = 1 | (5u << 5);
    s.rc.final0 = 8; s.rc.final1 = 0x1800;
    for (auto &vertex : v) std::memset(vertex.tex[1], 0, sizeof(vertex.tex[1]));
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));
    s.clip_plane_mode = 1u << 4;
    uint32_t sentinel = 0x12345678;
    std::memcpy(memory(COLOR, 80 * 12) + 3 * 80 + 4 * 4, &sentinel, 4);
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, sentinel));

    s = fixture_state();
    fixture_vertices(v);
    s.rc.final0 = 4; s.rc.final1 = 0x1400;
    CHECK(expect_texture_draw(renderer, s, v, nullptr, 0xffff8000u));
    s.rc = {};
    s.rc.stage_program = 0x001e1; s.rc.final0 = 9; s.rc.final1 = 0x1900;
    for (auto &vertex : v) {
        vertex.tex[1][0] = std::numeric_limits<float>::quiet_NaN();
        vertex.tex[2][0] = std::numeric_limits<float>::quiet_NaN();
    }
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xffc04011u));
    return true;
}

static uint32_t reference_combiner(const Nv2aGpuState &s, const Nv2aVshOutput &v)
{
    const float t[4][4] = {
        {64.0f / 255, 128.0f / 255, 192.0f / 255, 192.0f / 255},
        {192.0f / 255, 64.0f / 255, 17.0f / 255, 1},
        {0, 0, 0, 1}, {0, 0, 0, 1}
    };
    float fog[4] = {(s.fog_color & 255) / 255.0f, ((s.fog_color >> 8) & 255) / 255.0f,
                    ((s.fog_color >> 16) & 255) / 255.0f, v.fog[0]};
    float out[4];
    nv2a_rc_eval(&s.rc, v.d0, v.d1, fog, t, out);
    uint32_t r = (uint32_t)std::lround(out[0] * 255);
    uint32_t g = (uint32_t)std::lround(out[1] * 255);
    uint32_t b = (uint32_t)std::lround(out[2] * 255);
    uint32_t a = (uint32_t)std::lround(out[3] * 255);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static bool texture_combiner_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    for (auto &vertex : v) {
        const float color[] = {0.8f, 0.3f, 0.6f, 0.75f};
        const float secondary[] = {0.2f, 0.6f, 0.4f, 0.25f};
        std::memcpy(vertex.d0, color, sizeof(color));
        std::memcpy(vertex.d1, secondary, sizeof(secondary));
        vertex.fog[0] = 0.7f;
    }
    s.fog_color = 0xff203040;
    s.rc.stage_program = 0x001e1;
    s.rc.control = 1 | (1u << 8);
    s.rc.factor0[0] = 0xffcc8033;
    s.rc.factor1[0] = 0xff204080;
    s.rc.color_icw[0] = 0x09040801;
    s.rc.alpha_icw[0] = 0x19141811;
    s.rc.color_ocw[0] = s.rc.alpha_ocw[0] = (4u << 12) | (12u << 8);
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, reference_combiner(s, v[0])));
    s.rc.control = 1;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, reference_combiner(s, v[0])));

    s.rc.control = 2 | (0x111u << 8);
    s.rc.factor0[1] = 0xff336699;
    s.rc.factor1[1] = 0xff80a040;
    s.rc.color_icw[1] = 0xcc012902;
    s.rc.alpha_icw[1] = 0x1c113912;
    s.rc.color_ocw[1] = (0x96u << 12) | (12u << 8) | (13u << 4) | 12u;
    s.rc.alpha_ocw[1] = (0x08u << 12) | (12u << 8) | (13u << 4) | 12u;
    s.rc.final_c0 = 0xff20c080;
    s.rc.final_c1 = 0xff4080c0;
    s.rc.final0 = 0x010d0e0f;
    s.rc.final1 = 0x08021ce0;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, reference_combiner(s, v[0])));

    s.rc = {};
    s.rc.stage_program = 0x001e1;
    s.rc.final0 = 5; s.rc.final1 = 0x1500;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0x40339966u));
    s.rc.final0 = 3; s.rc.final1 = 0x1300;
    for (auto &vertex : v) vertex.fog[0] = 0.5f;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0x80403020u));

    s.rc = {};
    s.rc.stage_program = 0x001e1;
    s.rc.control = 9 | (0x110u << 8);
    for (unsigned i = 0; i < 8; ++i) {
        s.rc.factor0[i] = s.rc.factor1[i] = 0xffffffff;
        s.rc.color_icw[i] = ((i ? 12u : 8u) << 24) | (1u << 16);
        s.rc.alpha_icw[i] = ((i ? 0x1cu : 0x18u) << 24) | (0x12u << 16);
        s.rc.color_ocw[i] = s.rc.alpha_ocw[i] = 0xc0;
    }
    s.rc.factor0[4] = 0xff80ff00;
    s.rc.factor1[7] = 0x80ffffff;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, reference_combiner(s, v[0])));

    s.rc = {};
    s.rc.stage_program = 0x001e1;
    s.rc.control = 1;
    const uint32_t scales[] = {0, 8, 16, 24, 32, 48};
    for (uint32_t mapping = 0; mapping < 8; ++mapping) {
        s.rc.color_icw[0] = ((mapping * 32 + 8) << 24) | (0x20u << 16);
        s.rc.alpha_icw[0] = ((mapping * 32 + 0x18) << 24) | (0x20u << 16);
        for (uint32_t scale : scales) {
            s.rc.color_ocw[0] = s.rc.alpha_ocw[0] = (scale << 12) | (12u << 4);
            CHECK(expect_texture_draw(renderer, s, v, fixture_texel, reference_combiner(s, v[0])));
        }
    }
    fixture_vertices(v);
    for (auto &vertex : v) {
        vertex.d0[0] = vertex.d0[1] = vertex.d0[2] = 0;
        vertex.d0[3] = 1;
    }
    v[0].d0[0] = v[1].d0[1] = v[2].d0[2] = 1;
    s.legacy = 1;
    s.rc.color_icw[0] = 0x04200000;
    s.rc.alpha_icw[0] = 0x14200000;
    s.rc.color_ocw[0] = s.rc.alpha_ocw[0] = 0xc0;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xffa92630u));
    return true;
}

static unsigned mip_calls[3];

static int mip_texel(const Nv2aGpuTexture *t, uint32_t face,
                     uint32_t x, uint32_t y, uint32_t z, uint32_t *argb)
{
    if (!t || !argb || face || z || x >= t->width || y >= t->height) return 0;
    if (t->offset == 0x1000 && t->width == 4 && t->height == 4) {
        ++mip_calls[0]; *argb = 0xffc00000;
    } else if (t->offset == 0x1040 && t->width == 2 && t->height == 2) {
        ++mip_calls[1]; *argb = 0xff00c000;
    } else if (t->offset == 0x1050 && t->width == 1 && t->height == 1) {
        ++mip_calls[2]; *argb = 0xff0000c0;
    } else return 0;
    return 1;
}

static int surface_texel(const Nv2aGpuTexture *t, uint32_t face,
                         uint32_t x, uint32_t y, uint32_t z, uint32_t *argb)
{
    if (!t || !argb || face || z || x >= t->width || y >= t->height ||
        t->offset != COLOR || t->color != 0x12) return 0;
    uint8_t *pixel = memory(t->offset + y * t->pitch + x * 4, 4);
    if (!pixel) return 0;
    std::memcpy(argb, pixel, 4);
    return 1;
}

static bool texture_sampler_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    s.use_rc = 0; s.textured = 1; s.legacy = 1;
    s.textures[0].color = 0x12; s.textures[0].pitch = 16;
    for (auto &vertex : v) {
        vertex.tex[0][0] = vertex.tex[0][1] = 1;
        vertex.tex[0][3] = 1;
    }
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));
    s.legacy = 0;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc0404000u));
    s.textured = 0;
    CHECK(expect_texture_draw(renderer, s, v, nullptr, 0xffff8000u));
    s.textured = 1;
    s.legacy = 1;
    s.textures[0].filter = 0x02010000;
    for (auto &vertex : v) vertex.tex[0][0] = vertex.tex[0][1] = 2;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xef1c3854u));
    // Anisotropy (CONTROL0 bits 4-5) with linear min and mag stays on the GPU,
    // as in the D3D11 backend; this footprint is isotropic, so it matches bilinear.
    s.textures[0].filter = 0x02020000;
    uint64_t submissions = submitted(renderer);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    CHECK(submitted(renderer) == submissions + 1);
    uint32_t bilinear = read32(COLOR, 80, 4, 3);
    for (uint32_t control0 : {0x10u, 0x20u, 0x30u}) {
        s.textures[0].control0 = control0;
        CHECK(expect_texture_draw(renderer, s, v, fixture_texel, bilinear));
    }
    s.textures[0].control0 = 0;

    s.textures[0] = fixture_texture(3);
    s.textures[0].color = 0x12; s.textures[0].pitch = 16;
    for (auto &vertex : v) {
        vertex.tex[0][0] = 5.2f; vertex.tex[0][1] = 1.2f;
    }
    s.textures[0].addr_u = 1;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff404022u));
    s.textures[0].addr_u = 2;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff804022u));
    s.textures[0].addr_u = 3;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xffc04022u));
    s.textures[0].addr_u = 4;
    s.textures[0].border_color = 0xff000000;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff000000u));
    s.textures[0].border_color = 0xffffffff;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xffffffffu));
    s.textures[0].border_color = 0;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0u));
    // Any other border colour: blended in the shader by filter coverage.
    s.textures[0].border_color = 0x80402010;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0x80402010u));
    s.textures[0].filter = 0x02020000;
    for (auto &vertex : v) {
        vertex.tex[0][0] = 4.0f; vertex.tex[0][1] = 1.5f;  // half on texel (3,1), half border
    }
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    uint32_t half = read32(COLOR, 80, 4, 3);
    auto channel = [&](unsigned shift) { return (int)((half >> shift) & 255); };
    if (std::abs(channel(24) - 191) > 1 || std::abs(channel(16) - 128) > 1 ||
        std::abs(channel(8) - 48) > 1 || std::abs(channel(0) - 25) > 1)
        std::fprintf(stderr, "half border: got %08x\n", half);
    CHECK(std::abs(channel(24) - 191) <= 1 && std::abs(channel(16) - 128) <= 1);
    CHECK(std::abs(channel(8) - 48) <= 1 && std::abs(channel(0) - 25) <= 1);

    s.textures[0] = fixture_texture(3);
    fixture_vertices(v);
    const float uv[3][2] = {{0.125f, 0.125f}, {0.875f, 0.125f}, {0.125f, 0.875f}};
    const float w[] = {1, 2, 4};
    for (unsigned i = 0; i < 3; ++i) {
        v[i].pos[3] = w[i]; v[i].tex[0][0] = uv[i][0]; v[i].tex[0][1] = uv[i][1];
        v[i].tex[0][3] = 1;
    }
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff000022u));

    fixture_vertices(v);
    s.textures[0] = fixture_texture(1);
    for (auto &vertex : v) {
        vertex.tex[0][0] = vertex.tex[0][1] = 0.25f;
        vertex.tex[0][3] = 0;
    }
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));

    fixture_vertices(v);
    s.textures[0] = fixture_texture(1);
    s.textures[0].offset = 0x1000;
    s.textures[0].levels = 3;
    s.textures[0].filter = 0x01030000;
    const float mip_uv[3][2] = {{0, 0}, {10, 0}, {0, 8}};
    for (unsigned i = 0; i < 3; ++i) {
        v[i].tex[0][0] = mip_uv[i][0]; v[i].tex[0][1] = mip_uv[i][1]; v[i].tex[0][3] = 1;
    }
    std::memset(mip_calls, 0, sizeof(mip_calls));
    CHECK(expect_texture_draw(renderer, s, v, mip_texel, 0xff0000c0u));
    CHECK(mip_calls[0] == 16 && mip_calls[1] == 4 && mip_calls[2] == 1);
    s.textures[0].control0 = 1u << 6;
    CHECK(expect_texture_draw(renderer, s, v, mip_texel, 0xff00c000u));
    s.textures[0].control0 = 0;
    s.textures[0].filter = 0x01031f00;
    CHECK(expect_texture_draw(renderer, s, v, mip_texel, 0xff00c000u));
    s.textures[0].filter = 0x01051f80;
    CHECK(expect_texture_draw(renderer, s, v, mip_texel, 0xff006060u));

    fixture_vertices(v);
    s.textures[0] = fixture_texture(1);
    s.textures[0].offset = COLOR; s.textures[0].width = 20; s.textures[0].height = 11;
    s.textures[0].pitch = 80; s.textures[0].color = 0x12;
    for (auto &vertex : v) {
        vertex.tex[0][0] = 4.5f; vertex.tex[0][1] = 3.5f; vertex.tex[0][3] = 1;
    }
    std::memset(memory(COLOR, 80 * 12), 0, 80 * 12);
    uint32_t color = 0xffaa3322;
    std::memcpy(memory(COLOR, 80 * 12) + 3 * 80 + 4 * 4, &color, 4);
    CHECK(expect_texture_draw(renderer, s, v, surface_texel, color));
    CHECK(read32(COLOR, 80, 5, 3) == color);
    color = 0xff2255aa;
    std::memcpy(memory(COLOR, 80 * 12) + 3 * 80 + 4 * 4, &color, 4);
    CHECK(expect_texture_draw(renderer, s, v, surface_texel, color));
    CHECK(read32(COLOR, 80, 5, 3) == color);
    return true;
}

static int decoded_guest_texel(const Nv2aGpuTexture *t, uint32_t face,
                               uint32_t x, uint32_t y, uint32_t z, uint32_t *argb)
{
    const uint8_t *base = memory(0, 1);
    return base && nv2a_texture_decode(base, t, face, x, y, z, argb);
}

static bool texture_decoder_tests(Ma2MetalRenderer *renderer)
{
    constexpr uint32_t source = 0x00180000, palette = 0x00181000;
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    s.rc.stage_program = 1; s.rc.final0 = 8; s.rc.final1 = 0x1800;
    Nv2aGpuTexture &t = s.textures[0];
    t.offset = source; t.color = 0x12; t.pitch = 16;
    for (auto &vertex : v) {
        vertex.tex[0][0] = vertex.tex[0][1] = 1; vertex.tex[0][3] = 1;
    }
    uint8_t *pixels = memory(source, 64);
    CHECK(pixels);
    std::memset(pixels, 0, 64);
    uint32_t color = 0xa1b2c3d4;
    std::memcpy(pixels + (1 * 4 + 1) * 4, &color, 4);
    CHECK(expect_texture_draw(renderer, s, v, decoded_guest_texel, color));

    t.color = 0x06; t.pitch = 0;
    for (auto &vertex : v) vertex.tex[0][0] = vertex.tex[0][1] = 0.25f;
    std::memset(pixels, 0, 64);
    std::memcpy(pixels + 3 * 4, &color, 4);
    CHECK(expect_texture_draw(renderer, s, v, decoded_guest_texel, color));

    t.color = 0x0c;
    const uint16_t endpoints[] = {0xf800, 0x07e0};
    std::memset(pixels, 0, 64);
    std::memcpy(pixels, endpoints, sizeof(endpoints));
    CHECK(expect_texture_draw(renderer, s, v, decoded_guest_texel, 0xffff0000u));
    // The executor's own decoder: the miss decodes rows from guest RAM.
    const uint16_t green[] = {0x07e0, 0xf800};
    std::memcpy(pixels, green, sizeof(green));
    uint64_t misses = ma2_metal_test_texture_misses(renderer);
    CHECK(expect_texture_draw(renderer, s, v, nv2a_pb_guest_texel(), 0xff00ff00u));
    CHECK(ma2_metal_test_texture_misses(renderer) == misses + 1);

    t.color = 0x0b; t.palette = palette;
    std::memset(pixels, 0, 64);
    pixels[3] = 7;
    color = 0xaabbccdd;
    std::memset(memory(palette, 1024), 0, 1024);
    std::memcpy(memory(palette, 1024) + 7 * 4, &color, 4);
    CHECK(expect_texture_draw(renderer, s, v, decoded_guest_texel, color));
    return true;
}

/* A texture-cache miss decodes the executor's guest textures a row at a
 * time: every layout must give the texels the per-texel decoder gives. */
static bool texture_row_tests()
{
    constexpr uint32_t source = 0x00200000, palette = 0x0021f000, span = 0x10000;
    uint8_t *bytes = memory(source, span);
    uint8_t *colors = memory(palette, 1024);
    CHECK(bytes && colors);
    uint32_t seed = 0x2545f491u;
    auto next = [&seed] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    for (uint32_t i = 0; i < span; ++i) bytes[i] = (uint8_t)next();
    for (uint32_t i = 0; i < 1024; ++i) colors[i] = (uint8_t)next();
    // DXT1 blocks in both colour modes: c0 > c1 and c0 <= c1.
    for (uint32_t i = 0; i < span; i += 16) {
        uint16_t c0 = (uint16_t)next(), c1 = (uint16_t)next();
        if (i & 16) std::swap(c0, c1);
        std::memcpy(bytes + i, &c0, 2); std::memcpy(bytes + i + 2, &c1, 2);
    }
    // DXT5 alpha in both modes: a0 > a1 and a0 <= a1.
    for (uint32_t i = 0; i < span; i += 32) bytes[i] = (uint8_t)std::min<int>(bytes[i], bytes[i + 1]);

    struct Case { uint32_t color, width, height, depth, face; bool whole; };
    const Case cases[] = {
        // Linear, odd extents.
        {0x10, 5, 3, 1, 0, true}, {0x11, 5, 3, 1, 0, true}, {0x12, 7, 5, 1, 0, true},
        {0x13, 9, 2, 1, 0, true}, {0x16, 3, 3, 1, 0, true}, {0x17, 5, 4, 1, 0, true},
        {0x1b, 6, 2, 1, 0, true}, {0x1c, 5, 3, 1, 0, true}, {0x1d, 5, 3, 1, 0, true},
        {0x1e, 7, 5, 1, 0, true}, {0x1f, 3, 7, 1, 0, true}, {0x20, 5, 3, 1, 0, true},
        {0x24, 6, 3, 1, 0, true}, {0x25, 6, 3, 1, 0, true}, {0x3f, 4, 3, 1, 0, true},
        {0x40, 4, 3, 1, 0, true}, {0x41, 4, 3, 1, 0, true},
        // Swizzled, square and not, with a face offset.
        {0x00, 8, 8, 1, 0, true}, {0x01, 16, 4, 1, 0, true}, {0x02, 4, 16, 1, 0, true},
        {0x03, 8, 8, 1, 0, true}, {0x04, 8, 2, 1, 0, true}, {0x05, 1, 8, 1, 0, true},
        {0x06, 32, 16, 1, 0x200, true}, {0x07, 8, 8, 1, 0, true}, {0x0b, 16, 16, 1, 0, true},
        {0x19, 8, 8, 1, 0, true}, {0x1a, 8, 4, 1, 0, true}, {0x28, 8, 8, 1, 0, true},
        {0x29, 4, 8, 1, 0, true}, {0x3a, 8, 8, 1, 0, true},
        // DXT, whole and partial blocks, a face offset and volumes.
        {0x0c, 16, 8, 1, 0, true}, {0x0c, 2, 2, 1, 0, true}, {0x0c, 1, 1, 1, 0, true},
        {0x0c, 8, 4, 1, 0x80, true}, {0x0e, 8, 16, 1, 0, true}, {0x0e, 2, 1, 1, 0, true},
        {0x0f, 16, 16, 1, 0, true}, {0x0f, 4, 2, 1, 0, true},
        {0x0c, 8, 8, 4, 0, true}, {0x0f, 8, 4, 3, 0, true},
        // Swizzled volumes stay per texel.
        {0x06, 4, 4, 4, 0, false}, {0x1a, 8, 4, 2, 0, false},
    };
    for (const Case &c : cases) {
        Nv2aGpuTexture t{};
        t.offset = source; t.color = c.color; t.width = c.width; t.height = c.height;
        t.depth = c.depth; t.dimensionality = c.depth > 1 ? 3 : 2; t.levels = 1;
        t.addr_u = t.addr_v = t.addr_w = 1; t.valid = 1;
        t.palette = c.color == 0x0b ? palette : 0;
        uint32_t row = (c.color == 0x24 || c.color == 0x25) ? (c.width + 1) & ~1u : c.width;
        t.pitch = row * nv2a_texture_texel_bytes(c.color) + 8;
        size_t count = (size_t)c.width * c.height * c.depth;
        std::vector<uint32_t> rows(count, 0x5a5a5a5au), texels(count, 0xa5a5a5a5u);
        uint32_t whole = 0, none = 0;
        bool row_ok = ma2_metal_test_decode_level(&t, c.face, nv2a_pb_guest_texel(), 1,
                                                  rows.data(), &whole);
        bool texel_ok = ma2_metal_test_decode_level(&t, c.face, nv2a_pb_guest_texel(), 0,
                                                    texels.data(), &none);
        if (!row_ok || !texel_ok || rows != texels || none != 0 ||
            whole != (c.whole ? c.height * c.depth : 0)) {
            std::fprintf(stderr, "row decode fmt%02x %ux%ux%u face %x: ok %d/%d whole %u\n",
                         c.color, c.width, c.height, c.depth, c.face, row_ok, texel_ok, whole);
            for (size_t i = 0; i < count; ++i)
                if (rows[i] != texels[i]) {
                    std::fprintf(stderr, "  texel %zu: rows %08x, per texel %08x\n",
                                 i, rows[i], texels[i]);
                    break;
                }
            return false;
        }
    }
    // A format neither decodes fails both ways; another decoder is never
    // bypassed by reading guest RAM.
    Nv2aGpuTexture t{};
    t.offset = source; t.color = 0x2e; t.width = 4; t.height = 2; t.depth = 1; t.pitch = 16;
    t.dimensionality = 2; t.levels = 1; t.valid = 1;
    uint32_t out[8] = {}, whole = 0;
    CHECK(!ma2_metal_test_decode_level(&t, 0, nv2a_pb_guest_texel(), 1, out, &whole));
    CHECK(!ma2_metal_test_decode_level(&t, 0, nv2a_pb_guest_texel(), 0, out, &whole));
    t.offset = 1; t.color = 0x06;
    std::memset(fixture_texel_calls, 0, sizeof(fixture_texel_calls));
    CHECK(ma2_metal_test_decode_level(&t, 0, fixture_texel, 1, out, &whole));
    CHECK(whole == 0 && fixture_texel_calls[1] == 8);
    return true;
}

static bool textured_alpha_depth_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    s.rc.stage_program = 1;
    s.rc.final0 = 8; s.rc.final1 = 0x1800;
    s.alpha_test = 1; s.alpha_ref = 192;
    const bool passes[] = {false, false, true, true, false, false, true, true};
    for (unsigned i = 0; i < 8; ++i) {
        uint32_t sentinel = 0x12345678;
        std::memcpy(memory(COLOR, 80 * 12) + 3 * 80 + 4 * 4, &sentinel, 4);
        s.alpha_func = 0x200 + i;
        if (!expect_texture_draw(renderer, s, v, fixture_texel,
                                 passes[i] ? 0xc04080c0u : sentinel)) {
            std::fprintf(stderr, "alpha function %03x\n", s.alpha_func);
            return false;
        }
    }
    s.alpha_ref = 191; s.alpha_func = 0x204;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));
    s.use_rc = 0; s.textured = 1; s.legacy = 1; s.alpha_func = 0x202; s.alpha_ref = 192;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));

    s.use_rc = 1; s.textured = 0; s.legacy = 0;
    s.depth_test = 1; s.depth_pitch = 96; s.depth_func = 0x201; s.depth_mask = 1;
    s.stencil_clear = 0x5a;
    for (auto &vertex : v) vertex.pos[2] = 1000;
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xff102030, 16777215.0f));
    s.alpha_func = 0x200;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff102030u));
    CHECK(read32(DEPTH, 96, 4, 3) == 0xffffff5au);
    s.alpha_func = 0x207;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));
    CHECK(read32(DEPTH, 96, 4, 3) == ((1000u << 8) | 0x5au));
    s.alpha_test = 0; s.depth_test = 0;
    uint32_t sentinel = 0x12345678;
    std::memcpy(memory(COLOR, 80 * 12) + 3 * 80 + 4 * 4, &sentinel, 4);
    s.clip_min = 1100; s.clip_max = 0;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, sentinel));
    s.clip_min = 900; s.clip_max = 1100;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));
    std::memcpy(memory(COLOR, 80 * 12) + 3 * 80 + 4 * 4, &sentinel, 4);
    s.clip_min = 0; s.clip_max = 900;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, sentinel));
    s.depth_test = 1; s.depth_func = 0x207;
    s.clip_min = 1100; s.clip_max = 0;
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xff102030, 5000));
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xff102030u));
    CHECK(read32(DEPTH, 96, 4, 3) == ((5000u << 8) | 0x5au));
    s.clip_min = 900; s.clip_max = 1100;
    CHECK(expect_texture_draw(renderer, s, v, fixture_texel, 0xc04080c0u));
    CHECK(read32(DEPTH, 96, 4, 3) == ((1000u << 8) | 0x5au));
    return true;
}

/* A 4x4x4 swizzled volume at VOLUME: red is the slice, green x, blue y.
 * Smaller levels repeat the pattern at their own extent. */
enum : uint32_t { VOLUME = 0x2000u };
static unsigned volume_texel_calls;
static uint32_t volume_level_depths;  // bit d set when a level of depth d decoded

static int volume_texel(const Nv2aGpuTexture *t, uint32_t face,
                        uint32_t x, uint32_t y, uint32_t z, uint32_t *argb)
{
    if (!t || !argb || face || t->offset < VOLUME || t->dimensionality != 3 ||
        x >= t->width || y >= t->height || z >= t->depth)
        return 0;
    ++volume_texel_calls;
    volume_level_depths |= 1u << t->depth;
    *argb = 0xff000000u | ((z * 64u) << 16) | ((x * 64u) << 8) | (y * 64u);
    return 1;
}

static bool expect_volume_draw(Ma2MetalRenderer *renderer, Nv2aGpuState &s,
                               Nv2aVshOutput (&v)[3], float w, uint32_t expected,
                               int tolerance = 0)
{
    for (auto &vertex : v) vertex.tex[0][2] = w;
    uint64_t before = submitted(renderer);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, volume_texel));
    CHECK(submitted(renderer) == before + 1);
    uint32_t actual = read32(COLOR, 80, 4, 3);
    bool close = true;
    for (unsigned shift = 0; shift < 32; shift += 8)
        close = close && std::abs((int)((actual >> shift) & 255) -
                                  (int)((expected >> shift) & 255)) <= tolerance;
    if (!close) std::fprintf(stderr, "volume pixel: got %08x, expected %08x\n", actual, expected);
    CHECK(close);
    return true;
}

static bool volume_texture_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    // Stage 0 PROJECT3D; the final combiner outputs t0's colour and alpha.
    s.rc = {};
    s.rc.stage_program = 2;
    s.rc.final0 = 0x08;
    s.rc.final1 = 0x1800;
    s.textures[0] = fixture_texture(VOLUME);
    s.textures[0].dimensionality = 3;
    s.textures[0].depth = 4;
    std::memset(memory(VOLUME, 4 * 4 * 4 * 4 + 4 * 4), 0x31, 4 * 4 * 4 * 4 + 4 * 4);
    // Texel (1, 2) at its centre; q = 2 divides every coordinate.
    for (auto &vertex : v) {
        vertex.tex[0][0] = 0.375f * 2; vertex.tex[0][1] = 0.625f * 2;
        vertex.tex[0][3] = 2;
    }
    volume_texel_calls = 0;
    CHECK(expect_volume_draw(renderer, s, v, 0.875f * 2, 0xffc04080u));
    CHECK(volume_texel_calls == 64);
    // Same bytes and descriptor: the decoded volume is reused.
    CHECK(expect_volume_draw(renderer, s, v, 0.125f * 2, 0xff004080u));
    CHECK(volume_texel_calls == 64);

    // W addressing: 1.125 is slice 0 wrapped, 3 mirrored, 3 clamped.
    s.textures[0].addr_w = 1;
    CHECK(expect_volume_draw(renderer, s, v, 1.125f * 2, 0xff004080u));
    s.textures[0].addr_w = 2;
    CHECK(expect_volume_draw(renderer, s, v, 1.125f * 2, 0xffc04080u));
    s.textures[0].addr_w = 3;
    CHECK(expect_volume_draw(renderer, s, v, 1.125f * 2, 0xffc04080u));
    // Black and white borders come from the sampler.
    s.textures[0].addr_w = 4; s.textures[0].border_color = 0xff000000u;
    CHECK(expect_volume_draw(renderer, s, v, 1.125f * 2, 0xff000000u));
    s.textures[0].border_color = 0xffffffffu;
    CHECK(expect_volume_draw(renderer, s, v, 1.125f * 2, 0xffffffffu));
    s.textures[0].addr_w = 3; s.textures[0].border_color = 0;

    // Linear filtering blends neighbouring slices, as the CPU's eight taps do.
    s.textures[0].filter = 0x02020000;
    CHECK(expect_volume_draw(renderer, s, v, 0.5f * 2, 0xff604080u, 1));
    s.textures[0].filter = 0x01010000;

    // Mipmapped: every level keeps its own depth (4, 2, 1).
    s.textures[0].offset = VOLUME + 0x400;
    s.textures[0].levels = 3;
    s.textures[0].filter = 0x01030000;
    std::memset(memory(VOLUME + 0x400, 0x200), 0x42, 0x200);
    volume_texel_calls = 0; volume_level_depths = 0;
    CHECK(expect_volume_draw(renderer, s, v, 0.875f * 2, 0xffc04080u));
    CHECK(volume_texel_calls == 64 + 8 + 1);
    CHECK(volume_level_depths == ((1u << 4) | (1u << 2) | (1u << 1)));
    return true;
}

static unsigned failing_texel_calls;

static int failing_texel(const Nv2aGpuTexture *t, uint32_t face,
                         uint32_t x, uint32_t y, uint32_t z, uint32_t *argb)
{
    if (++failing_texel_calls == 17) return 0;
    return fixture_texel(t, face, x, y, z, argb);
}

static bool texture_decline_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    s.rc.stage_program = 0x02621;
    s.rc.other_stage_input = 0x11;
    s.rc.final0 = 10; s.rc.final1 = 0x1a00;
    uint8_t before[80 * 12];
    std::memcpy(before, memory(COLOR, sizeof(before)), sizeof(before));
    uint64_t submissions = submitted(renderer);
    uint64_t commands = ma2_metal_test_command_count(renderer);
    std::memset(fixture_texel_calls, 0, sizeof(fixture_texel_calls));
#define DECLINE_TEXTURE(...) do { Nv2aGpuState bad = s; __VA_ARGS__; \
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, fixture_texel)); } while (0)
    DECLINE_TEXTURE(bad.rc.stage_program = 1 | (8u << 5));
    CHECK(fixture_texel_calls[1] == 0);
    DECLINE_TEXTURE(bad.textures[0].valid = 0);
    DECLINE_TEXTURE(bad.textures[0].width = 0);
    DECLINE_TEXTURE(bad.textures[0].width = 4097);
    DECLINE_TEXTURE(bad.textures[0].cube = 1);
    // Volumes: only PROJECT3D, swizzled or compressed, with a sampler border.
    DECLINE_TEXTURE(bad.textures[0].dimensionality = 3; bad.textures[0].depth = 4);
    DECLINE_TEXTURE(bad.rc.stage_program = 0x02622; bad.textures[0].dimensionality = 3);
    DECLINE_TEXTURE(bad.rc.stage_program = 0x02622; bad.textures[0].dimensionality = 3;
                    bad.textures[0].depth = 4; bad.textures[0].color = 0x12;
                    bad.textures[0].pitch = 16);
    DECLINE_TEXTURE(bad.rc.stage_program = 0x02622; bad.textures[0].dimensionality = 3;
                    bad.textures[0].depth = 4; bad.textures[0].addr_w = 4;
                    bad.textures[0].border_color = 0xff123456);
    DECLINE_TEXTURE(bad.rc.stage_program = 0x02622; bad.textures[0].dimensionality = 3;
                    bad.textures[0].depth = 4096);
    DECLINE_TEXTURE(bad.textures[0].color = 0x12; bad.textures[0].pitch = 15);
    DECLINE_TEXTURE(bad.textures[0].addr_u = 4; bad.textures[0].border_color = 0xff123456;
                    bad.textures[0].filter = 0x01030000);
    // Anisotropy with a custom border: the shader's border blend assumes bilinear.
    DECLINE_TEXTURE(bad.textures[0].addr_u = 4; bad.textures[0].border_color = 0xff123456;
                    bad.textures[0].filter = 0x02020000; bad.textures[0].control0 = 0x10);
    DECLINE_TEXTURE(bad.textures[0].filter = 0x01030000; bad.textures[0].levels = 4);
    DECLINE_TEXTURE(bad.textures[2].offset = 0xfffffff0);
    DECLINE_TEXTURE(bad.alpha_test = 1; bad.alpha_func = 0x208);
    DECLINE_TEXTURE(bad.clip_max = std::numeric_limits<float>::quiet_NaN());
    DECLINE_TEXTURE(bad.rc.stage_program = 1 | (7u << 5);
                    bad.bump_matrix[1][0] = std::numeric_limits<float>::quiet_NaN());
#undef DECLINE_TEXTURE
    CHECK(!nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    v[0].tex[1][2] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    fixture_vertices(v);
    v[0].d1[0] = std::numeric_limits<float>::infinity();
    CHECK(!nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    fixture_vertices(v);
    // New guest bytes behind both stages, so neither is a cache hit.
    memory(4, 1)[0] ^= 0x5a;
    failing_texel_calls = 0;
    CHECK(!nv2a_dispatch_draw(&s, v, 3, 5, failing_texel));
    CHECK(failing_texel_calls == 17);
    memory(4, 1)[0] ^= 0x5a;
    CHECK(submitted(renderer) == submissions);
    CHECK(ma2_metal_test_command_count(renderer) == commands);
    CHECK(std::memcmp(before, memory(COLOR, sizeof(before)), sizeof(before)) == 0);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

static bool near16(uint16_t value, unsigned g, unsigned b)
{
    return std::abs((int)(value >> 8) - (int)g) <= 1 && std::abs((int)(value & 255) - (int)b) <= 1;
}

/* G8B8 (colour format 0xA) stays on the GPU: 16-bit pixels with G high and
 * B low; red and alpha are never written. Matches the D3D11 backend. */
static bool g8b8_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = state();
    s.color_va = OTHER; s.pitch = 40; s.bpp = 2; s.format = 0x12a;
    s.clip_x = 1; s.clip_y = 1; s.clip_w = 14; s.clip_h = 10;
    std::memset(memory(OTHER, 40 * 12), 0x33, 40 * 12);
    uint64_t count = submitted(renderer);

    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff123456, 0));
    CHECK(read16(OTHER, 40, 4, 3) == 0x3456u);
    CHECK(read16(OTHER, 40, 0, 3) == 0x3333u);
    CHECK(read16(OTHER, 40, 15, 3) == 0x3333u);
    CHECK(read16(OTHER, 40, 4, 11) == 0x3333u);
    CHECK(nv2a_dispatch_clear(&s, 0x20, 0xffffab00, 0));
    CHECK(read16(OTHER, 40, 4, 3) == 0xab56u);
    // Red and alpha only: nothing in a G8B8 surface changes.
    CHECK(nv2a_dispatch_clear(&s, 0x90, 0xffffffff, 0));
    CHECK(read16(OTHER, 40, 4, 3) == 0xab56u);

    Nv2aVshOutput v[3];
    make_triangle(v, 0, 1, 0.5f, 0.25f, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(near16(read16(OTHER, 40, 4, 3), 128, 64));
    CHECK(read16(OTHER, 40, 0, 3) == 0x3333u);
    CHECK(read16(OTHER, 40, 12, 9) == 0xab56u);  // inside the clip, outside the triangle

    // Blend against the stored G:B (dst alpha reads as 1).
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0xff000080, 0));
    s.blend_enable = 1; s.blend_src = 0x302; s.blend_dst = 0x303; s.blend_equation = 0x8006;
    make_triangle(v, 0, 0, 1, 0, 0.5f);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(near16(read16(OTHER, 40, 4, 3), 128, 64));
    s.blend_enable = 0;

    // Guest writes reload into the texture: blue-only draw keeps the guest's G.
    uint8_t *pixel = memory(OTHER, 40 * 12) + 3 * 40 + 4 * 2;
    uint16_t guest = 0x12ff;
    std::memcpy(pixel, &guest, 2);
    s.color_mask = 0x00000001u;
    make_triangle(v, 0, 1, 1, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read16(OTHER, 40, 4, 3) == 0x1200u);

    CHECK(submitted(renderer) > count);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

/* Render to texture: a linear texture that is exactly a resident colour
 * surface is copied on the GPU, with no write-back wait and no texel
 * decode (the texel callback fails if it is ever called). */
static bool render_to_texture_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState target = state();
    target.color_va = OTHER; target.pitch = 16; target.bpp = 4; target.format = 0x128;
    target.clip_x = 0; target.clip_y = 0; target.clip_w = 4; target.clip_h = 4;
    CHECK(nv2a_dispatch_clear(&target, 0xf0, 0x80402010, 0));

    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    s.use_rc = 0; s.textured = 1; s.legacy = 1;
    s.textures[0] = fixture_texture(1);
    s.textures[0].offset = OTHER; s.textures[0].pitch = 16; s.textures[0].color = 0x12;
    for (auto &vertex : v) {
        vertex.tex[0][0] = vertex.tex[0][1] = 1;
        vertex.tex[0][3] = 1;
    }
    CHECK(expect_texture_draw(renderer, s, v, failing_texel, 0x80402010u));
    s.textures[0].color = 0x1E;
    CHECK(expect_texture_draw(renderer, s, v, failing_texel, 0xff402010u));
    // New contents reach the next sample (the copy follows the surface).
    CHECK(nv2a_dispatch_clear(&target, 0xf0, 0x11223344, 0));
    s.textures[0].color = 0x12;
    CHECK(expect_texture_draw(renderer, s, v, failing_texel, 0x11223344u));

    target.color_va = DEPTH2; target.pitch = 8; target.bpp = 2; target.format = 0x12a;
    CHECK(nv2a_dispatch_clear(&target, 0xf0, 0xff123456, 0));
    s.textures[0].offset = DEPTH2; s.textures[0].pitch = 8; s.textures[0].color = 0x17;
    CHECK(expect_texture_draw(renderer, s, v, failing_texel, 0xff003456u));

    // A Z24S8 depth surface read as LIN_A8R8G8B8: the guest's z << 8 | stencil.
    Nv2aGpuState z = state();
    z.color_va = OTHER; z.pitch = 16; z.depth_va = DEPTH; z.depth_pitch = 16; z.format = 0x128;
    z.clip_x = 0; z.clip_y = 0; z.clip_w = 4; z.clip_h = 4; z.stencil_clear = 0x5a;
    s.textures[0].offset = DEPTH; s.textures[0].pitch = 16; s.textures[0].color = 0x12;
    for (uint32_t value : {12345u, 8388607u, 16777215u, 1u}) {
        CHECK(nv2a_dispatch_clear(&z, 3, 0, (float)value));
        CHECK(expect_texture_draw(renderer, s, v, failing_texel, (value << 8) | 0x5au));
    }
    s.textures[0].color = 0x1E;
    CHECK(expect_texture_draw(renderer, s, v, failing_texel, 0xff00015au));
    CHECK(!nv2a_dispatch_failed());
    return true;
}

/* A linear A8R8G8B8 texel straight from guest RAM, without publishing
 * anything first. */
static int raw_guest_texel(const Nv2aGpuTexture *t, uint32_t, uint32_t x, uint32_t y,
                           uint32_t, uint32_t *argb)
{
    const void *texel = xbox_TranslateMappedRam(t->offset + y * t->pitch + x * 4, 4);
    if (!texel || t->color != 0x12) return 0;
    std::memcpy(argb, texel, 4);
    return 1;
}

/* Surfaces of different pitch over the same memory, as MA2's downsample
 * chain uses it: each replaces the last with no GPU wait, carries the bytes
 * the last one wrote, and guest RAM ends up as the CPU would have left it. */
static bool alias_tests(Ma2MetalRenderer *renderer)
{
    const uint32_t red = 0xffff0000u, green = 0xff00ff00u, blue = 0xff0000ffu;
    Nv2aGpuState wide = state(), narrow = state();
    wide.color_va = narrow.color_va = OTHER;
    wide.pitch = 64; narrow.pitch = 32;  // 16 and 8 pixels a row
    wide.clip_x = wide.clip_y = 0; wide.clip_w = 16; wide.clip_h = 8;
    narrow.clip_x = 2; narrow.clip_y = 1; narrow.clip_w = 3; narrow.clip_h = 2;
    std::memset(memory(OTHER, 64 * 9), 0x5a, 64 * 9);
    nv2a_dispatch_sync_all();

    uint64_t waits = ma2_metal_test_wait_count(renderer);
    CHECK(nv2a_dispatch_clear(&wide, 0xf0, red, 0));
    CHECK(nv2a_dispatch_clear(&narrow, 0xf0, green, 0));
    // Back to the wide surface: it must see the narrow one's pixels.
    wide.clip_y = 7; wide.clip_h = 1;
    CHECK(nv2a_dispatch_clear(&wide, 0xf0, blue, 0));
    narrow.clip_x = 0; narrow.clip_y = 0; narrow.clip_w = 1; narrow.clip_h = 1;
    CHECK(nv2a_dispatch_clear(&narrow, 0xf0, blue, 0));
    CHECK(ma2_metal_test_wait_count(renderer) == waits);

    uint32_t expected[16 * 9];
    std::memset(expected, 0x5a, sizeof(expected));
    for (unsigned i = 0; i < 16 * 8; ++i) expected[i] = red;
    for (unsigned y = 1; y < 3; ++y)
        for (unsigned x = 2; x < 5; ++x) expected[y * 8 + x] = green;  // narrow rows
    for (unsigned x = 0; x < 16; ++x) expected[7 * 16 + x] = blue;
    expected[0] = blue;
    const uint8_t *guest = memory(OTHER, sizeof(expected));
    for (unsigned i = 0; i < 16 * 9; ++i) {
        uint32_t value;
        std::memcpy(&value, guest + i * 4, 4);
        if (value != expected[i])
            std::fprintf(stderr, "alias byte %u: %08x, expected %08x\n", i * 4, value, expected[i]);
        CHECK(value == expected[i]);
    }

    // A texture over deferred bytes reads them, not stale guest RAM: the
    // texel reader takes guest RAM as it is, without syncing.
    std::memset(memory(OTHER, 64 * 9), 0x5a, 64 * 9);
    nv2a_dispatch_sync_all();
    wide.clip_x = 0; wide.clip_y = 0; wide.clip_w = 16; wide.clip_h = 8;
    CHECK(nv2a_dispatch_clear(&wide, 0xf0, red, 0));
    narrow.clip_x = 0; narrow.clip_y = 0; narrow.clip_w = 8; narrow.clip_h = 1;
    CHECK(nv2a_dispatch_clear(&narrow, 0xf0, green, 0));  // wide's write-back deferred
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    s.use_rc = 0; s.textured = 1; s.legacy = 1;
    s.textures[0] = fixture_texture(1);
    s.textures[0].offset = OTHER + 4 * 64;  // wide's row 4, clear of narrow
    s.textures[0].pitch = 64; s.textures[0].color = 0x12;
    s.textures[0].width = 4; s.textures[0].height = 1;
    for (auto &vertex : v) {
        vertex.tex[0][0] = vertex.tex[0][1] = 0;
        vertex.tex[0][3] = 1;
    }
    // No sync before the draw: that would publish the write-back itself.
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, raw_guest_texel));
    CHECK(read32(COLOR, 80, 4, 3) == red);

    // A surface loaded over a deferred write-back starts with its bytes:
    // sample narrow's untouched texel (0, 0) through the GPU surface copy.
    std::memset(memory(OTHER, 64 * 9), 0x5a, 64 * 9);
    nv2a_dispatch_sync_all();
    CHECK(nv2a_dispatch_clear(&wide, 0xf0, red, 0));
    narrow.clip_x = 7; narrow.clip_y = 2; narrow.clip_w = 1; narrow.clip_h = 1;
    CHECK(nv2a_dispatch_clear(&narrow, 0xf0, green, 0));
    s.textures[0].offset = OTHER; s.textures[0].pitch = 32;
    s.textures[0].width = 4; s.textures[0].height = 3;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, failing_texel));
    CHECK(read32(COLOR, 80, 4, 3) == red);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

/* Byte offset of texel (x, y) in a swizzled (Morton order) surface,
 * computed independently of the runtime's swizzle helpers: x and y bits
 * interleave from bit 0, x first, while each axis still has bits. */
static uint32_t morton(uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    uint32_t out = 0, shift = 0;
    for (uint32_t bit = 1; bit < width || bit < height; bit <<= 1) {
        if (bit < width) out |= (x & bit ? 1u : 0u) << shift++;
        if (bit < height) out |= (y & bit ? 1u : 0u) << shift++;
    }
    return out * 4;
}

/* Swizzled render targets stay resident: they load from and write back to
 * guest RAM in Morton order, and a swizzled texture with the surface's
 * address and extent is copied on the GPU (the texel callback fails if it
 * is ever called). */
static bool swizzled_target_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState target = state();
    target.color_va = OTHER; target.pitch = 2048; target.bpp = 4;
    target.format = 0x02030228;  // A8R8G8B8, swizzled, 8x4
    target.clip_x = 2; target.clip_y = 1; target.clip_w = 3; target.clip_h = 2;
    auto pattern = [](uint32_t x, uint32_t y) { return 0xff000000u | x << 8 | y; };
    auto expected = [&](uint32_t x, uint32_t y) {
        if (x >= 3 && y >= 2) return 0xffff8000u;                  // the triangle
        if (x >= 2 && x < 5 && y >= 1 && y < 3) return 0x80402010u; // the clear
        return pattern(x, y);
    };
    uint8_t *ram = memory(OTHER, 8 * 4 * 4);
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 8; ++x) {
            uint32_t value = pattern(x, y);
            std::memcpy(ram + morton(x, y, 8, 4), &value, 4);
        }
    CHECK(nv2a_dispatch_clear(&target, 0xf0, 0x80402010, 0));
    target.clip_x = 0; target.clip_y = 0; target.clip_w = 8; target.clip_h = 4;
    Nv2aVshOutput v[3];
    make_triangle(v, 0, 1, 0.5f, 0, 1);  // covers x >= 3, y >= 2 of 8x4
    CHECK(nv2a_dispatch_draw(&target, v, 3, 5, nullptr));
    ram = memory(OTHER, 8 * 4 * 4);
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 8; ++x) {
            uint32_t value = 0;
            std::memcpy(&value, ram + morton(x, y, 8, 4), 4);
            if (value != expected(x, y))
                std::fprintf(stderr, "swizzled (%u,%u): got %08x, expected %08x\n",
                             x, y, value, expected(x, y));
            CHECK(value == expected(x, y));
        }

    // Depth with a swizzled colour target is not modelled: both decline.
    Nv2aGpuState depth = target;
    depth.depth_test = 1;
    CHECK(!nv2a_dispatch_draw(&depth, v, 3, 5, nullptr));
    CHECK(!nv2a_dispatch_clear(&target, 0xf3, 0, 0));

    Nv2aGpuState s = fixture_state();
    fixture_vertices(v);
    s.use_rc = 0; s.textured = 1; s.legacy = 1;
    s.textures[0] = fixture_texture(1);
    s.textures[0].offset = OTHER; s.textures[0].width = 8; s.textures[0].height = 4;
    failing_texel_calls = 0;
    for (uint32_t texel : {0u, 9u, 17u, 31u}) {
        uint32_t x = texel % 8, y = texel / 8;
        for (auto &vertex : v) {
            vertex.tex[0][0] = (x + 0.5f) / 8; vertex.tex[0][1] = (y + 0.5f) / 4;
            vertex.tex[0][3] = 1;
        }
        s.textures[0].color = 0x06;
        CHECK(expect_texture_draw(renderer, s, v, failing_texel, expected(x, y)));
        s.textures[0].color = 0x07;
        CHECK(expect_texture_draw(renderer, s, v, failing_texel, expected(x, y) | 0xff000000u));
    }
    // Contents drawn after a copy reach the next sample.
    target.clip_x = 1; target.clip_y = 1; target.clip_w = 1; target.clip_h = 1;
    CHECK(nv2a_dispatch_clear(&target, 0xf0, 0x11223344, 0));
    for (auto &vertex : v) {
        vertex.tex[0][0] = 1.5f / 8; vertex.tex[0][1] = 1.5f / 4;
    }
    s.textures[0].color = 0x06;
    CHECK(expect_texture_draw(renderer, s, v, failing_texel, 0x11223344u));
    CHECK(failing_texel_calls == 0);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

static bool unsupported_tests(Ma2MetalRenderer *renderer)
{
    Nv2aGpuState s = state();
    Nv2aVshOutput v[3];
    make_triangle(v, 0, 1, 1, 1, 1);
    uint8_t before[40 * 8];
    std::memcpy(before, memory(COLOR, sizeof(before)), sizeof(before));
    uint64_t count = submitted(renderer);
#define DECLINE(field, value) do { Nv2aGpuState bad = s; bad.field = value; \
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr)); } while (0)
    DECLINE(textured, 1);
    DECLINE(stencil_test, 1);
    DECLINE(alpha_test, 1);
    DECLINE(polygon_offset_enable, 1);
    DECLINE(format, 0x228);
    DECLINE(pitch, 39);
    DECLINE(color_va, 0xfe800000u);
    DECLINE(color_mask, 0xffffffffu);
#undef DECLINE
    Nv2aGpuState bad = s;
    bad.use_rc = 1; bad.rc.stage_program = 8;
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    bad = s;
    bad.depth_test = 1; bad.depth_va = COLOR;
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    bad.depth_va = 0xf0020000u;
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    bad.color_va = 0x00020000u; bad.depth_va = 0x08020000u;
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    bad = s; bad.blend_enable = 1; bad.blend_src = 0xdead;
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    bad = s; bad.z_clamp = 1; bad.clip_min = 1;
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    bad.clip_min = -1;
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    bad.clip_min = 0; bad.clip_max = 16777216.0f;
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    CHECK(!nv2a_dispatch_draw(&s, v, 3, 1, nullptr));  // points
    v[0].pos[0] = std::numeric_limits<float>::quiet_NaN();
    v[0].d0[0] = std::numeric_limits<float>::infinity();
    CHECK(!nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    v[0].d0[0] = 1;
    CHECK(!nv2a_dispatch_clear(&s, 0x100, 0, 0));
    bad = s; bad.format = 0x228;
    CHECK(!nv2a_dispatch_clear(&bad, 0xf0, 0, 0));
    CHECK(!nv2a_dispatch_clear(&s, 1, 0, std::numeric_limits<float>::quiet_NaN()));
    v[0].pos[0] = 3;
    uint32_t old_lo = g_xbox_image_lo, old_hi = g_xbox_image_hi;
    g_xbox_image_lo = 0x10000; g_xbox_image_hi = 0x11000;
    bad = s; bad.color_va = 0x08010000;
    CHECK(!nv2a_dispatch_clear(&bad, 0xf0, 0, 0));
    CHECK(!nv2a_dispatch_draw(&bad, v, 3, 5, nullptr));
    g_xbox_image_lo = old_lo; g_xbox_image_hi = old_hi;
    CHECK(submitted(renderer) == count);
    CHECK(std::memcmp(before, memory(COLOR, sizeof(before)), sizeof(before)) == 0);

    /* The CPU path culls a triangle whose position is not finite: handled,
     * with no GPU work. A vertex on or behind the eye plane is clipped by
     * Metal as the CPU's homogeneous clipper would, so it is not declined. */
    v[0].pos[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(submitted(renderer) == count);
    v[0].pos[0] = 3; v[0].pos[3] = 0;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    v[0].pos[3] = -1;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(!nv2a_dispatch_failed());
    return true;
}

static void pb(uint32_t method, uint32_t value)
{
    nv2a_pb_exec_method(0, method, value);
}

static void submit_program_vertices(const float vertices[3][8])
{
    std::memcpy(memory(VERTICES, sizeof(float) * 24), vertices, sizeof(float) * 24);
    pb(0x17fc, 5);
    pb(0x1810, 2u << 24);
    pb(0x17fc, 0);
}

static void submit_program_triangle(float z, float r, float g, float b, float left = 3)
{
    float vertices[3][8] = {
        {left, 2, z, 1, r, g, b, 1}, {13, 2, z, 1, r, g, b, 1},
        {left, 10, z, 1, r, g, b, 1}
    };
    submit_program_vertices(vertices);
}

/* GET_REPORT through the executor; returns the reported sample count. */
static uint32_t report_count()
{
    constexpr uint32_t offset = 0x000c0000u;
    uint32_t va = offset < xbox_ContiguousAllocatedBytes() ? 0x80000000u + offset : offset;
    std::memset(memory(va, 16), 0xff, 16);
    pb(0x17d0, offset);
    uint32_t count = 0, status = 0;
    std::memcpy(&count, memory(va, 16) + 8, 4);
    std::memcpy(&status, memory(va, 16) + 12, 4);
    return status == 0 ? count : UINT32_MAX;
}

static void setup_program()
{
    /* MOV oPos,v0; MOV oD0,v3, with identity swizzles. */
    const uint32_t position[] = {0, (1u << 21) | 0x1b, 2u << 26, (15u << 12) | (1u << 11)};
    const uint32_t diffuse[] = {0, (1u << 21) | (3u << 9) | 0x1b, 2u << 26,
                                (15u << 12) | (1u << 11) | (3u << 3) | 1u};
    nv2a_vsh_set_instruction(0, position);
    nv2a_vsh_set_instruction(1, diffuse);
    nv2a_vsh_set_start_slot(0);
    pb(0x030c, 1); pb(0x0354, 0x201); pb(0x035c, 1);
    pb(0x0358, 0x01010101); pb(0x1e94, 2);
    pb(0x1720, VERTICES); pb(0x172c, VERTICES + 16);
    pb(0x1760, 2u | (4u << 4) | (32u << 8));
    pb(0x176c, 2u | (4u << 4) | (32u << 8));
}

static bool executor_tests(Ma2MetalRenderer *renderer)
{
    pb(0x0200, (12u << 16) | 2); pb(0x0204, (10u << 16) | 1);
    pb(0x0208, 0x128); pb(0x020c, (96u << 16) | 80u);
    pb(0x0210, COLOR); pb(0x0214, DEPTH);
    pb(0x1d90, 0xff000000); pb(0x1d8c, 0xffffff5a);
    pb(0x1d94, 0xf3);
    setup_program();
    uint64_t before = submitted(renderer);
    submit_program_triangle(1000, 1, 0, 0);
    CHECK(submitted(renderer) == before + 1);
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    CHECK(read32(DEPTH, 96, 4, 3) == ((1000u << 8) | 0x5au));

    /* Alpha testing is deliberately unsupported by Metal; its software
     * fallback must see the GPU's depth and publish its own Z writes. */
    pb(0x0300, 1); pb(0x033c, 0x207); pb(0x0340, 0);
    before = submitted(renderer);
    submit_program_triangle(2000, 0, 0, 1);
    CHECK(submitted(renderer) == before);
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    submit_program_triangle(500, 0, 0, 1);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff0000ffu);
    CHECK(read32(DEPTH, 96, 4, 3) == ((500u << 8) | 0x5au));
    pb(0x0300, 0);
    submit_program_triangle(750, 0, 1, 0);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff0000ffu);
    submit_program_triangle(250, 0, 1, 0);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff00ff00u);

    pb(0x1d90, 0xff000000); pb(0x1d8c, (1000u << 8) | 0x5a); pb(0x1d94, 0xf3);
    pb(0x0354, 0x203); pb(0x0300, 1);
    submit_program_triangle(1000.4f, 1, 0, 0);
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    CHECK(read32(DEPTH, 96, 4, 3) == ((1000u << 8) | 0x5au));
    submit_program_triangle(1000.6f, 0, 0, 1);
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    pb(0x0300, 0); pb(0x0354, 0x201);

    pb(0x030c, 0); pb(0x1d90, 0xff000000); pb(0x1d94, 0xf0);
    pb(0x0300, 1);
    submit_program_triangle(0, 1, 1, 0, 4.51f);
    CHECK(read32(COLOR, 80, 4, 3) == 0xffffff00u);
    pb(0x1d94, 0xf0);
    const float bright[3][8] = {
        {3, 2, 0, 1, 2, 0, 0, 1}, {13, 2, 0, 1, 0, 0, 0, 1},
        {3, 10, 0, 1, 0, 0, 0, 1}
    };
    submit_program_vertices(bright);
    CHECK(std::abs((int)((read32(COLOR, 80, 4, 3) >> 16) & 255) - 169) <= 1);
    pb(0x1d94, 0xf0);
    pb(0x0308, 1); pb(0x03a0, 0x900); pb(0x039c, 0x404);
    submit_program_triangle(0, 1, 0, 0);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff000000u);
    pb(0x039c, 0x405);
    submit_program_triangle(0, 1, 0, 0);
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff0000u);
    pb(0x0308, 0);
    pb(0x0300, 0); pb(0x030c, 1);

    /* Visibility tests run on Metal with exact sample counts. The report
     * must equal the pixels the counted draw changed, and a draw that the
     * depth test rejects everywhere must count nothing. */
    pb(0x1d90, 0xff000000); pb(0x1d8c, 0xffffff5a); pb(0x1d94, 0xf3);
    pb(0x17c8, 0); pb(0x17cc, 1);
    before = submitted(renderer);
    submit_program_triangle(100, 1, 0, 1);
    CHECK(submitted(renderer) == before + 1);
    pb(0x17cc, 0);
    CHECK(read32(DEPTH, 96, 4, 3) == ((100u << 8) | 0x5au));
    uint32_t covered = 0;
    for (unsigned y = 0; y < 12; ++y)
        for (unsigned x = 0; x < 20; ++x)
            covered += read32(COLOR, 80, x, y) == 0xffff00ffu;
    CHECK(covered > 0);
    CHECK(report_count() == covered);
    pb(0x17c8, 0); pb(0x17cc, 1);
    submit_program_triangle(100, 0, 1, 1);
    pb(0x17cc, 0);
    CHECK(report_count() == 0);
    CHECK(read32(COLOR, 80, 4, 3) == 0xffff00ffu);
    uint32_t outside_color = read32(COLOR, 80, 6, 3);
    uint32_t outside_depth = read32(DEPTH, 96, 6, 3);
    pb(0x1d98, (5u << 16) | 3); pb(0x1d9c, (4u << 16) | 2);
    pb(0x1d90, 0xff220000); pb(0x1d8c, (600u << 8) | 0x5a);
    pb(0x1d94, 0x11);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff2200ffu);
    CHECK(read32(DEPTH, 96, 4, 3) == ((600u << 8) | 0x5au));
    CHECK(read32(COLOR, 80, 6, 3) == outside_color);
    CHECK(read32(DEPTH, 96, 6, 3) == outside_depth);
    pb(0x1d98, 639u << 16); pb(0x1d9c, 479u << 16);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

// ---------------------------------------------------------------------------
// Nothing waits once a frame: reports and presentation complete on the GPU.

/* Poll the report's status word without synchronizing: only a completion
 * handler can write it. */
static bool await_report(const uint8_t *report)
{
    for (unsigned i = 0; i < 2000; ++i) {
        uint32_t status = __atomic_load_n(reinterpret_cast<const uint32_t *>(report + 12),
                                          __ATOMIC_ACQUIRE);
        if (status == 0) return true;
        usleep(1000);
    }
    return false;
}

static bool async_report_tests(Ma2MetalRenderer *renderer)
{
    pb(0x0200, (12u << 16) | 2); pb(0x0204, (10u << 16) | 1);
    pb(0x0208, 0x128); pb(0x020c, (96u << 16) | 80u);
    pb(0x0210, COLOR); pb(0x0214, DEPTH);
    pb(0x1d90, 0xff000000); pb(0x1d8c, 0xffffff5a); pb(0x1d94, 0xf3);
    setup_program();
    constexpr uint32_t offset = 0x000c0000u;
    uint32_t va = offset < xbox_ContiguousAllocatedBytes() ? 0x80000000u + offset : offset;
    uint8_t *report = memory(va, 16);
    std::memset(report, 0xff, 16);

    // The counted draw is still on the GPU at GET_REPORT, which must not wait.
    pb(0x17c8, 0); pb(0x17cc, 1);
    submit_program_triangle(100, 1, 0, 1);
    pb(0x17cc, 0);
    uint64_t waits = ma2_metal_test_wait_count(renderer);
    pb(0x17d0, offset);
    CHECK(ma2_metal_test_wait_count(renderer) == waits);
    CHECK(await_report(report));
    uint32_t count = 0;
    std::memcpy(&count, report + 8, 4);
    uint32_t covered = 0;
    for (unsigned y = 0; y < 12; ++y)
        for (unsigned x = 0; x < 20; ++x)
            covered += read32(COLOR, 80, x, y) == 0xffff00ffu;
    CHECK(covered > 0 && count == covered);

    // A later report to the same slot, with nothing counted, must not be
    // overtaken by the earlier one still on the GPU.
    std::memset(memory(va, 16), 0xff, 16);
    pb(0x17c8, 0); pb(0x17cc, 1);
    submit_program_triangle(50, 0, 1, 0);
    pb(0x17cc, 0);
    waits = ma2_metal_test_wait_count(renderer);
    pb(0x17d0, offset);
    pb(0x17c8, 0);
    pb(0x17d0, offset);
    CHECK(ma2_metal_test_wait_count(renderer) == waits);
    CHECK(await_report(report));
    nv2a_dispatch_sync_all();
    std::memcpy(&count, report + 8, 4);
    CHECK(count == 0);

    // A flip with the GPU idle submits the frame without waiting.
    waits = ma2_metal_test_wait_count(renderer);
    pb(0x1d90, 0xff000000); pb(0x1d94, 0xf0);
    nv2a_dispatch_flip(COLOR, 80);
    CHECK(ma2_metal_test_wait_count(renderer) == waits);
    CHECK(read32(COLOR, 80, 4, 3) == 0xff000000u);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

static std::atomic<unsigned> frames_ready;
static void frame_ready() { ++frames_ready; }

static bool gpu_present_tests(Ma2MetalRenderer *renderer)
{
    void *layer = ma2_metal_test_layer(renderer, 64, 48);
    setenv("RECOMP_METAL_FINGERPRINT", "1", 1);
    CHECK(layer && ma2_metal_attach_presenter(renderer, layer, frame_ready));
    unsetenv("RECOMP_METAL_FINGERPRINT");
    constexpr uint32_t pitch = 640 * 4;
    uint32_t *guest = reinterpret_cast<uint32_t *>(memory(FRAME_RENDER, pitch * 480));
    CHECK(guest);
    for (unsigned i = 0; i < 640 * 480; ++i) guest[i] = 0xff00ff00u;
    pb(0x0200, 640u << 16); pb(0x0204, 480u << 16);
    pb(0x0208, 8); pb(0x020c, pitch); pb(0x0210, FRAME_RENDER);
    pb(0x1d90, 0xffff0000); pb(0x1d94, 0xf0);
    nv2a_pb_set_scanout(FRAME_RENDER, pitch);
    uint64_t waits = ma2_metal_test_wait_count(renderer);
    uint64_t presents = ma2_metal_test_gpu_presents(renderer);
    pb(0x0130, 0);
    CHECK(ma2_metal_test_gpu_presents(renderer) == presents + 1);
    CHECK(ma2_metal_test_wait_count(renderer) == waits);
    // The frame went to the window without coming back to guest RAM.
    CHECK(guest[240 * 640 + 320] == 0xff00ff00u);
    for (unsigned i = 0; i < 2000 && !frames_ready.load(); ++i) usleep(1000);
    CHECK(frames_ready.load() == 1);
    CHECK(ma2_metal_draw_layer(renderer, layer) == 1);
    CHECK(ma2_metal_test_layer_draws(renderer) == 1);
    CHECK(ma2_metal_test_drawn_texel(renderer, 32, 24) == 0xffff0000u);
    CHECK(ma2_metal_test_drawn_texel(renderer, 0, 0) == 0xffff0000u);
    // Nothing newer to draw.
    CHECK(ma2_metal_draw_layer(renderer, layer) == 0);

    // Several frames queued before the window draws: it shows the newest.
    for (uint32_t colour : {0xff0000ffu, 0xff00ffffu, 0xffffff00u}) {
        pb(0x1d90, colour); pb(0x1d94, 0xf0);
        pb(0x0130, 0);
    }
    CHECK(ma2_metal_test_gpu_presents(renderer) == presents + 4);
    nv2a_dispatch_sync_all();
    CHECK(ma2_metal_draw_layer(renderer, layer) == 1);
    CHECK(ma2_metal_test_drawn_texel(renderer, 32, 24) == 0xffffff00u);

    // The frame-content check: every frame so far differed from the one
    // before, and flipping again without drawing repeats the last frame.
    uint64_t hashed = 0, repeats = 0;
    for (unsigned i = 0; i < 2000 && hashed < 4; ++i) {
        CHECK(ma2_metal_test_frame_content(renderer, &hashed, &repeats));
        if (hashed < 4) usleep(1000);
    }
    CHECK(hashed == 4 && repeats == 0);
    pb(0x0130, 0);
    nv2a_dispatch_sync_all();
    for (unsigned i = 0; i < 2000 && hashed < 5; ++i) {
        CHECK(ma2_metal_test_frame_content(renderer, &hashed, &repeats));
        if (hashed < 5) usleep(1000);
    }
    CHECK(hashed == 5 && repeats == 1);
    CHECK(ma2_metal_draw_layer(renderer, layer) == 1);

    // Readback still publishes the scanout on demand.
    CHECK(read32(FRAME_RENDER, pitch, 320, 240) == 0xffffff00u);
    // read32 left the surface stale: its scanout comes from guest RAM, so
    // the CPU presenter takes this frame.
    presents = ma2_metal_test_gpu_presents(renderer);
    pb(0x0130, 0);
    CHECK(ma2_metal_test_gpu_presents(renderer) == presents);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

// ---------------------------------------------------------------------------
// Scene surfaces at the render size: 640x480 guest pixels drawn at 1920x1080
// host pixels (3 x 9/4), as pc_display_render_extent gives for a 16:9 1080p
// render size.

static bool scale_scene = true;
static void render_extent(unsigned width, unsigned height, unsigned *pixel_width,
                          unsigned *pixel_height)
{
    *pixel_width = scale_scene ? width * 3 : width;
    *pixel_height = scale_scene ? height * 9 / 4 : height;
}

/* A 640-pixel-wide scene surface over 16 rows, with a Z24S8 depth buffer. */
static Nv2aGpuState scene_state()
{
    Nv2aGpuState s = state();
    s.color_va = FRAME_RENDER; s.pitch = 640 * 4;
    s.depth_va = FRAME_SCANOUT; s.depth_pitch = 640 * 4;
    s.clip_x = 0; s.clip_y = 0; s.clip_w = 640; s.clip_h = 16;
    s.depth_test = 1; s.depth_func = 0x201; s.depth_mask = 1; s.stencil_clear = 0x5a;
    return s;
}

/* Two triangles covering guest pixels [x0, x1) x [y0, y1) exactly. */
static void make_rectangle(Nv2aVshOutput (&v)[6], float x0, float y0, float x1, float y1,
                           float z, float r, float g, float b)
{
    std::memset(v, 0, sizeof(v));
    const float xy[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y0}, {x1, y1}, {x0, y1}};
    for (unsigned i = 0; i < 6; ++i) {
        v[i].pos[0] = xy[i][0]; v[i].pos[1] = xy[i][1];
        v[i].pos[2] = z; v[i].pos[3] = 1;
        v[i].d0[0] = r; v[i].d0[1] = g; v[i].d0[2] = b; v[i].d0[3] = 1;
    }
}

static bool scaled_tests(Ma2MetalRenderer *renderer)
{
    constexpr uint32_t pitch = 640 * 4;
    const uint32_t clear = 0xff102030u, red = 0xffff0000u, green = 0xff00ff00u;
    ma2_metal_set_render_extent(renderer, render_extent);
    Nv2aGpuState s = scene_state();
    CHECK(nv2a_dispatch_clear(&s, 0xf3, clear, 16777215.0f));
    Nv2aVshOutput v[3];
    make_triangle(v, 1000, 1, 0, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    // Inside, outside, and depth (nearest sample) back in guest pixels.
    CHECK(read32(FRAME_RENDER, pitch, 4, 3) == red);
    CHECK(read32(FRAME_RENDER, pitch, 1, 3) == clear);
    CHECK(read32(FRAME_SCANOUT, pitch, 4, 3) == ((1000u << 8) | 0x5au));
    CHECK(read32(FRAME_SCANOUT, pitch, 1, 3) == 0xffffff5au);
    // Guest pixel (7, 6) straddles the hypotenuse but its centre is outside:
    // at guest resolution it would keep the clear colour. Drawn at 3 x 9/4
    // some of its host pixels are red, and the write-back averages them.
    uint32_t edge = read32(FRAME_RENDER, pitch, 7, 6);
    unsigned edge_red = (edge >> 16) & 255;
    CHECK(edge_red > 0x10 && edge_red < 0xff);
    CHECK((edge & 255) > 0 && (edge & 255) < 0x30);

    // The guest's pixels reach the scaled surface: depth rewritten in guest
    // RAM (read32 published and invalidated everything) decides the test.
    uint8_t *depth = memory(FRAME_SCANOUT, (size_t)pitch * 16);
    for (unsigned i = 0; i < 640 * 16; ++i) {
        uint32_t value = (2000u << 8) | 0x33u;
        std::memcpy(depth + i * 4, &value, 4);
    }
    uint32_t near_value = (500u << 8) | 0x44u;
    std::memcpy(depth + 3 * pitch + 4 * 4, &near_value, 4);
    make_triangle(v, 1500, 0, 1, 0, 1);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    CHECK(read32(FRAME_RENDER, pitch, 4, 3) == red);
    CHECK(read32(FRAME_RENDER, pitch, 5, 3) == green);
    CHECK(read32(FRAME_SCANOUT, pitch, 4, 3) == near_value);
    CHECK(read32(FRAME_SCANOUT, pitch, 5, 3) == ((1500u << 8) | 0x33u));
    CHECK(read32(FRAME_SCANOUT, pitch, 30, 12) == ((2000u << 8) | 0x33u));
    // Untouched colour survives the round trip through host pixels exactly.
    CHECK(read32(FRAME_RENDER, pitch, 1, 3) == clear);

    // Visibility counts guest pixels: a pixel-aligned 6x4 rectangle covers
    // 162 host pixels and counts 24.
    CHECK(nv2a_dispatch_clear(&s, 0xf3, clear, 16777215.0f));
    Nv2aVshOutput rectangle[6];
    make_rectangle(rectangle, 2, 1, 8, 5, 100, 0, 0, 1);
    nv2a_dispatch_visibility_reset();
    s.zpass_enable = 1;
    CHECK(nv2a_dispatch_draw(&s, rectangle, 6, 5, nullptr));
    s.zpass_enable = 0;
    CHECK(nv2a_dispatch_visibility_count() == 24);

    // A narrower surface over the same memory writes the scaled one back on
    // the GPU (reduced into guest bytes) and starts from those bytes.
    CHECK(nv2a_dispatch_clear(&s, 0xf0, red, 0));
    Nv2aGpuState narrow = state();
    narrow.color_va = FRAME_RENDER; narrow.pitch = 320 * 4;
    narrow.clip_x = 0; narrow.clip_y = 0; narrow.clip_w = 2; narrow.clip_h = 1;
    CHECK(nv2a_dispatch_clear(&narrow, 0xf0, green, 0));
    CHECK(read32(FRAME_RENDER, pitch, 0, 0) == green);
    CHECK(read32(FRAME_RENDER, pitch, 2, 0) == red);
    CHECK(read32(FRAME_RENDER, pitch, 400, 0) == red);
    CHECK(read32(FRAME_RENDER, pitch, 639, 15) == red);

    // Sampled as a texture, the scaled surface is copied at its host pixels.
    CHECK(nv2a_dispatch_clear(&s, 0xf0, 0x80402010u, 0));
    Nv2aGpuState t = fixture_state();
    Nv2aVshOutput tv[3];
    fixture_vertices(tv);
    t.use_rc = 0; t.textured = 1; t.legacy = 1;
    t.textures[0] = fixture_texture(1);
    t.textures[0].offset = FRAME_RENDER; t.textures[0].pitch = pitch; t.textures[0].color = 0x12;
    t.textures[0].width = 640; t.textures[0].height = 16;
    for (auto &vertex : tv) {
        vertex.tex[0][0] = vertex.tex[0][1] = 1;
        vertex.tex[0][3] = 1;
    }
    CHECK(expect_texture_draw(renderer, t, tv, failing_texel, 0x80402010u));

    // A new render size takes effect at the next flip: the surface is
    // replaced at guest resolution and keeps its pixels.
    make_triangle(v, 0, 1, 0, 0, 1);
    s.depth_test = 0;
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, nullptr));
    nv2a_dispatch_sync_all();
    scale_scene = false;
    nv2a_dispatch_flip(FRAME_RENDER, pitch);
    s.clip_x = 600; s.clip_w = 4;
    CHECK(nv2a_dispatch_clear(&s, 0xf0, green, 0));
    CHECK(read32(FRAME_RENDER, pitch, 4, 3) == red);
    CHECK(read32(FRAME_RENDER, pitch, 20, 3) == 0x80402010u);
    CHECK(read32(FRAME_RENDER, pitch, 601, 3) == green);
    scale_scene = true;
    nv2a_dispatch_flip(FRAME_RENDER, pitch);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

/* Texels equal to within 1 per channel: MetalFX may round edge texels. */
static bool near_texel(uint32_t a, uint32_t b)
{
    for (unsigned shift = 0; shift < 32; shift += 8) {
        int d = (int)((a >> shift) & 0xff) - (int)((b >> shift) & 0xff);
        if (d < -1 || d > 1) return false;
    }
    return true;
}

/* A scaled 640x480 scanout reaches the window whole, at 16:9: a 4:3 layer
 * shows it letterboxed. */
static bool scaled_present_tests(Ma2MetalRenderer *renderer)
{
    void *layer = ma2_metal_test_layer(renderer, 64, 48);
    CHECK(layer && ma2_metal_attach_presenter(renderer, layer, frame_ready));
    constexpr uint32_t pitch = 640 * 4;
    pb(0x0200, 640u << 16); pb(0x0204, 480u << 16);
    pb(0x0208, 8); pb(0x020c, pitch); pb(0x0210, FRAME_RENDER);
    pb(0x1d90, 0xff00ff00u); pb(0x1d94, 0xf0);
    nv2a_pb_set_scanout(FRAME_RENDER, pitch);
    uint64_t presents = ma2_metal_test_gpu_presents(renderer);
    pb(0x0130, 0);
    CHECK(ma2_metal_test_gpu_presents(renderer) == presents + 1);
    nv2a_dispatch_sync_all();
    CHECK(ma2_metal_draw_layer(renderer, layer) == 1);
    // 1920x1080 into 64x48: 64x36, six rows of bars above and below.
    CHECK(ma2_metal_test_drawn_texel(renderer, 32, 24) == 0xff00ff00u);
    CHECK(ma2_metal_test_drawn_texel(renderer, 32, 2) == 0xff000000u);
    CHECK(ma2_metal_test_drawn_texel(renderer, 32, 45) == 0xff000000u);
    CHECK(ma2_metal_test_drawn_texel(renderer, 0, 24) == 0xff00ff00u);
    // A downscale stretches linearly: no MetalFX.
    uint64_t upscales = 0, builds = 0;
    ma2_metal_test_upscale_counts(renderer, &upscales, &builds);
    CHECK(upscales == 0 && builds == 0);

    // 1920x1080 into a larger 2400x1600 layer goes through MetalFX: 2400x1350,
    // 125 rows of bars above and below.
    pb(0x1d90, 0xffff0000u); pb(0x1d94, 0xf0);
    pb(0x0130, 0);
    nv2a_dispatch_sync_all();
    void *large = ma2_metal_test_layer(renderer, 2400, 1600);
    CHECK(large && ma2_metal_draw_layer(renderer, large) == 1);
    ma2_metal_test_upscale_counts(renderer, &upscales, &builds);
    CHECK(upscales == 1 && builds == 1);
    CHECK(ma2_metal_test_drawn_texel(renderer, 1200, 800) == 0xffff0000u);
    CHECK(near_texel(ma2_metal_test_drawn_texel(renderer, 0, 125), 0xffff0000u));
    CHECK(near_texel(ma2_metal_test_drawn_texel(renderer, 2399, 1474), 0xffff0000u));
    CHECK(ma2_metal_test_drawn_texel(renderer, 1200, 124) == 0xff000000u);
    CHECK(ma2_metal_test_drawn_texel(renderer, 1200, 1475) == 0xff000000u);

    // The same sizes reuse the scaler; a resized layer rebuilds it.
    pb(0x1d90, 0xff0000ffu); pb(0x1d94, 0xf0);
    pb(0x0130, 0);
    nv2a_dispatch_sync_all();
    CHECK(ma2_metal_draw_layer(renderer, large) == 1);
    ma2_metal_test_upscale_counts(renderer, &upscales, &builds);
    CHECK(upscales == 2 && builds == 1);
    CHECK(ma2_metal_test_drawn_texel(renderer, 1200, 800) == 0xff0000ffu);
    pb(0x1d90, 0xff00ff00u); pb(0x1d94, 0xf0);
    pb(0x0130, 0);
    nv2a_dispatch_sync_all();
    void *wide = ma2_metal_test_layer(renderer, 3000, 1800);
    CHECK(wide && ma2_metal_draw_layer(renderer, wide) == 1);
    ma2_metal_test_upscale_counts(renderer, &upscales, &builds);
    CHECK(upscales == 3 && builds == 2);
    CHECK(ma2_metal_test_drawn_texel(renderer, 1500, 900) == 0xff00ff00u);

    // RECOMP_METAL_UPSCALE=linear: the same frame stretched linearly.
    ma2_metal_test_set_upscale(renderer, 0);
    pb(0x1d90, 0xffffff00u); pb(0x1d94, 0xf0);
    pb(0x0130, 0);
    nv2a_dispatch_sync_all();
    CHECK(ma2_metal_draw_layer(renderer, wide) == 1);
    ma2_metal_test_upscale_counts(renderer, &upscales, &builds);
    CHECK(upscales == 3 && builds == 2);
    CHECK(ma2_metal_test_drawn_texel(renderer, 1500, 900) == 0xffffff00u);
    ma2_metal_test_set_upscale(renderer, 1);

    // A guest-resolution 640x480 frame keeps the nearest path.
    scale_scene = false;
    pb(0x1d90, 0xff00ffffu); pb(0x1d94, 0xf0);
    pb(0x0130, 0);
    pb(0x1d90, 0xff00ffffu); pb(0x1d94, 0xf0);
    pb(0x0130, 0);
    nv2a_dispatch_sync_all();
    CHECK(ma2_metal_draw_layer(renderer, wide) == 1);
    ma2_metal_test_upscale_counts(renderer, &upscales, &builds);
    CHECK(upscales == 3 && builds == 2);
    // 640x480 into 3000x1800: 2400x1800, 300 columns of bars on each side.
    CHECK(ma2_metal_test_drawn_texel(renderer, 1500, 900) == 0xff00ffffu);
    CHECK(ma2_metal_test_drawn_texel(renderer, 299, 900) == 0xff000000u);
    CHECK(ma2_metal_test_drawn_texel(renderer, 300, 900) == 0xff00ffffu);

    // Frames that are not upscaled free the scaler: the next 1080p frame
    // builds it again.
    scale_scene = true;
    pb(0x1d90, 0xffff00ffu); pb(0x1d94, 0xf0);
    pb(0x0130, 0);
    pb(0x1d90, 0xffff00ffu); pb(0x1d94, 0xf0);
    pb(0x0130, 0);
    nv2a_dispatch_sync_all();
    CHECK(ma2_metal_draw_layer(renderer, wide) == 1);
    ma2_metal_test_upscale_counts(renderer, &upscales, &builds);
    CHECK(upscales == 4 && builds == 3);
    CHECK(ma2_metal_test_drawn_texel(renderer, 1500, 900) == 0xffff00ffu);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

// ---------------------------------------------------------------------------
// GPU vertex programs: the generated MSL must match the CPU interpreter.

struct Src { uint32_t mux, reg, swz, neg; };
static Src TR(uint32_t r, uint32_t swz = 0x1b, uint32_t neg = 0) { return {1, r, swz, neg}; }
static Src TV(uint32_t i, uint32_t swz = 0x1b, uint32_t neg = 0) { return {2, i, swz, neg}; }
static Src TC(uint32_t i, uint32_t swz = 0x1b, uint32_t neg = 0) { return {3, i, swz, neg}; }

/* One NV2A vertex instruction. out is an output register (0 oPos, 3 oD0),
 * written from the ILU result when out_ilu is set. */
struct Ins {
    uint32_t mac = 0, ilu = 0;
    Src a = TR(0), b = TR(0), c = TR(0);
    uint32_t temp = 0, mac_mask = 0, ilu_mask = 0;
    uint32_t out = 0, out_mask = 0, out_ilu = 0, rel = 0;
};

static void encode(const Ins &x, uint32_t w[4], bool final)
{
    uint32_t input = 0, constant = 0;
    for (const Src *src : {&x.a, &x.b, &x.c}) {
        if (src->mux == 2) input = src->reg;
        if (src->mux == 3) constant = src->reg;
    }
    uint32_t areg = x.a.mux == 1 ? x.a.reg : 0, breg = x.b.mux == 1 ? x.b.reg : 0;
    uint32_t creg = x.c.mux == 1 ? x.c.reg : 0;
    w[0] = 0;
    w[1] = x.a.swz | (x.a.neg << 8) | (input << 9) | (constant << 13) | (x.mac << 21) | (x.ilu << 25);
    w[2] = ((creg >> 2) & 3) | (x.c.swz << 2) | (x.c.neg << 10) | (x.b.mux << 11) | (breg << 13) |
           (x.b.swz << 17) | (x.b.neg << 25) | (x.a.mux << 26) | (areg << 28);
    w[3] = (final ? 1u : 0u) | (x.rel << 1) | (x.out_ilu << 2) | (x.out << 3) |
           (x.out_mask ? 1u << 11 : 0u) | (x.out_mask << 12) | (x.ilu_mask << 16) |
           (x.temp << 20) | (x.mac_mask << 24) | (x.c.mux << 28) | ((creg & 3) << 30);
}

static Ins mac_op(uint32_t mac, Src a, Src b, Src c, uint32_t temp = 2)
{
    Ins x; x.mac = mac; x.a = a; x.b = b; x.c = c; x.temp = temp; x.mac_mask = 15;
    return x;
}

static Ins ilu_op(uint32_t ilu, Src c, uint32_t temp = 2)
{
    Ins x; x.ilu = ilu; x.c = c; x.temp = temp; x.ilu_mask = 15;
    return x;
}

/* MOV oPos, v0; body; MOV R3, c31; MAD oD0, R2, c30, R3. */
static Nv2aVshProgram make_program(std::initializer_list<Ins> body)
{
    Nv2aVshProgram p{};
    Ins position = mac_op(1, TV(0), TR(0), TR(0), 0);
    position.mac_mask = 0; position.out = 0; position.out_mask = 15;
    encode(position, p.words[p.count++], false);
    for (const Ins &x : body) encode(x, p.words[p.count++], false);
    encode(mac_op(1, TC(31), TR(0), TR(0), 3), p.words[p.count++], false);
    Ins color = mac_op(4, TR(2), TC(30), TR(3), 0);
    color.mac_mask = 0; color.out = 3; color.out_mask = 15;
    encode(color, p.words[p.count++], true);
    return p;
}

constexpr uint32_t kProgramPitch = 256, kProgramWidth = 64, kProgramHeight = 48;

static Nv2aGpuState program_state()
{
    Nv2aGpuState s{};
    s.color_va = OTHER; s.pitch = kProgramPitch; s.bpp = 4; s.format = 0x128;
    s.clip_w = kProgramWidth; s.clip_h = kProgramHeight;
    s.color_mask = 0x01010101; s.depth_func = 0x201;
    s.front_face = 0x900; s.cull_face = 0x405;
    return s;
}

static std::vector<uint32_t> program_pixels()
{
    std::vector<uint32_t> pixels(kProgramWidth * kProgramHeight);
    const uint8_t *base = memory(OTHER, kProgramPitch * kProgramHeight);
    for (uint32_t y = 0; y < kProgramHeight; ++y)
        std::memcpy(&pixels[y * kProgramWidth], base + y * kProgramPitch, kProgramWidth * 4);
    return pixels;
}

static void program_inputs(Nv2aGpuRawVertex (&raw)[4])
{
    const float inf = std::numeric_limits<float>::infinity();
    const float pos[4][2] = {{2, 2}, {60, 2}, {2, 45}, {60, 45}};
    const float v3[4][4] = {{0.8f, 0.2f, -0.5f, 2.0f}, {0.0f, 1.5f, 0.25f, -1.0f},
                            {-0.6f, 0.0f, 3.0f, 0.5f}, {2.5f, -0.3f, 0.0f, 0.0f}};
    const float v9[4][4] = {{1.0f, 0.5f, -2.0f, 2.0f}, {-1.5f, 0.75f, 0.5f, -3.0f},
                            {0.3f, -0.25f, 1.0f, 0.5f}, {4.0f, 0.0f, -1.0f, 130.0f}};
    std::memset(raw, 0, sizeof(raw));
    for (unsigned i = 0; i < 4; ++i) {
        raw[i].attributes[0][0] = pos[i][0]; raw[i].attributes[0][1] = pos[i][1];
        raw[i].attributes[0][2] = 0; raw[i].attributes[0][3] = 1;
        std::memcpy(raw[i].attributes[3], v3[i], 16);
        std::memcpy(raw[i].attributes[9], v9[i], 16);
        // Only multiplied by zero: the NV2A multiplier gives 0, not NaN.
        const float v10[4] = {1.0f, inf, -1.0f, 0.5f};
        std::memcpy(raw[i].attributes[10], v10, 16);
    }
}

static void program_constants(float (&c)[NV2A_VSH_CONSTANTS][4])
{
    std::memset(c, 0, sizeof(c));
    auto set = [&](unsigned i, float x, float y, float z, float w) {
        c[i][0] = x; c[i][1] = y; c[i][2] = z; c[i][3] = w;
    };
    set(10, 0.5f, 0.0f, -2.0f, 3.0f);
    set(11, 0.25f, 0.5f, -0.75f, 1.0f);
    for (unsigned i = 17; i < 26; ++i) set(i, 0.1f * (i - 16), 0.9f - 0.1f * (i - 16), 0.05f * i, 1);
    set(30, 0.2f, 0.2f, 0.2f, 0.1f);
    set(31, 0.5f, 0.5f, 0.5f, 0.6f);
}

/* Draw one program through the GPU path and through the CPU interpreter
 * (nv2a_vsh_evaluate, then the transformed-vertex path); every pixel must
 * agree to within one unit of rounding. */
static bool program_parity(Ma2MetalRenderer *renderer, const char *name, const Nv2aVshProgram &p,
                           bool expect_gpu = true, const Nv2aGpuState *state = nullptr)
{
    Nv2aGpuState s = state ? *state : program_state();
    Nv2aGpuRawVertex raw[4];
    program_inputs(raw);
    float constants[NV2A_VSH_CONSTANTS][4];
    program_constants(constants);
    const uint32_t indices[4] = {0, 1, 2, 3};

    std::memset(memory(OTHER, kProgramPitch * kProgramHeight), 0, kProgramPitch * kProgramHeight);
    uint64_t before = ma2_metal_test_program_draws(renderer);
    int gpu = nv2a_dispatch_draw_program_indexed(&s, raw, 4, indices, 4, 6, nullptr, &p,
                                                 constants, s.fog_enable, s.fog_mode, s.fog_params);
    if (!expect_gpu) {
        if (gpu || ma2_metal_test_program_draws(renderer) != before) {
            std::fprintf(stderr, "FAIL %s: expected the CPU to keep this program\n", name);
            return false;
        }
        return true;
    }
    if (!gpu || ma2_metal_test_program_draws(renderer) != before + 1) {
        std::fprintf(stderr, "FAIL %s: GPU program draw declined\n", name);
        return false;
    }
    std::vector<uint32_t> on_gpu = program_pixels();

    std::memset(memory(OTHER, kProgramPitch * kProgramHeight), 0, kProgramPitch * kProgramHeight);
    Nv2aVshOutput out[4];
    for (unsigned i = 0; i < 4; ++i)
        CHECK(nv2a_vsh_evaluate(&p, constants, raw[i].attributes, &out[i]));
    CHECK(nv2a_dispatch_draw(&s, out, 4, 6, nullptr));
    std::vector<uint32_t> on_cpu = program_pixels();

    unsigned covered = 0, worst = 0;
    for (size_t i = 0; i < on_gpu.size(); ++i) {
        covered += on_cpu[i] != 0;
        for (unsigned shift = 0; shift < 32; shift += 8) {
            int a = (int)((on_gpu[i] >> shift) & 255), b = (int)((on_cpu[i] >> shift) & 255);
            worst = std::max(worst, (unsigned)std::abs(a - b));
        }
    }
    if (covered < 1000 || worst > 1) {
        std::fprintf(stderr, "FAIL %s: covered=%u worst channel difference=%u\n", name, covered, worst);
        return false;
    }
    return true;
}

static bool vertex_program_tests(Ma2MetalRenderer *renderer)
{
    ma2_metal_test_sync_programs(renderer, 1);
    struct Case { const char *name; Nv2aVshProgram program; };
    Ins paired = mac_op(2, TV(3), TC(10), TR(0));
    paired.ilu = 2; paired.c = TC(10, 0x00); paired.ilu_mask = 8;  // rcp c10.x -> R1.x
    Ins relative = mac_op(1, TC(20), TR(0), TR(0));
    relative.rel = 1;
    Ins arl = mac_op(13, TV(9), TR(0), TR(0), 0);
    arl.mac_mask = 0;
    const Case cases[] = {
        {"mov swizzle negate", make_program({mac_op(1, TV(3, 0xe4, 1), TR(0), TR(0))})},
        {"mul", make_program({mac_op(2, TV(3), TC(10), TR(0))})},
        {"mul zero guard", make_program({mac_op(2, TV(10), TC(10), TR(0))})},
        {"add", make_program({mac_op(3, TV(3), TR(0), TC(11))})},
        {"mad", make_program({mac_op(1, TV(9), TR(0), TR(0), 1), mac_op(4, TV(3), TC(10), TR(1))})},
        {"dp3", make_program({mac_op(5, TV(3), TC(11), TR(0))})},
        {"dph", make_program({mac_op(6, TV(3), TC(11), TR(0))})},
        {"dp4", make_program({mac_op(7, TV(3), TC(11), TR(0))})},
        {"dst", make_program({mac_op(1, TV(9), TR(0), TR(0), 1), mac_op(8, TV(3), TR(1), TR(0))})},
        {"min", make_program({mac_op(9, TV(3), TC(11), TR(0))})},
        {"max", make_program({mac_op(10, TV(3), TC(11), TR(0))})},
        {"slt", make_program({mac_op(11, TV(3), TC(11), TR(0))})},
        {"sge", make_program({mac_op(12, TV(3), TC(11), TR(0))})},
        {"arl relative", make_program({arl, relative})},
        {"rcp", make_program({ilu_op(2, TV(9))})},
        {"rcc", make_program({ilu_op(3, TV(9))})},
        {"rsq", make_program({ilu_op(4, TV(9))})},
        {"exp", make_program({ilu_op(5, TV(9))})},
        {"log", make_program({ilu_op(6, TV(9))})},
        {"lit", make_program({ilu_op(7, TV(9))})},
        {"paired mac/ilu", make_program({paired, mac_op(3, TR(2), TR(0), TR(1, 0x00))})},
    };
    for (const Case &c : cases)
        if (!program_parity(renderer, c.name, c.program)) return false;

    /* Register combiners see oD1 and the fog factor the GPU computes from
     * oFog: final = fog * oD0 + (1 - fog) * oD1, alpha from oD0. */
    Ins specular = mac_op(1, TV(9), TR(0), TR(0), 0);
    specular.mac_mask = 0; specular.out = 4; specular.out_mask = 15;
    Ins fog_out = mac_op(2, TV(9), TC(11), TR(0), 0);
    fog_out.mac_mask = 0; fog_out.out = 5; fog_out.out_mask = 4;   // oFog from the y lane
    Nv2aVshProgram fogged = make_program({mac_op(1, TV(3), TR(0), TR(0)), specular, fog_out});
    Nv2aGpuState rc = program_state();
    rc.use_rc = 1;
    rc.rc.control = 1;
    rc.rc.final0 = 0x13040500u;
    rc.rc.final1 = 0x00001400u;
    rc.fog_enable = 1;
    rc.fog_params[0] = 0.9f; rc.fog_params[1] = 0.3f;
    for (uint32_t mode : {0x2601u, 0x800u, 0x803u}) {
        rc.fog_mode = mode;
        if (!program_parity(renderer, "combiner fog", fogged, true, &rc)) return false;
    }

    // A program that writes constants with CXT_WRITE stays on the CPU.
    Nv2aVshProgram writer = make_program({mac_op(1, TV(3), TR(0), TR(0))});
    Ins store = mac_op(1, TV(3), TR(0), TR(0), 0);
    store.mac_mask = 0; store.out = 40; store.out_mask = 15;
    encode(store, writer.words[1], false);
    writer.words[1][3] &= ~(1u << 11);
    writer.context_write = 1;
    if (!program_parity(renderer, "constant writes", writer, false)) return false;

    // Asynchronous compiles decline until the program is ready.
    ma2_metal_test_sync_programs(renderer, 0);
    Nv2aVshProgram fresh = make_program({mac_op(2, TV(3), TC(11), TR(0))});
    Nv2aGpuState s = program_state();
    Nv2aGpuRawVertex raw[4];
    program_inputs(raw);
    float constants[NV2A_VSH_CONSTANTS][4];
    program_constants(constants);
    const uint32_t indices[4] = {0, 1, 2, 3};
    const float fog[2] = {0, 0};
    int accepted = 0;
    for (int tries = 0; tries < 1000 && !accepted; ++tries) {
        accepted = nv2a_dispatch_draw_program_indexed(&s, raw, 4, indices, 4, 6, nullptr, &fresh,
                                                      constants, 0, 0, fog);
        if (!accepted) usleep(10000);
    }
    CHECK(accepted);
    ma2_metal_test_sync_programs(renderer, 1);
    CHECK(program_parity(renderer, "async", fresh));

    /* A line strip around the four inputs, through the GPU program and
     * through the interpreter's transformed vertices: the same pixels. */
    Nv2aVshProgram plain = make_program({mac_op(1, TV(3), TR(0), TR(0))});
    const uint32_t outline[5] = {0, 1, 3, 2, 0};
    std::memset(memory(OTHER, kProgramPitch * kProgramHeight), 0, kProgramPitch * kProgramHeight);
    uint64_t draws = ma2_metal_test_program_draws(renderer);
    CHECK(nv2a_dispatch_draw_program_indexed(&s, raw, 4, outline, 5, 4, nullptr, &plain,
                                             constants, 0, 0, fog));
    CHECK(ma2_metal_test_program_draws(renderer) == draws + 1);
    std::vector<uint32_t> on_gpu = program_pixels();
    Nv2aVshOutput out[5];
    for (unsigned i = 0; i < 5; ++i)
        CHECK(nv2a_vsh_evaluate(&plain, constants, raw[outline[i]].attributes, &out[i]));
    std::memset(memory(OTHER, kProgramPitch * kProgramHeight), 0, kProgramPitch * kProgramHeight);
    CHECK(nv2a_dispatch_draw(&s, out, 5, 4, nullptr));
    std::vector<uint32_t> on_cpu = program_pixels();
    unsigned covered = 0, worst = 0;
    for (size_t i = 0; i < on_gpu.size(); ++i) {
        covered += on_cpu[i] != 0;
        for (unsigned shift = 0; shift < 32; shift += 8) {
            int a = (int)((on_gpu[i] >> shift) & 255), b = (int)((on_cpu[i] >> shift) & 255);
            worst = std::max(worst, (unsigned)std::abs(a - b));
        }
    }
    CHECK(covered >= 150 && covered < 300 && worst <= 1);
    CHECK(!nv2a_dispatch_failed());
    return true;
}

/* The executor's fetch_attr(), the reference for guest-buffer batches. */
static void reference_attribute(const Nv2aGpuVertexAttr &a, const float immediate[4],
                                uint32_t index, float out[4])
{
    out[0] = out[1] = out[2] = 0; out[3] = 1;
    if (!a.size) { std::memcpy(out, immediate, 16); return; }
    if (!a.offset) return;
    const uint8_t *p = static_cast<const uint8_t *>(
        xbox_TranslateMappedRam(a.offset + index * a.stride, 16));
    auto s16 = [&](unsigned i) { int16_t v; std::memcpy(&v, p + 2 * i, 2); return (float)v; };
    uint32_t word; std::memcpy(&word, p, 4);
    switch (a.type) {
    case 0:
        out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f; out[3] = p[3] / 255.0f;
        break;
    case 1: for (unsigned i = 0; i < a.size && i < 4; ++i) out[i] = s16(i) / 32767.0f; break;
    case 2: for (unsigned i = 0; i < a.size && i < 4; ++i) std::memcpy(&out[i], p + 4 * i, 4); break;
    case 4: for (unsigned i = 0; i < a.size && i < 4; ++i) out[i] = p[i] / 255.0f; break;
    case 5: for (unsigned i = 0; i < a.size && i < 4; ++i) out[i] = s16(i); break;
    case 6:
        out[0] = (float)((int32_t)(word << 21) >> 21) / 1023.0f;
        out[1] = (float)((int32_t)(word << 10) >> 21) / 1023.0f;
        out[2] = (float)((int32_t)word >> 22) / 511.0f;
        break;
    default: break;
    }
}

/* Store vertex `index` of attribute a: position x, y for attribute 0, else
 * a value derived from (index, attribute) in a's format. */
static void store_attribute(const Nv2aGpuVertexAttr &a, unsigned attribute, uint32_t index,
                            const float position[2])
{
    if (!a.size || !a.offset) return;
    uint8_t *p = static_cast<uint8_t *>(xbox_TranslateMappedRam(a.offset + index * a.stride, 16));
    for (unsigned i = 0; i < 4; ++i) {
        unsigned seed = index * 7 + attribute * 13 + i * 29;
        float f = attribute == 0 ? (i < 2 ? position[i] : i == 2 ? 0.0f : 1.0f)
                                 : (float)(seed % 17) / 8.0f - 1.0f;
        int16_t h = (int16_t)((int)(seed * 2654435761u >> 16) - 32768);
        if (a.type == 5) h = (int16_t)((int)(seed % 5) - 2);
        switch (a.type) {
        case 0: case 4: p[i] = (uint8_t)(seed * 37 + 11); break;
        case 1: case 5: if (i < a.size) std::memcpy(p + 2 * i, &h, 2); break;
        case 2: if (i < a.size) std::memcpy(p + 4 * i, &f, 4); break;
        case 6: if (!i) { uint32_t w = seed * 2246822519u; std::memcpy(p, &w, 4); } break;
        }
    }
}

/* A guest-buffer batch (draw_buffers) must draw what the same vertices
 * fetched by the CPU draw through draw_program_indexed. */
static bool fetch_parity(Ma2MetalRenderer *renderer, const char *name,
                         const Nv2aGpuVertexAttr (&attrs)[16], uint32_t first)
{
    // MOV R1, v9; MOV R4, v11; MAD R2, v3, R1, R4: one input per instruction.
    Nv2aVshProgram p = make_program({mac_op(1, TV(9), TR(0), TR(0), 1),
                                     mac_op(1, TV(11), TR(0), TR(0), 4),
                                     mac_op(4, TV(3), TR(1), TR(4))});
    float immediate[16][4];
    for (unsigned a = 0; a < 16; ++a)
        for (unsigned i = 0; i < 4; ++i) immediate[a][i] = 0.125f * (float)((a + i) % 7) - 0.25f;
    const float pos[4][2] = {{2, 2}, {60, 2}, {2, 45}, {60, 45}};
    std::memset(memory(VERTICES, 0x20000), 0, 0x20000);
    const uint32_t indices[4] = {first, first + 1, first + 2, first + 3};
    for (unsigned v = 0; v < 4; ++v)
        for (unsigned a : {0u, 3u, 9u, 11u}) store_attribute(attrs[a], a, indices[v], pos[v]);
    Nv2aGpuRawVertex raw[4];
    std::memset(raw, 0, sizeof(raw));
    for (unsigned v = 0; v < 4; ++v)
        for (unsigned a = 0; a < 16; ++a)
            reference_attribute(attrs[a], immediate[a], indices[v], raw[v].attributes[a]);
    float constants[NV2A_VSH_CONSTANTS][4];
    program_constants(constants);
    Nv2aGpuState s = program_state();
    const uint32_t local[4] = {0, 1, 2, 3};

    std::memset(memory(OTHER, kProgramPitch * kProgramHeight), 0, kProgramPitch * kProgramHeight);
    uint64_t before = ma2_metal_test_fetch_draws(renderer);
    int gpu = nv2a_dispatch_draw_buffers(&s, attrs, immediate, indices, 4, 6, nullptr, &p,
                                         constants, 0, 0, s.fog_params);
    if (!gpu || ma2_metal_test_fetch_draws(renderer) != before + 1) {
        std::fprintf(stderr, "FAIL %s: guest-buffer draw declined\n", name);
        return false;
    }
    std::vector<uint32_t> pulled = program_pixels();
    std::memset(memory(OTHER, kProgramPitch * kProgramHeight), 0, kProgramPitch * kProgramHeight);
    CHECK(nv2a_dispatch_draw_program_indexed(&s, raw, 4, local, 4, 6, nullptr, &p, constants,
                                             0, 0, s.fog_params));
    std::vector<uint32_t> fetched = program_pixels();
    unsigned covered = 0, worst = 0;
    for (size_t i = 0; i < pulled.size(); ++i) {
        covered += fetched[i] != 0;
        for (unsigned shift = 0; shift < 32; shift += 8) {
            int a = (int)((pulled[i] >> shift) & 255), b = (int)((fetched[i] >> shift) & 255);
            worst = std::max(worst, (unsigned)std::abs(a - b));
        }
    }
    if (covered < 1000 || worst > 0) {
        std::fprintf(stderr, "FAIL %s: covered=%u worst channel difference=%u\n", name, covered, worst);
        return false;
    }
    return true;
}

static bool vertex_fetch_tests(Ma2MetalRenderer *renderer)
{
    ma2_metal_test_sync_programs(renderer, 1);
    auto attr = [](uint32_t offset, uint32_t type, uint32_t size, uint32_t stride) {
        return Nv2aGpuVertexAttr{offset, type, size, stride};
    };
    {
        // Interleaved, 26-byte stride: floats and shorts at odd alignments.
        Nv2aGpuVertexAttr a[16] = {};
        a[0] = attr(VERTICES, 2, 3, 26);
        a[3] = attr(VERTICES + 12, 0, 4, 26);    // D3DCOLOR
        a[9] = attr(VERTICES + 16, 1, 3, 26);    // signed short, normalised
        a[11] = attr(VERTICES + 22, 4, 4, 26);   // unsigned byte, normalised
        CHECK(fetch_parity(renderer, "interleaved", a, 0));
        CHECK(fetch_parity(renderer, "interleaved, later vertices", a, 37));
    }
    {
        // Separate arrays pages apart; a disabled array uses its immediate value.
        Nv2aGpuVertexAttr a[16] = {};
        a[0] = attr(VERTICES + 0x100, 2, 2, 8);
        a[3] = attr(VERTICES + 0x9000, 6, 1, 4);    // packed 11:11:10 normal
        a[9] = attr(VERTICES + 0x13002, 5, 2, 6);   // signed short, as is
        CHECK(fetch_parity(renderer, "separate arrays", a, 5));
    }
    {
        // Unused components default; an array without an address reads (0, 0, 0, 1).
        Nv2aGpuVertexAttr a[16] = {};
        a[0] = attr(VERTICES, 2, 2, 16);
        a[3] = attr(VERTICES + 8, 4, 1, 16);
        a[9] = attr(0, 2, 4, 16);
        a[11] = attr(VERTICES + 9, 1, 2, 16);
        CHECK(fetch_parity(renderer, "defaults", a, 2));
    }
    {
        // Indices far apart decline; the CPU fetches the few vertices instead.
        Nv2aGpuVertexAttr a[16] = {};
        a[0] = attr(VERTICES, 2, 2, 8);
        a[3] = attr(VERTICES + 8, 0, 1, 8);
        float constants[NV2A_VSH_CONSTANTS][4];
        program_constants(constants);
        float immediate[16][4] = {};
        Nv2aGpuState s = program_state();
        Nv2aVshProgram p = make_program({mac_op(1, TV(3), TR(0), TR(0))});
        const uint32_t far[4] = {0, 1, 2, 60000};
        CHECK(!nv2a_dispatch_draw_buffers(&s, a, immediate, far, 4, 6, nullptr, &p, constants,
                                          0, 0, s.fog_params));
    }
    CHECK(!nv2a_dispatch_failed());
    return true;
}

static bool interop_failure_test(Ma2MetalRenderer *renderer, int error_fd)
{
    pb(0x0200, (12u << 16) | 2); pb(0x0204, (10u << 16) | 1);
    pb(0x0208, 0x128); pb(0x020c, (96u << 16) | 80u);
    pb(0x0210, COLOR); pb(0x0214, 0x08010000u);
    setup_program();
    pb(0x0300, 1); pb(0x033c, 0x207);
    uint8_t before[4096];
    std::memcpy(before, memory(0x10000, sizeof(before)), sizeof(before));
    g_xbox_image_lo = 0x10000; g_xbox_image_hi = 0x11000;
    uint64_t count = submitted(renderer);
    submit_program_triangle(500, 0, 0, 1);
    CHECK(submitted(renderer) == count);
    CHECK(nv2a_dispatch_failed() && nv2a_dispatch_discard_frame());
    CHECK(ma2_metal_last_error(renderer) && std::strstr(ma2_metal_last_error(renderer), "depth mapping"));
    CHECK(std::memcmp(before, memory(0x10000, sizeof(before)), sizeof(before)) == 0);
    char record[512] = {};
    ssize_t n = read(error_fd, record, sizeof(record) - 1);
    CHECK(n > 0 && std::strstr(record, "guest_metal_interop_failed"));
    return true;
}

static bool color_failure_test(Ma2MetalRenderer *renderer, int error_fd)
{
    uint8_t before[4096];
    std::memcpy(before, memory(0x10000, sizeof(before)), sizeof(before));
    g_xbox_image_lo = 0x10000; g_xbox_image_hi = 0x11000;
    pb(0x0200, (12u << 16) | 2); pb(0x0204, (10u << 16) | 1);
    pb(0x0208, 0x128); pb(0x020c, (96u << 16) | 80u);
    pb(0x0210, 0x08010000u); pb(0x1d90, 0xffabcdef);
    uint64_t count = submitted(renderer);
    pb(0x1d94, 0xf0);
    CHECK(submitted(renderer) == count);
    CHECK(nv2a_dispatch_failed() && nv2a_dispatch_discard_frame());
    CHECK(ma2_metal_last_error(renderer) && std::strstr(ma2_metal_last_error(renderer), "color mapping"));
    CHECK(std::memcmp(before, memory(0x10000, sizeof(before)), sizeof(before)) == 0);
    char record[512] = {};
    ssize_t n = read(error_fd, record, sizeof(record) - 1);
    CHECK(n > 0 && std::strstr(record, "guest_metal_interop_failed"));
    return true;
}

static bool alias_failure_test(Ma2MetalRenderer *renderer, int error_fd, bool draw)
{
    uint8_t before[96 * 12];
    std::memset(memory(COLOR, sizeof(before)), 0x37, sizeof(before));
    std::memcpy(before, memory(COLOR, sizeof(before)), sizeof(before));
    pb(0x0200, (12u << 16) | 2); pb(0x0204, (10u << 16) | 1);
    pb(0x0208, 0x128); pb(0x020c, (96u << 16) | 80u);
    pb(0x0210, COLOR); pb(0x0214, 0xf0020000u);
    uint64_t count = submitted(renderer);
    if (draw) {
        setup_program();
        submit_program_triangle(500, 1, 0, 0);
    } else {
        pb(0x1d90, 0xffabcdef); pb(0x1d8c, 0x12345678);
        pb(0x1d94, 0xf3);
    }
    CHECK(submitted(renderer) == count);
    CHECK(nv2a_dispatch_failed() && nv2a_dispatch_discard_frame());
    CHECK(ma2_metal_last_error(renderer) && std::strstr(ma2_metal_last_error(renderer), "surface overlap"));
    CHECK(std::memcmp(before, memory(COLOR, sizeof(before)), sizeof(before)) == 0);
    char record[512] = {};
    ssize_t n = read(error_fd, record, sizeof(record) - 1);
    CHECK(n > 0 && std::strstr(record, "guest_metal_interop_failed"));
    return true;
}

static bool mixed_depth_test(Ma2MetalRenderer *renderer, int error_fd, bool nonlinear_first)
{
    pb(0x0200, (12u << 16) | 2); pb(0x0204, (10u << 16) | 1);
    pb(0x020c, (96u << 16) | 80u); pb(0x0210, COLOR); pb(0x0214, DEPTH);
    std::memset(memory(DEPTH, 96 * 12), 0x45, 96 * 12);
    constexpr uint32_t linear = 0x128, swizzled = 0x04040228;
    pb(0x0208, nonlinear_first ? swizzled : linear);
    pb(0x1d8c, 0x12345678); pb(0x1d94, 1);
    CHECK(!nv2a_dispatch_failed());
    uint64_t count = submitted(renderer);
    uint8_t before[96 * 12];
    std::memcpy(before, memory(DEPTH, sizeof(before)), sizeof(before));
    pb(0x0208, nonlinear_first ? linear : swizzled);
    pb(0x1d8c, 0xabcdef12); pb(0x1d94, 1);
    CHECK(submitted(renderer) == count);
    CHECK(nv2a_dispatch_failed() && nv2a_dispatch_discard_frame());
    CHECK(ma2_metal_last_error(renderer) && std::strstr(ma2_metal_last_error(renderer), "mixed linear"));
    CHECK(std::memcmp(before, memory(DEPTH, sizeof(before)), sizeof(before)) == 0);
    char record[512] = {};
    ssize_t n = read(error_fd, record, sizeof(record) - 1);
    CHECK(n > 0 && std::strstr(record, "guest_metal_interop_failed"));
    return true;
}

static bool presenter_test()
{
    constexpr uint32_t pitch = 640 * 4;
    uint32_t *scanout = reinterpret_cast<uint32_t *>(memory(FRAME_SCANOUT, pitch * 480));
    CHECK(scanout);
    for (unsigned i = 0; i < 640 * 480; ++i) scanout[i] = 0xff00ff00u;
    CHECK(xbox_FramebufferHostOpen("Metal synthetic fixture", 64, 48));
    pb(0x0200, 640u << 16); pb(0x0204, 480u << 16);
    pb(0x0208, 8); pb(0x020c, pitch); pb(0x0210, FRAME_RENDER);
    pb(0x1d90, 0xffff0000); pb(0x1d94, 0xf0);
    CHECK(read32(FRAME_RENDER, pitch, 0, 0) == 0xffff0000u);
    nv2a_pb_set_scanout(FRAME_SCANOUT, pitch);
    pb(0x0130, 0);
    CHECK(xbox_FramebufferHostPump(10) == 1);
    SDL_Renderer *sdl = SDL_GetRenderer(static_cast<SDL_Window *>(xbox_FramebufferWindowHandle()));
    int width = 0, height = 0;
    CHECK(sdl && SDL_GetRendererOutputSize(sdl, &width, &height) == 0 && width > 0 && height > 0);
    // The output is larger than the logical 64x48 window on a HiDPI display.
    std::vector<uint32_t> pixels((size_t)width * height);
    CHECK(SDL_RenderReadPixels(sdl, nullptr, SDL_PIXELFORMAT_ARGB8888, pixels.data(), width * 4) == 0);
    std::fprintf(stderr, "output %dx%d first %08x centre %08x\n", width, height, pixels[0], pixels[(size_t)(height / 2) * width + width / 2]);
    CHECK((pixels[(size_t)(height / 2) * width + width / 2] & 0x00ffffffu) == 0x0000ff00u);
    xbox_FramebufferHostClose();
    return true;
}

static bool failure_test(Ma2MetalRenderer *renderer, Nv2aBackend &backend, int error_fd)
{
    Nv2aGpuState s = state();
    uint8_t before[40 * 8];
    uint8_t depth_before[48 * 8];
    std::memcpy(before, memory(COLOR, sizeof(before)), sizeof(before));
    std::memcpy(depth_before, memory(DEPTH, sizeof(depth_before)), sizeof(depth_before));
    ma2_metal_test_fail_next_submission(renderer);
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xffabcdef, 500));
    // Work is encoded now and fails when it is completed.
    nv2a_dispatch_sync_all();
    CHECK(nv2a_dispatch_failed() && nv2a_dispatch_discard_frame());
    CHECK(!backend.sync(backend.context));
    CHECK(ma2_metal_last_error(renderer) && std::strstr(ma2_metal_last_error(renderer), "command"));
    CHECK(std::memcmp(before, memory(COLOR, sizeof(before)), sizeof(before)) == 0);
    CHECK(std::memcmp(depth_before, memory(DEPTH, sizeof(depth_before)), sizeof(depth_before)) == 0);
    char record[512] = {};
    ssize_t n = read(error_fd, record, sizeof(record) - 1);
    CHECK(n > 0 && std::strstr(record, "guest_metal_command_failed"));
    return true;
}

static bool readback_failure_test(Ma2MetalRenderer *renderer, int error_fd)
{
    Nv2aGpuState s = state();
    s.stencil_clear = 0x5a;
    CHECK(nv2a_dispatch_clear(&s, 0xf3, 0xff334455, 1000));
    uint8_t before[40 * 8], depth_before[48 * 8];
    std::memcpy(before, memory(COLOR, sizeof(before)), sizeof(before));
    std::memcpy(depth_before, memory(DEPTH, sizeof(depth_before)), sizeof(depth_before));
    Nv2aVshOutput vertices[3];
    make_triangle(vertices, 10, 0, 1, 0, 1);
    s.depth_test = 1;
    uint64_t submissions = submitted(renderer);
    ma2_metal_test_fail_next_depth_readback(renderer);
    CHECK(nv2a_dispatch_draw(&s, vertices, 3, 5, nullptr));
    CHECK(submitted(renderer) == submissions + 1);
    CHECK(nv2a_dispatch_failed() && nv2a_dispatch_discard_frame());
    CHECK(std::memcmp(before, memory(COLOR, sizeof(before)), sizeof(before)) == 0);
    CHECK(std::memcmp(depth_before, memory(DEPTH, sizeof(depth_before)), sizeof(depth_before)) == 0);
    char record[512] = {};
    ssize_t n = read(error_fd, record, sizeof(record) - 1);
    CHECK(n > 0 && std::strstr(record, "guest_metal_command_failed"));
    return true;
}

static bool textured_failure_test(Ma2MetalRenderer *renderer, int error_fd)
{
    Nv2aGpuState s = fixture_state();
    s.rc.stage_program = 0x001e1;
    s.rc.final0 = 9; s.rc.final1 = 0x1900;
    s.depth_test = 1; s.depth_pitch = 96;
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    uint8_t before[80 * 12], depth_before[96 * 12];
    std::memcpy(before, memory(COLOR, sizeof(before)), sizeof(before));
    std::memcpy(depth_before, memory(DEPTH, sizeof(depth_before)), sizeof(depth_before));
    uint64_t submissions = submitted(renderer);
    uint64_t commands = ma2_metal_test_command_count(renderer);
    std::memset(fixture_texel_calls, 0, sizeof(fixture_texel_calls));
    ma2_metal_test_fail_next_submission(renderer);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    CHECK(submitted(renderer) == submissions + 1);
    CHECK(ma2_metal_test_command_count(renderer) == commands + 1);
    CHECK(fixture_texel_calls[1] == 16 && fixture_texel_calls[2] == 16);
    CHECK(nv2a_dispatch_failed() && nv2a_dispatch_discard_frame());
    CHECK(ma2_metal_last_error(renderer) && std::strstr(ma2_metal_last_error(renderer), "command"));
    CHECK(std::memcmp(before, memory(COLOR, sizeof(before)), sizeof(before)) == 0);
    CHECK(std::memcmp(depth_before, memory(DEPTH, sizeof(depth_before)), sizeof(depth_before)) == 0);
    CHECK(!nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    CHECK(ma2_metal_test_command_count(renderer) == commands + 1);
    char record[512] = {};
    ssize_t n = read(error_fd, record, sizeof(record) - 1);
    CHECK(n > 0 && std::strstr(record, "guest_metal_command_failed"));
    return true;
}

/* Without specialised variants, a combiner draw's generic pipeline for a
 * new vertex program builds in the background: the draw declines (the CPU
 * transforms its vertices) until the pipeline is ready, then runs on the
 * GPU and matches the interpreter. */
static bool background_pipeline_tests(Nv2aBackend &main_backend)
{
    const char *specialise = std::getenv("RECOMP_METAL_SPECIALISE");
    std::string saved = specialise ? specialise : "";
    setenv("RECOMP_METAL_SPECIALISE", "0", 1);
    setenv("RECOMP_METAL_VERTEX_PROGRAMS", "1", 1);
    Ma2MetalRenderer *renderer = ma2_metal_create(-1, -1);
    setenv("RECOMP_METAL_VERTEX_PROGRAMS", "sync", 1);
    if (specialise) setenv("RECOMP_METAL_SPECIALISE", saved.c_str(), 1);
    else unsetenv("RECOMP_METAL_SPECIALISE");
    CHECK(renderer);
    Nv2aBackend backend;
    ma2_metal_backend(renderer, &backend);
    bool ok = nv2a_backend_register(&backend) && [&]() -> bool {
        Nv2aVshProgram fresh = make_program({mac_op(2, TV(3), TC(10), TR(0))});
        Nv2aGpuState s = program_state();
        s.use_rc = 1;
        s.rc.control = 1;
        s.rc.final0 = 0x13040500u;
        s.rc.final1 = 0x00001400u;
        Nv2aGpuRawVertex raw[4];
        program_inputs(raw);
        float constants[NV2A_VSH_CONSTANTS][4];
        program_constants(constants);
        const uint32_t indices[4] = {0, 1, 2, 3};
        int accepted = 0;
        for (int tries = 0; tries < 1000 && !accepted; ++tries) {
            accepted = nv2a_dispatch_draw_program_indexed(&s, raw, 4, indices, 4, 6, nullptr, &fresh,
                                                          constants, s.fog_enable, s.fog_mode,
                                                          s.fog_params);
            if (!accepted) usleep(10000);
        }
        CHECK(accepted && !nv2a_dispatch_failed());
        CHECK(ma2_metal_test_generic_deferred(renderer) >= 1);
        ma2_metal_test_sync_programs(renderer, 1);
        CHECK(program_parity(renderer, "background generic pipeline", fresh, true, &s));
        return true;
    }();
    nv2a_dispatch_sync_all();
    if (!nv2a_backend_register(&main_backend) || !ma2_metal_destroy(renderer)) ok = false;
    return ok;
}

/* The shader cache: a renderer opening the cache a previous one saved
 * compiles that one's vertex programs and fragment variants before its
 * first draws, so even with background compiles those draws use them. A
 * damaged file is ignored and then replaced. */
static Ma2MetalRenderer *cache_renderer(const char *directory, bool sync)
{
    setenv("RECOMP_METAL_SPECIALISE", sync ? "sync" : "1", 1);
    setenv("RECOMP_METAL_VERTEX_PROGRAMS", sync ? "sync" : "1", 1);
    Ma2MetalRenderer *renderer = ma2_metal_create(-1, -1);
    Nv2aBackend backend;
    ma2_metal_backend(renderer, &backend);
    if (!renderer || !ma2_metal_open_cache(renderer, directory) ||
        !ma2_metal_test_wait_cache(renderer) || !nv2a_backend_register(&backend)) {
        std::fprintf(stderr, "FAIL cache_renderer: cannot open the cache\n");
        if (renderer) ma2_metal_destroy(renderer);
        return nullptr;
    }
    return renderer;
}

/* A combiner draw with the fixed vertex function and one with a vertex
 * program: two fragment variants, one of them needing the program. */
static bool cache_draws(Ma2MetalRenderer *renderer, const Nv2aVshProgram &program, bool expect_gpu)
{
    Nv2aGpuState s = fixture_state();
    Nv2aVshOutput v[3];
    fixture_vertices(v);
    CHECK(nv2a_dispatch_draw(&s, v, 3, 5, fixture_texel));
    Nv2aGpuState p = program_state();
    p.use_rc = 1;
    Nv2aGpuRawVertex raw[4];
    program_inputs(raw);
    float constants[NV2A_VSH_CONSTANTS][4];
    program_constants(constants);
    const uint32_t indices[4] = {0, 1, 2, 3};
    uint64_t before = ma2_metal_test_program_draws(renderer);
    int gpu = nv2a_dispatch_draw_program_indexed(&p, raw, 4, indices, 4, 6, nullptr, &program,
                                                 constants, p.fog_enable, p.fog_mode, p.fog_params);
    if (expect_gpu) CHECK(gpu && ma2_metal_test_program_draws(renderer) == before + 1);
    nv2a_dispatch_sync_all();
    return true;
}

static bool shader_cache_tests(Nv2aBackend &main_backend)
{
    const char *temp = std::getenv("TMPDIR");
    std::string pattern = std::string(temp && *temp ? temp : "/tmp") + "/ma2-shader-cache-XXXXXX";
    std::vector<char> directory(pattern.begin(), pattern.end());
    directory.push_back('\0');
    CHECK(mkdtemp(directory.data()));
    std::string file = std::string(directory.data()) + "/metal-shaders.bin";
    Nv2aVshProgram program = make_program({mac_op(2, TV(3), TC(10), TR(0))});
    uint64_t programs = 0, variants = 0;
    bool ok = [&]() -> bool {
        // First launch: everything compiles on first use, and destroy saves it.
        Ma2MetalRenderer *first = cache_renderer(directory.data(), true);
        CHECK(first);
        ma2_metal_test_cache_size(first, &programs, &variants);
        CHECK(programs == 0 && variants == 0);
        CHECK(cache_draws(first, program, true));
        CHECK(ma2_metal_test_special_draws(first) == 2 && ma2_metal_test_generic_draws(first) == 0);
        ma2_metal_test_cache_size(first, &programs, &variants);
        CHECK(programs == 1 && variants == 2);
        CHECK(nv2a_backend_register(&main_backend) && ma2_metal_destroy(first));
        struct stat status;
        CHECK(stat(file.c_str(), &status) == 0 && (status.st_mode & 0777) == 0600);

        // Next launch, compiling in the background: the cache compiled both
        // variants before the first draws, the second only after its vertex
        // program. (The program alone proves nothing here: Metal returns a
        // library this process already compiled at once.)
        Ma2MetalRenderer *second = cache_renderer(directory.data(), false);
        CHECK(second);
        ma2_metal_test_cache_size(second, &programs, &variants);
        CHECK(programs == 1 && variants == 2);
        CHECK(cache_draws(second, program, true));
        uint64_t special = ma2_metal_test_special_draws(second);
        uint64_t generic = ma2_metal_test_generic_draws(second);
        if (special != 2 || generic != 0)
            std::fprintf(stderr, "cached draws: %llu special, %llu generic\n",
                         (unsigned long long)special, (unsigned long long)generic);
        CHECK(special == 2 && generic == 0);
        CHECK(nv2a_backend_register(&main_backend) && ma2_metal_destroy(second));

        // A damaged file is ignored, then replaced by the next save.
        FILE *f = std::fopen(file.c_str(), "r+b");
        CHECK(f);
        CHECK(std::fseek(f, -1, SEEK_END) == 0);
        int last = std::fgetc(f);
        CHECK(last != EOF && std::fseek(f, -1, SEEK_END) == 0);
        std::fputc(last ^ 0x5a, f);
        CHECK(std::fclose(f) == 0);
        Ma2MetalRenderer *third = cache_renderer(directory.data(), true);
        CHECK(third);
        ma2_metal_test_cache_size(third, &programs, &variants);
        CHECK(programs == 0 && variants == 0);
        CHECK(cache_draws(third, program, true));
        CHECK(nv2a_backend_register(&main_backend) && ma2_metal_destroy(third));
        Ma2MetalRenderer *fourth = cache_renderer(directory.data(), true);
        CHECK(fourth);
        ma2_metal_test_cache_size(fourth, &programs, &variants);
        CHECK(programs == 1 && variants == 2);
        CHECK(nv2a_backend_register(&main_backend) && ma2_metal_destroy(fourth));
        return true;
    }();
    unlink(file.c_str());
    rmdir(directory.data());
    return ok;
}

int main(int argc, char **argv)
{
    int errors[2];
    if (pipe(errors) != 0) return 1;
    if (fcntl(errors[0], F_SETFL, O_NONBLOCK) != 0) return 1;
    // Deterministic: each vertex program compiles before its first draw.
    setenv("RECOMP_METAL_VERTEX_PROGRAMS", "sync", 0);
    // The guest-exact depth checks need depth rounded as NV2A stores it;
    // hardware-depth covers the default.
    bool hardware_depth = argc == 2 && std::strcmp(argv[1], "hardware-depth") == 0;
    setenv("RECOMP_METAL_DEPTH", hardware_depth ? "hardware" : "exact", hardware_depth);
    // Every shaded draw uses its specialised fragment function, compiled
    // before the draw; textures-generic runs the same checks without them.
    bool generic = argc == 2 && std::strcmp(argv[1], "textures-generic") == 0;
    setenv("RECOMP_METAL_SPECIALISE", generic ? "0" : "sync", generic);
    Ma2MetalRenderer *renderer = ma2_metal_create(-1, errors[1]);
    close(errors[1]);
    if (!renderer) { close(errors[0]); return 1; }
    Nv2aBackend backend;
    ma2_metal_backend(renderer, &backend);
    if (!nv2a_backend_register(&backend)) return 1;
    uint8_t xbe[0x1000] = {};
    uint32_t base = XBOX_BASE_ADDRESS, size = sizeof(xbe);
    std::memcpy(xbe + 0x104, &base, 4); std::memcpy(xbe + 0x108, &size, 4);
    if (!xbox_MemoryLayoutInit(xbe, sizeof(xbe))) return 1;

    bool ok, expect_failure = true;
    if (argc == 2 && std::strcmp(argv[1], "interop-failure") == 0)
        ok = interop_failure_test(renderer, errors[0]);
    else if (argc == 2 && std::strcmp(argv[1], "color-failure") == 0)
        ok = color_failure_test(renderer, errors[0]);
    else if (argc == 2 && std::strcmp(argv[1], "depth-readback-failure") == 0)
        ok = readback_failure_test(renderer, errors[0]);
    else if (argc == 2 && std::strcmp(argv[1], "textured-failure") == 0)
        ok = textured_failure_test(renderer, errors[0]);
    else if (argc == 2 && std::strcmp(argv[1], "clean-shutdown") == 0) {
        expect_failure = false;
        ok = clear_tests() && !nv2a_dispatch_failed();
    }
    else if (argc == 2 && (std::strcmp(argv[1], "textures") == 0 || generic)) {
        expect_failure = false;
        ok = texture_tests(renderer) && texture_stage_tests(renderer) &&
             texture_combiner_tests(renderer) && texture_sampler_tests(renderer) &&
             texture_decoder_tests(renderer) && texture_row_tests() &&
             textured_alpha_depth_tests(renderer) &&
             texture_decline_tests(renderer) && volume_texture_tests(renderer) &&
             render_to_texture_tests(renderer) && alias_tests(renderer) &&
             swizzled_target_tests(renderer) &&
             !nv2a_dispatch_failed();
        // The checks above ran on the path this mode selects, and only on it.
        uint64_t special = ma2_metal_test_special_draws(renderer);
        uint64_t generic_draws = ma2_metal_test_generic_draws(renderer);
        if (generic ? special != 0 || generic_draws == 0 : special == 0 || generic_draws != 0) {
            std::fprintf(stderr, "FAIL fragment variants: %llu special, %llu generic\n",
                         (unsigned long long)special, (unsigned long long)generic_draws);
            ok = false;
        }
    }
    else if (argc == 2 && std::strcmp(argv[1], "vertex-programs") == 0) {
        expect_failure = false;
        ok = vertex_program_tests(renderer) && vertex_fetch_tests(renderer) &&
             background_pipeline_tests(backend);
    }
    else if (hardware_depth) {
        expect_failure = false;
        ok = hardware_depth_tests(renderer);
    }
    else if (argc == 2 && std::strcmp(argv[1], "async") == 0) {
        expect_failure = false;
        ok = async_report_tests(renderer) && gpu_present_tests(renderer);
    }
    else if (argc == 2 && std::strcmp(argv[1], "shader-cache") == 0) {
        expect_failure = false;
        ok = shader_cache_tests(backend) && !nv2a_dispatch_failed();
    }
    else if (argc == 2 && std::strcmp(argv[1], "scaled") == 0) {
        expect_failure = false;
        ok = scaled_tests(renderer) && scaled_present_tests(renderer);
    }
    else if (argc == 2 && std::strcmp(argv[1], "alias-clear") == 0)
        ok = alias_failure_test(renderer, errors[0], false);
    else if (argc == 2 && std::strcmp(argv[1], "alias-draw") == 0)
        ok = alias_failure_test(renderer, errors[0], true);
    else if (argc == 2 && std::strcmp(argv[1], "linear-then-swizzled") == 0)
        ok = mixed_depth_test(renderer, errors[0], false);
    else if (argc == 2 && std::strcmp(argv[1], "swizzled-then-linear") == 0)
        ok = mixed_depth_test(renderer, errors[0], true);
    else
        ok = clear_tests() && stencil_tests() && draw_tests() && g8b8_tests(renderer) &&
             unsupported_tests(renderer) && line_tests(renderer) &&
             executor_tests(renderer) && presenter_test() && failure_test(renderer, backend, errors[0]);
    if (!xbox_MemoryLayoutShutdownChecked()) ok = false;
    if (!nv2a_backend_register(nullptr)) ok = false;
    if ((ma2_metal_destroy(renderer) != 0) == expect_failure) ok = false;
    close(errors[0]);
    if (!ok) return 1;
    std::puts("Metal NV2A: clear, triangles, depth interop, scanout and failures passed");
    return 0;
}
