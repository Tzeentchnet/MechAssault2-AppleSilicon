/* Game-side and window-side symbols the runtime kernel library calls, for the
 * runtime unit tests (tests/runtime). Nothing here is reached by the tests
 * except recomp_lookup / recomp_lookup_manual, which resolve the guest
 * functions a test registered with rt_register_guest_fn. */
#include <stdint.h>
#include <windows.h>

typedef void (*recomp_func_t)(void);

#define RT_MAX_GUEST_FNS 64
static struct { uint32_t va; recomp_func_t fn; } s_fns[RT_MAX_GUEST_FNS];
static volatile LONG s_fn_count;

void rt_register_guest_fn(uint32_t va, recomp_func_t fn)
{
    LONG i = InterlockedIncrement(&s_fn_count) - 1;
    if (i < RT_MAX_GUEST_FNS) {
        s_fns[i].fn = fn;
        MemoryBarrier();
        s_fns[i].va = va;
    }
}

recomp_func_t recomp_lookup(uint32_t va)
{
    LONG n = s_fn_count;
    for (LONG i = 0; i < n && i < RT_MAX_GUEST_FNS; i++)
        if (s_fns[i].va == va)
            return s_fns[i].fn;
    return NULL;
}

recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

/* xbox_HeapFree's XACT use-after-free probe lives in the game's generated code. */
void ma2_xact_on_free(uint32_t addr, uint32_t size) { (void)addr; (void)size; }

/* Window, video and input layers (xbox_d3d8, xbox_video, xbox_input). */
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch) { (void)fb_va; (void)pitch; }
void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars) { (void)name; (void)max_chars; }
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t a, uint32_t b) { (void)a; (void)b; }
void *xbox_FramebufferWindowHandle(void) { return NULL; }
int xbox_FramebufferWindowHardware(void) { return 0; }
unsigned long long xbox_InputTraceState(void) { return 0; }
int xbox_VideoPlayFile(const char *host_path) { (void)host_path; return 0; }
int xbox_VideoIsPlaying(void) { return 0; }

/* nv2a_texture_pack.cpp (C++, D3D11 texture packs): never reached without a device. */
void nv2a_texture_pack_frame(void) {}
void nv2a_texture_pack_device_lost(void) {}
void nv2a_texture_pack_draw(void) {}
int nv2a_texture_pack_hold(unsigned programs_pending) { (void)programs_pending; return 0; }
void *nv2a_texture_pack_view(void *d, const void *t, int texel, uint32_t stride, void *key,
                             uint32_t *levels, uint32_t *scale)
{
    (void)d; (void)t; (void)texel; (void)stride; (void)key; (void)levels; (void)scale;
    return NULL;
}
typedef struct { uint64_t hits, misses, loads, failures, cache_bytes; uint32_t quality, entries; } rt_pack_stats;
rt_pack_stats nv2a_texture_pack_stats(void) { rt_pack_stats s = {0}; return s; }
