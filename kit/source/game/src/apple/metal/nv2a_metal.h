#ifndef MA2_NV2A_METAL_H
#define MA2_NV2A_METAL_H

#include "kernel/nv2a_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Ma2MetalRenderer Ma2MetalRenderer;

/* Clears pitched A8R8G8B8/RGB565 and draws transformed triangles, including
 * supported 2D textures and register combiners, into pitched A8R8G8B8 with
 * linear Z16/Z24S8. Vertex-program batches run their program on the GPU
 * once its MSL translation has compiled (asynchronously, unless
 * RECOMP_METAL_VERTEX_PROGRAMS=sync; =0 disables it), decoding attributes
 * from guest vertex arrays on the GPU when the executor supplies them
 * (draw_buffers; RECOMP_VERTEX_PULL=0 fetches on the CPU); until then, and for
 * programs the GPU cannot run, the CPU interpreter transforms them and
 * they arrive as transformed triangles. Unsupported states decline
 * before submission; the existing software fallback retains its own limits.
 * Work is asynchronous, at most two frames ahead of the GPU: GET_REPORT is
 * written by a completion handler (RECOMP_METAL_VISIBILITY=sync waits
 * instead), and guest-RAM readback is synchronous. SDL owns the window. The
 * contract does not expose a full pitched allocation height, so optional
 * surface_info is omitted rather than reporting a clipped extent as full.
 *
 * Register before the executor starts; unregister only after it has stopped.
 * Log descriptors may be -1; otherwise they are duplicated for durable
 * errors. last_error remains valid until destroy, which returns 0 after a
 * fatal renderer/interop or descriptor-close failure. */
Ma2MetalRenderer *ma2_metal_create(int console_fd, int log_fd);
void ma2_metal_backend(Ma2MetalRenderer *, Nv2aBackend *);
const char *ma2_metal_last_error(const Ma2MetalRenderer *);
int ma2_metal_destroy(Ma2MetalRenderer *);

/* Shader cache. directory is a private per-user folder (the host's Caches
 * folder): metal-shaders.bin there lists the vertex programs and fragment
 * variants compiled so far, and every one of them starts compiling in the
 * background now, so they are usually ready before the first draw that
 * needs them. New ones are added and the file saved at most every ten
 * seconds, and at destroy. Metal's own per-app cache keeps the compiled
 * code. Returns 0 when there is no cache: RECOMP_METAL_CACHE=0, an
 * unusable directory, or nothing to compile. Call before the executor
 * starts. */
int ma2_metal_open_cache(Ma2MetalRenderer *, const char *directory);

/* Render resolution. extent gives the host pixels of a guest scene surface
 * (pc_display_render_extent's contract); it is read now and at every flip.
 * Colour surfaces at least 640 guest pixels wide, and their depth buffers,
 * are drawn at that size: guest coordinates are scaled, write-backs reduce
 * colour by averaging and depth by its nearest sample, and visibility counts
 * are reported in guest pixels. Without one every surface stays at guest
 * resolution. Call on the executor thread, or before it starts. */
void ma2_metal_set_render_extent(Ma2MetalRenderer *,
                                 void (*extent)(unsigned width, unsigned height,
                                                unsigned *pixel_width, unsigned *pixel_height));

/* Host-owned presentation. Attach on the guest thread before the executor
 * starts, with the window's CAMetalLayer and a callback that any thread may
 * call when a newer frame is ready; returns 0 (presenting through the CPU)
 * when the layer uses another device or RECOMP_METAL_PRESENT=0. draw_layer is
 * an XboxFramebufferGpuDraw for the main thread; unregister it before
 * destroy. */
int ma2_metal_attach_presenter(Ma2MetalRenderer *, void *metal_layer, void (*frame_ready)(void));
int ma2_metal_draw_layer(void *renderer, void *metal_layer);
/* Wait for every submitted command buffer and its completion handlers, which
 * write guest RAM: call after the executor stops, before guest memory goes. */
void ma2_metal_drain(Ma2MetalRenderer *);

#ifdef MA2_METAL_TESTING
void ma2_metal_test_fail_next_submission(Ma2MetalRenderer *);
void ma2_metal_test_fail_next_depth_readback(Ma2MetalRenderer *);
uint64_t ma2_metal_test_submission_count(const Ma2MetalRenderer *);
uint64_t ma2_metal_test_command_count(const Ma2MetalRenderer *);
/* Pipelines built with a fragment function that writes depth. */
uint64_t ma2_metal_test_depth_write_pipelines(const Ma2MetalRenderer *);
/* Times the CPU waited for the GPU. */
uint64_t ma2_metal_test_wait_count(const Ma2MetalRenderer *);
/* Vertex-program batches drawn by the GPU; compile mode for new programs. */
uint64_t ma2_metal_test_program_draws(const Ma2MetalRenderer *);
/* Of those, batches whose attributes the GPU decoded from guest arrays. */
uint64_t ma2_metal_test_fetch_draws(const Ma2MetalRenderer *);
void ma2_metal_test_sync_programs(Ma2MetalRenderer *, int sync);
/* Shaded draws with a specialised fragment function, and with the generic one. */
uint64_t ma2_metal_test_special_draws(const Ma2MetalRenderer *);
uint64_t ma2_metal_test_generic_draws(const Ma2MetalRenderer *);
/* Draws declined while their generic pipeline built in the background. */
uint64_t ma2_metal_test_generic_deferred(const Ma2MetalRenderer *);
/* Wait (up to 30 s) until the shader cache's compiles finish; 0 on timeout
 * or without a cache. Then the cache's lists, as the next save writes them. */
int ma2_metal_test_wait_cache(Ma2MetalRenderer *);
void ma2_metal_test_cache_size(Ma2MetalRenderer *, uint64_t *programs, uint64_t *variants);
/* An offscreen CAMetalLayer on the renderer's device, kept by the renderer. */
void *ma2_metal_test_layer(Ma2MetalRenderer *, unsigned width, unsigned height);
/* Frames copied for host presentation, and frames drawn into a layer. */
uint64_t ma2_metal_test_gpu_presents(const Ma2MetalRenderer *);
/* Frames the frame-content check hashed, and those that repeated the frame
 * before; 0 when the check is off. */
int ma2_metal_test_frame_content(Ma2MetalRenderer *, uint64_t *frames, uint64_t *repeats);
uint64_t ma2_metal_test_layer_draws(const Ma2MetalRenderer *);
/* Layer draws that went through the MetalFX scaler, and scaler (re)builds. */
void ma2_metal_test_upscale_counts(const Ma2MetalRenderer *, uint64_t *upscales, uint64_t *builds);
/* Turn MetalFX upscaling on or off, as RECOMP_METAL_UPSCALE does at attach. */
void ma2_metal_test_set_upscale(Ma2MetalRenderer *, int metalfx);
/* The texel at (x, y) of the drawable last drawn by draw_layer. */
uint32_t ma2_metal_test_drawn_texel(Ma2MetalRenderer *, unsigned x, unsigned y);
/* One texture level as a texture-cache miss decodes it (width * height * depth
 * texels): rows from guest memory when rows is set and texel is the executor's
 * decoder, else texel by texel. 0 when a texel does not decode. whole_rows,
 * if given, counts the rows decoded whole. */
int ma2_metal_test_decode_level(const Nv2aGpuTexture *, uint32_t face_offset, Nv2aGpuTexel,
                                int rows, uint32_t *out, uint32_t *whole_rows);
/* Texture-cache misses so far. */
uint64_t ma2_metal_test_texture_misses(const Ma2MetalRenderer *);
#endif

#ifdef __cplusplus
}
#endif
#endif
