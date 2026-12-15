#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>

#include "nv2a_metal.h"
#include "nv2a_metal_memory.h"
#include "nv2a_metal_shader.h"
#include "nv2a_metal_vsh.h"
#include "kernel/nv2a_backend_dispatch.h"
#include "d3d/d3d8_swizzle.h"

extern "C" {
#include "kernel/nv2a_texture.h"
#include "kernel/nv2a_vertex_layout.h"
}

#include <algorithm>
#include <cmath>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <numeric>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * GPU-resident NV2A renderer.
 *
 * Guest colour and depth surfaces live in Metal textures keyed by guest
 * address. Draws and clears are encoded into batched command buffers without
 * waiting; guest RAM is updated only when the executor asks for it (sync,
 * readback, present) or when a draw samples memory a resident surface has
 * written (render to texture). invalidate() marks a surface stale after the
 * CPU path writes guest RAM, and the next use reloads it. Textures are cached
 * by descriptor and content hash, and visibility tests use Metal's exact
 * sample counting. Vertex programs run on the GPU: each is translated to MSL
 * (nv2a_metal_vsh.cpp) and compiled in the background, and the CPU
 * interpreter transforms a batch only until its program is ready. Batches
 * from guest vertex arrays (draw_buffers) copy the byte ranges their indices
 * reach and the program decodes the NV2A attribute formats itself, so the
 * CPU no longer fetches vertices one by one.
 *
 * Nothing waits for the GPU once a frame. Each command buffer carries a
 * serial; a completion handler advances the watermark below which every
 * buffer has completed, and the executor retires against it: upload blocks
 * and visibility slots are reused, and deferred write-backs reach guest RAM.
 * GET_REPORT is answered by that handler, which writes the report into guest
 * RAM as the GPU would. Present copies the scanout into a host-owned texture
 * that the main thread draws into the window's CAMetalLayer, so the frame
 * never returns to guest RAM unless something reads it. At most
 * kFramesInFlight frames are queued ahead of the GPU.
 */

namespace {

constexpr uint32_t kMaxExtent = 4096;
// Metal's 2D texture limit on Apple GPUs: scaled surfaces stay within it.
constexpr uint32_t kMaxPixelExtent = 16384;
// Guest surfaces at least this wide are scene surfaces, drawn at the render
// size (as the D3D11 backend decides); narrower ones keep guest resolution.
constexpr uint32_t kSceneWidth = 640;
constexpr uint32_t kMaxVertices = 4096;
constexpr uint64_t kMaxTextureBytes = UINT64_C(64) * 1024 * 1024;
constexpr uint32_t kMaxVolumeExtent = 2048;  // Metal's 3D texture limit
constexpr size_t kUploadBlock = size_t(16) << 20;
constexpr size_t kUploadBlocksBeforeSync = 8;
constexpr uint32_t kVisibilitySlots = 4096;
// Slots are reused a half at a time, once nothing in flight still reads it.
constexpr uint32_t kVisibilityHalf = kVisibilitySlots / 2;
constexpr size_t kFramesInFlight = 2;
// Host presentation: the CPU presenter's fixed 640x480 scanout (scaled like
// any scene surface), in a few textures so the GPU, the window and a queued
// frame never share one.
constexpr uint32_t kPresentWidth = 640, kPresentHeight = 480;
constexpr int kPresentSlots = 4;
// Frame-content check: a grid of samples read from each presented frame.
constexpr uint32_t kFingerprintWidth = 128, kFingerprintHeight = 72;
constexpr uint32_t kDrawsPerCommit = 256;
constexpr uint64_t kTextureCacheBytes = UINT64_C(512) << 20;
constexpr size_t kMaxTargets = 64;
constexpr size_t kMaxPendingWrites = 32;
constexpr uint32_t kMinTargetExtent = 1024;

/* NV2A colour surface formats (NV097_SET_SURFACE_FORMAT_COLOR). G8B8 is
 * 16-bit with G in the high byte and B in the low byte. Like the D3D11
 * backend, it is mirrored in a BGRA8 texture whose red and alpha stay 0 and
 * 1 (only green and blue are ever written) and packed back on write-back. */
constexpr uint32_t kColorR5G6B5 = 3, kColorA8R8G8B8 = 8, kColorG8B8 = 0xA;

/* Colour formats a draw or a resident clear can target. */
static bool resident_color(uint32_t format) { return format == kColorA8R8G8B8 || format == kColorG8B8; }

/* Clear-mask bits (0x10 R .. 0x80 A) that land in a surface of this format. */
static uint32_t clear_color_bits(uint32_t format)
{
    return format == kColorR5G6B5 ? 0x70u : format == kColorG8B8 ? 0x60u : 0xf0u;
}

struct Surface {
    uint32_t va, pitch, bpp;
    size_t bytes;
    uint8_t *base;
};

struct Geometry {
    uint32_t width, height, x, y, w, h;
    bool swizzled = false;  // type-2 surface: Morton order, whole extent from the format
};

struct Vertex {
    float position[4];
    float color[4];
    float secondary[4];
    float fog[4];
    float tex[4][4];
};

struct Viewport {
    float width, height, depth_max, unused;
};

struct Clear {
    uint32_t width, height, color_format, depth_format;
    uint32_t mask, color, depth, stencil;
};

struct ClearValue {
    float color[4];
    float depth[4];
};

struct alignas(16) Float4 { float value[4]; };
struct alignas(16) Uint4 { uint32_t value[4]; };

struct Guest {
    Uint4 control, final_words;
    Float4 fog_color, final_c0, final_c1;
    Uint4 programs[8];
    Float4 factor0[8], factor1[8], tex_info[4];
    Uint4 texture_control;
    Float4 bump_matrix[4], bump_luminance[4], eye_vector, texture_bias, misc;
    // Border colours Metal samplers cannot express: per stage, bit 0/1 for
    // U/V in border mode and bit 2 for bilinear filtering.
    Float4 border_color[4];
    Uint4 border_mode;
};

static_assert(sizeof(Guest) == 50 * 16, "Metal Guest layout");
static_assert(sizeof(Vertex) == 8 * 16, "Metal Vertex layout");

struct TextureLevel {
    Nv2aGpuTexture descriptor;
    uint64_t bytes;
};

struct TextureUpload {
    bool sampled = false, mipmapped = false, min_linear = false, mag_linear = false;
    bool cube = false;
    bool volume = false;       // 3D: levels carry their depth
    uint32_t anisotropy = 1;   // NV2A CONTROL0 log2 max anisotropy, as D3D11 applies it
    float min_lod = 0, max_lod = 0;
    uint64_t span = 0;         // guest bytes behind every level (and face)
    uint64_t face_stride = 0;  // cube: one face with its levels, 128-byte aligned
    std::vector<TextureLevel> levels;
};

enum class Failure { Device, Shader, Resource, Pipeline, Command, Memory, Interop };

/* Why an operation stayed on the CPU path; reported with RECOMP_PERF. */
enum Decline : unsigned {
    DeclineSurface, DeclineState, DeclineStencil, DeclinePolygonOffset, DeclineAlias,
    DeclinePrimitive, DeclineVertexCount, DeclineNonFinite, DeclineBehindEye,
    DeclineTexture, DeclineTextureStage, DeclineTextureFormat, DeclineTextureDecode,
    // Vertex-program draws only: the CPU transforms the batch instead.
    DeclineProgramPending, DeclineProgramUnsupported, DeclineProgramFlat,
    // Guest-buffer batches only: the CPU fetches the attributes instead.
    DeclineFetchRange, DeclineFetchSparse,
    DeclineCount
};
const char *const kDeclineNames[DeclineCount] = {
    "surface", "state", "stencil", "polygon_offset", "alias",
    "primitive", "vertex_count", "non_finite", "clip_overflow",
    "texture", "texture_stage", "texture_format", "texture_decode",
    "program_pending", "program_unsupported", "program_flat",
    "fetch_range", "fetch_sparse"
};

/* Why the CPU waited for the GPU; reported with RECOMP_PERF. */
enum Wait : unsigned {
    WaitSync, WaitPresent, WaitReadback, WaitInvalidate, WaitVisibility,
    WaitVisibilitySlots, WaitUpload, WaitAlias, WaitTargets, WaitResize,
    WaitClear, WaitTexture, WaitFrames,
    WaitCount
};
const char *const kWaitNames[WaitCount] = {
    "sync", "present", "readback", "invalidate", "visibility",
    "visibility_slots", "upload", "alias", "targets", "resize",
    "clear", "texture", "frames"
};

/* Host pixels per guest pixel along each axis, as num/den, never below one.
 * The rasterizer decides by pixel centres, and so does everything else: host
 * pixel p belongs to guest pixel floor((p + 1/2) * den / num), so guest
 * pixel v starts at host pixel x(v) = ceil(v * num / den - 1/2). */
struct Scale {
    uint32_t num_x = 1, den_x = 1, num_y = 1, den_y = 1;
    bool unit() const { return num_x == den_x && num_y == den_y; }
    static uint32_t start(uint32_t v, uint32_t num, uint32_t den)
    {
        return (uint32_t)((2 * (uint64_t)v * num + den - 1) / (2 * (uint64_t)den));
    }
    uint32_t x(uint32_t v) const { return start(v, num_x, den_x); }
    uint32_t y(uint32_t v) const { return start(v, num_y, den_y); }
    // Exact host extent of v guest pixels, for viewports.
    double fx(uint32_t v) const { return (double)v * num_x / den_x; }
    double fy(uint32_t v) const { return (double)v * num_y / den_y; }
    // Host pixels per guest pixel, for visibility counts.
    double area() const { return (double)num_x * num_y / ((double)den_x * den_y); }
    bool operator==(const Scale &o) const
    {
        return num_x == o.num_x && den_x == o.den_x && num_y == o.num_y && den_y == o.den_y;
    }
    bool operator!=(const Scale &o) const { return !(*this == o); }
};

/* Half-open pixel rectangle; empty when nothing is pending. */
struct Rect {
    uint32_t x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0;
    bool empty() const { return x1 <= x0 || y1 <= y0; }
    void clear() { *this = Rect(); }
    void add(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
    {
        x0 = std::min(x0, x); y0 = std::min(y0, y);
        x1 = std::max(x1, x + w); y1 = std::max(y1, y + h);
    }
};

/* A guest surface mirrored by a GPU texture. width/height is the guest extent
 * the texture mirrors, at scale host pixels per guest pixel; the texture
 * itself may be larger so colour and depth attachments of one pass can share
 * dimensions. Coordinates kept here (dirty) are guest pixels. A scaled
 * texture is private: it moves to and from guest RAM through GPU resampling. */
struct Resident {
    uint32_t va = 0, pitch = 0, bpp = 0, format = 0, width = 0, height = 0;
    unsigned domain = 0;
    uint64_t offset = 0;
    size_t bytes = 0;
    bool depth = false;
    bool swizzled = false; // Morton order in guest RAM; pitch is width * bpp
    bool stale = false;   // guest RAM is newer than the texture
    Rect dirty;           // texture is newer than guest RAM here
    uint64_t serial = 0;  // unique per resident surface
    uint64_t version = 0; // bumped whenever the texture's contents change
    Scale scale;
    __strong id<MTLTexture> texture = nil;
};

/* A write-back still on the GPU: image holds the guest bytes of
 * [offset, offset + bytes) as they will be once the command buffers already
 * encoded complete. Once command buffer serial has completed, retire() copies
 * [lo, hi), the evicted surface's dirty rows, into guest RAM, oldest first. */
struct PendingWrite {
    unsigned domain = 0;
    uint64_t offset = 0, serial = 0;
    size_t bytes = 0, lo = 0, hi = 0;
    uint8_t *guest = nullptr;
    __strong id<MTLBuffer> image = nil;
};

/* An upload block; reusable once command buffer serial has completed. */
struct Upload {
    __strong id<MTLBuffer> buffer = nil;
    size_t used = 0;
    uint64_t serial = 0;
};

/* A visibility slot counting since the last reset, written by serial.
 * area: host pixels per guest pixel of the pass it counted. */
struct VisibilitySlot {
    uint32_t slot = 0;
    uint64_t serial = 0;
    double area = 1;
};

/* Samples in a slot as guest pixels: a scaled pass counts every host pixel. */
static uint64_t guest_samples(uint64_t samples, double area)
{
    return area == 1 ? samples : (uint64_t)std::llround((double)samples / area);
}

/* A GET_REPORT the GPU has not answered yet. Written into guest RAM once
 * every command buffer up to serial has completed: base (the CPU's count and
 * slots already resolved) plus the samples in slots. */
struct Report {
    uint64_t serial = 0, stamp = 0, base = 0;
    uint8_t *guest = nullptr;
    std::vector<uint32_t> slots;
    std::vector<double> areas;  // per slot
};

/* Shared with completion handlers, which run on Metal's threads. */
struct Completions {
    std::mutex lock;
    std::condition_variable done;
    uint64_t committed = 0;        // last serial committed
    uint64_t watermark = 0;        // every serial <= watermark has completed
    std::vector<uint64_t> early;   // completed above the watermark
    std::deque<Report> reports;    // by serial
    bool failed = false;
    __strong NSError *error = nil;
    __strong id<MTLBuffer> visibility = nil;
    // GPU busy time of completed buffers, overlaps counted once (RECOMP_PERF).
    double gpu_busy = 0, gpu_end = 0;
};

/* A frame on its way to the window: written by the GPU, then shown. */
struct PresentSlot {
    enum State : int { Free, Writing, Ready, Shown };
    __strong id<MTLTexture> texture = nil;
    int state = Free;
};

/* Host-owned presentation. Slots move between the executor, completion
 * handlers and the main thread under lock; the rest is main thread only. */
struct Presenter {
    std::mutex lock;
    PresentSlot slots[kPresentSlots];
    uint64_t frames = 0, ready_frame = 0;
    int ready = -1, shown = -1;
    void (*frame_ready)(void) = nullptr;
    std::atomic<uint64_t> published{0}, drawn{0};

    __strong id<MTLDevice> device = nil;
    __strong id<MTLCommandQueue> queue = nil;
    __strong id<MTLFunction> vertex = nil, fragment = nil;
    __strong id<MTLRenderPipelineState> pipeline = nil;
    MTLPixelFormat pipeline_format = MTLPixelFormatInvalid;
    __strong id<MTLSamplerState> sampler = nil, linear = nil;
    __strong id<MTLCommandBuffer> last = nil;
#ifdef MA2_METAL_TESTING
    __strong id<MTLTexture> last_drawable = nil;
#endif

    /* MetalFX spatial upscaling (RECOMP_METAL_UPSCALE=metalfx, the default):
     * a render-size frame drawn into a larger viewport is upscaled into
     * `upscaled` (the viewport's size) and drawn 1:1. The scaler and its
     * output are rebuilt when either size changes. Main thread only. */
    bool metalfx = false;
    __strong id<MTLFXSpatialScaler> scaler = nil;
    __strong id<MTLTexture> upscaled = nil;
    uint64_t scaler_builds = 0;
    std::atomic<uint64_t> upscales{0};
    /* RECOMP_PERF: GPU time of the window draws (scaler included), in ns. */
    bool timing = false;
    std::atomic<uint64_t> window_gpu_ns{0};

    /* Frame-content check (RECOMP_PERF or RECOMP_METAL_FINGERPRINT=1): after
     * each present copy a compute pass samples the frame into its slot's
     * buffer, and the completion handler hashes it, so frames whose content
     * repeats the frame before (stale frames, a frozen simulation) are
     * counted without a wait. Counts are under lock. */
    __strong id<MTLComputePipelineState> fingerprint = nil;
    __strong id<MTLBuffer> samples[kPresentSlots] = {};
    struct Content {
        uint64_t frames = 0, repeats = 0, last_frame = 0, last_hash = 0;
        uint64_t run = 0, window_run = 0;  // repeats in a row
        double run_start = 0, last_time = 0, window_run_ms = 0;
    } content;
};

/* Draws the newest frame letterboxed into the window at its own aspect, as
 * SDL's logical size does. A guest-resolution frame uses nearest filtering,
 * like SDL's default scale quality; a frame rendered at the render size is
 * fitted to the window with linear filtering, or, when it grows, upscaled by
 * MetalFX and drawn 1:1 (nearest). */
const char *const kPresentSource = R"(
#include <metal_stdlib>
using namespace metal;
struct PresentOut { float4 position [[position]]; float2 uv; };
vertex PresentOut ma2_present_vertex(uint id [[vertex_id]])
{
    float2 p = float2((id << 1) & 2, id & 2);
    PresentOut out;
    out.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    out.uv = float2(p.x, 1.0 - p.y);
    return out;
}
fragment float4 ma2_present_fragment(PresentOut in [[stage_in]],
                                     texture2d<float> frame [[texture(0)]],
                                     sampler nearest [[sampler(0)]])
{
    return float4(frame.sample(nearest, in.uv).rgb, 1.0);
}
kernel void ma2_present_fingerprint(texture2d<float, access::read> frame [[texture(0)]],
                                    device uint *samples [[buffer(0)]],
                                    uint2 id [[thread_position_in_grid]])
{
    const uint w = 128, h = 72;
    if (id.x >= w || id.y >= h) return;
    uint2 at = uint2((id.x * 2 + 1) * frame.get_width() / (w * 2),
                     (id.y * 2 + 1) * frame.get_height() / (h * 2));
    samples[id.y * w + id.x] = pack_float_to_unorm4x8(frame.read(at));
}
)";

struct CachedTexture {
    __strong id<MTLTexture> texture = nil;
    uint64_t bytes = 0, used = 0;
};

/* A sampled copy of a resident colour surface, made on the GPU, at the
 * source's scale: pixel_width x pixel_height host pixels. */
struct SurfaceCopy {
    __strong id<MTLTexture> texture = nil;
    uint64_t source = 0, version = 0;
    uint32_t offset = 0, width = 0, height = 0, pitch = 0, color = 0;
    uint32_t pixel_width = 0, pixel_height = 0;
    // Z24S8 sources: depth and stencil planes and the packed dwords.
    __strong id<MTLBuffer> depth = nil, stencil = nil, packed = nil;
};

struct ContentMemo {
    uint64_t content = 0, epoch = 0;
};

/* One guest vertex program translated to MSL. Compiles finish on Metal's
 * threads: they fill function, then publish state with release ordering. */
struct VertexProgram {
    enum State : int { Pending, Ready, Failed };
    std::atomic<int> state{Pending};
    __strong id<MTLFunction> function = nil;
    uint32_t inputs = 0;
};

struct ProgramCache {
    std::mutex lock;
    std::unordered_map<uint64_t, std::shared_ptr<VertexProgram>> entries;
    std::atomic<uint64_t> compiled{0}, failed{0};
    std::atomic<uint64_t> compile_us{0};
};

/* The Guest words a specialised fragment function bakes in as function
 * constants (kControl... in MSL), with words the draw cannot read zeroed so
 * equivalent states share one variant. */
struct FragmentSpec {
    uint32_t control[4], final_words[4], texture_control[4];
    uint32_t border_mode[4], texture_kind[4];
    uint32_t depth_clip;
    uint32_t programs[8][4];
};

/* Everything a draw pipeline is built from apart from its functions: it
 * names the pipeline, and with a FragmentSpec it is a record of the shader
 * cache. program is 1 for a generated vertex function (program_hash). */
struct PipelineRecipe {
    uint32_t depth_test, blend_enable, blend_src, blend_dst, blend_equation, color_mask;
    uint32_t cformat, depth_format, write_depth, program;
    uint64_t program_hash;
};
static_assert(sizeof(PipelineRecipe) == 48, "PipelineRecipe is stored without padding");

/* The key of a draw's generic pipeline: compared and hashed as bytes, so
 * it has no padding and is always value-initialised. */
struct PipelineKey {
    PipelineRecipe recipe;
    uint32_t shaded, reserved;
};
static_assert(sizeof(PipelineKey) == 56, "PipelineKey has no padding");

static bool operator==(const PipelineKey &a, const PipelineKey &b)
{
    return memcmp(&a, &b, sizeof(a)) == 0;
}

/* A pipeline whose fragment function is specialised for one FragmentSpec.
 * Pending while it compiles in the background; draws use the generic
 * pipeline until it is Ready. */
struct SpecialPipeline {
    enum State : int { Pending, Ready, Failed };
    std::atomic<int> state{Pending};
    __strong id<MTLRenderPipelineState> pipeline = nil;
    FragmentSpec spec = {};
    PipelineKey key = {};  // the generic pipeline's key, to rule out collisions
};

/* A generic pipeline for a generated vertex program, built in the
 * background: linking the generic combiner against a new vertex function
 * takes ~80-120 ms, a visible hitch on the pushbuffer thread. Until it is
 * ready the draw declines, and the CPU transforms its vertices for the
 * fixed vertex function, as while the program itself compiles. */
struct GenericPipeline {
    enum State : int { Pending, Ready, Failed };
    std::atomic<int> state{Pending};
    __strong id<MTLRenderPipelineState> pipeline = nil;
    __strong NSError *error = nil;
};

/* Executor-thread map; completion handlers touch only their entry and the
 * atomic counters. */
struct SpecialCache {
    std::unordered_map<uint64_t, std::shared_ptr<SpecialPipeline>> entries;
    std::atomic<uint64_t> compiled{0}, failed{0}, compile_us{0};
};

/* The shader cache (ma2_metal_open_cache): the vertex programs and fragment
 * variants compiled so far, kept on disk so a later launch compiles them
 * before its first draws. Metal's own per-app cache keeps their compiled
 * code, which makes those compiles quick; this keeps the list. The serial
 * queue owns the lists and the file. */
struct ShaderStore {
    __strong dispatch_queue_t queue = nil;
    int directory = -1;
    uint64_t shader_hash = 0;
    std::vector<std::vector<uint32_t>> programs;  // count, context_write, words
    std::unordered_set<uint64_t> program_hashes;
    std::vector<std::pair<PipelineRecipe, FragmentSpec>> variants;
    std::unordered_set<uint64_t> variant_hashes;
    bool write_failed = false;
    std::atomic<bool> dirty{false};
    std::atomic<int64_t> warming{0};  // prewarm compiles not yet finished
    ~ShaderStore()
    {
        if (directory >= 0) close(directory);
    }
};

/* Uniforms of a generated vertex function (ProgramConstants in MSL). */
struct ProgramConstants {
    Float4 c[NV2A_VSH_CONSTANTS];
    Float4 fog;
    Uint4 flags;
};
static_assert(sizeof(ProgramConstants) == (NV2A_VSH_CONSTANTS + 2) * 16, "Metal program constants");

/* How a generated vertex function finds its attributes (Fetch in MSL). */
struct Fetch {
    Uint4 mode;         // x: decode guest bytes, y: first index
    Uint4 stream[16];   // byte offset of the first index, stride, type, count
    Float4 value[16];   // attributes with count 0
};
static_assert(sizeof(Fetch) == 33 * 16, "Metal fetch layout");

static inline uint64_t rotl(uint64_t v, unsigned r) { return (v << r) | (v >> (64 - r)); }

static inline uint64_t mix64(uint64_t h)
{
    h ^= h >> 33; h *= UINT64_C(0xff51afd7ed558ccd);
    h ^= h >> 33; h *= UINT64_C(0xc4ceb9fe1a85ec53);
    return h ^ (h >> 33);
}

/* Fast non-cryptographic content hash for cache keys. */
static uint64_t hash_bytes(const void *data, size_t n, uint64_t seed)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    const uint64_t k1 = UINT64_C(0x9e3779b97f4a7c15), k2 = UINT64_C(0xc2b2ae3d27d4eb4f);
    uint64_t a = seed ^ k1, b = seed + n, c = rotl(seed, 17) ^ k2, d = ~seed;
    while (n >= 32) {
        uint64_t w[4];
        memcpy(w, p, sizeof(w));
        a = rotl(a + w[0] * k2, 31) * k1;
        b = rotl(b + w[1] * k2, 31) * k1;
        c = rotl(c + w[2] * k2, 31) * k1;
        d = rotl(d + w[3] * k2, 31) * k1;
        p += 32; n -= 32;
    }
    uint64_t h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18);
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = rotl(h ^ mix64(w), 27) * k1 + k2;
        p += 8; n -= 8;
    }
    uint64_t tail = 0;
    memcpy(&tail, p, n);
    return mix64(h ^ mix64(tail ^ (uint64_t)n));
}

struct PipelineKeyHash {
    size_t operator()(const PipelineKey &k) const
    {
        return (size_t)hash_bytes(&k, sizeof(k), 0x6d613270697065ull);
    }
};

} // namespace

struct Ma2MetalRenderer {
    __strong id<MTLDevice> device = nil;
    __strong id<MTLCommandQueue> queue = nil;
    __strong id<MTLLibrary> library = nil;
    __strong id<MTLFunction> vertex = nil;
    __strong id<MTLFunction> color = nil;
    __strong id<MTLFunction> color_depth = nil;
    __strong id<MTLFunction> shaded = nil;
    __strong id<MTLFunction> shaded_depth = nil;
    __strong id<MTLFunction> clear_vertex = nil;
    __strong id<MTLFunction> clear_color = nil;
    __strong id<MTLFunction> clear_depth = nil;
    __strong id<MTLComputePipelineState> clear = nil;
    __strong id<MTLComputePipelineState> pack_depth = nil;
    // Scaled surfaces: guest planes to host pixels and back.
    __strong id<MTLComputePipelineState> upscale_word = nil, upscale_byte = nil;
    __strong id<MTLComputePipelineState> reduce_word = nil, reduce_byte = nil, reduce_color = nil;
    std::vector<uint32_t> draw_indices;  // draw_impl's index list
    // Draw pipelines by key; clear pipelines by name.
    std::unordered_map<PipelineKey, __strong id<MTLRenderPipelineState>, PipelineKeyHash> draw_pipelines;
    std::unordered_map<PipelineKey, std::shared_ptr<GenericPipeline>, PipelineKeyHash> generic_builds;
    uint64_t generic_deferred = 0;  // draws declined while their generic pipeline builds
    __strong NSMutableDictionary<NSString *, id<MTLRenderPipelineState>> *pipelines = nil;
    std::unordered_map<uint64_t, __strong id<MTLSamplerState>> samplers;
    std::unordered_map<uint64_t, __strong id<MTLDepthStencilState>> depth_states;
    __strong id<MTLTexture> white = nil;
    __strong id<MTLTexture> white_cube = nil;
    __strong id<MTLTexture> white_volume = nil;
    __strong id<MTLSamplerState> white_sampler = nil;

    std::vector<std::unique_ptr<Resident>> surfaces;
    // Scene surfaces' scale, from render_extent (host pixels of a 640x480
    // scene surface), checked at every flip; unit without one.
    void (*render_extent)(unsigned, unsigned, unsigned *, unsigned *) = nullptr;
    Scale scene;
    uint64_t rescales = 0;

    __strong id<MTLCommandBuffer> command = nil;
    __strong id<MTLRenderCommandEncoder> encoder = nil;
    Resident *pass_color = nullptr, *pass_depth = nullptr;
    uint32_t command_draws = 0;

    // Submitted command buffers by serial; completed is the retired watermark.
    std::shared_ptr<Completions> completions;
    std::deque<uint64_t> frames;   // last serial of each frame not yet done
    uint64_t completed = 0;

    std::vector<Upload> uploads;
    size_t upload_index = 0;

    __strong id<MTLBuffer> visibility = nil;
    uint32_t visibility_next = 0;
    uint32_t visibility_checked = UINT32_MAX;  // half boundary known to be free
    uint64_t visibility_busy[2] = {};          // serial each half waits for
    int visibility_slot = -1;
    bool visibility_counting = false;
    std::vector<VisibilitySlot> visibility_pending;
    uint64_t visibility_resolved = 0;
    bool async_reports = true;
    // Round fragment depth to the guest's integer precision in the shader.
    // Off by default: a fragment function that writes depth disables early
    // depth testing and hidden-surface removal on Apple GPUs.
    bool exact_depth = false;
    uint64_t reports_async = 0;

    std::shared_ptr<Presenter> presenter;
    uint64_t gpu_presents = 0, present_fallbacks = 0;

    std::unordered_map<uint64_t, CachedTexture> textures;
    std::unordered_map<uint64_t, SurfaceCopy> surface_copies;
    uint64_t resident_ids = 0, surface_copy_blits = 0, surface_copy_hits = 0;
    std::unordered_map<uint64_t, ContentMemo> memo;
    uint64_t texture_bytes = 0, epoch = 1, texture_clock = 0;

    std::vector<PendingWrite> pending_writes;
    uint64_t submissions = 0, waits = 0, deferred_writebacks = 0, flips = 0;
    uint64_t render_passes = 0, blit_passes = 0, compute_passes = 0;
    uint64_t wait_reasons[WaitCount] = {};
    uint64_t clear_accepted = 0, clear_declined = 0;
    uint64_t draw_accepted = 0, draw_declined = 0;
    uint64_t declines[DeclineCount] = {};
    uint64_t color_loads = 0, depth_loads = 0, color_writebacks = 0, depth_writebacks = 0;
    uint64_t texture_hits = 0, texture_misses = 0;
    // Texture misses decode the executor's guest textures a row at a time;
    // RECOMP_METAL_TEXTURE_ROWS=0 calls the texel callback for every texel.
    bool row_decode = true;

    // GPU vertex programs (draw_program_indexed).
    __strong MTLCompileOptions *compile_options = nil;
    std::shared_ptr<ProgramCache> programs;
    uint64_t last_program_hash = 0;
    std::shared_ptr<VertexProgram> last_program;
    bool gpu_programs = true, sync_programs = false;
    // Specialised fragment functions: 0 off, 1 compiled in the background,
    // 2 compiled before the first draw that needs one.
    int specialise = 1;
    std::shared_ptr<SpecialCache> special;
    std::shared_ptr<ShaderStore> store;
    std::chrono::steady_clock::time_point store_saved;
    uint64_t special_draws = 0, generic_draws = 0;
    bool program_attempt = false;  // declines count as program declines
    uint64_t program_accepted = 0, program_declined = 0;
    uint64_t program_declines[DeclineCount] = {};
    // Guest-buffer batches (draw_buffers): the GPU decodes the attributes.
    uint64_t fetch_accepted = 0, fetch_bytes = 0;
    // A declined guest-buffer batch comes straight back as CPU-fetched
    // vertices; its declines are already counted.
    bool fetch_declined = false, fetch_retry = false;
    int console_fd = -1, log_fd = -1;
    bool perf = false;
    bool failed = false;
    char error[128] = {};
#ifdef MA2_METAL_TESTING
    bool fail_next_submission = false;
    bool fail_next_depth_readback = false;
    uint64_t command_buffers = 0;
    uint64_t depth_write_pipelines = 0;
    __strong CAMetalLayer *test_layer = nil;
#endif
};

namespace {

static void write_record(int fd, const char *text)
{
    if (fd < 0) return;
    size_t left = strlen(text);
    while (left) {
        ssize_t n = write(fd, text, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        text += n;
        left -= (size_t)n;
    }
}

static void fail(Ma2MetalRenderer *m, Failure kind, const char *detail,
                 NSError *error = nil, bool notify_dispatch = true)
{
    if (!m || m->failed) return;
    m->failed = true;
    const char *name = "unknown";
    const char *record = nullptr;
    switch (kind) {
    case Failure::Device:
        name = "device";
        record = "{\"level\":\"error\",\"event\":\"guest_metal_device_failed\",\"message\":\"Metal device or command queue initialization failed.\"}\n";
        break;
    case Failure::Shader:
        name = "shader";
        record = "{\"level\":\"error\",\"event\":\"guest_metal_shader_failed\",\"message\":\"Metal shader initialization failed.\"}\n";
        break;
    case Failure::Resource:
        name = "resource";
        record = "{\"level\":\"error\",\"event\":\"guest_metal_resource_failed\",\"message\":\"Metal renderer resource allocation failed; the frame was discarded.\"}\n";
        break;
    case Failure::Pipeline:
        name = "pipeline";
        record = "{\"level\":\"error\",\"event\":\"guest_metal_pipeline_failed\",\"message\":\"Metal render pipeline creation failed; the frame was discarded.\"}\n";
        break;
    case Failure::Command:
        name = "command";
        record = "{\"level\":\"error\",\"event\":\"guest_metal_command_failed\",\"message\":\"Metal command execution failed; the frame was discarded.\"}\n";
        break;
    case Failure::Memory:
        name = "memory";
        record = "{\"level\":\"error\",\"event\":\"guest_metal_memory_failed\",\"message\":\"Metal renderer host memory allocation failed; the frame was discarded.\"}\n";
        break;
    case Failure::Interop:
        name = "interop";
        record = "{\"level\":\"error\",\"event\":\"guest_metal_interop_failed\",\"message\":\"Metal/software surface interop failed; the frame was discarded.\"}\n";
        break;
    }
    snprintf(m->error, sizeof(m->error), "%s: %s", name, detail ? detail : "failure");
    write_record(m->console_fd, record);
    if (m->log_fd != m->console_fd) write_record(m->log_fd, record);
    fprintf(stderr, "[NV2A-METAL] %s%s%s\n", m->error,
            error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    if (notify_dispatch) nv2a_dispatch_report_failure("Metal renderer");
}

static bool geometry(const Nv2aGpuState *s, Geometry &g)
{
    if (!s || (s->format & 0xf000u) || ((s->format >> 8) & 15u) > 2u)
        return false;
    uint32_t format = s->format & 15u;
    if (((s->format >> 8) & 15u) == 2u) {
        // Swizzled render target (A8R8G8B8 only): Morton order over the
        // power-of-two extent in the format word; the pitch is unused.
        uint32_t width = 1u << ((s->format >> 16) & 15u);
        uint32_t height = 1u << ((s->format >> 24) & 15u);
        if (format != kColorA8R8G8B8 || s->bpp != 4 ||
            width > kMaxExtent || height > kMaxExtent || !s->clip_w || !s->clip_h ||
            (uint64_t)s->clip_x + s->clip_w > width || (uint64_t)s->clip_y + s->clip_h > height)
            return false;
        g = {width, height, s->clip_x, s->clip_y, s->clip_w, s->clip_h, true};
        return true;
    }
    if (!((format == kColorA8R8G8B8 && s->bpp == 4) ||
          ((format == kColorR5G6B5 || format == kColorG8B8) && s->bpp == 2)) ||
        !s->pitch || s->pitch % s->bpp)
        return false;
    uint64_t right = (uint64_t)s->clip_x + s->clip_w;
    uint64_t bottom = (uint64_t)s->clip_y + s->clip_h;
    uint32_t width = s->pitch / s->bpp;
    if (!width || width > kMaxExtent || !s->clip_w || !s->clip_h ||
        right > width || bottom > kMaxExtent)
        return false;
    g = {width, (uint32_t)bottom, s->clip_x, s->clip_y, s->clip_w, s->clip_h};
    return true;
}

static bool mapped_surface(uint32_t va, uint32_t pitch, uint32_t bpp,
                           const Geometry &g, Surface &out)
{
    if (!va || !pitch || !bpp || pitch % bpp ||
        ((uint64_t)g.x + g.w) * bpp > pitch)
        return false;
    uint64_t bytes = ((uint64_t)g.y + g.h - 1) * pitch
                   + ((uint64_t)g.x + g.w) * bpp;
    if (!bytes || bytes > SIZE_MAX || bytes > UINT64_C(0x100000000) - va)
        return false;
    if (!ma2_metal_writable(va, (size_t)bytes)) return false;
    void *base = ma2_metal_translate(va, (size_t)bytes);
    if (!base) return false;
    out = {va, pitch, bpp, (size_t)bytes, static_cast<uint8_t *>(base)};
    return true;
}

/* The guest colour surface a draw or clear writes. A swizzled one spans its
 * whole extent whatever the clip, since Morton order scatters every row. */
static uint32_t color_pitch(const Nv2aGpuState *s, const Geometry &g)
{
    return g.swizzled ? g.width * s->bpp : s->pitch;
}

static bool color_surface_of(const Nv2aGpuState *s, const Geometry &g, Surface &out)
{
    if (!g.swizzled) return mapped_surface(s->color_va, s->pitch, s->bpp, g, out);
    Geometry whole = {g.width, g.height, 0, 0, g.width, g.height, true};
    return mapped_surface(s->color_va, color_pitch(s, g), s->bpp, whole, out);
}

static bool overlap(const Surface &a, const Surface &b)
{
    unsigned da, db;
    uint64_t aa, bb;
    if (!ma2_metal_backing(a.va, a.bytes, &da, &aa) ||
        !ma2_metal_backing(b.va, b.bytes, &db, &bb))
        return true;
    return da == db && aa < bb + b.bytes && bb < aa + a.bytes;
}

static bool depth_pitch(const Nv2aGpuState *s, const Geometry &g, uint32_t &bpp, uint32_t &pitch)
{
    uint32_t zformat = (s->format >> 4) & 15u;
    if (zformat != 1 && zformat != 2) return false;
    bpp = zformat == 1 ? 2 : 4;
    uint64_t value = s->depth_pitch ? s->depth_pitch : (uint64_t)g.width * bpp;
    if (value > UINT32_MAX) return false;
    pitch = (uint32_t)value;
    return true;
}

static bool depth_surface(const Nv2aGpuState *s, const Geometry &g, Surface &depth)
{
    uint32_t bpp, pitch;
    return depth_pitch(s, g, bpp, pitch) && mapped_surface(s->depth_va, pitch, bpp, g, depth);
}

static void copy_from_guest(void *dst, const Surface &surface, const Geometry &g)
{
    size_t row = (size_t)g.w * surface.bpp;
    for (uint32_t y = 0; y < g.h; ++y)
        memcpy(static_cast<uint8_t *>(dst) + (size_t)y * row,
               surface.base + (size_t)(g.y + y) * surface.pitch + (size_t)g.x * surface.bpp,
               row);
}

static void copy_to_guest(const Surface &surface, const Geometry &g, const void *src)
{
    size_t row = (size_t)g.w * surface.bpp;
    for (uint32_t y = 0; y < g.h; ++y)
        memcpy(surface.base + (size_t)(g.y + y) * surface.pitch + (size_t)g.x * surface.bpp,
               static_cast<const uint8_t *>(src) + (size_t)y * row, row);
}

// ---------------------------------------------------------------------------
// Command submission

static void end_encoder(Ma2MetalRenderer *m)
{
    if (m->encoder) [m->encoder endEncoding];
    m->encoder = nil;
    m->pass_color = m->pass_depth = nullptr;
    m->visibility_slot = -1;
    m->visibility_counting = false;
}

static bool ensure_command(Ma2MetalRenderer *m)
{
    if (m->command) return true;
#ifdef MA2_METAL_TESTING
    ++m->command_buffers;
#endif
    m->command = [m->queue commandBuffer];
    m->command_draws = 0;
    if (!m->command) {
        fail(m, Failure::Resource, "command buffer");
        return false;
    }
    return true;
}

/* Serial of the command buffer being encoded, or of the next one. */
static uint64_t current_serial(const Ma2MetalRenderer *m) { return m->submissions + 1; }

/* Timestamp and count, then 0 for "done" last: a guest polling the status
 * word then reads a complete report. Without values only base is counted. */
static void write_report(const Report &r, const uint64_t *values)
{
    uint64_t total = r.base;
    if (values)
        for (size_t i = 0; i < r.slots.size(); ++i)
            total += guest_samples(values[r.slots[i]], r.areas[i]);
    uint32_t count = (uint32_t)std::min<uint64_t>(total, UINT32_MAX), done = 0;
    memcpy(r.guest, &r.stamp, 8);
    memcpy(r.guest + 8, &count, 4);
    if (reinterpret_cast<uintptr_t>(r.guest + 12) % 4 == 0) {
        __atomic_store_n(reinterpret_cast<uint32_t *>(r.guest + 12), done, __ATOMIC_RELEASE);
    } else {
        std::atomic_thread_fence(std::memory_order_release);
        memcpy(r.guest + 12, &done, 4);
    }
}

/* Completion handler of command buffer serial, on a Metal thread. */
static void complete(Completions &c, uint64_t serial, bool ok, NSError *error,
                     double gpu_start = 0, double gpu_end = 0)
{
    std::lock_guard<std::mutex> hold(c.lock);
    if (gpu_end > gpu_start && gpu_end > c.gpu_end) {
        c.gpu_busy += gpu_end - std::max(gpu_start, c.gpu_end);
        c.gpu_end = gpu_end;
    }
    if (!ok && !c.failed) {
        c.failed = true;
        c.error = error;
    }
    c.early.push_back(serial);
    for (bool moved = true; moved;) {
        moved = false;
        for (size_t i = 0; i < c.early.size(); ++i)
            if (c.early[i] == c.watermark + 1) {
                c.early[i] = c.early.back();
                c.early.pop_back();
                ++c.watermark;
                moved = true;
                break;
            }
    }
    // A failed buffer's counts are meaningless, but a polling guest must
    // still see its reports finish.
    const uint64_t *values = c.failed ? nullptr : static_cast<const uint64_t *>(c.visibility.contents);
    while (!c.reports.empty() && c.reports.front().serial <= c.watermark) {
        write_report(c.reports.front(), values);
        c.reports.pop_front();
    }
    c.done.notify_all();
}

/* Submit encoded work without waiting for it. */
static void commit(Ma2MetalRenderer *m)
{
    end_encoder(m);
    if (!m->command) return;
    uint64_t serial = current_serial(m);
    std::shared_ptr<Completions> completions = m->completions;
    [m->command addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        bool ok = buffer.status == MTLCommandBufferStatusCompleted;
        complete(*completions, serial, ok, ok ? nil : buffer.error,
                 buffer.GPUStartTime, buffer.GPUEndTime);
    }];
    {
        std::lock_guard<std::mutex> hold(completions->lock);
        completions->committed = serial;
    }
    [m->command commit];
    ++m->submissions;
    m->command = nil;
}

/* Catch up with the GPU without waiting: everything below the watermark has
 * completed, so its deferred write-backs reach guest RAM (oldest first), its
 * visibility counts join the running total and its upload space is free. */
static void retire(Ma2MetalRenderer *m)
{
    Completions &c = *m->completions;
    uint64_t mark;
    bool failed;
    NSError *error;
    {
        std::lock_guard<std::mutex> hold(c.lock);
        mark = c.watermark;
        failed = c.failed;
        error = c.error;
    }
    while (!m->frames.empty() && m->frames.front() <= mark) m->frames.pop_front();
    if (mark == m->completed && !failed) return;
#ifdef MA2_METAL_TESTING
    if (m->fail_next_submission && mark > m->completed) {
        m->fail_next_submission = false;
        fail(m, Failure::Command, "injected submission failure");
    }
#endif
    if (failed) fail(m, Failure::Command, "command buffer", error);
    m->completed = mark;
    // A failed frame publishes none of its deferred write-backs.
    size_t published = 0;
    while (!m->failed && published < m->pending_writes.size() &&
           m->pending_writes[published].serial <= mark) {
        const PendingWrite &p = m->pending_writes[published++];
        memcpy(p.guest + p.lo, static_cast<const uint8_t *>(p.image.contents) + p.lo, p.hi - p.lo);
    }
    if (published) {
        m->pending_writes.erase(m->pending_writes.begin(),
                                m->pending_writes.begin() + (ptrdiff_t)published);
        ++m->epoch;
    }
    const uint64_t *values = static_cast<const uint64_t *>(m->visibility.contents);
    size_t kept = 0;
    for (const VisibilitySlot &v : m->visibility_pending) {
        if (v.serial <= mark) m->visibility_resolved += guest_samples(values[v.slot], v.area);
        else m->visibility_pending[kept++] = v;
    }
    m->visibility_pending.resize(kept);
}

/* Block until command buffer serial and everything before it completed. */
static bool wait_for(Ma2MetalRenderer *m, uint64_t serial, Wait reason)
{
    retire(m);
    if (m->completed >= serial) return !m->failed;
    ++m->waits;
    ++m->wait_reasons[reason];
    Completions &c = *m->completions;
    {
        std::unique_lock<std::mutex> hold(c.lock);
        c.done.wait(hold, [&] { return c.watermark >= serial; });
    }
    retire(m);
    return !m->failed;
}

/* Submit and complete all work, then start the rings over. */
static bool finish(Ma2MetalRenderer *m, Wait reason)
{
    commit(m);
    if (!wait_for(m, m->submissions, reason)) {
        m->pending_writes.clear();
        return false;
    }
    m->visibility_next = 0;
    m->visibility_checked = UINT32_MAX;
    m->visibility_busy[0] = m->visibility_busy[1] = 0;
    for (Upload &upload : m->uploads) upload.used = 0;
    m->upload_index = 0;
    return !m->failed;
}

/* bytes of upload space for this command buffer; null after a failure.
 * Blocks are used in turn, each once the GPU has finished reading it. */
static uint8_t *reserve(Ma2MetalRenderer *m, size_t bytes, __strong id<MTLBuffer> &buffer,
                        NSUInteger &offset)
{
    size_t aligned = (bytes + 255) & ~size_t(255);
    auto fits = [&](const Upload &u) { return u.used + aligned <= u.buffer.length; };
    if (m->upload_index >= m->uploads.size() || !fits(m->uploads[m->upload_index])) {
        retire(m);
        size_t count = m->uploads.size(), found = count;
        for (size_t i = 1; i <= count && found == count; ++i) {
            size_t j = (m->upload_index + i) % count;
            if (m->uploads[j].serial <= m->completed && m->uploads[j].buffer.length >= aligned)
                found = j;
        }
        if (found < count) {
            m->uploads[found].used = 0;
        } else if (count < kUploadBlocksBeforeSync) {
            id<MTLBuffer> block = [m->device newBufferWithLength:std::max(kUploadBlock, aligned)
                                                         options:MTLResourceStorageModeShared |
                                                                 MTLResourceCPUCacheModeWriteCombined];
            if (!block) {
                fail(m, Failure::Resource, "vertex upload buffer");
                return nullptr;
            }
            m->uploads.push_back({block, 0, 0});
        } else {
            if (!finish(m, WaitUpload)) return nullptr;
            for (size_t j = 0; j < count && found == count; ++j)
                if (fits(m->uploads[j])) found = j;
            if (found == count) {
                fail(m, Failure::Resource, "vertex upload capacity");
                return nullptr;
            }
        }
        m->upload_index = found < count ? found : m->uploads.size() - 1;
    }
    Upload &target = m->uploads[m->upload_index];
    buffer = target.buffer;
    offset = target.used;
    target.used += aligned;
    target.serial = current_serial(m);
    return static_cast<uint8_t *>(target.buffer.contents) + offset;
}

static bool upload(Ma2MetalRenderer *m, const void *data, size_t bytes,
                   __strong id<MTLBuffer> &buffer, NSUInteger &offset)
{
    uint8_t *out = reserve(m, bytes, buffer, offset);
    if (out) memcpy(out, data, bytes);
    return out != nullptr;
}

// ---------------------------------------------------------------------------
// Resident surfaces

static double depth_maximum(uint32_t zformat) { return zformat == 1 ? 65535.0 : 16777215.0; }

/* Z24S8 keeps its stencil resident beside the depth. */
static bool has_stencil(const Resident &r) { return r.depth && r.format == 2; }

static id<MTLBlitCommandEncoder> blit_encoder(Ma2MetalRenderer *m)
{
    end_encoder(m);
    if (!ensure_command(m)) return nil;
    id<MTLBlitCommandEncoder> blit = [m->command blitCommandEncoder];
    if (!blit) fail(m, Failure::Resource, "blit encoder");
    ++m->blit_passes;
    return blit;
}

static id<MTLBuffer> staging(Ma2MetalRenderer *m, size_t bytes)
{
    id<MTLBuffer> buffer = [m->device newBufferWithLength:std::max<size_t>(bytes, 4)
                                                  options:MTLResourceStorageModeShared];
    if (!buffer) fail(m, Failure::Resource, "surface staging buffer");
    return buffer;
}

static id<MTLBuffer> private_buffer(Ma2MetalRenderer *m, size_t bytes)
{
    id<MTLBuffer> buffer = [m->device newBufferWithLength:std::max<size_t>(bytes, 4)
                                                  options:MTLResourceStorageModePrivate];
    if (!buffer) fail(m, Failure::Resource, "scaled surface buffer");
    return buffer;
}

static id<MTLComputeCommandEncoder> compute_encoder(Ma2MetalRenderer *m)
{
    end_encoder(m);
    if (!ensure_command(m)) return nil;
    id<MTLComputeCommandEncoder> encoder = [m->command computeCommandEncoder];
    if (!encoder) fail(m, Failure::Resource, "compute encoder");
    ++m->compute_passes;
    return encoder;
}

/* Resample in the shader: a width x height dispatch between planes. */
struct Resample {
    uint32_t width, height, src_pitch, dst_pitch;
    uint32_t src_offset, dst_offset, src_width, src_height;
    uint32_t num_x, den_x, num_y, den_y;
    uint32_t x0, y0, unused0, unused1;
};
static_assert(sizeof(Resample) == 64, "Metal Resample layout");

static Resample resample(const Scale &scale, uint32_t width, uint32_t height)
{
    Resample r = {};
    r.width = width;
    r.height = height;
    r.num_x = scale.num_x; r.den_x = scale.den_x;
    r.num_y = scale.num_y; r.den_y = scale.den_y;
    return r;
}

static void dispatch(id<MTLComputeCommandEncoder> encoder, id<MTLComputePipelineState> state,
                     const Resample &r)
{
    [encoder setComputePipelineState:state];
    [encoder setBytes:&r length:sizeof(r) atIndex:2];
    [encoder dispatchThreads:MTLSizeMake(r.width, r.height, 1)
       threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}

/* A depth readback encoded into the current command buffer, converted to
 * guest RAM once that buffer completes. */
struct DepthReadback {
    Resident *surface = nullptr;
    Rect rect;
    __strong id<MTLBuffer> depth = nil, stencil = nil;
};

static Rect dirty_extent(const Resident &r)
{
    Rect d = r.dirty;
    d.x1 = std::min(d.x1, r.width);
    d.y1 = std::min(d.y1, r.height);
    return d;
}

static bool encode_depth_readback(Ma2MetalRenderer *m, Resident &r, DepthReadback &out)
{
    Rect d = dirty_extent(r);
    out = DepthReadback();
    out.surface = &r;
    out.rect = d;
    if (d.empty()) return true;
    uint32_t w = d.x1 - d.x0, h = d.y1 - d.y0;
    bool stencil = has_stencil(r);
    out.depth = staging(m, (size_t)w * h * sizeof(float));
    out.stencil = stencil ? staging(m, (size_t)w * h) : nil;
    if (!out.depth || (stencil && !out.stencil)) return false;
    if (!r.scale.unit()) {
        // The host pixels under the rectangle, then the one under each
        // guest pixel's centre: a filter would invent depths.
        uint32_t hx = r.scale.x(d.x0), hy = r.scale.y(d.y0);
        uint32_t hw = r.scale.x(d.x1) - hx, hh = r.scale.y(d.y1) - hy;
        id<MTLBuffer> depth_plane = private_buffer(m, (size_t)hw * hh * 4);
        id<MTLBuffer> stencil_plane = stencil ? private_buffer(m, (size_t)hw * hh) : nil;
        if (!depth_plane || (stencil && !stencil_plane)) return false;
        id<MTLBlitCommandEncoder> blit = blit_encoder(m);
        if (!blit) return false;
        [blit copyFromTexture:r.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(hx, hy, 0)
                   sourceSize:MTLSizeMake(hw, hh, 1) toBuffer:depth_plane destinationOffset:0
       destinationBytesPerRow:(NSUInteger)hw * 4 destinationBytesPerImage:(NSUInteger)hw * hh * 4
                      options:stencil ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
        if (stencil)
            [blit copyFromTexture:r.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(hx, hy, 0)
                       sourceSize:MTLSizeMake(hw, hh, 1) toBuffer:stencil_plane destinationOffset:0
           destinationBytesPerRow:hw destinationBytesPerImage:(NSUInteger)hw * hh
                          options:MTLBlitOptionStencilFromDepthStencil];
        [blit endEncoding];
        id<MTLComputeCommandEncoder> encoder = compute_encoder(m);
        if (!encoder) return false;
        Resample q = resample(r.scale, w, h);
        q.src_pitch = q.src_width = hw;
        q.src_height = hh;
        q.dst_pitch = w;
        q.x0 = d.x0;
        q.y0 = d.y0;
        [encoder setBuffer:depth_plane offset:0 atIndex:0];
        [encoder setBuffer:out.depth offset:0 atIndex:1];
        dispatch(encoder, m->reduce_word, q);
        if (stencil) {
            [encoder setBuffer:stencil_plane offset:0 atIndex:0];
            [encoder setBuffer:out.stencil offset:0 atIndex:1];
            dispatch(encoder, m->reduce_byte, q);
        }
        [encoder endEncoding];
        return true;
    }
    id<MTLBlitCommandEncoder> blit = blit_encoder(m);
    if (!blit) return false;
    MTLOrigin origin = {d.x0, d.y0, 0};
    MTLSize size = {w, h, 1};
    [blit copyFromTexture:r.texture sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                 toBuffer:out.depth destinationOffset:0 destinationBytesPerRow:(NSUInteger)w * 4
  destinationBytesPerImage:(NSUInteger)w * h * 4
                  options:stencil ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
    if (stencil)
        [blit copyFromTexture:r.texture sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                     toBuffer:out.stencil destinationOffset:0 destinationBytesPerRow:w
      destinationBytesPerImage:(NSUInteger)w * h options:MTLBlitOptionStencilFromDepthStencil];
    [blit endEncoding];
    return true;
}

/* After the readback's command buffer completed. */
static bool complete_depth_readback(Ma2MetalRenderer *m, const DepthReadback &readback)
{
    Resident &r = *readback.surface;
    const Rect &d = readback.rect;
    if (d.empty()) {
        r.dirty.clear();
        return true;
    }
#ifdef MA2_METAL_TESTING
    if (m->fail_next_depth_readback) {
        m->fail_next_depth_readback = false;
        fail(m, Failure::Command, "injected depth readback failure");
        return false;
    }
#endif
    uint8_t *base = static_cast<uint8_t *>(ma2_metal_translate(r.va, r.bytes));
    if (!base) {
        fail(m, Failure::Interop, "resident surface writeback mapping");
        return false;
    }
    ++m->depth_writebacks;
    uint32_t w = d.x1 - d.x0, h = d.y1 - d.y0;
    const float *values = static_cast<const float *>(readback.depth.contents);
    const uint8_t *stencils = readback.stencil ? static_cast<const uint8_t *>(readback.stencil.contents) : nullptr;
    double maximum = depth_maximum(r.format);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t *row = base + (size_t)(d.y0 + y) * r.pitch + (size_t)d.x0 * r.bpp;
        for (uint32_t x = 0; x < w; ++x) {
            size_t i = (size_t)y * w + x;
            float value = std::max(0.0f, std::min(1.0f, values[i]));
            uint32_t z = (uint32_t)std::round((double)value * maximum);
            uint32_t packed = r.format == 2 ? (z << 8) | stencils[i] : z;
            memcpy(row + (size_t)x * r.bpp, &packed, r.bpp);
        }
    }
    r.dirty.clear();
    ++m->epoch;
    return true;
}

/* A colour write-back. A scaled surface's dirty rectangle is reduced to
 * guest pixels (BGRA words) on the GPU in the command buffer being encoded;
 * an unscaled one is read from its texture once that buffer completed. */
struct ColorReadback {
    Rect rect;
    __strong id<MTLBuffer> pixels = nil;
};

static bool encode_color_readback(Ma2MetalRenderer *m, Resident &r, ColorReadback &out)
{
    out = ColorReadback();
    out.rect = dirty_extent(r);
    if (out.rect.empty() || r.scale.unit()) return true;
    const Rect &d = out.rect;
    uint32_t w = d.x1 - d.x0, h = d.y1 - d.y0;
    out.pixels = staging(m, (size_t)w * h * 4);
    if (!out.pixels) return false;
    id<MTLComputeCommandEncoder> encoder = compute_encoder(m);
    if (!encoder) return false;
    Resample q = resample(r.scale, w, h);
    q.dst_pitch = w;
    q.x0 = d.x0;
    q.y0 = d.y0;
    [encoder setTexture:r.texture atIndex:0];
    [encoder setBuffer:out.pixels offset:0 atIndex:1];
    dispatch(encoder, m->reduce_color, q);
    [encoder endEncoding];
    return true;
}

/* After the readback's command buffer completed. */
static bool write_back_color(Ma2MetalRenderer *m, Resident &r, const ColorReadback &readback)
{
    Rect d = readback.rect;
    if (d.empty()) {
        r.dirty.clear();
        return true;
    }
    uint8_t *base = static_cast<uint8_t *>(ma2_metal_translate(r.va, r.bytes));
    if (!base) {
        fail(m, Failure::Interop, "resident surface writeback mapping");
        return false;
    }
    ++m->color_writebacks;
    MTLRegion region = MTLRegionMake2D(d.x0, d.y0, d.x1 - d.x0, d.y1 - d.y0);
    const uint32_t *reduced = readback.pixels
        ? static_cast<const uint32_t *>(readback.pixels.contents) : nullptr;
    if (reduced && r.bpp == 4) {
        uint32_t w = d.x1 - d.x0;
        for (uint32_t y = d.y0; y < d.y1; ++y)
            memcpy(base + (size_t)y * r.pitch + (size_t)d.x0 * 4,
                   reduced + (size_t)(y - d.y0) * w, (size_t)w * 4);
    } else if (r.swizzled) {
        // Texel (x, y) lives at the Morton offset the CPU rasterizer uses.
        uint32_t w = d.x1 - d.x0, h = d.y1 - d.y0, mx, my;
        std::vector<uint32_t> pixels((size_t)w * h);
        [r.texture getBytes:pixels.data() bytesPerRow:(NSUInteger)w * 4
                 fromRegion:region mipmapLevel:0];
        xbox_swizzle_masks(r.width, r.height, &mx, &my);
        uint32_t oy = swizzle_deposit(d.y0, my);
        for (uint32_t y = 0; y < h; ++y, oy = (oy - my) & my) {
            uint32_t ox = swizzle_deposit(d.x0, mx);
            for (uint32_t x = 0; x < w; ++x, ox = (ox - mx) & mx)
                memcpy(base + (size_t)(ox | oy) * 4, &pixels[(size_t)y * w + x], 4);
        }
    } else if (r.bpp == 4) {
        [r.texture getBytes:base + (size_t)d.y0 * r.pitch + (size_t)d.x0 * 4
                bytesPerRow:r.pitch fromRegion:region mipmapLevel:0];
    } else {
        // G8B8: BGRA8 texel little-endian is B,G,R,A, so the low half is G:B.
        uint32_t w = d.x1 - d.x0, h = d.y1 - d.y0;
        std::vector<uint32_t> pixels;
        if (!reduced) {
            pixels.resize((size_t)w * h);
            [r.texture getBytes:pixels.data() bytesPerRow:(NSUInteger)w * 4
                     fromRegion:region mipmapLevel:0];
            reduced = pixels.data();
        }
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t *row = base + (size_t)(d.y0 + y) * r.pitch + (size_t)d.x0 * 2;
            for (uint32_t x = 0; x < w; ++x) {
                uint16_t packed = (uint16_t)reduced[(size_t)y * w + x];
                memcpy(row + (size_t)x * 2, &packed, 2);
            }
        }
    }
    r.dirty.clear();
    ++m->epoch;
    return true;
}

static bool write_back(Ma2MetalRenderer *m, Resident &r, Wait reason)
{
    if (r.dirty.empty()) return true;
    if (!r.depth) {
        ColorReadback readback;
        return encode_color_readback(m, r, readback) && finish(m, reason) &&
               write_back_color(m, r, readback);
    }
    DepthReadback readback;
    return encode_depth_readback(m, r, readback) && finish(m, reason) &&
           complete_depth_readback(m, readback);
}

static bool pending_overlap(const Ma2MetalRenderer *m, unsigned domain, uint64_t offset, size_t bytes)
{
    for (const PendingWrite &p : m->pending_writes)
        if (p.domain == domain && p.offset + p.lo < offset + bytes && offset < p.offset + p.hi)
            return true;
    return false;
}

/* A colour surface whose guest bytes the GPU can copy as they lie. */
static bool deferrable(const Resident &r)
{
    return !r.depth && !r.swizzled && r.bpp == 4 && r.offset % 4 == 0;
}

/* A shared buffer of at least capacity bytes holding the guest bytes of
 * [offset, offset + bytes) once the work already encoded completes: guest RAM
 * now, then every pending write-back over it in order, copied on the GPU. */
static id<MTLBuffer> guest_image(Ma2MetalRenderer *m, unsigned domain, uint64_t offset,
                                 size_t bytes, const uint8_t *guest, size_t capacity)
{
    id<MTLBuffer> image = staging(m, std::max(bytes, capacity));
    if (!image) return nil;
    memcpy(image.contents, guest, bytes);
    id<MTLBlitCommandEncoder> blit = nil;
    for (const PendingWrite &p : m->pending_writes) {
        if (p.domain != domain) continue;
        uint64_t lo = std::max(p.offset + p.lo, offset);
        uint64_t hi = std::min(p.offset + p.hi, offset + bytes);
        if (lo >= hi) continue;
        if (!blit && !(blit = blit_encoder(m))) return nil;
        [blit copyFromBuffer:p.image sourceOffset:(NSUInteger)(lo - p.offset) toBuffer:image
           destinationOffset:(NSUInteger)(lo - offset) size:(NSUInteger)(hi - lo)];
    }
    [blit endEncoding];
    return image;
}

/* Write a dirty colour surface back on the GPU, without waiting: guest RAM
 * receives it at the next finish(). The caller then drops the surface. */
static bool defer_write_back(Ma2MetalRenderer *m, Resident &r)
{
    Rect d = dirty_extent(r);
    if (d.empty()) {
        r.dirty.clear();
        return true;
    }
    if (m->pending_writes.size() >= kMaxPendingWrites && !finish(m, WaitAlias)) return false;
    uint8_t *guest = static_cast<uint8_t *>(ma2_metal_translate(r.va, r.bytes));
    if (!guest) {
        fail(m, Failure::Interop, "resident surface writeback mapping");
        return false;
    }
    // A spare row: the blit's image extent starts at lo, not at row 0.
    id<MTLBuffer> image = guest_image(m, r.domain, r.offset, r.bytes, guest,
                                      (size_t)r.pitch * (r.height + 1));
    if (!image) return false;
    uint32_t w = d.x1 - d.x0, h = d.y1 - d.y0;
    size_t lo = (size_t)d.y0 * r.pitch + (size_t)d.x0 * 4;
    if (r.scale.unit()) {
        id<MTLBlitCommandEncoder> blit = blit_encoder(m);
        if (!blit) return false;
        [blit copyFromTexture:r.texture sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(d.x0, d.y0, 0) sourceSize:MTLSizeMake(w, h, 1)
                     toBuffer:image destinationOffset:lo destinationBytesPerRow:r.pitch
      destinationBytesPerImage:(NSUInteger)r.pitch * h];
        [blit endEncoding];
    } else {
        // Reduced to guest pixels straight into the image's rows.
        id<MTLComputeCommandEncoder> encoder = compute_encoder(m);
        if (!encoder) return false;
        Resample q = resample(r.scale, w, h);
        q.dst_pitch = r.pitch / 4;
        q.dst_offset = (uint32_t)(lo / 4);
        q.x0 = d.x0;
        q.y0 = d.y0;
        [encoder setTexture:r.texture atIndex:0];
        [encoder setBuffer:image offset:0 atIndex:1];
        dispatch(encoder, m->reduce_color, q);
        [encoder endEncoding];
    }
    PendingWrite p;
    p.domain = r.domain; p.offset = r.offset; p.bytes = r.bytes;
    p.serial = current_serial(m);
    p.lo = lo; p.hi = (size_t)(d.y1 - 1) * r.pitch + (size_t)d.x1 * 4;
    p.guest = guest;
    p.image = image;
    m->pending_writes.push_back(p);
    ++m->deferred_writebacks;
    r.dirty.clear();
    return true;
}

/* A scaled surface from guest RAM (or, while write-backs over it are still
 * on the GPU, from its image): the guest planes are uploaded, widened to host
 * pixels on the GPU and blitted into the texture, all in command order. */
static bool load_scaled(Ma2MetalRenderer *m, Resident &r, const uint8_t *base)
{
    bool pending = pending_overlap(m, r.domain, r.offset, r.bytes);
    if (pending && !deferrable(r) && !finish(m, WaitAlias)) return false;
    pending = pending && deferrable(r);
    bool stencil = has_stencil(r);
    uint32_t pw = r.scale.x(r.width), ph = r.scale.y(r.height);
    size_t pixels = (size_t)r.width * r.height, host = (size_t)pw * ph;
    Resample q = resample(r.scale, pw, ph);
    q.src_width = r.width;
    q.src_height = r.height;
    q.src_pitch = r.width;
    q.dst_pitch = pw;
    id<MTLBuffer> source = nil, stencil_source = nil;
    if (!r.depth && r.bpp == 4) {
        // As the guest lays it out, pending write-backs applied.
        source = pending ? guest_image(m, r.domain, r.offset, r.bytes, base, r.bytes)
                         : staging(m, r.bytes);
        if (!source) return false;
        if (!pending) memcpy(source.contents, base, r.bytes);
        q.src_pitch = r.pitch / 4;
    } else if (!r.depth) {
        // G8B8 expands to A=1, R=0, G:B from the guest's 16 bits.
        source = staging(m, pixels * 4);
        if (!source) return false;
        uint32_t *out = static_cast<uint32_t *>(source.contents);
        for (uint32_t y = 0; y < r.height; ++y) {
            const uint8_t *row = base + (size_t)y * r.pitch;
            for (uint32_t x = 0; x < r.width; ++x) {
                uint16_t packed;
                memcpy(&packed, row + (size_t)x * 2, 2);
                out[(size_t)y * r.width + x] = 0xff000000u | packed;
            }
        }
    } else {
        source = staging(m, pixels * sizeof(float));
        stencil_source = stencil ? staging(m, pixels) : nil;
        if (!source || (stencil && !stencil_source)) return false;
        float *values = static_cast<float *>(source.contents);
        uint8_t *stencils = stencil ? static_cast<uint8_t *>(stencil_source.contents) : nullptr;
        double maximum = depth_maximum(r.format);
        for (uint32_t y = 0; y < r.height; ++y) {
            const uint8_t *row = base + (size_t)y * r.pitch;
            for (uint32_t x = 0; x < r.width; ++x) {
                uint32_t packed = 0;
                memcpy(&packed, row + (size_t)x * r.bpp, r.bpp);
                size_t i = (size_t)y * r.width + x;
                values[i] = (float)((double)(r.format == 1 ? packed : packed >> 8) / maximum);
                if (stencils) stencils[i] = (uint8_t)packed;
            }
        }
    }
    id<MTLBuffer> plane = private_buffer(m, host * 4);
    id<MTLBuffer> stencil_plane = stencil ? private_buffer(m, host) : nil;
    if (!plane || (stencil && !stencil_plane)) return false;
    id<MTLComputeCommandEncoder> encoder = compute_encoder(m);
    if (!encoder) return false;
    [encoder setBuffer:source offset:0 atIndex:0];
    [encoder setBuffer:plane offset:0 atIndex:1];
    dispatch(encoder, m->upscale_word, q);
    if (stencil) {
        Resample bytes = q;
        bytes.src_pitch = r.width;
        [encoder setBuffer:stencil_source offset:0 atIndex:0];
        [encoder setBuffer:stencil_plane offset:0 atIndex:1];
        dispatch(encoder, m->upscale_byte, bytes);
    }
    [encoder endEncoding];
    id<MTLBlitCommandEncoder> blit = blit_encoder(m);
    if (!blit) return false;
    MTLSize size = {pw, ph, 1};
    [blit copyFromBuffer:plane sourceOffset:0 sourceBytesPerRow:(NSUInteger)pw * 4
       sourceBytesPerImage:host * 4 sourceSize:size toTexture:r.texture destinationSlice:0
          destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)
                   options:stencil ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
    if (stencil)
        [blit copyFromBuffer:stencil_plane sourceOffset:0 sourceBytesPerRow:pw
           sourceBytesPerImage:host sourceSize:size toTexture:r.texture destinationSlice:0
              destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)
                       options:MTLBlitOptionStencilFromDepthStencil];
    [blit endEncoding];
    ++(r.depth ? m->depth_loads : m->color_loads);
    ++r.version;
    r.stale = false;
    return true;
}

/* Copy guest RAM into the texture. Colour textures have no pending GPU work;
 * depth and stencil are uploaded in command order with a blit. */
static bool load(Ma2MetalRenderer *m, Resident &r)
{
    const uint8_t *base = static_cast<const uint8_t *>(ma2_metal_translate(r.va, r.bytes));
    if (!base) {
        fail(m, Failure::Interop, "resident surface load mapping");
        return false;
    }
    retire(m);
    if (!r.scale.unit()) return load_scaled(m, r, base);
    if (pending_overlap(m, r.domain, r.offset, r.bytes)) {
        if (deferrable(r)) {
            // Guest RAM is not current yet: load from its image, in command order.
            id<MTLBuffer> image = guest_image(m, r.domain, r.offset, r.bytes, base,
                                              (size_t)r.pitch * r.height);
            if (!image) return false;
            id<MTLBlitCommandEncoder> blit = blit_encoder(m);
            if (!blit) return false;
            [blit copyFromBuffer:image sourceOffset:0 sourceBytesPerRow:r.pitch
               sourceBytesPerImage:(NSUInteger)r.pitch * r.height
                        sourceSize:MTLSizeMake(r.width, r.height, 1) toTexture:r.texture
                  destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            ++m->color_loads;
            ++r.version;
            r.stale = false;
            return true;
        }
        if (!finish(m, WaitAlias)) return false;
    }
    if (!r.depth) {
        ++m->color_loads;
        ++r.version;
        MTLRegion region = MTLRegionMake2D(0, 0, r.width, r.height);
        if (r.swizzled) {
            uint32_t mx, my;
            std::vector<uint32_t> pixels((size_t)r.width * r.height);
            xbox_swizzle_masks(r.width, r.height, &mx, &my);
            uint32_t oy = 0;
            for (uint32_t y = 0; y < r.height; ++y, oy = (oy - my) & my) {
                uint32_t ox = 0;
                for (uint32_t x = 0; x < r.width; ++x, ox = (ox - mx) & mx)
                    memcpy(&pixels[(size_t)y * r.width + x], base + (size_t)(ox | oy) * 4, 4);
            }
            [r.texture replaceRegion:region mipmapLevel:0 withBytes:pixels.data()
                         bytesPerRow:(NSUInteger)r.width * 4];
        } else if (r.bpp == 4) {
            [r.texture replaceRegion:region mipmapLevel:0 withBytes:base bytesPerRow:r.pitch];
        } else {
            // G8B8 expands to A=1, R=0, G:B from the guest's 16 bits.
            std::vector<uint32_t> pixels((size_t)r.width * r.height);
            for (uint32_t y = 0; y < r.height; ++y) {
                const uint8_t *row = base + (size_t)y * r.pitch;
                for (uint32_t x = 0; x < r.width; ++x) {
                    uint16_t packed;
                    memcpy(&packed, row + (size_t)x * 2, 2);
                    pixels[(size_t)y * r.width + x] = 0xff000000u | packed;
                }
            }
            [r.texture replaceRegion:region mipmapLevel:0 withBytes:pixels.data()
                         bytesPerRow:(NSUInteger)r.width * 4];
        }
        r.stale = false;
        return true;
    }
    ++m->depth_loads;
    bool stencil = has_stencil(r);
    size_t pixels = (size_t)r.width * r.height;
    id<MTLBuffer> depth_values = staging(m, pixels * sizeof(float));
    id<MTLBuffer> stencil_values = stencil ? staging(m, pixels) : nil;
    if (!depth_values || (stencil && !stencil_values)) return false;
    float *values = static_cast<float *>(depth_values.contents);
    uint8_t *stencils = stencil ? static_cast<uint8_t *>(stencil_values.contents) : nullptr;
    double maximum = depth_maximum(r.format);
    for (uint32_t y = 0; y < r.height; ++y) {
        const uint8_t *row = base + (size_t)y * r.pitch;
        for (uint32_t x = 0; x < r.width; ++x) {
            uint32_t packed = 0;
            memcpy(&packed, row + (size_t)x * r.bpp, r.bpp);
            size_t i = (size_t)y * r.width + x;
            values[i] = (float)((double)(r.format == 1 ? packed : packed >> 8) / maximum);
            if (stencils) stencils[i] = (uint8_t)packed;
        }
    }
    id<MTLBlitCommandEncoder> blit = blit_encoder(m);
    if (!blit) return false;
    MTLSize size = {r.width, r.height, 1};
    [blit copyFromBuffer:depth_values sourceOffset:0 sourceBytesPerRow:(NSUInteger)r.width * 4
       sourceBytesPerImage:pixels * 4 sourceSize:size toTexture:r.texture destinationSlice:0
          destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)
                   options:stencil ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
    if (stencil)
        [blit copyFromBuffer:stencil_values sourceOffset:0 sourceBytesPerRow:r.width
           sourceBytesPerImage:pixels sourceSize:size toTexture:r.texture destinationSlice:0
              destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)
                       options:MTLBlitOptionStencilFromDepthStencil];
    [blit endEncoding];
    r.stale = false;
    ++r.version;
    return true;
}

/* Depth first: a failed depth readback then leaves guest colour untouched,
 * so a discarded frame never publishes half of its results. */
static bool sync_surfaces(Ma2MetalRenderer *m)
{
    // Every depth readback, and every scaled colour reduction, rides in the
    // frame's command buffer: one wait.
    std::vector<DepthReadback> readbacks;
    std::vector<std::pair<Resident *, ColorReadback>> colors;
    for (auto &surface : m->surfaces) {
        if (surface->dirty.empty()) continue;
        if (surface->depth) {
            readbacks.emplace_back();
            if (!encode_depth_readback(m, *surface, readbacks.back())) return false;
        } else {
            colors.emplace_back(surface.get(), ColorReadback());
            if (!encode_color_readback(m, *surface, colors.back().second)) return false;
        }
    }
    if (!finish(m, WaitSync)) return false;
    for (const DepthReadback &readback : readbacks)
        if (!complete_depth_readback(m, readback)) return false;
    for (const auto &color : colors)
        if (!write_back_color(m, *color.first, color.second)) return false;
    return true;
}

static bool contains(const Resident &r, uint32_t va)
{
    return va >= r.va && (uint64_t)va < (uint64_t)r.va + r.bytes;
}

static bool aliases(const Resident &r, unsigned domain, uint64_t offset, size_t bytes)
{
    return r.domain == domain && r.offset < offset + bytes && offset < r.offset + r.bytes;
}

/* Write back and forget every resident surface sharing guest memory with the
 * range, except keep. Fails without side effects on keep if keep aliases. */
static bool evict_aliases(Ma2MetalRenderer *m, unsigned domain, uint64_t offset, size_t bytes,
                          const Resident *keep, bool &keep_aliased, const char *what = "clear")
{
    keep_aliased = keep && aliases(*keep, domain, offset, bytes);
    if (keep_aliased) return true;
    bool any = false;
    for (auto &surface : m->surfaces)
        if (aliases(*surface, domain, offset, bytes)) any = true;
    if (!any) return true;
    static unsigned events;
    if (m->perf && (++events <= 12 || events % 500 == 0)) {
        for (auto &surface : m->surfaces)
            if (aliases(*surface, domain, offset, bytes))
                fprintf(stderr, "[NV2A-METAL] alias evict for %s range=%u:%llx+%zx keep=%08x/%u/%x/%c%c "
                        "old=%08x pitch%u fmt%x %ux%u %c%c dirty=%d\n", what, domain,
                        (unsigned long long)offset, bytes, keep ? keep->va : 0,
                        keep ? keep->pitch : 0, keep ? keep->format : 0,
                        keep && keep->depth ? 'z' : 'c', keep && keep->swizzled ? 's' : 'l',
                        surface->va, surface->pitch, surface->format, surface->width,
                        surface->height, surface->depth ? 'z' : 'c',
                        surface->swizzled ? 's' : 'l', !surface->dirty.empty());
    }
    for (size_t i = 0; i < m->surfaces.size();) {
        Resident &r = *m->surfaces[i];
        if (!aliases(r, domain, offset, bytes)) { ++i; continue; }
        if (!(deferrable(r) ? defer_write_back(m, r) : write_back(m, r, WaitAlias))) return false;
        // Encoded commands keep the texture alive; the open pass must not.
        if (m->pass_color == &r || m->pass_depth == &r) end_encoder(m);
        m->surfaces.erase(m->surfaces.begin() + (ptrdiff_t)i);
    }
    return true;
}

static MTLPixelFormat surface_format(bool depth, uint32_t format)
{
    if (!depth) return MTLPixelFormatBGRA8Unorm;
    return format == 2 ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float;
}

/* width x height host pixels; colour the CPU reads and writes directly is
 * shared, a scaled surface's is private. */
static id<MTLTexture> surface_texture(Ma2MetalRenderer *m, bool depth, uint32_t format,
                                      uint32_t width, uint32_t height, bool scaled)
{
    MTLTextureDescriptor *desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:surface_format(depth, format)
                                    width:width height:height mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    desc.storageMode = depth || scaled ? MTLStorageModePrivate : MTLStorageModeShared;
    id<MTLTexture> texture = [m->device newTextureWithDescriptor:desc];
    if (!texture) fail(m, Failure::Resource, depth ? "resident depth texture" : "resident color texture");
    return texture;
}

static uint32_t texture_extent(uint32_t needed)
{
    return std::min(kMaxPixelExtent, std::max(kMinTargetExtent, (needed + 63u) & ~63u));
}

/* The scale a colour surface is drawn at: the scene's for a linear surface
 * of scene width, guest resolution otherwise or past Metal's texture limit.
 * A depth surface takes its colour target's. */
static Scale surface_scale(const Ma2MetalRenderer *m, uint32_t width, uint32_t height, bool swizzled)
{
    Scale scale = !swizzled && width >= kSceneWidth ? m->scene : Scale();
    if (std::ceil(scale.fx(width)) > kMaxPixelExtent || std::ceil(scale.fy(height)) > kMaxPixelExtent)
        return Scale();
    return scale;
}

/* Find or create the resident surface for a guest range at a scale. One at
 * another scale is written back and replaced. *declined is set when the
 * surface cannot be represented; no GPU command has been issued. */
static Resident *resident(Ma2MetalRenderer *m, bool depth, uint32_t va, uint32_t pitch,
                          uint32_t bpp, uint32_t format, uint32_t height,
                          const Resident *keep, bool &declined, bool swizzled,
                          const Scale &scale)
{
    declined = false;
    uint32_t width = pitch / bpp;
    for (auto &surface : m->surfaces) {
        Resident &r = *surface;
        if (r.depth != depth || r.va != va || r.pitch != pitch || r.format != format ||
            r.swizzled != swizzled) continue;
        if (r.scale != scale) {
            ++m->rescales;
            break;
        }
        if (r.height >= height) {
            if (r.stale && !load(m, r)) return nullptr;
            return &r;
        }
        height = std::max(height, r.height);
        break;
    }
    Surface mapped;
    Geometry whole = {width, height, 0, 0, width, height};
    unsigned domain;
    uint64_t offset;
    if (!mapped_surface(va, pitch, bpp, whole, mapped) ||
        !ma2_metal_backing(va, mapped.bytes, &domain, &offset)) {
        declined = true;
        return nullptr;
    }
    bool keep_aliased = false;
    char what[96] = "";
    if (m->perf)
        snprintf(what, sizeof(what), "%08x pitch%u fmt%x %ux%u %c%c", va, pitch, format,
                 width, height, depth ? 'z' : 'c', swizzled ? 's' : 'l');
    if (!evict_aliases(m, domain, offset, mapped.bytes, keep, keep_aliased, what)) return nullptr;
    if (keep_aliased) {
        declined = true;
        return nullptr;
    }
    if (m->surfaces.size() >= kMaxTargets) {
        if (!finish(m, WaitTargets)) return nullptr;
        for (size_t i = 0; i < m->surfaces.size() && m->surfaces.size() >= kMaxTargets;) {
            if (m->surfaces[i].get() == keep) { ++i; continue; }
            if (!write_back(m, *m->surfaces[i], WaitTargets)) return nullptr;
            m->surfaces.erase(m->surfaces.begin() + (ptrdiff_t)i);
        }
    }
    auto r = std::make_unique<Resident>();
    r->va = va; r->pitch = pitch; r->bpp = bpp; r->format = format;
    r->width = width; r->height = height;
    r->domain = domain; r->offset = offset; r->bytes = mapped.bytes;
    r->depth = depth;
    r->swizzled = swizzled;
    r->serial = ++m->resident_ids;
    r->scale = scale;
    r->texture = surface_texture(m, depth, format,
                                 texture_extent((uint32_t)std::ceil(scale.fx(width))),
                                 texture_extent((uint32_t)std::ceil(scale.fy(height))),
                                 !scale.unit());
    if (!r->texture || !load(m, *r)) return nullptr;
    m->surfaces.push_back(std::move(r));
    return m->surfaces.back().get();
}

/* Give a pass's colour and depth attachments identical texture dimensions. */
static bool match_attachments(Ma2MetalRenderer *m, Resident *color, Resident *depth)
{
    if (!color || !depth) return true;
    NSUInteger w = std::max(color->texture.width, depth->texture.width);
    NSUInteger h = std::max(color->texture.height, depth->texture.height);
    for (Resident *r : {color, depth}) {
        if (r->texture.width == w && r->texture.height == h) continue;
        if (!finish(m, WaitResize) || !write_back(m, *r, WaitResize)) return false;
        r->texture = surface_texture(m, r->depth, r->format, (uint32_t)w, (uint32_t)h,
                                     !r->scale.unit());
        if (!r->texture || !load(m, *r)) return false;
    }
    return true;
}

static bool begin_pass(Ma2MetalRenderer *m, Resident *color, Resident *depth)
{
    if (m->encoder && m->pass_color == color && (!depth || m->pass_depth == depth)) return true;
    end_encoder(m);
    if (!match_attachments(m, color, depth) || !ensure_command(m)) return false;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (color) {
        pass.colorAttachments[0].texture = color->texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    if (depth) {
        pass.depthAttachment.texture = depth->texture;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        if (has_stencil(*depth)) {
            pass.stencilAttachment.texture = depth->texture;
            pass.stencilAttachment.loadAction = MTLLoadActionLoad;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
        }
    }
    pass.visibilityResultBuffer = m->visibility;
    m->encoder = [m->command renderCommandEncoderWithDescriptor:pass];
    if (!m->encoder) {
        fail(m, Failure::Resource, "render encoder");
        return false;
    }
    ++m->render_passes;
    m->pass_color = color;
    m->pass_depth = depth;
    return true;
}

/* Route this draw's depth-passing samples into the open visibility test. */
static void set_visibility(Ma2MetalRenderer *m, bool counted)
{
    if (counted) {
        if (m->visibility_slot < 0) {
            uint32_t slot = m->visibility_next++;
            uint64_t &busy = m->visibility_busy[slot / kVisibilityHalf];
            busy = std::max(busy, current_serial(m));
            static_cast<uint64_t *>(m->visibility.contents)[slot] = 0;
            const Resident *pass = m->pass_color ? m->pass_color : m->pass_depth;
            m->visibility_pending.push_back({slot, current_serial(m), pass ? pass->scale.area() : 1.0});
            m->visibility_slot = (int)slot;
            m->visibility_counting = false;
        }
        if (!m->visibility_counting) {
            [m->encoder setVisibilityResultMode:MTLVisibilityResultModeCounting
                                         offset:(NSUInteger)m->visibility_slot * sizeof(uint64_t)];
            m->visibility_counting = true;
        }
    } else if (m->visibility_counting) {
        [m->encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        m->visibility_counting = false;
    }
}

/* Room for the next visibility slot. Entering a half needs every command
 * buffer and report that used it last time to be done, which by then they
 * almost always are; otherwise wait for them. */
static bool visibility_room(Ma2MetalRenderer *m)
{
    if (m->visibility_next % kVisibilityHalf != 0 || m->visibility_next == m->visibility_checked)
        return true;
    uint32_t next = m->visibility_next >= kVisibilitySlots ? 0 : m->visibility_next;
    retire(m);
    if (m->completed < m->visibility_busy[next / kVisibilityHalf])
        return finish(m, WaitVisibilitySlots);
    m->visibility_next = m->visibility_checked = next;
    return true;
}

static void after_draw(Ma2MetalRenderer *m)
{
    if (++m->command_draws >= kDrawsPerCommit) commit(m);
}

// ---------------------------------------------------------------------------
// State objects

static bool blend_factor(uint32_t value, MTLBlendFactor &rgb, MTLBlendFactor &alpha,
                         bool destination)
{
    switch (value) {
    case 0: rgb = alpha = MTLBlendFactorZero; return true;
    case 1: rgb = alpha = MTLBlendFactorOne; return true;
    case 0x300: rgb = MTLBlendFactorSourceColor; alpha = MTLBlendFactorSourceAlpha; return true;
    case 0x301: rgb = MTLBlendFactorOneMinusSourceColor; alpha = MTLBlendFactorOneMinusSourceAlpha; return true;
    case 0x302: rgb = alpha = MTLBlendFactorSourceAlpha; return true;
    case 0x303: rgb = alpha = MTLBlendFactorOneMinusSourceAlpha; return true;
    case 0x304: rgb = alpha = MTLBlendFactorDestinationAlpha; return true;
    case 0x305: rgb = alpha = MTLBlendFactorOneMinusDestinationAlpha; return true;
    case 0x306: rgb = MTLBlendFactorDestinationColor; alpha = MTLBlendFactorDestinationAlpha; return true;
    case 0x307: rgb = MTLBlendFactorOneMinusDestinationColor; alpha = MTLBlendFactorOneMinusDestinationAlpha; return true;
    case 0x308:
        if (destination) return false;
        rgb = MTLBlendFactorSourceAlphaSaturated; alpha = MTLBlendFactorOne; return true;
    case 0x8001: rgb = MTLBlendFactorBlendColor; alpha = MTLBlendFactorBlendAlpha; return true;
    case 0x8002: rgb = MTLBlendFactorOneMinusBlendColor; alpha = MTLBlendFactorOneMinusBlendAlpha; return true;
    case 0x8003: rgb = alpha = MTLBlendFactorBlendAlpha; return true;
    case 0x8004: rgb = alpha = MTLBlendFactorOneMinusBlendAlpha; return true;
    default: return false;
    }
}

static bool blend_operation(uint32_t value, MTLBlendOperation &out)
{
    switch (value) {
    case 0: case 0x8006: out = MTLBlendOperationAdd; return true;
    case 0x800a: out = MTLBlendOperationSubtract; return true;
    case 0x800b: out = MTLBlendOperationReverseSubtract; return true;
    case 0x8007: out = MTLBlendOperationMin; return true;
    case 0x8008: out = MTLBlendOperationMax; return true;
    default: return false;
    }
}

static MTLColorWriteMask color_write_mask(uint32_t mask)
{
    NSUInteger result = 0;
    if (mask & 0x00010000u) result |= MTLColorWriteMaskRed;
    if (mask & 0x00000100u) result |= MTLColorWriteMaskGreen;
    if (mask & 0x00000001u) result |= MTLColorWriteMaskBlue;
    if (mask & 0x01000000u) result |= MTLColorWriteMaskAlpha;
    return (MTLColorWriteMask)result;
}

/* RECOMP_PERF: log work on the pushbuffer thread that takes over 4 ms,
 * the stalls a frame-pacing hitch is made of. */
struct SlowWork {
    const Ma2MetalRenderer *m;
    std::chrono::steady_clock::time_point start;
    char what[160] = {};
    explicit SlowWork(const Ma2MetalRenderer *renderer)
        : m(renderer), start(m->perf ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point()) {}
    ~SlowWork()
    {
        static unsigned printed;
        if (!m->perf || !what[0] || printed >= 400) return;
        double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        if (ms < 4.0) return;
        ++printed;
        fprintf(stderr, "[NV2A-METAL] slow %s %.1f ms\n", what, ms);
    }
};

static id<MTLRenderPipelineState> new_pipeline(Ma2MetalRenderer *m, MTLRenderPipelineDescriptor *desc)
{
    NSError *error = nil;
    id<MTLRenderPipelineState> result = [m->device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!result) fail(m, Failure::Pipeline, "render pipeline", error);
    return result;
}

static void attachment_formats(MTLRenderPipelineDescriptor *desc, MTLPixelFormat depth)
{
    desc.depthAttachmentPixelFormat = depth;
    desc.stencilAttachmentPixelFormat =
        depth == MTLPixelFormatDepth32Float_Stencil8 ? depth : MTLPixelFormatInvalid;
}

/* Channels a draw may write: G8B8 has no red or alpha. */
static MTLColorWriteMask surface_write_mask(uint32_t format, MTLColorWriteMask mask)
{
    if (format == kColorG8B8)
        mask = (MTLColorWriteMask)(mask & (MTLColorWriteMaskGreen | MTLColorWriteMaskBlue));
    return mask;
}

/* The descriptor of a draw pipeline with the given fragment function; nil if
 * the blend state has no Metal equivalent. */
static MTLRenderPipelineDescriptor *describe_pipeline(const PipelineRecipe &r,
                                                      id<MTLFunction> vertex,
                                                      id<MTLFunction> fragment)
{
    MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = vertex;
    desc.fragmentFunction = fragment;
    attachment_formats(desc, (MTLPixelFormat)r.depth_format);
    MTLRenderPipelineColorAttachmentDescriptor *attachment = desc.colorAttachments[0];
    attachment.pixelFormat = MTLPixelFormatBGRA8Unorm;
    attachment.writeMask = surface_write_mask(r.cformat, color_write_mask(r.color_mask));
    attachment.blendingEnabled = r.blend_enable != 0;
    if (r.blend_enable) {
        MTLBlendFactor sr, sa, dr, da;
        MTLBlendOperation op;
        if (!blend_factor(r.blend_src, sr, sa, false) ||
            !blend_factor(r.blend_dst, dr, da, true) ||
            !blend_operation(r.blend_equation, op)) return nil;
        attachment.sourceRGBBlendFactor = sr;
        attachment.sourceAlphaBlendFactor = sa;
        attachment.destinationRGBBlendFactor = dr;
        attachment.destinationAlphaBlendFactor = da;
        attachment.rgbBlendOperation = attachment.alphaBlendOperation = op;
    }
    return desc;
}

/* The words of g that steer the combiner shader, as function constants. */
static FragmentSpec fragment_spec(const Guest &g)
{
    FragmentSpec f = {};
    memcpy(f.control, g.control.value, sizeof(f.control));
    memcpy(f.final_words, g.final_words.value, sizeof(f.final_words));
    memcpy(f.texture_control, g.texture_control.value, sizeof(f.texture_control));
    memcpy(f.border_mode, g.border_mode.value, sizeof(f.border_mode));
    for (unsigned i = 0; i < 4; ++i)
        f.texture_kind[i] = g.tex_info[i].value[2] != 0 ? 1 + (uint32_t)g.tex_info[i].value[3] : 0;
    f.depth_clip = g.misc.value[3] != 0;
    if (f.control[3]) {
        unsigned stages = std::min(f.control[0] & 255u, 8u);
        for (unsigned i = 0; i < stages; ++i) {
            f.programs[i][0] = g.programs[i].value[0];
            f.programs[i][1] = g.programs[i].value[1];
            f.programs[i][2] = g.programs[i].value[2];
            f.programs[i][3] = g.programs[i].value[3];
        }
    } else {
        // Without combiners only final_words.w and stage 0 are read.
        f.control[0] = f.control[1] = f.control[2] = 0;
        f.final_words[0] = f.final_words[1] = 0;
        f.texture_control[0] = 0;
        for (unsigned i = 1; i < 4; ++i) f.texture_kind[i] = f.border_mode[i] = 0;
    }
    if (!f.texture_control[1]) f.final_words[2] = 0;  // alpha function unused
    f.texture_control[2] = f.texture_control[3] = 0;
    return f;
}

static bool same_spec(const FragmentSpec &a, const FragmentSpec &b)
{
    return memcmp(&a, &b, sizeof(a)) == 0;
}

static PipelineRecipe pipeline_recipe(const Nv2aGpuState *s, MTLPixelFormat depth, bool program,
                                      uint64_t program_hash, bool write_depth)
{
    PipelineRecipe r = {};
    r.depth_test = s->depth_test != 0;
    r.blend_enable = s->blend_enable != 0;
    r.blend_src = s->blend_src;
    r.blend_dst = s->blend_dst;
    r.blend_equation = s->blend_equation;
    r.color_mask = s->color_mask;
    r.cformat = s->format & 15u;
    r.depth_format = (uint32_t)depth;
    r.write_depth = write_depth;
    r.program = program;
    r.program_hash = program ? program_hash : 0;
    return r;
}

/* The key of the generic pipeline in the pipeline cache. */
static PipelineKey pipeline_key(const PipelineRecipe &r, bool shaded)
{
    PipelineKey key = {};
    key.recipe = r;
    key.shaded = shaded;
    return key;
}

static uint64_t special_hash(const PipelineKey &key, const FragmentSpec &spec)
{
    return hash_bytes(&spec, sizeof(spec), hash_bytes(&key, sizeof(key), 0x6d61327370656331ull));
}

static constexpr size_t kSpecialEntries = 16384;
static constexpr size_t kStoredPrograms = 2048, kStoredVariants = 4096;

static uint64_t variant_hash(const PipelineRecipe &r, const FragmentSpec &spec)
{
    return hash_bytes(&spec, sizeof(spec), hash_bytes(&r, sizeof(r), 0x6d61327661726e74ull));
}

/* Record a compiled variant in the shader cache. Any thread. */
static void store_variant(const std::shared_ptr<ShaderStore> &store, const PipelineRecipe &r,
                          const FragmentSpec &spec)
{
    std::shared_ptr<ShaderStore> s = store;
    std::pair<PipelineRecipe, FragmentSpec> record(r, spec);
    uint64_t hash = variant_hash(r, spec);
    dispatch_async(s->queue, ^{
        if (s->variants.size() >= kStoredVariants || !s->variant_hashes.insert(hash).second) return;
        s->variants.push_back(record);
        s->dirty.store(true, std::memory_order_relaxed);
    });
}

/* What compiling a fragment variant needs. Completion handlers keep it, so
 * it holds nothing of the renderer itself. */
struct VariantCompiler {
    __strong id<MTLDevice> device = nil;
    __strong id<MTLLibrary> library = nil;
    std::shared_ptr<SpecialCache> cache;
    std::shared_ptr<ShaderStore> store;
    bool sync = false;
};

static VariantCompiler variant_compiler(const Ma2MetalRenderer *m)
{
    VariantCompiler c;
    c.device = m->device;
    c.library = m->library;
    c.cache = m->special;
    c.store = m->store;
    c.sync = m->specialise == 2;
    return c;
}

/* Compile entry's specialised pipeline for r with vertex, in the background
 * unless c.sync, then call finished (if given) on whichever thread
 * completed it. */
static void compile_variant(const VariantCompiler &c, const std::shared_ptr<SpecialPipeline> &entry,
                            const PipelineRecipe &r, id<MTLFunction> vertex,
                            void (^finished)(void) = nil)
{
    MTLRenderPipelineDescriptor *desc = describe_pipeline(r, vertex, nil);
    if (!desc) {
        entry->state.store(SpecialPipeline::Failed, std::memory_order_release);
        if (finished) finished();
        return;
    }
    const FragmentSpec &spec = entry->spec;
    MTLFunctionConstantValues *values = [[MTLFunctionConstantValues alloc] init];
    [values setConstantValue:spec.control type:MTLDataTypeUInt4 atIndex:0];
    [values setConstantValue:spec.final_words type:MTLDataTypeUInt4 atIndex:1];
    [values setConstantValue:spec.texture_control type:MTLDataTypeUInt4 atIndex:2];
    [values setConstantValue:spec.border_mode type:MTLDataTypeUInt4 atIndex:3];
    [values setConstantValue:spec.texture_kind type:MTLDataTypeUInt4 atIndex:4];
    [values setConstantValue:&spec.depth_clip type:MTLDataTypeUInt atIndex:5];
    for (unsigned i = 0; i < 8; ++i)
        [values setConstantValue:spec.programs[i] type:MTLDataTypeUInt4 atIndex:6 + i];
    NSString *name = r.write_depth ? @"ma2_shaded_depth" : @"ma2_shaded";
    std::shared_ptr<SpecialCache> cache = c.cache;
    std::shared_ptr<ShaderStore> store = c.store;
    std::shared_ptr<SpecialPipeline> target = entry;
    PipelineRecipe recipe = r;
    auto start = std::chrono::steady_clock::now();
    void (^done)(id<MTLRenderPipelineState>, NSError *) =
        ^(id<MTLRenderPipelineState> result, NSError *error) {
            auto elapsed = std::chrono::steady_clock::now() - start;
            cache->compile_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
            if (result) {
                target->pipeline = result;
                ++cache->compiled;
                if (store) store_variant(store, recipe, target->spec);
                target->state.store(SpecialPipeline::Ready, std::memory_order_release);
            } else {
                // The generic pipeline keeps drawing this state.
                if (cache->failed++ < 4)
                    fprintf(stderr, "[NV2A-METAL] fragment variant failed: %s\n",
                            error ? error.localizedDescription.UTF8String : "no function");
                target->state.store(SpecialPipeline::Failed, std::memory_order_release);
            }
            if (finished) finished();
        };
    if (c.sync) {
        NSError *error = nil;
        id<MTLFunction> function = [c.library newFunctionWithName:name constantValues:values error:&error];
        id<MTLRenderPipelineState> result = nil;
        if (function) {
            desc.fragmentFunction = function;
            result = [c.device newRenderPipelineStateWithDescriptor:desc error:&error];
        }
        done(result, error);
        return;
    }
    id<MTLDevice> device = c.device;
    [c.library newFunctionWithName:name constantValues:values
                 completionHandler:^(id<MTLFunction> function, NSError *error) {
        if (!function) {
            done(nil, error);
            return;
        }
        desc.fragmentFunction = function;
        [device newRenderPipelineStateWithDescriptor:desc
                                   completionHandler:^(id<MTLRenderPipelineState> result, NSError *failure) {
            done(result, failure);
        }];
    }];
}

/* The specialised pipeline for spec under the generic pipeline's key, or
 * nil while it compiles (or if it failed): the caller then draws with the
 * generic one. */
static id<MTLRenderPipelineState> special_pipeline(Ma2MetalRenderer *m, const PipelineKey &key,
                                                   const PipelineRecipe &r, const FragmentSpec &spec,
                                                   id<MTLFunction> vertex)
{
    uint64_t hash = special_hash(key, spec);
    auto found = m->special->entries.find(hash);
    if (found != m->special->entries.end()) {
        SpecialPipeline &entry = *found->second;
        if (entry.state.load(std::memory_order_acquire) != SpecialPipeline::Ready ||
            !same_spec(entry.spec, spec) || !(entry.key == key)) return nil;
        return entry.pipeline;
    }
    if (m->special->entries.size() >= kSpecialEntries) m->special->entries.clear();
    std::shared_ptr<SpecialPipeline> entry = std::make_shared<SpecialPipeline>();
    entry->spec = spec;
    entry->key = key;
    m->special->entries.emplace(hash, entry);
    compile_variant(variant_compiler(m), entry, r, vertex);
    return entry->state.load(std::memory_order_acquire) == SpecialPipeline::Ready ? entry->pipeline : nil;
}

/* The generic pipeline for key, building it in the background on first
 * use. nil with building set while it builds; nil alone if it failed. */
static id<MTLRenderPipelineState> background_pipeline(Ma2MetalRenderer *m, const PipelineKey &key,
                                                      MTLRenderPipelineDescriptor *desc,
                                                      bool &building)
{
    auto found = m->generic_builds.find(key);
    if (found == m->generic_builds.end()) {
        if (!desc) return nil;
        std::shared_ptr<GenericPipeline> entry = std::make_shared<GenericPipeline>();
        m->generic_builds.emplace(key, entry);
        [m->device newRenderPipelineStateWithDescriptor:desc
                                      completionHandler:^(id<MTLRenderPipelineState> result,
                                                          NSError *error) {
            entry->pipeline = result;
            entry->error = error;
            entry->state.store(result ? GenericPipeline::Ready : GenericPipeline::Failed,
                               std::memory_order_release);
        }];
        building = true;
        return nil;
    }
    std::shared_ptr<GenericPipeline> entry = found->second;
    int state = entry->state.load(std::memory_order_acquire);
    if (state == GenericPipeline::Pending) {
        building = true;
        return nil;
    }
    m->generic_builds.erase(found);
    if (state == GenericPipeline::Failed) {
        fail(m, Failure::Pipeline, "render pipeline", entry->error);
        return nil;
    }
    if (m->draw_pipelines.size() >= 4096) m->draw_pipelines.clear();
    m->draw_pipelines.emplace(key, entry->pipeline);
    return entry->pipeline;
}

/* program is a generated vertex function (with its hash), or nil for the
 * fixed function that takes CPU-transformed vertices. spec, for a shaded
 * draw, selects a specialised fragment function once one has compiled.
 * Given building, a shaded program draw's generic pipeline builds in the
 * background (unless programs compile synchronously): nil with building
 * set means decline until it is ready. */
static id<MTLRenderPipelineState> pipeline(Ma2MetalRenderer *m, const Nv2aGpuState *s,
                                           MTLPixelFormat depth,
                                           id<MTLFunction> program = nil, uint64_t program_hash = 0,
                                           const FragmentSpec *spec = nullptr,
                                           bool *building = nullptr)
{
    bool shaded = s->use_rc || s->textured;
    // Without exact_depth the hardware writes the interpolated depth as a
    // float; with it the shader rounds it to the guest's integer value.
    bool write_depth = s->depth_test && m->exact_depth;
    PipelineRecipe r = pipeline_recipe(s, depth, program != nil, program_hash, write_depth);
    PipelineKey key = pipeline_key(r, shaded);
    id<MTLFunction> vertex = program ? program : m->vertex;
    if (shaded && spec && m->special) {
        id<MTLRenderPipelineState> special = special_pipeline(m, key, r, *spec, vertex);
        if (special) {
            ++m->special_draws;
            return special;
        }
    }
    if (shaded) ++m->generic_draws;
    auto found = m->draw_pipelines.find(key);
    if (found != m->draw_pipelines.end()) return found->second;
    id<MTLFunction> fragment = shaded ? (write_depth ? m->shaded_depth : m->shaded)
                                      : (write_depth ? m->color_depth : m->color);
#ifdef MA2_METAL_TESTING
    if (write_depth) ++m->depth_write_pipelines;
#endif
    if (program && shaded && building && !m->sync_programs) {
        if (m->generic_builds.count(key)) return background_pipeline(m, key, nil, *building);
        return background_pipeline(m, key, describe_pipeline(r, vertex, fragment), *building);
    }
    SlowWork slow(m);
    snprintf(slow.what, sizeof slow.what, "generic pipeline program=%016llx shaded=%d",
             (unsigned long long)program_hash, (int)shaded);
    MTLRenderPipelineDescriptor *desc = describe_pipeline(r, vertex, fragment);
    id<MTLRenderPipelineState> result = desc ? new_pipeline(m, desc) : nil;
    if (!result) return nil;
    if (m->draw_pipelines.size() >= 4096) m->draw_pipelines.clear();
    m->draw_pipelines.emplace(key, result);
    return result;
}

static id<MTLRenderPipelineState> clear_pipeline(Ma2MetalRenderer *m, bool has_color,
                                                 MTLColorWriteMask mask, MTLPixelFormat depth)
{
    NSString *key = [NSString stringWithFormat:@"c%u:%lu:%lu", has_color,
                     (unsigned long)mask, (unsigned long)depth];
    id<MTLRenderPipelineState> cached = m->pipelines[key];
    if (cached) return cached;
    MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = m->clear_vertex;
    desc.fragmentFunction = depth != MTLPixelFormatInvalid ? m->clear_depth : m->clear_color;
    attachment_formats(desc, depth);
    desc.colorAttachments[0].pixelFormat = has_color ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatInvalid;
    desc.colorAttachments[0].writeMask = has_color ? mask : MTLColorWriteMaskNone;
    id<MTLRenderPipelineState> result = new_pipeline(m, desc);
    if (result) m->pipelines[key] = result;
    return result;
}

/* Depth/stencil test for one draw. func is 0..7 for NV2A's 0x200..0x207, or
 * 8 for "always" on a draw without a depth test. Ops are MTLStencilOperation. */
struct DepthStencil {
    uint32_t func = 8;
    bool write = false, stencil = false;
    uint32_t stencil_func = 7, fail = 0, zfail = 0, zpass = 0, read = 0xff, mask = 0xff;
};

static bool stencil_operation(uint32_t op, uint32_t &out)
{
    switch (op) {
    case 0x1e00: out = MTLStencilOperationKeep; return true;
    case 0: out = MTLStencilOperationZero; return true;
    case 0x1e01: out = MTLStencilOperationReplace; return true;
    case 0x1e02: out = MTLStencilOperationIncrementClamp; return true;
    case 0x1e03: out = MTLStencilOperationDecrementClamp; return true;
    case 0x150a: out = MTLStencilOperationInvert; return true;
    case 0x8507: out = MTLStencilOperationIncrementWrap; return true;
    case 0x8508: out = MTLStencilOperationDecrementWrap; return true;
    default: return false;
    }
}

/* The draw's depth/stencil test, or false if Metal cannot express it. */
static bool draw_depth_stencil(const Nv2aGpuState *s, DepthStencil &k)
{
    k = DepthStencil();
    if (s->depth_test) {
        if (s->depth_func < 0x200 || s->depth_func > 0x207) return false;
        k.func = s->depth_func - 0x200;
        k.write = s->depth_mask != 0;
    }
    if (!s->stencil_test) return true;
    if (s->stencil_func < 0x200 || s->stencil_func > 0x207 ||
        !stencil_operation(s->stencil_fail, k.fail) ||
        !stencil_operation(s->stencil_zfail, k.zfail) ||
        !stencil_operation(s->stencil_zpass, k.zpass))
        return false;
    k.stencil = true;
    k.stencil_func = s->stencil_func - 0x200;
    k.read = s->stencil_read_mask & 0xff;
    k.mask = s->stencil_write_mask & 0xff;
    return true;
}

static bool writes_stencil(const DepthStencil &k)
{
    return k.stencil && k.mask &&
           (k.fail != MTLStencilOperationKeep || k.zfail != MTLStencilOperationKeep ||
            k.zpass != MTLStencilOperationKeep);
}

static id<MTLDepthStencilState> depth_state(Ma2MetalRenderer *m, const DepthStencil &k)
{
    uint64_t packed = (uint64_t)k.func | (uint64_t)k.write << 4 | (uint64_t)k.stencil << 5;
    if (k.stencil)
        packed |= (uint64_t)k.stencil_func << 6 | (uint64_t)k.fail << 10 |
                  (uint64_t)k.zfail << 13 | (uint64_t)k.zpass << 16 |
                  (uint64_t)k.read << 19 | (uint64_t)k.mask << 27;
    auto found = m->depth_states.find(packed);
    if (found != m->depth_states.end()) return found->second;
    static const MTLCompareFunction compare[] = {
        MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual,
        MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionNotEqual,
        MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways, MTLCompareFunctionAlways
    };
    MTLDepthStencilDescriptor *desc = [[MTLDepthStencilDescriptor alloc] init];
    desc.depthCompareFunction = compare[k.func];
    desc.depthWriteEnabled = k.write;
    if (k.stencil) {
        MTLStencilDescriptor *stencil = [[MTLStencilDescriptor alloc] init];
        stencil.stencilCompareFunction = compare[k.stencil_func];
        stencil.stencilFailureOperation = (MTLStencilOperation)k.fail;
        stencil.depthFailureOperation = (MTLStencilOperation)k.zfail;
        stencil.depthStencilPassOperation = (MTLStencilOperation)k.zpass;
        stencil.readMask = k.read;
        stencil.writeMask = k.mask;
        desc.frontFaceStencil = stencil;
        desc.backFaceStencil = stencil;
    }
    id<MTLDepthStencilState> result = [m->device newDepthStencilStateWithDescriptor:desc];
    if (!result) {
        fail(m, Failure::Resource, "depth state");
        return nil;
    }
    m->depth_states.emplace(packed, result);
    return result;
}

static void report_operation(Ma2MetalRenderer *m, bool draw, int accepted)
{
    uint64_t &counter = draw
        ? (accepted ? m->draw_accepted : m->draw_declined)
        : (accepted ? m->clear_accepted : m->clear_declined);
    ++counter;
    uint64_t total = m->clear_accepted + m->clear_declined
                   + m->draw_accepted + m->draw_declined;
    if (!m->perf || (total != 1 && (total & 4095u) != 0)) return;
    char waits[512];
    size_t used = 0;
    waits[0] = 0;
    for (unsigned i = 0; i < WaitCount; ++i)
        if (m->wait_reasons[i])
            used += (size_t)snprintf(waits + used, sizeof(waits) - used, " %s=%llu",
                                     kWaitNames[i], (unsigned long long)m->wait_reasons[i]);
    if (!used) snprintf(waits, sizeof(waits), " none");
    double gpu_busy;
    {
        std::lock_guard<std::mutex> hold(m->completions->lock);
        gpu_busy = m->completions->gpu_busy;
    }
    char declines[256];
    used = 0;
    declines[0] = 0;
    for (unsigned i = 0; i < DeclineCount; ++i)
        if (m->declines[i])
            used += (size_t)snprintf(declines + used, sizeof(declines) - used, " %s=%llu",
                                     kDeclineNames[i], (unsigned long long)m->declines[i]);
    fprintf(stderr,
            "[NV2A-METAL] operations=%llu submissions=%llu waits=%llu "
            "clear=%llu accepted/%llu declined draw=%llu accepted/%llu declined "
            "loads=%llu/%llu writebacks=%llu/%llu textures=%llu hit/%llu miss %.1fMB "
            "rtt=%llu blit/%llu reuse surfaces=%zu deferred=%llu reports=%llu async "
            "present=%llu gpu/%llu cpu/%llu shown flips=%llu gpu-busy=%.1fms "
            "window-gpu=%.1fms upscaled=%llu "
            "passes=%llu render/%llu blit/%llu compute scene=%ux%u rescaled=%llu "
            "waits:%s declines:%s\n",
            (unsigned long long)total, (unsigned long long)m->submissions,
            (unsigned long long)m->waits,
            (unsigned long long)m->clear_accepted, (unsigned long long)m->clear_declined,
            (unsigned long long)m->draw_accepted, (unsigned long long)m->draw_declined,
            (unsigned long long)m->color_loads, (unsigned long long)m->depth_loads,
            (unsigned long long)m->color_writebacks, (unsigned long long)m->depth_writebacks,
            (unsigned long long)m->texture_hits, (unsigned long long)m->texture_misses,
            m->texture_bytes / 1048576.0,
            (unsigned long long)m->surface_copy_blits, (unsigned long long)m->surface_copy_hits,
            m->surfaces.size(), (unsigned long long)m->deferred_writebacks,
            (unsigned long long)m->reports_async, (unsigned long long)m->gpu_presents,
            (unsigned long long)m->present_fallbacks,
            (unsigned long long)(m->presenter ? m->presenter->drawn.load() : 0),
            (unsigned long long)m->flips, gpu_busy * 1000.0,
            m->presenter ? m->presenter->window_gpu_ns.load() / 1e6 : 0.0,
            (unsigned long long)(m->presenter ? m->presenter->upscales.load() : 0),
            (unsigned long long)m->render_passes, (unsigned long long)m->blit_passes,
            (unsigned long long)m->compute_passes, m->scene.x(kPresentWidth),
            m->scene.y(kPresentHeight), (unsigned long long)m->rescales, waits,
            used ? declines : " none");
    if (m->presenter && m->presenter->fingerprint) {
        Presenter &p = *m->presenter;
        Presenter::Content c;
        {
            std::lock_guard<std::mutex> hold(p.lock);
            c = p.content;
            // The longest run is per report; one still going carries over.
            p.content.window_run = p.content.run;
            p.content.window_run_ms = (p.content.last_time - p.content.run_start) * 1000.0;
        }
        fprintf(stderr,
                "[NV2A-METAL] frame content: frames=%llu repeats=%llu "
                "longest-repeat=%llu frames/%.1fms\n",
                (unsigned long long)c.frames, (unsigned long long)c.repeats,
                (unsigned long long)c.window_run, c.window_run_ms);
    }
    if (m->special)
        fprintf(stderr,
                "[NV2A-METAL] fragment variants: draws=%llu special/%llu generic "
                "compiled=%llu failed=%llu compile=%.1fms\n",
                (unsigned long long)m->special_draws, (unsigned long long)m->generic_draws,
                (unsigned long long)m->special->compiled.load(),
                (unsigned long long)m->special->failed.load(),
                m->special->compile_us.load() / 1000.0);
    if (!m->programs) return;
    used = 0;
    declines[0] = 0;
    for (unsigned i = 0; i < DeclineCount; ++i)
        if (m->program_declines[i])
            used += (size_t)snprintf(declines + used, sizeof(declines) - used, " %s=%llu",
                                     kDeclineNames[i], (unsigned long long)m->program_declines[i]);
    fprintf(stderr,
            "[NV2A-METAL] vertex programs: draws=%llu gpu/%llu cpu gpu-fetch=%llu %.1fMB "
            "compiled=%llu failed=%llu compile=%.1fms pipeline-builds=%llu "
            "cpu-transform reasons:%s\n",
            (unsigned long long)m->program_accepted, (unsigned long long)m->program_declined,
            (unsigned long long)m->fetch_accepted, m->fetch_bytes / 1048576.0,
            (unsigned long long)m->programs->compiled.load(),
            (unsigned long long)m->programs->failed.load(),
            m->programs->compile_us.load() / 1000.0,
            (unsigned long long)m->generic_deferred, used ? declines : " none");
}

// ---------------------------------------------------------------------------
// Clears

/* R5G6B5 surfaces are not resident: clear guest RAM directly after flushing
 * any resident surface that shares the memory. */
static int clear_unresident(Ma2MetalRenderer *m, const Nv2aGpuState *s, const Geometry &g,
                            uint32_t mask, uint32_t color, float depth_value,
                            bool color_write, bool depth_write, bool stencil_write)
{
    uint32_t cformat = s->format & 15u, zformat = (s->format >> 4) & 15u;
    Surface color_surface = {}, z_surface = {};
    if (color_write && !mapped_surface(s->color_va, s->pitch, s->bpp, g, color_surface)) return 0;
    if ((depth_write || stencil_write) && !depth_surface(s, g, z_surface)) return 0;
    if (color_write && (depth_write || stencil_write) && overlap(color_surface, z_surface)) return 0;
    for (const Surface *surface : {&color_surface, &z_surface}) {
        unsigned domain;
        uint64_t offset;
        bool keep_aliased = false;
        if (surface->bytes && ma2_metal_backing(surface->va, surface->bytes, &domain, &offset) &&
            !evict_aliases(m, domain, offset, surface->bytes, nullptr, keep_aliased))
            return 1;
    }
    if (!finish(m, WaitClear)) return 1;

    size_t pixels = (size_t)g.w * g.h;
    size_t color_bytes = color_write ? pixels * s->bpp : 4;
    size_t depth_bytes = depth_write || stencil_write ? pixels * z_surface.bpp : 4;
    id<MTLBuffer> colors = [m->device newBufferWithLength:color_bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> depths = [m->device newBufferWithLength:depth_bytes options:MTLResourceStorageModeShared];
    if (!colors || !depths || !ensure_command(m)) {
        fail(m, Failure::Resource, "clear buffers or command buffer");
        return 1;
    }
    if (color_write) copy_from_guest(colors.contents, color_surface, g);
    if (depth_write || stencil_write) copy_from_guest(depths.contents, z_surface, g);
    Clear constants = {g.w, g.h, cformat, zformat, mask, color,
                       depth_write ? (uint32_t)depth_value : 0, s->stencil_clear & 255u};
    id<MTLComputeCommandEncoder> encoder = [m->command computeCommandEncoder];
    ++m->compute_passes;
    if (!encoder) {
        fail(m, Failure::Resource, "clear encoder");
        return 1;
    }
    [encoder setComputePipelineState:m->clear];
    [encoder setBuffer:colors offset:0 atIndex:0];
    [encoder setBuffer:depths offset:0 atIndex:1];
    [encoder setBytes:&constants length:sizeof(constants) atIndex:2];
    [encoder dispatchThreads:MTLSizeMake(g.w, g.h, 1)
       threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [encoder endEncoding];
    if (!finish(m, WaitClear)) return 1;
    if (color_write) copy_to_guest(color_surface, g, colors.contents);
    if (depth_write || stencil_write) copy_to_guest(z_surface, g, depths.contents);
    return 1;
}

static int clear_impl(Ma2MetalRenderer *m, const Nv2aGpuState *s, uint32_t mask,
                      uint32_t color, float depth_value)
{
    Geometry g;
    if (!geometry(s, g) || (mask & ~0xf3u)) return 0;
    uint32_t cformat = s->format & 15u, zformat = (s->format >> 4) & 15u;
    bool color_write = (mask & clear_color_bits(cformat)) != 0;
    bool depth_write = (mask & 1u) != 0;
    bool stencil_write = (mask & 2u) != 0;
    if (stencil_write && zformat == 1) stencil_write = false;
    if (!color_write && !depth_write && !stencil_write) return 1;
    if ((depth_write || stencil_write) && zformat != 1 && zformat != 2) return 0;
    float max_depth = zformat == 1 ? 65535.0f : 16777215.0f;
    if (depth_write && (!std::isfinite(depth_value) || depth_value < 0 ||
                        depth_value > max_depth || std::trunc(depth_value) != depth_value))
        return 0;
    if (cformat == kColorR5G6B5)
        return clear_unresident(m, s, g, mask, color, depth_value,
                                color_write, depth_write, stencil_write);
    // A swizzled colour target's depth layout is not modelled.
    if (g.swizzled && (depth_write || stencil_write)) return 0;

    Surface color_surface = {}, z_surface = {};
    if (color_write && !color_surface_of(s, g, color_surface)) return 0;
    if ((depth_write || stencil_write) && !depth_surface(s, g, z_surface)) return 0;
    if (color_write && (depth_write || stencil_write) && overlap(color_surface, z_surface)) return 0;

    bool declined = false;
    Resident *target = nullptr, *depth = nullptr;
    if (color_write) {
        target = resident(m, false, s->color_va, color_pitch(s, g), s->bpp, cformat, g.height,
                          nullptr, declined, g.swizzled,
                          surface_scale(m, g.width, g.height, g.swizzled));
        if (!target) return declined && !m->failed ? 0 : 1;
    }
    if (depth_write || stencil_write) {
        uint32_t bpp, pitch;
        depth_pitch(s, g, bpp, pitch);
        depth = resident(m, true, s->depth_va, pitch, bpp, zformat, g.height, target, declined,
                         false, target ? target->scale : surface_scale(m, pitch / bpp, g.height, false));
        if (!depth) return declined && !m->failed ? 0 : 1;
    }

    if (!begin_pass(m, target, depth)) return 1;
    const Scale &scale = (target ? target : depth)->scale;
    // A reused pass may carry a depth attachment this clear does not touch.
    MTLPixelFormat depth_format = m->pass_depth ? m->pass_depth->texture.pixelFormat
                                                : MTLPixelFormatInvalid;
    bool pass_depth = m->pass_depth != nullptr;
    MTLColorWriteMask write_mask = MTLColorWriteMaskNone;
    if (color_write) {
        NSUInteger bits = 0;
        if (mask & 0x10u) bits |= MTLColorWriteMaskRed;
        if (mask & 0x20u) bits |= MTLColorWriteMaskGreen;
        if (mask & 0x40u) bits |= MTLColorWriteMaskBlue;
        if (mask & 0x80u) bits |= MTLColorWriteMaskAlpha;
        write_mask = surface_write_mask(cformat, (MTLColorWriteMask)bits);
    }
    DepthStencil clear_test;
    clear_test.write = depth_write;
    if (stencil_write) {
        clear_test.stencil = true;
        clear_test.fail = clear_test.zfail = clear_test.zpass = MTLStencilOperationReplace;
    }
    id<MTLRenderPipelineState> state = clear_pipeline(m, m->pass_color != nullptr, write_mask, depth_format);
    id<MTLDepthStencilState> z_state = pass_depth ? depth_state(m, clear_test) : nil;
    if (!state || (pass_depth && !z_state)) return 1;
    ClearValue value = {};
    value.color[0] = ((color >> 16) & 255) / 255.0f;
    value.color[1] = ((color >> 8) & 255) / 255.0f;
    value.color[2] = (color & 255) / 255.0f;
    value.color[3] = (color >> 24) / 255.0f;
    value.depth[0] = depth_write ? (float)((double)depth_value / (double)max_depth) : 0.0f;
    set_visibility(m, false);
    [m->encoder setRenderPipelineState:state];
    if (z_state) [m->encoder setDepthStencilState:z_state];
    if (stencil_write) [m->encoder setStencilReferenceValue:s->stencil_clear & 255u];
    // Host pixels [x(g.x), x(g.x + g.w)) are exactly the guest rectangle's.
    uint32_t hx = scale.x(g.x), hy = scale.y(g.y);
    uint32_t hw = scale.x(g.x + g.w) - hx, hh = scale.y(g.y + g.h) - hy;
    MTLViewport viewport = {(double)hx, (double)hy, (double)hw, (double)hh, 0, 1};
    MTLScissorRect scissor = {hx, hy, hw, hh};
    [m->encoder setViewport:viewport];
    [m->encoder setScissorRect:scissor];
    [m->encoder setCullMode:MTLCullModeNone];
    [m->encoder setDepthClipMode:MTLDepthClipModeClamp];
    [m->encoder setFragmentBytes:&value length:sizeof(value) atIndex:0];
    [m->encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    if (target) {
        target->dirty.add(g.x, g.y, g.w, g.h);
        ++target->version;
    }
    if (depth) {
        depth->dirty.add(g.x, g.y, g.w, g.h);
        ++depth->version;
    }
    after_draw(m);
    return 1;
}

// ---------------------------------------------------------------------------
// Draws

static void unpack_color(uint32_t color, Float4 &out)
{
    out.value[0] = ((color >> 16) & 255) / 255.0f;
    out.value[1] = ((color >> 8) & 255) / 255.0f;
    out.value[2] = (color & 255) / 255.0f;
    out.value[3] = (color >> 24) / 255.0f;
}

static void guest_constants(const Nv2aGpuState *s, Guest &g)
{
    g = {};
    g.control.value[0] = s->rc.control;
    g.control.value[1] = s->rc.stage_program;
    g.control.value[2] = s->clip_plane_mode;
    g.control.value[3] = s->use_rc != 0;
    g.final_words.value[0] = s->rc.final0;
    g.final_words.value[1] = s->rc.final1;
    g.final_words.value[2] = s->alpha_func;
    g.final_words.value[3] = s->textured ? (s->legacy ? 1 : 2) : 0;
    g.misc.value[0] = s->alpha_ref / 255.0f;
    float max_depth = ((s->format >> 4) & 15u) == 1 ? 65535.0f : 16777215.0f;
    g.misc.value[1] = s->clip_min / max_depth;
    g.misc.value[2] = s->clip_max > 0 ? s->clip_max / max_depth : 1.0f;
    g.misc.value[3] = !s->z_clamp && (g.misc.value[1] > 0 || g.misc.value[2] < 1);
    unpack_color(s->fog_color, g.fog_color);
    std::swap(g.fog_color.value[0], g.fog_color.value[2]);
    unpack_color(s->rc.final_c0, g.final_c0);
    unpack_color(s->rc.final_c1, g.final_c1);
    g.texture_control.value[0] = s->rc.other_stage_input;
    g.texture_control.value[1] = s->alpha_test != 0;
    for (unsigned i = 0; i < 8; ++i) {
        g.programs[i].value[0] = s->rc.color_icw[i];
        g.programs[i].value[1] = s->rc.alpha_icw[i];
        g.programs[i].value[2] = s->rc.color_ocw[i];
        g.programs[i].value[3] = s->rc.alpha_ocw[i];
        unpack_color(s->rc.factor0[i], g.factor0[i]);
        unpack_color(s->rc.factor1[i], g.factor1[i]);
    }
    for (unsigned i = 0; i < 4; ++i) {
        memcpy(g.bump_matrix[i].value, s->bump_matrix[i], sizeof(s->bump_matrix[i]));
        g.bump_luminance[i].value[0] = s->bump_scale[i];
        g.bump_luminance[i].value[1] = s->bump_offset[i];
    }
    memcpy(g.eye_vector.value, s->eye_vector, sizeof(s->eye_vector));
}

static bool stage_texture(uint32_t mode, bool &sampled)
{
    switch (mode) {
    case 0: case 4: case 5: case 10: case 17:
        sampled = false;
        return true;
    case 1: case 2: case 3: case 6: case 7: case 9:
    case 11: case 12: case 13: case 14: case 15: case 16: case 18:
        sampled = true;
        return true;
    default:
        return false;
    }
}

/* Validate every stage and describe the guest levels; nothing is decoded. */
static bool prepare_textures(const Nv2aGpuState *s, Nv2aGpuTexel texel,
                             Guest &g, TextureUpload (&uploads)[4], Decline &reason)
{
    for (unsigned stage = 0; stage < 4; ++stage) {
        uint32_t mode = s->use_rc ? (s->rc.stage_program >> (stage * 5)) & 31u : 0;
        bool sampled = !s->use_rc && s->textured && stage == 0;
        reason = DeclineTextureStage;
        if (s->use_rc && !stage_texture(mode, sampled)) return false;
        if (mode == 6 || mode == 7) {
            for (float value : s->bump_matrix[stage])
                if (!std::isfinite(value)) return false;
            if (mode == 7 && (!std::isfinite(s->bump_scale[stage]) ||
                              !std::isfinite(s->bump_offset[stage]))) return false;
        }
        if (mode == 18)
            for (float value : s->eye_vector)
                if (!std::isfinite(value)) return false;
        if (!sampled) continue;

        const Nv2aGpuTexture &t = s->textures[stage];
        reason = DeclineTextureFormat;
        if (!texel || !t.valid || !t.width || !t.height ||
            t.width > kMaxExtent || t.height > kMaxExtent ||
            t.dimensionality > 3)
            return false;
        // Volumes: only PROJECT3D reads the third coordinate. The CPU samples
        // a volume at w = 0 in every other mode; those draws stay on the CPU.
        bool volume = t.dimensionality == 3;
        uint32_t depth = volume ? t.depth : 1;
        if (volume && (mode != 2 || t.cube || !depth || depth > kMaxVolumeExtent ||
                       t.width > kMaxVolumeExtent || t.height > kMaxVolumeExtent))
            return false;
        bool border = t.addr_u == 4 || t.addr_v == 4 || (volume && t.addr_w == 4);
        // Other border colours are blended in the shader by coverage, which
        // is exact only for one level and one filter, as the CPU samples.
        bool custom_border = border && t.border_color != 0 &&
            t.border_color != 0xff000000u && t.border_color != 0xffffffffu;
        if (custom_border && (t.cube || volume)) return false;

        uint32_t block = d3d8_format_dxt_block_bytes(t.color);
        bool packed = block || d3d8_format_is_swizzled(t.color);
        uint32_t texel_bytes = nv2a_texture_texel_bytes(t.color);
        uint64_t row_pixels = (t.color == 0x24 || t.color == 0x25)
            ? ((uint64_t)t.width + 1) & ~UINT64_C(1) : t.width;
        if (!packed && (!t.pitch || row_pixels * texel_bytes > t.pitch)) return false;
        // Cube maps: square swizzled or compressed faces, as the CPU samples them.
        if (t.cube && (!packed || t.width != t.height)) return false;
        // Volumes: swizzled or compressed, so coordinates are normalised.
        if (volume && !packed) return false;

        uint32_t min_filter = (t.filter >> 16) & 255, mag_filter = (t.filter >> 24) & 15;
        TextureUpload &upload = uploads[stage];
        upload.sampled = true;
        upload.mipmapped = packed && min_filter >= 3 && min_filter <= 6;
        upload.min_linear = min_filter == 2 || min_filter == 4 || min_filter == 6 || min_filter == 7;
        upload.mag_linear = mag_filter == 2 || mag_filter == 4;
        // Anisotropy applies only to linear/linear filtering, as in the D3D11
        // backend. The custom-border blend assumes plain bilinear coverage.
        if (((t.control0 >> 4) & 3) && upload.min_linear && upload.mag_linear) {
            if (custom_border) return false;
            upload.anisotropy = 1u << ((t.control0 >> 4) & 3);
        }
        if (custom_border) {
            if (upload.mipmapped || upload.min_linear != upload.mag_linear) return false;
            unpack_color(t.border_color, g.border_color[stage]);
            g.border_mode.value[stage] = (t.addr_u == 4 ? 1u : 0u) | (t.addr_v == 4 ? 2u : 0u) |
                                         (upload.mag_linear ? 4u : 0u);
        }
        uint32_t levels = upload.mipmapped && t.levels ? std::min(t.levels, 13u) : 1;
        uint32_t max_levels = 1;
        for (uint32_t extent = std::max({t.width, t.height, depth}); extent > 1; extent >>= 1)
            ++max_levels;
        if (levels > max_levels) return false;
        upload.max_lod = upload.mipmapped ? (float)(levels - 1) : 0;
        if (t.control0 && upload.mipmapped) {
            uint32_t lo = (t.control0 >> 18) & 4095, hi = (t.control0 >> 6) & 4095;
            upload.min_lod = (float)std::min(lo, levels - 1);
            upload.max_lod = (float)std::min(hi, levels - 1);
            if (upload.min_lod > upload.max_lod) upload.min_lod = upload.max_lod;
        }
        int32_t bias = (int32_t)(t.filter & 0x1fff);
        if (bias & 0x1000) bias -= 0x2000;
        g.texture_bias.value[stage] = bias / 256.0f;
        g.tex_info[stage].value[0] = packed ? 1.0f : 1.0f / t.width;
        g.tex_info[stage].value[1] = packed ? 1.0f : 1.0f / t.height;
        g.tex_info[stage].value[2] = 1;
        g.tex_info[stage].value[3] = volume ? 2.0f : t.cube ? 1.0f : 0.0f;
        upload.volume = volume;

        uint64_t offset = 0, decoded_bytes = 0;
        upload.levels.reserve(levels);
        for (uint32_t level = 0; level < levels; ++level) {
            uint32_t width = std::max(t.width >> level, 1u);
            uint32_t height = std::max(t.height >> level, 1u);
            uint32_t slices = std::max(depth >> level, 1u);
            uint64_t bytes = (block ? (uint64_t)((width + 3) / 4) * ((height + 3) / 4) * block
                            : packed ? (uint64_t)width * height * texel_bytes
                                     : (uint64_t)t.pitch * height) * slices;
            decoded_bytes += (uint64_t)width * height * slices * 4;
            if (bytes > kMaxTextureBytes || offset + bytes > kMaxTextureBytes ||
                decoded_bytes > kMaxTextureBytes ||
                offset + bytes > UINT64_C(0x100000000) - t.offset)
                return false;
            Nv2aGpuTexture descriptor = t;
            descriptor.offset += (uint32_t)offset;
            descriptor.width = width;
            descriptor.height = height;
            descriptor.depth = slices;
            upload.levels.push_back({descriptor, bytes});
            offset += bytes;
        }
        upload.span = offset;
        if (t.cube) {
            upload.cube = true;
            upload.face_stride = (offset + 127) & ~UINT64_C(127);
            upload.span = upload.face_stride * 5 + offset;
            if (upload.span > kMaxTextureBytes || decoded_bytes * 6 > kMaxTextureBytes ||
                upload.span > UINT64_C(0x100000000) - t.offset)
                return false;
        }
    }
    return true;
}

static MTLSamplerAddressMode texture_address(uint32_t mode)
{
    switch (mode) {
    case 1: return MTLSamplerAddressModeRepeat;
    case 2: return MTLSamplerAddressModeMirrorRepeat;
    case 4: return MTLSamplerAddressModeClampToBorderColor;
    default: return MTLSamplerAddressModeClampToEdge;
    }
}

static id<MTLSamplerState> sampler(Ma2MetalRenderer *m, const Nv2aGpuTexture &t,
                                   const TextureUpload &upload)
{
    uint32_t min_filter = (t.filter >> 16) & 255;
    uint32_t mip = !upload.mipmapped ? 0 : min_filter >= 5 ? 2 : 1;
    // Any other colour samples transparent black; the shader adds the rest.
    uint32_t border = t.border_color == 0xff000000u ? 1 : t.border_color == 0xffffffffu ? 2 : 0;
    uint64_t key = (uint64_t)(t.addr_u & 7) | (uint64_t)(t.addr_v & 7) << 3 |
                   (uint64_t)upload.min_linear << 6 | (uint64_t)upload.mag_linear << 7 |
                   (uint64_t)mip << 8 | (uint64_t)border << 10 |
                   (uint64_t)__builtin_ctz(upload.anisotropy) << 12 |
                   (uint64_t)(uint32_t)(upload.min_lod * 16) << 16 |
                   (uint64_t)(uint32_t)(upload.max_lod * 16) << 32 |
                   (uint64_t)(upload.volume ? t.addr_w & 7 : 0) << 48;
    auto found = m->samplers.find(key);
    if (found != m->samplers.end()) return found->second;
    MTLSamplerDescriptor *desc = [[MTLSamplerDescriptor alloc] init];
    desc.normalizedCoordinates = YES;
    desc.sAddressMode = texture_address(t.addr_u);
    desc.tAddressMode = texture_address(t.addr_v);
    desc.rAddressMode = upload.volume ? texture_address(t.addr_w) : MTLSamplerAddressModeClampToEdge;
    desc.minFilter = upload.min_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    desc.magFilter = upload.mag_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    desc.mipFilter = mip == 0 ? MTLSamplerMipFilterNotMipmapped :
                     mip == 2 ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
    desc.maxAnisotropy = upload.anisotropy;
    desc.lodMinClamp = upload.min_lod;
    desc.lodMaxClamp = upload.max_lod;
    desc.borderColor = border == 1 ? MTLSamplerBorderColorOpaqueBlack :
                       border == 2 ? MTLSamplerBorderColorOpaqueWhite :
                                     MTLSamplerBorderColorTransparentBlack;
    id<MTLSamplerState> result = [m->device newSamplerStateWithDescriptor:desc];
    if (!result) {
        fail(m, Failure::Resource, "sampler");
        return nil;
    }
    m->samplers.emplace(key, result);
    return result;
}

/* Bring guest RAM up to date wherever a resident surface wrote the range. */
static bool flush_writes(Ma2MetalRenderer *m, uint32_t va, uint64_t bytes)
{
    unsigned domain;
    uint64_t offset;
    if (!bytes || bytes > SIZE_MAX || !ma2_metal_backing(va, (size_t)bytes, &domain, &offset))
        return true;
    for (auto &surface : m->surfaces)
        if (!surface->dirty.empty() && aliases(*surface, domain, offset, (size_t)bytes) &&
            !write_back(m, *surface, WaitTexture))
            return false;
    // Write-backs the GPU has already finished reach guest RAM without a wait.
    retire(m);
    return !pending_overlap(m, domain, offset, (size_t)bytes) || finish(m, WaitTexture);
}

static void evict_textures(Ma2MetalRenderer *m)
{
    if (m->texture_bytes <= kTextureCacheBytes) return;
    std::vector<std::pair<uint64_t, uint64_t>> order;
    order.reserve(m->textures.size());
    for (auto &entry : m->textures) order.push_back({entry.second.used, entry.first});
    std::sort(order.begin(), order.end());
    for (auto &entry : order) {
        if (m->texture_bytes <= kTextureCacheBytes / 2) break;
        auto found = m->textures.find(entry.second);
        m->texture_bytes -= found->second.bytes;
        m->textures.erase(found);
    }
}

/* Returns 1 with the texture, 0 to decline (nothing issued), -1 on failure. */
/* Z24S8 to the guest's dwords, on the GPU and in command order: blit depth
 * and stencil to buffers, pack them, blit the dwords into copy.texture. The
 * dword's little-endian bytes are BGRA8's B,G,R,A, as LIN_A8R8G8B8 decodes. */
static bool encode_depth_pack(Ma2MetalRenderer *m, Resident &source, SurfaceCopy &copy)
{
    uint32_t w = copy.pixel_width, h = copy.pixel_height;
    size_t pixels = (size_t)w * h;
    if (!copy.depth) {
        copy.depth = [m->device newBufferWithLength:pixels * 4 options:MTLResourceStorageModePrivate];
        copy.stencil = [m->device newBufferWithLength:pixels options:MTLResourceStorageModePrivate];
        copy.packed = [m->device newBufferWithLength:pixels * 4 options:MTLResourceStorageModePrivate];
        if (!copy.depth || !copy.stencil || !copy.packed) {
            fail(m, Failure::Resource, "depth texture buffers");
            return false;
        }
    }
    MTLOrigin origin = {0, 0, 0};
    MTLSize size = {w, h, 1};
    id<MTLBlitCommandEncoder> blit = blit_encoder(m);
    if (!blit) return false;
    [blit copyFromTexture:source.texture sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                 toBuffer:copy.depth destinationOffset:0 destinationBytesPerRow:(NSUInteger)w * 4
  destinationBytesPerImage:pixels * 4 options:MTLBlitOptionDepthFromDepthStencil];
    [blit copyFromTexture:source.texture sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                 toBuffer:copy.stencil destinationOffset:0 destinationBytesPerRow:w
  destinationBytesPerImage:pixels options:MTLBlitOptionStencilFromDepthStencil];
    [blit endEncoding];
    id<MTLComputeCommandEncoder> encoder = [m->command computeCommandEncoder];
    ++m->compute_passes;
    if (!encoder) {
        fail(m, Failure::Resource, "depth pack encoder");
        return false;
    }
    uint32_t extent[2] = {w, h};
    [encoder setComputePipelineState:m->pack_depth];
    [encoder setBuffer:copy.depth offset:0 atIndex:0];
    [encoder setBuffer:copy.stencil offset:0 atIndex:1];
    [encoder setBuffer:copy.packed offset:0 atIndex:2];
    [encoder setBytes:extent length:sizeof(extent) atIndex:3];
    [encoder dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [encoder endEncoding];
    blit = [m->command blitCommandEncoder];
    if (!blit) {
        fail(m, Failure::Resource, "blit encoder");
        return false;
    }
    [blit copyFromBuffer:copy.packed sourceOffset:0 sourceBytesPerRow:(NSUInteger)w * 4
       sourceBytesPerImage:pixels * 4 sourceSize:size toTexture:copy.texture destinationSlice:0
          destinationLevel:0 destinationOrigin:origin];
    [blit endEncoding];
    return true;
}

/* Render to texture: a linear texture that is exactly a resident colour
 * surface is copied on the GPU, in command order, instead of written back,
 * waited for and decoded texel by texel. So is a single-level swizzled
 * A8R8G8B8/X8R8G8B8 texture with a swizzled surface's address and extent.
 * Channels match the CPU decoder: A8R8G8B8 and LIN_G8B8 (0xFF000000 | G:B)
 * are the resident texels as stored; X8R8G8B8 reads alpha as one. A Z24S8 depth surface read as
 * LIN_A8R8G8B8/X8R8G8B8 is packed to its guest dwords by a compute pass.
 * Returns 0 when not applicable. */
static int resolve_resident(Ma2MetalRenderer *m, const TextureUpload &upload,
                            __strong id<MTLTexture> &out)
{
    const Nv2aGpuTexture &t = upload.levels[0].descriptor;
    if (upload.cube || upload.volume || upload.levels.size() != 1) return 0;
    uint32_t surface_format;
    bool swizzled = false;
    switch (t.color) {
    case 0x12: case 0x1E: surface_format = kColorA8R8G8B8; break;
    case 0x17: surface_format = kColorG8B8; break;
    case 0x06: case 0x07: surface_format = kColorA8R8G8B8; swizzled = true; break;
    default: return 0;
    }
    Resident *source = nullptr;
    for (auto &surface : m->surfaces) {
        Resident &r = *surface;
        bool format_ok = r.depth ? r.format == 2 && surface_format == kColorA8R8G8B8 && !swizzled
                                 : r.format == surface_format && r.swizzled == swizzled;
        // A swizzled texture's layout depends on its extent: it must be the surface's.
        bool extent_ok = swizzled ? t.width == r.width && t.height == r.height
                                  : r.pitch == t.pitch && t.width <= r.width && t.height <= r.height;
        if (format_ok && r.va == t.offset && extent_ok) {
            source = &r;
            break;
        }
    }
    if (!source) return 0;
    if (source->stale && !load(m, *source)) return -1;

    uint32_t fields[] = {t.offset, t.width, t.height, t.pitch, t.color};
    SurfaceCopy &copy = m->surface_copies[hash_bytes(fields, sizeof(fields), 0x7274742d636f7079ull)];
    // A hash collision must not hand back another surface's copy.
    if (copy.offset != t.offset || copy.width != t.width || copy.height != t.height ||
        copy.pitch != t.pitch || copy.color != t.color) {
        copy = SurfaceCopy();
        copy.offset = t.offset; copy.width = t.width; copy.height = t.height;
        copy.pitch = t.pitch; copy.color = t.color;
    }
    // The copy keeps the source's host pixels; samplers address it normalised.
    uint32_t pixel_width = source->scale.x(t.width), pixel_height = source->scale.y(t.height);
    if (copy.pixel_width != pixel_width || copy.pixel_height != pixel_height) {
        copy.texture = nil;
        copy.depth = copy.stencil = copy.packed = nil;
        copy.pixel_width = pixel_width;
        copy.pixel_height = pixel_height;
    }
    if (copy.texture && copy.source == source->serial && copy.version == source->version) {
        ++m->surface_copy_hits;
        out = copy.texture;
        return 1;
    }
    if (!copy.texture) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                        width:pixel_width height:pixel_height mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModePrivate;
        if (t.color == 0x1E || t.color == 0x07)
            desc.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                                         MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
        copy.texture = [m->device newTextureWithDescriptor:desc];
        if (!copy.texture) {
            fail(m, Failure::Resource, "render-to-texture copy");
            return -1;
        }
    }
    if (source->depth) {
        if (!encode_depth_pack(m, *source, copy)) return -1;
    } else {
        id<MTLBlitCommandEncoder> blit = blit_encoder(m);
        if (!blit) return -1;
        [blit copyFromTexture:source->texture sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(pixel_width, pixel_height, 1)
                    toTexture:copy.texture destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
    }
    ++m->surface_copy_blits;
    copy.source = source->serial;
    copy.version = source->version;
    out = copy.texture;
    if (m->surface_copies.size() > 256) {
        // Bounded: drop the others; the one just made stays.
        SurfaceCopy keep = copy;
        m->surface_copies.clear();
        m->surface_copies[hash_bytes(fields, sizeof(fields), 0x7274742d636f7079ull)] = keep;
    }
    return 1;
}

/* RECOMP_PERF: the first few textures that force a resident surface to be
 * written back (and waited for) because they overlap it without matching. */
static void sample_texture_writeback(Ma2MetalRenderer *m, const Nv2aGpuTexture &t, uint64_t span)
{
    static unsigned printed;
    unsigned domain;
    uint64_t offset;
    if (printed >= 12 || !span || span > SIZE_MAX ||
        !ma2_metal_backing(t.offset, (size_t)span, &domain, &offset))
        return;
    for (auto &surface : m->surfaces) {
        const Resident &r = *surface;
        if (r.dirty.empty() || !aliases(r, domain, offset, (size_t)span)) continue;
        ++printed;
        fprintf(stderr, "[NV2A-METAL] texture writeback tex=%08x fmt%02x %ux%u pitch%u lv%u "
                "surface=%08x fmt%x %ux%u pitch%u %s\n", t.offset, t.color, t.width, t.height,
                t.pitch, t.levels, r.va, r.format, r.width, r.height, r.pitch,
                r.depth ? "depth" : "color");
        return;
    }
}

/* One level of a texture (every slice) as BGRA8, whose little-endian texels
 * are the decoder's ARGB dwords. With memory (the executor's own decoder, so
 * guest RAM is the source), rows nv2a_texture_decode_row handles are decoded
 * whole, to the same values; the rest go through texel one by one. False when
 * a texel does not decode, as the per-texel path would find. */
static bool decode_level(const Nv2aGpuTexture &d, uint32_t face_offset, Nv2aGpuTexel texel,
                         const uint8_t *memory, uint32_t *out, uint32_t *whole_rows = nullptr)
{
    size_t image = (size_t)d.width * d.height;
    for (uint32_t z = 0; z < d.depth; ++z)
        for (uint32_t y = 0; y < d.height; ++y) {
            uint32_t *row = out + image * z + (size_t)y * d.width;
            int whole = memory ? nv2a_texture_decode_row(memory, &d, face_offset, y, z, row) : -1;
            if (whole == 1) {
                if (whole_rows) ++*whole_rows;
                continue;
            }
            if (whole == 0) return false;
            for (uint32_t x = 0; x < d.width; ++x)
                if (!texel(&d, face_offset, x, y, z, &row[x])) return false;
        }
    return true;
}

static int resolve_texture(Ma2MetalRenderer *m, const TextureUpload &upload,
                           Nv2aGpuTexel texel, __strong id<MTLTexture> &out)
{
    const Nv2aGpuTexture &t = upload.levels[0].descriptor;
    if (int resident_status = resolve_resident(m, upload, out)) return resident_status;
    if (m->perf) sample_texture_writeback(m, t, upload.span);
    bool paletted = t.color == 0x0B && t.palette;
    if (!flush_writes(m, t.offset, upload.span) ||
        (paletted && !flush_writes(m, t.palette, 1024)))
        return -1;
    uint32_t fields[] = {t.offset, t.width, t.height, t.pitch, t.color, t.palette,
                         (uint32_t)upload.levels.size(), (uint32_t)upload.span,
                         (uint32_t)upload.cube, upload.volume ? t.depth : 0};
    uint64_t key = hash_bytes(fields, sizeof(fields), 0x6d61326d6574616cull);
    const void *bytes = ma2_metal_translate(t.offset, (size_t)upload.span);
    const void *palette = paletted ? ma2_metal_translate(t.palette, 1024) : nullptr;
    bool cacheable = bytes && (!paletted || palette);
    uint64_t content = 0;
    if (cacheable) {
        ContentMemo &memo = m->memo[key];
        if (memo.epoch != m->epoch) {
            memo.content = hash_bytes(bytes, (size_t)upload.span, key);
            if (palette) memo.content = hash_bytes(palette, 1024, memo.content);
            memo.epoch = m->epoch;
        }
        content = memo.content;
        auto found = m->textures.find(content);
        if (found != m->textures.end()) {
            found->second.used = ++m->texture_clock;
            ++m->texture_hits;
            out = found->second.texture;
            return 1;
        }
    }
    ++m->texture_misses;
    const uint8_t *memory = m->row_decode && texel == nv2a_pb_guest_texel()
        ? ma2_metal_guest_memory() : nullptr;
    SlowWork slow(m);
    snprintf(slow.what, sizeof slow.what, "texture miss fmt%02x %ux%ux%u levels=%zu%s%s",
             t.color, t.width, t.height, upload.volume ? t.depth : 1, upload.levels.size(),
             upload.cube ? " cube" : "", memory ? " rows" : "");
    // Faces are consecutive in guest RAM; the texel callback takes a face's
    // byte offset. Slices follow Metal's +X, -X, +Y, -Y, +Z, -Z order.
    const uint32_t faces = upload.cube ? 6 : 1;
    size_t count = upload.levels.size();
    std::vector<std::vector<uint32_t>> pixels(count * faces);
    for (uint32_t face = 0; face < faces; ++face)
        for (size_t level = 0; level < count; ++level) {
            const Nv2aGpuTexture &d = upload.levels[level].descriptor;
            std::vector<uint32_t> &out = pixels[face * count + level];
            uint32_t face_offset = (uint32_t)(upload.face_stride * face);
            out.resize((size_t)d.width * d.height * d.depth);
            if (!decode_level(d, face_offset, texel, memory, out.data())) return 0;
        }
    MTLTextureDescriptor *desc = upload.volume ? [[MTLTextureDescriptor alloc] init] : upload.cube
        ? [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                size:t.width mipmapped:count > 1]
        : [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                    width:t.width height:t.height mipmapped:count > 1];
    if (upload.volume) {
        desc.textureType = MTLTextureType3D;
        desc.pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.width = t.width;
        desc.height = t.height;
        desc.depth = t.depth;
    }
    desc.mipmapLevelCount = count;
    desc.usage = MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [m->device newTextureWithDescriptor:desc];
    if (!texture) {
        fail(m, Failure::Resource, "sampled texture");
        return -1;
    }
    uint64_t total = 0;
    for (uint32_t face = 0; face < faces; ++face)
        for (size_t level = 0; level < count; ++level) {
            const Nv2aGpuTexture &d = upload.levels[level].descriptor;
            [texture replaceRegion:MTLRegionMake3D(0, 0, 0, d.width, d.height, d.depth)
                       mipmapLevel:level slice:face withBytes:pixels[face * count + level].data()
                       bytesPerRow:(size_t)d.width * 4 bytesPerImage:(size_t)d.width * d.height * 4];
            total += (uint64_t)d.width * d.height * d.depth * 4;
        }
    if (cacheable) {
        m->textures[content] = {texture, total, ++m->texture_clock};
        m->texture_bytes += total;
        evict_textures(m);
    }
    out = texture;
    return 1;
}

struct TextureResources {
    __strong id<MTLTexture> textures[4] = {};
    __strong id<MTLTexture> cubes[4] = {};
    __strong id<MTLTexture> volumes[4] = {};
    __strong id<MTLSamplerState> samplers[4] = {};
};

static int bind_textures(Ma2MetalRenderer *m, const Nv2aGpuState *s, Nv2aGpuTexel texel,
                         const TextureUpload (&uploads)[4], TextureResources &resources)
{
    int first = -1;
    for (unsigned stage = 0; stage < 4; ++stage) {
        const TextureUpload &upload = uploads[stage];
        if (!upload.sampled) continue;
        __strong id<MTLTexture> &slot = upload.cube ? resources.cubes[stage]
                                      : upload.volume ? resources.volumes[stage]
                                                      : resources.textures[stage];
        int status = resolve_texture(m, upload, texel, slot);
        if (status <= 0) return status;
        if (upload.cube) continue;
        resources.samplers[stage] = sampler(m, s->textures[stage], upload);
        if (!resources.samplers[stage]) return -1;
        if (first < 0 && !upload.volume) first = (int)stage;
    }
    for (unsigned stage = 0; stage < 4; ++stage) {
        if (!resources.cubes[stage]) resources.cubes[stage] = m->white_cube;
        if (!resources.volumes[stage]) resources.volumes[stage] = m->white_volume;
        if (uploads[stage].cube && !resources.samplers[stage])
            resources.samplers[stage] = sampler(m, s->textures[stage], uploads[stage]);
        if (!resources.textures[stage])
            resources.textures[stage] = first < 0 ? m->white : resources.textures[first];
        if (!resources.samplers[stage])
            resources.samplers[stage] = first < 0 ? m->white_sampler : resources.samplers[first];
    }
    return 1;
}

/* The executor's fog_factor(): oFog to the factor the final combiner uses.
 * Saturation happens after interpolation, in the shader. */
static float fog_factor(const Nv2aGpuState *s, float d)
{
    if (!s->fog_enable) return 1.0f;
    float f, px = s->fog_params[0], py = s->fog_params[1];
    switch (s->fog_mode) {
    case 0x800: case 0x802:
        f = px + exp2f(d * py * 16.0f) - 1.5f;
        break;
    case 0x801: case 0x803:
        f = px + exp2f(-d * d * py * py * 32.0f) - 1.5f;
        break;
    default:
        f = px + d * py - 1.0f;
        break;
    }
    if (s->fog_mode == 0x802 || s->fog_mode == 0x803 || s->fog_mode == 0x804) f = fabsf(f);
    if (std::isinf(d) || f != f) f = s->fog_mode == 0x800 || s->fog_mode == 0x2601 ? 1.0f : 0.0f;
    return std::max(-FLT_MAX, std::min(FLT_MAX, f));
}

/* Appends vertices[indices[0..n)]; the legacy flat colour comes from flat. */
static void add_vertices(std::vector<Vertex> &out, const Nv2aVshOutput *vertices,
                         const uint32_t *indices, unsigned n, uint32_t flat,
                         const Nv2aGpuState *s, uint32_t tex_coords)
{
    bool legacy = s->legacy && !s->use_rc, use_rc = s->use_rc != 0;
    for (unsigned i = 0; i < n; ++i) {
        uint32_t index = indices[i];
        Vertex v = {};
        memcpy(v.position, vertices[index].pos, sizeof(v.position));
        memcpy(v.color, vertices[legacy ? flat : index].d0, sizeof(v.color));
        if (use_rc) {
            memcpy(v.secondary, vertices[index].d1, sizeof(v.secondary));
            v.fog[0] = fog_factor(s, vertices[index].fog[0]);
        }
        for (unsigned stage = 0; stage < 4; ++stage)
            if (tex_coords & (1u << stage))
                memcpy(v.tex[stage], vertices[index].tex[stage], sizeof(v.tex[stage]));
        out.push_back(v);
    }
}

/* NV2A primitives 5..10 as triangles (a, b, c) with the vertex that supplies
 * flat colour. Odd strip triangles swap their first two vertices, as the
 * hardware does, so every triangle keeps the strip's winding. */
template <typename F>
static void decompose(uint32_t primitive, uint32_t count, F &&tri)
{
    switch (primitive) {
    case 5:
        for (uint32_t i = 0; i + 2 < count; i += 3) tri(i, i + 1, i + 2, i);
        break;
    case 6:
        for (uint32_t i = 0; i + 2 < count; ++i) {
            if (i & 1) tri(i + 1, i, i + 2, i);
            else tri(i, i + 1, i + 2, i);
        }
        break;
    case 7: case 10:
        for (uint32_t i = 1; i + 1 < count; ++i) tri(0, i, i + 1, 0);
        break;
    case 8:
        for (uint32_t i = 0; i + 3 < count; i += 4) {
            tri(i, i + 1, i + 2, i); tri(i, i + 2, i + 3, i);
        }
        break;
    case 9:
        for (uint32_t i = 0; i + 3 < count; i += 2) {
            tri(i, i + 1, i + 3, i); tri(i, i + 3, i + 2, i);
        }
        break;
    }
}

/* NV2A primitives 2..4 (lines, line loop, line strip) as segments (a, b),
 * the line list the D3D11 backend draws: a loop closes on its first vertex. */
static bool is_line(uint32_t primitive) { return primitive >= 2 && primitive <= 4; }

template <typename F>
static void segments(uint32_t primitive, uint32_t count, F &&line)
{
    if (primitive == 2) {
        for (uint32_t i = 0; i + 1 < count; i += 2) line(i, i + 1);
        return;
    }
    for (uint32_t i = 0; i + 1 < count; ++i) line(i, i + 1);
    if (primitive == 3 && count > 1) line(count - 1, 0);
}

/* Primitive's count vertices as a line or triangle list of index(i) into
 * out, which has room for 3 * count; returns the number written. */
template <typename Index>
static size_t list_indices(uint32_t primitive, uint32_t count, Index index, uint32_t *out)
{
    uint32_t *o = out;
    if (is_line(primitive)) {
        segments(primitive, count, [&](uint32_t a, uint32_t b) {
            o[0] = index(a); o[1] = index(b); o += 2;
        });
    } else {
        decompose(primitive, count, [&](uint32_t a, uint32_t b, uint32_t c, uint32_t) {
            o[0] = index(a); o[1] = index(b); o[2] = index(c); o += 3;
        });
    }
    return (size_t)(o - out);
}

/* The smallest and largest of n indices (0 and 0 when n is 0). */
static void index_range(const uint32_t *indices, size_t n, uint32_t &first, uint32_t &last)
{
    uint32_t lo = n ? UINT32_MAX : 0, hi = 0;
    for (size_t i = 0; i < n; ++i) {
        lo = std::min(lo, indices[i]);
        hi = std::max(hi, indices[i]);
    }
    first = lo;
    last = hi;
}

/* Lines or triangles as a list of vertices, two or three per primitive. */
static bool assemble(std::vector<Vertex> &out, const Nv2aVshOutput *v,
                     uint32_t count, uint32_t primitive, const Nv2aGpuState *s,
                     Decline &reason)
{
    reason = DeclinePrimitive;
    if (primitive < 2 || primitive > 10) return false;
    reason = DeclineVertexCount;
    if (count > kMaxVertices || (count && !v)) return false;
    reason = DeclineNonFinite;
    std::vector<uint8_t> culled(count);
    uint32_t tex_coords = 0;
    if (s->use_rc) {
        for (unsigned stage = 0; stage < 4; ++stage) {
            uint32_t mode = (s->rc.stage_program >> (stage * 5)) & 31u;
            if (mode && mode != 15 && mode != 16) tex_coords |= 1u << stage;
            if (mode == 11) tex_coords |= 1u << 3;
            if (mode == 12) tex_coords |= 0xeu;
        }
    } else if (s->textured) tex_coords = 1;
    for (uint32_t i = 0; i < count; ++i) {
        for (unsigned j = 0; j < 4; ++j)
            if (!std::isfinite(v[i].d0[j])) return false;
        // The CPU path culls a triangle whose screen area is not finite.
        bool finite = true;
        for (float value : v[i].pos) finite = finite && std::isfinite(value);
        if (!finite) {
            culled[i] = 1;
            continue;
        }
        if (s->use_rc) {
            for (float value : v[i].d1)
                if (!std::isfinite(value)) return false;
        }
        for (unsigned stage = 0; stage < 4; ++stage)
            if (tex_coords & (1u << stage))
                for (float value : v[i].tex[stage])
                    if (!std::isfinite(value)) return false;
        /* Positions are screen coordinates; the shader multiplies them by w
         * to rebuild clip space, and Metal's clipper handles w <= 0 the way
         * the CPU's homogeneous near-plane clipper does. Values that would
         * overflow in that product stay on the CPU. */
        double w = v[i].pos[3];
        if (std::fabs((double)v[i].pos[0]) > FLT_MAX / 16.0 ||
            std::fabs((double)v[i].pos[1]) > FLT_MAX / 16.0 ||
            std::fabs((double)v[i].pos[0] * w) > FLT_MAX / 4.0 ||
            std::fabs((double)v[i].pos[1] * w) > FLT_MAX / 4.0 ||
            std::fabs((double)v[i].pos[2] * w) > FLT_MAX / 4.0) {
            reason = DeclineBehindEye;
            return false;
        }
    }
    out.reserve((size_t)count * 3);
    // Keep the old legacy color path flat; register combiners interpolate it.
    // A line takes its flat colour from its first vertex.
    if (is_line(primitive)) {
        segments(primitive, count, [&](uint32_t a, uint32_t b) {
            const uint32_t line[] = {a, b};
            if (!culled[a] && !culled[b]) add_vertices(out, v, line, 2, a, s, tex_coords);
        });
        return true;
    }
    decompose(primitive, count, [&](uint32_t a, uint32_t b, uint32_t c, uint32_t flat) {
        const uint32_t triangle[] = {a, b, c};
        if (!culled[a] && !culled[b] && !culled[c])
            add_vertices(out, v, triangle, 3, flat, s, tex_coords);
    });
    return true;
}

static int decline(Ma2MetalRenderer *m, Decline reason)
{
    if (!m->fetch_retry) ++(m->program_attempt ? m->program_declines : m->declines)[reason];
    return 0;
}

/* RECOMP_PERF: the first few declined draws of each kind, for triage. */
static int decline_draw(Ma2MetalRenderer *m, Decline reason, const Nv2aGpuState *s,
                        const Nv2aVshOutput *v, uint32_t count, uint32_t primitive)
{
    static unsigned samples[DeclineCount];
    if (m->perf && !m->program_attempt && samples[reason] < 6) {
        ++samples[reason];
        fprintf(stderr, "[NV2A-METAL] decline %s prim=%u n=%u fmt=%08x pitch=%u clip=%u,%u+%ux%u "
                "color=%08x zeta=%08x/%u mask=%08x z=%u/%x/%u stencil=%u/%x/%x/%x/%x/%x/%x/%x "
                "blend=%u/%x/%x/%x alpha=%u/%x rc=%d tex=%d legacy=%d zpass=%u",
                kDeclineNames[reason], primitive, count, s->format, s->pitch,
                s->clip_x, s->clip_y, s->clip_w, s->clip_h, s->color_va, s->depth_va,
                s->depth_pitch, s->color_mask, s->depth_test, s->depth_func, s->depth_mask,
                s->stencil_test, s->stencil_func, s->stencil_ref, s->stencil_read_mask,
                s->stencil_write_mask, s->stencil_fail, s->stencil_zfail, s->stencil_zpass,
                s->blend_enable, s->blend_src, s->blend_dst, s->blend_equation,
                s->alpha_test, s->alpha_func, s->use_rc, s->textured, s->legacy, s->zpass_enable);
        if (reason == DeclineNonFinite && v)
            for (uint32_t i = 0; i < count && i < 4; ++i)
                fprintf(stderr, " v%u=pos(%g,%g,%g,%g)d0(%g,%g,%g,%g)d1(%g,%g,%g,%g)fog%g t0(%g,%g,%g,%g)",
                        i, v[i].pos[0], v[i].pos[1], v[i].pos[2], v[i].pos[3],
                        v[i].d0[0], v[i].d0[1], v[i].d0[2], v[i].d0[3],
                        v[i].d1[0], v[i].d1[1], v[i].d1[2], v[i].d1[3], v[i].fog[0],
                        v[i].tex[0][0], v[i].tex[0][1], v[i].tex[0][2], v[i].tex[0][3]);
        fputc('\n', stderr);
    }
    return decline(m, reason);
}

/* RECOMP_PERF: the first few declined texture descriptors, for triage. */
static void sample_texture_decline(Ma2MetalRenderer *m, const Nv2aGpuState *s, Decline reason)
{
    static unsigned samples;
    if (!m->perf || samples >= 16) return;
    ++samples;
    fprintf(stderr, "[NV2A-METAL] texture decline %s program=%05x", kDeclineNames[reason],
            s->use_rc ? s->rc.stage_program : 0u);
    for (unsigned i = 0; i < 4; ++i) {
        const Nv2aGpuTexture &t = s->textures[i];
        if (t.valid)
            fprintf(stderr, " t%u=fmt%02x/%ux%u/lv%u/dim%u/cube%d/addr%u%u/filter%08x/ctl%08x/border%08x/pitch%u",
                    i, t.color, t.width, t.height, t.levels, t.dimensionality, t.cube,
                    t.addr_u, t.addr_v, t.filter, t.control0, t.border_color, t.pitch);
    }
    fputc('\n', stderr);
}

// ---------------------------------------------------------------------------
// GPU vertex programs

/* A batch whose vertex program runs on the GPU. Either raw holds the
 * attributes the program reads for each unique vertex and indices select
 * them, or attrs describes the guest's vertex arrays and indices are the
 * guest's own (draw_buffers). */
struct ProgramDraw {
    const Nv2aGpuRawVertex *raw;
    uint32_t vertex_count;
    const uint32_t *indices;
    uint32_t index_count;
    const Nv2aVshProgram *program;
    const float (*constants)[4];
    uint32_t fog_enable, fog_mode;
    const float *fog_params;
    const Nv2aGpuVertexAttr *attrs = nullptr;
    const float (*immediate)[4] = nullptr;
};

/* Guest bytes [lo, hi) copied to byte `at` of the batch's upload. */
struct FetchSpan {
    uint64_t lo, hi;
    const uint8_t *source;
    uint32_t at;
};

struct FetchPlan {
    Fetch uniforms = {};
    FetchSpan spans[16];
    unsigned count = 0;
    uint32_t bytes = 0;
};

/* Where each attribute the program reads comes from, decoded on the GPU as
 * the executor's fetch_attr() would. Every range the indices can reach is
 * copied when the batch is encoded: the guest may rewrite its arrays as soon
 * as the executor moves on, long before the GPU runs. */
/* first and last are the smallest and largest of the draw's index_count
 * indices. */
static bool plan_fetch(const ProgramDraw &d, uint32_t inputs, uint32_t first, uint32_t last,
                       size_t index_count, FetchPlan &plan, Decline &reason)
{
    plan.uniforms.mode = {{1, first, 0, 0}};
    struct Want { uint64_t lo, hi; unsigned attribute; } wants[16];
    unsigned count = 0;
    uint64_t vertex_bytes = 0;
    for (unsigned a = 0; a < NV2A_VSH_INPUTS; ++a) {
        if (!(inputs & (1u << a))) continue;
        const Nv2aGpuVertexAttr &attr = d.attrs[a];
        if (!attr.size) {   // a disabled array keeps its immediate value
            memcpy(plan.uniforms.value[a].value, d.immediate[a], 16);
            continue;
        }
        uint32_t bytes = nv2a_vertex_value_bytes(attr.type, attr.size);
        if (!attr.offset || !bytes) {   // fetch_attr's degenerate vertex
            plan.uniforms.value[a] = {{0, 0, 0, 1}};
            continue;
        }
        uint64_t lo = attr.offset + (uint64_t)first * attr.stride;
        uint64_t hi = attr.offset + (uint64_t)last * attr.stride + bytes;
        if (hi > UINT64_C(0x100000000)) {
            reason = DeclineFetchRange;
            return false;
        }
        plan.uniforms.stream[a] = {{(uint32_t)lo, attr.stride, attr.type, attr.size}};
        wants[count++] = {lo & ~UINT64_C(3), (hi + 3) & ~UINT64_C(3), a};
        vertex_bytes += bytes;
    }
    std::sort(wants, wants + count, [](const Want &x, const Want &y) { return x.lo < y.lo; });
    for (unsigned w = 0; w < count; ++w) {
        // Interleaved arrays, and arrays a page apart, share one copy.
        if (!plan.count || wants[w].lo > plan.spans[plan.count - 1].hi + 4096) {
            plan.spans[plan.count++] = {wants[w].lo, wants[w].hi, nullptr, 0};
        } else {
            FetchSpan &span = plan.spans[plan.count - 1];
            span.hi = std::max(span.hi, wants[w].hi);
        }
    }
    uint64_t total = 0;
    for (unsigned i = 0; i < plan.count; ++i) {
        FetchSpan &span = plan.spans[i];
        span.at = (uint32_t)total;
        total += span.hi - span.lo;
        if (total > kUploadBlock / 2) {
            reason = DeclineFetchRange;
            return false;
        }
        span.source = static_cast<const uint8_t *>(
            ma2_metal_translate((uint32_t)span.lo, (size_t)(span.hi - span.lo)));
        if (!span.source) {
            reason = DeclineFetchRange;
            return false;
        }
    }
    // A few indices far apart: fetching just those vertices on the CPU is cheaper.
    if (total > 65536 && total > 16 * vertex_bytes * index_count) {
        reason = DeclineFetchSparse;
        return false;
    }
    for (unsigned a = 0; a < NV2A_VSH_INPUTS; ++a) {
        Uint4 &stream = plan.uniforms.stream[a];
        if (!stream.value[3]) continue;
        for (unsigned i = 0; i < plan.count; ++i)
            if (stream.value[0] >= plan.spans[i].lo && stream.value[0] < plan.spans[i].hi) {
                stream.value[0] = plan.spans[i].at + (uint32_t)(stream.value[0] - plan.spans[i].lo);
                break;
            }
    }
    plan.bytes = std::max<uint32_t>(4, (uint32_t)total);
    return true;
}

static uint64_t program_hash(const Nv2aVshProgram *program)
{
    return hash_bytes(program->words, (size_t)program->count * sizeof(program->words[0]),
                      program->count | (program->context_write ? 1ull << 32 : 0));
}

/* Record a compiled vertex program in the shader cache. Any thread. */
static void store_program(const std::shared_ptr<ShaderStore> &store, uint64_t hash,
                          const std::shared_ptr<std::vector<uint32_t>> &record)
{
    std::shared_ptr<ShaderStore> s = store;
    std::shared_ptr<std::vector<uint32_t>> words = record;
    dispatch_async(s->queue, ^{
        if (s->programs.size() >= kStoredPrograms || !s->program_hashes.insert(hash).second) return;
        s->programs.push_back(*words);
        s->dirty.store(true, std::memory_order_relaxed);
    });
}

/* Compile program's MSL translation into entry, then call ready (if given)
 * with its function, or nil if it failed, on whichever thread completed it. */
static void compile_program(Ma2MetalRenderer *m, const Nv2aVshProgram *program,
                            const std::shared_ptr<VertexProgram> &entry,
                            void (^ready)(id<MTLFunction>) = nil)
{
    std::string source;
    if (!ma2_metal_vsh_source(program, source)) {
        entry->state.store(VertexProgram::Failed, std::memory_order_release);
        if (ready) ready(nil);
        return;
    }
    entry->inputs = ma2_metal_vsh_inputs(program);
    NSString *text = [[NSString alloc] initWithBytes:source.data() length:source.size()
                                            encoding:NSUTF8StringEncoding];
    std::shared_ptr<ProgramCache> cache = m->programs;
    std::shared_ptr<VertexProgram> target = entry;
    std::shared_ptr<ShaderStore> store = m->store;
    std::shared_ptr<std::vector<uint32_t>> record;
    uint64_t hash = 0;
    if (store) {
        hash = program_hash(program);
        record = std::make_shared<std::vector<uint32_t>>();
        record->reserve(2 + (size_t)program->count * 4);
        record->push_back(program->count);
        record->push_back(program->context_write != 0);
        for (uint32_t i = 0; i < program->count; ++i)
            record->insert(record->end(), program->words[i], program->words[i] + 4);
    }
    auto start = std::chrono::steady_clock::now();
    void (^done)(id<MTLLibrary>, NSError *) = ^(id<MTLLibrary> library, NSError *error) {
        id<MTLFunction> function = library ? [library newFunctionWithName:@"ma2_program_vertex"] : nil;
        auto elapsed = std::chrono::steady_clock::now() - start;
        cache->compile_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
        if (function) {
            target->function = function;
            ++cache->compiled;
            if (store) store_program(store, hash, record);
            target->state.store(VertexProgram::Ready, std::memory_order_release);
        } else {
            // A generator bug, not a renderer failure: the CPU keeps this program.
            if (cache->failed++ < 4)
                fprintf(stderr, "[NV2A-METAL] vertex program compile failed: %s\n",
                        error ? error.localizedDescription.UTF8String : "no entry point");
            target->state.store(VertexProgram::Failed, std::memory_order_release);
        }
        if (ready) ready(function);
    };
    if (!text) {
        done(nil, nil);
    } else if (m->sync_programs) {
        NSError *error = nil;
        id<MTLLibrary> library = [m->device newLibraryWithSource:text options:m->compile_options
                                                           error:&error];
        done(library, error);
    } else {
        [m->device newLibraryWithSource:text options:m->compile_options completionHandler:done];
    }
}

/* The cached translation of a program, starting its compile on first use. */
static std::shared_ptr<VertexProgram> vertex_program(Ma2MetalRenderer *m,
                                                     const Nv2aVshProgram *program,
                                                     uint64_t &hash)
{
    hash = program_hash(program);
    if (m->last_program && hash == m->last_program_hash) return m->last_program;
    std::shared_ptr<VertexProgram> entry;
    bool created = false;
    {
        std::lock_guard<std::mutex> guard(m->programs->lock);
        auto found = m->programs->entries.find(hash);
        if (found != m->programs->entries.end()) {
            entry = found->second;
        } else {
            if (m->programs->entries.size() >= 4096) m->programs->entries.clear();
            entry = std::make_shared<VertexProgram>();
            m->programs->entries.emplace(hash, entry);
            created = true;
        }
    }
    if (created) compile_program(m, program, entry);
    m->last_program_hash = hash;
    m->last_program = entry;
    return entry;
}

// ---------------------------------------------------------------------------
// Shader cache on disk

static const char kStoreFile[] = "metal-shaders.bin";
static const char kStoreTemp[] = "metal-shaders.tmp";
static const char kStoreMagic[8] = {'M', 'A', '2', 'S', 'H', 'D', 'R', 'S'};
static constexpr uint32_t kStoreVersion = 1;
static constexpr off_t kStoreBytes = 64 << 20;

/* The file: this header, then each program (count, context_write, then
 * count instructions of four words), then each variant (PipelineRecipe,
 * FragmentSpec), all native-endian. */
struct StoreHeader {
    char magic[8];
    uint32_t version, recipe_size, spec_size, programs, variants, reserved;
    uint64_t shader_hash, payload_hash;
};
static_assert(sizeof(StoreHeader) == 48, "StoreHeader is stored without padding");

/* Variants compile from the combiner shader's source, so a change to it
 * retires the file. Programs are stored as NV2A words and translated again
 * on load, and a FragmentSpec from older rules is harmless: no draw asks
 * for it. */
static uint64_t shader_source_hash()
{
    return hash_bytes(ma2_metal_shader_source, strlen(ma2_metal_shader_source),
                      hash_bytes(ma2_metal_prelude_source, strlen(ma2_metal_prelude_source),
                                 kStoreVersion));
}

static bool write_all(int fd, const void *data, size_t n)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    while (n) {
        ssize_t done = write(fd, p, n);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) return false;
        p += done;
        n -= (size_t)done;
    }
    return true;
}

/* Write the lists, replacing the file whole. On the store's queue. */
static void save_store(ShaderStore &s)
{
    if (!s.dirty.exchange(false, std::memory_order_relaxed)) return;
    std::vector<uint8_t> payload;
    auto put = [&](const void *data, size_t n) {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        payload.insert(payload.end(), p, p + n);
    };
    StoreHeader header = {};
    memcpy(header.magic, kStoreMagic, sizeof(header.magic));
    header.version = kStoreVersion;
    header.recipe_size = sizeof(PipelineRecipe);
    header.spec_size = sizeof(FragmentSpec);
    header.shader_hash = s.shader_hash;
    for (const std::vector<uint32_t> &program : s.programs)
        put(program.data(), program.size() * sizeof(uint32_t));
    header.programs = (uint32_t)s.programs.size();
    for (const auto &variant : s.variants) {
        // Useless without its vertex program, which a later save may add.
        if (variant.first.program && !s.program_hashes.count(variant.first.program_hash)) continue;
        put(&variant.first, sizeof(variant.first));
        put(&variant.second, sizeof(variant.second));
        ++header.variants;
    }
    header.payload_hash = hash_bytes(payload.data(), payload.size(), kStoreVersion);
    int fd = openat(s.directory, kStoreTemp,
                    O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && write_all(fd, &header, sizeof(header)) &&
              write_all(fd, payload.data(), payload.size());
    int saved_errno = errno;
    if (fd >= 0 && close(fd) != 0 && ok) {
        ok = false;
        saved_errno = errno;
    }
    if (ok && renameat(s.directory, kStoreTemp, s.directory, kStoreFile) != 0) {
        ok = false;
        saved_errno = errno;
    }
    if (ok) return;
    unlinkat(s.directory, kStoreTemp, 0);
    s.dirty.store(true, std::memory_order_relaxed);  // the next save tries again
    if (!s.write_failed) {
        s.write_failed = true;
        fprintf(stderr, "[NV2A-METAL] shader cache: cannot write %s: %s\n", kStoreFile,
                strerror(saved_errno));
    }
}

/* Read the lists a previous launch saved. A missing file is an empty
 * cache; a damaged or outdated one is ignored and replaced at the next
 * save. Before the store is shared. */
static void load_store(ShaderStore &s)
{
    int fd = openat(s.directory, kStoreFile, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    struct stat status;
    std::vector<uint8_t> data;
    bool ok = fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
              status.st_uid == geteuid() && status.st_size >= (off_t)sizeof(StoreHeader) &&
              status.st_size <= kStoreBytes;
    if (ok) {
        data.resize((size_t)status.st_size);
        size_t got = 0;
        while (got < data.size()) {
            ssize_t n = read(fd, data.data() + got, data.size() - got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += (size_t)n;
        }
        ok = got == data.size();
    }
    close(fd);
    const char *problem = ok ? nullptr : "unreadable";
    StoreHeader header = {};
    const uint8_t *p = nullptr;
    size_t left = 0;
    if (ok) {
        memcpy(&header, data.data(), sizeof(header));
        p = data.data() + sizeof(header);
        left = data.size() - sizeof(header);
        if (memcmp(header.magic, kStoreMagic, sizeof(header.magic)) != 0 ||
            header.version != kStoreVersion || header.recipe_size != sizeof(PipelineRecipe) ||
            header.spec_size != sizeof(FragmentSpec) || header.shader_hash != s.shader_hash)
            problem = "from another build";
        else if (hash_bytes(p, left, kStoreVersion) != header.payload_hash)
            problem = "damaged";
    }
    for (uint32_t i = 0; !problem && i < header.programs; ++i) {
        uint32_t head[2];
        if (left < sizeof(head)) {
            problem = "damaged";
            break;
        }
        memcpy(head, p, sizeof(head));
        size_t bytes = (size_t)head[0] * 16;
        if (head[0] == 0 || head[0] > NV2A_VSH_SLOTS || head[1] > 1 ||
            left - sizeof(head) < bytes) {
            problem = "damaged";
            break;
        }
        std::vector<uint32_t> record(2 + (size_t)head[0] * 4);
        memcpy(record.data(), p, sizeof(head) + bytes);
        p += sizeof(head) + bytes;
        left -= sizeof(head) + bytes;
        // As program_hash() hashes an Nv2aVshProgram's words.
        uint64_t hash = hash_bytes(record.data() + 2, bytes,
                                   head[0] | (head[1] ? 1ull << 32 : 0));
        if (s.programs.size() < kStoredPrograms && s.program_hashes.insert(hash).second)
            s.programs.push_back(std::move(record));
    }
    for (uint32_t i = 0; !problem && i < header.variants; ++i) {
        std::pair<PipelineRecipe, FragmentSpec> variant;
        if (left < sizeof(variant.first) + sizeof(variant.second)) {
            problem = "damaged";
            break;
        }
        memcpy(&variant.first, p, sizeof(variant.first));
        memcpy(&variant.second, p + sizeof(variant.first), sizeof(variant.second));
        p += sizeof(variant.first) + sizeof(variant.second);
        left -= sizeof(variant.first) + sizeof(variant.second);
        const PipelineRecipe &r = variant.first;
        if ((r.depth_format != MTLPixelFormatInvalid && r.depth_format != MTLPixelFormatDepth32Float &&
             r.depth_format != MTLPixelFormatDepth32Float_Stencil8) ||
            r.depth_test > 1 || r.blend_enable > 1 || r.write_depth > 1 || r.program > 1 ||
            (!r.program && r.program_hash) ||
            (r.program && !s.program_hashes.count(r.program_hash))) {
            problem = "damaged";
            break;
        }
        if (s.variants.size() < kStoredVariants &&
            s.variant_hashes.insert(variant_hash(variant.first, variant.second)).second)
            s.variants.push_back(variant);
    }
    if (!problem && left) problem = "damaged";
    if (!problem) return;
    s.programs.clear();
    s.program_hashes.clear();
    s.variants.clear();
    s.variant_hashes.clear();
    fprintf(stderr, "[NV2A-METAL] shader cache: ignoring %s (%s)\n", kStoreFile, problem);
}

/* Start compiling every stored program and variant the draws of this
 * renderer could ask for, so they are ready before those draws. Before the
 * executor starts: entries go into the executor-thread maps now, and only
 * completion handlers touch them later. */
static void prewarm(Ma2MetalRenderer *m)
{
    std::shared_ptr<ShaderStore> store = m->store;
    // Copies: completed compiles may append to the store's lists meanwhile.
    const std::vector<std::vector<uint32_t>> stored_programs = store->programs;
    const std::vector<std::pair<PipelineRecipe, FragmentSpec>> stored_variants = store->variants;
    using Waiting = std::vector<std::pair<std::shared_ptr<SpecialPipeline>, PipelineRecipe>>;
    std::unordered_map<uint64_t, std::shared_ptr<Waiting>> waiting;  // by program hash
    Waiting fixed;
    VariantCompiler compiler = variant_compiler(m);
    // Variants whose vertex program this does not compile: the draws
    // compile them as before.
    auto forget = [&](const Waiting &list) {
        for (const auto &item : list) {
            const SpecialPipeline &entry = *item.first;
            m->special->entries.erase(special_hash(entry.key, entry.spec));
        }
    };
    auto start = std::chrono::steady_clock::now();
    void (^finished)(void) = ^{
        if (store->warming.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        auto elapsed = std::chrono::steady_clock::now() - start;
        fprintf(stderr, "[NV2A-METAL] shader cache: compiled in %.1f ms\n",
                std::chrono::duration<double, std::milli>(elapsed).count());
    };
    // Held until every compile has started, so early completions cannot
    // report the end.
    store->warming.store(1, std::memory_order_relaxed);
    size_t programs = 0, variants = 0;
    if (m->special) {
        for (const auto &variant : stored_variants) {
            const PipelineRecipe &r = variant.first;
            // Only draws in the same depth mode, and with GPU vertex programs, use it.
            if (r.write_depth != (r.depth_test && m->exact_depth) || (r.program && !m->programs))
                continue;
            PipelineKey key = pipeline_key(r, true);
            uint64_t hash = special_hash(key, variant.second);
            if (m->special->entries.count(hash)) continue;
            std::shared_ptr<SpecialPipeline> entry = std::make_shared<SpecialPipeline>();
            entry->spec = variant.second;
            entry->key = key;
            m->special->entries.emplace(hash, entry);
            if (!r.program) {
                fixed.emplace_back(entry, r);
                continue;
            }
            std::shared_ptr<Waiting> &list = waiting[r.program_hash];
            if (!list) list = std::make_shared<Waiting>();
            list->emplace_back(entry, r);
        }
    }
    for (const auto &item : fixed) {
        store->warming.fetch_add(1, std::memory_order_relaxed);
        compile_variant(compiler, item.first, item.second, m->vertex, finished);
        ++variants;
    }
    for (size_t i = 0; m->programs && i < stored_programs.size(); ++i) {
        const std::vector<uint32_t> &record = stored_programs[i];
        std::unique_ptr<Nv2aVshProgram> program(new Nv2aVshProgram());
        program->count = record[0];
        program->context_write = record[1];
        memcpy(program->words, record.data() + 2, (size_t)record[0] * 16);
        uint64_t hash = program_hash(program.get());
        std::shared_ptr<Waiting> dependents;
        auto found = waiting.find(hash);
        if (found != waiting.end()) {
            dependents = found->second;
            waiting.erase(found);
        }
        std::shared_ptr<VertexProgram> entry;
        {
            std::lock_guard<std::mutex> guard(m->programs->lock);
            if (!m->programs->entries.count(hash)) {
                entry = std::make_shared<VertexProgram>();
                m->programs->entries.emplace(hash, entry);
            }
        }
        if (!entry) {
            if (dependents) forget(*dependents);
            continue;
        }
        store->warming.fetch_add(1 + (dependents ? dependents->size() : 0), std::memory_order_relaxed);
        ++programs;
        variants += dependents ? dependents->size() : 0;
        compile_program(m, program.get(), entry, ^(id<MTLFunction> function) {
            for (size_t j = 0; dependents && j < dependents->size(); ++j) {
                const auto &item = (*dependents)[j];
                if (function) {
                    compile_variant(compiler, item.first, item.second, function, finished);
                } else {
                    item.first->state.store(SpecialPipeline::Failed, std::memory_order_release);
                    finished();
                }
            }
            finished();
        });
    }
    for (const auto &item : waiting) forget(*item.second);
    fprintf(stderr, "[NV2A-METAL] shader cache: compiling %zu vertex programs and %zu fragment "
            "variants from %s\n", programs, variants, kStoreFile);
    finished();
}

/* Save soon after new shaders compile, at most every ten seconds: the
 * guest may not get to a clean shutdown. Executor thread. */
static void save_store_later(Ma2MetalRenderer *m)
{
    if (!m->store || !m->store->dirty.load(std::memory_order_relaxed)) return;
    auto now = std::chrono::steady_clock::now();
    if (now - m->store_saved < std::chrono::seconds(10)) return;
    m->store_saved = now;
    std::shared_ptr<ShaderStore> store = m->store;
    dispatch_async(store->queue, ^{ save_store(*store); });
}

/* Draw CPU-transformed vertices v, or with program set, run the batch's
 * vertex program on the GPU (v is then null and count unused). */
static int draw_impl(Ma2MetalRenderer *m, const Nv2aGpuState *s, const Nv2aVshOutput *v,
                     uint32_t count, uint32_t primitive, Nv2aGpuTexel texel,
                     const ProgramDraw *program = nullptr)
{
    Geometry g;
    uint32_t cformat = s->format & 15u;
    if (!geometry(s, g) || !resident_color(cformat))
        return decline_draw(m, DeclineSurface, s, v, count, primitive);
    DepthStencil test;
    uint32_t zformat_check = (s->format >> 4) & 15u;
    // Stencil lives only in Z24S8; NV2A stencil ops must map to Metal's.
    if (!draw_depth_stencil(s, test) || (s->stencil_test && zformat_check != 2))
        return decline_draw(m, s->stencil_test ? DeclineStencil : DeclineState, s, v, count, primitive);
    bool needs_depth = s->depth_test || s->stencil_test;
    if (needs_depth && g.swizzled) return decline_draw(m, DeclineSurface, s, v, count, primitive);
    if (s->polygon_offset_enable) return decline(m, DeclinePolygonOffset);
    if ((s->alpha_test && !(s->use_rc || s->textured)) ||
        (s->color_mask & ~0x01010101u))
        return decline(m, DeclineState);
    bool shaded = s->use_rc || s->textured;
    if (s->alpha_test && (s->alpha_func < 0x200 || s->alpha_func > 0x207)) return decline(m, DeclineState);
    if (shaded && (!std::isfinite(s->clip_min) || !std::isfinite(s->clip_max))) return decline(m, DeclineState);
    uint32_t zformat = (s->format >> 4) & 15u;
    float max_depth = zformat == 1 ? 65535.0f : 16777215.0f;
    if (s->z_clamp && (!std::isfinite(s->clip_min) || !std::isfinite(s->clip_max) ||
        s->clip_min != 0 || (s->clip_max > 0 && s->clip_max != max_depth)))
        return decline(m, DeclineState);
    if (s->cull_enable && ((s->front_face != 0x900 && s->front_face != 0x901) ||
        (s->cull_face != 0x404 && s->cull_face != 0x405 && s->cull_face != 0x408)))
        return decline(m, DeclineState);
    if (s->blend_enable) {
        MTLBlendFactor sr, sa, dr, da;
        MTLBlendOperation op;
        if (!blend_factor(s->blend_src, sr, sa, false) ||
            !blend_factor(s->blend_dst, dr, da, true) ||
            !blend_operation(s->blend_equation, op)) return decline(m, DeclineState);
    }
    Surface color_surface = {}, z_surface = {};
    if (!color_surface_of(s, g, color_surface)) return decline(m, DeclineSurface);
    if (needs_depth && !depth_surface(s, g, z_surface)) return decline(m, DeclineSurface);
    if (needs_depth && overlap(color_surface, z_surface)) return decline(m, DeclineAlias);
    std::vector<Vertex> vertices;
    // Reused across draws; nothing below draws again before the upload.
    std::vector<uint32_t> &indices = m->draw_indices;
    std::vector<Float4> attributes;
    uint32_t first_index = 0, last_index = 0;
    std::shared_ptr<VertexProgram> code;
    uint64_t program_hash = 0;
    ProgramConstants uniforms;
    FetchPlan fetch;
    Decline reason = DeclineState;
    if (program) {
        // The flat legacy colour comes from a provoking vertex the GPU
        // cannot select per NV2A primitive.
        if (s->legacy && !s->use_rc) return decline(m, DeclineProgramFlat);
        if (primitive < 2 || primitive > 10) return decline(m, DeclinePrimitive);
        code = vertex_program(m, program->program, program_hash);
        int state = code->state.load(std::memory_order_acquire);
        if (state == VertexProgram::Pending) return decline(m, DeclineProgramPending);
        if (state == VertexProgram::Failed) return decline(m, DeclineProgramUnsupported);
        unsigned stride = (unsigned)__builtin_popcount(code->inputs);
        if ((!program->attrs &&
             (uint64_t)program->vertex_count * stride * sizeof(Float4) > kUploadBlock / 2) ||
            (uint64_t)program->index_count * 3 * sizeof(uint32_t) > kUploadBlock / 2)
            return decline(m, DeclineVertexCount);
        if (indices.size() < (size_t)program->index_count * 3)
            indices.resize((size_t)program->index_count * 3);
        size_t emitted = program->indices
            ? list_indices(primitive, program->index_count,
                           [source = program->indices](uint32_t i) { return source[i]; }, indices.data())
            : list_indices(primitive, program->index_count, [](uint32_t i) { return i; }, indices.data());
        index_range(indices.data(), emitted, first_index, last_index);
        indices.resize(emitted);
        uint32_t limit = program->attrs ? UINT32_MAX : program->vertex_count;
        if (emitted && last_index >= limit) return decline(m, DeclineVertexCount);
        if (program->attrs) {
            if (emitted && !plan_fetch(*program, code->inputs, first_index, last_index, emitted,
                                       fetch, reason))
                return decline(m, reason);
        } else {
            attributes.resize(std::max<size_t>(1, (size_t)program->vertex_count * stride));
            Float4 *out = attributes.data();
            for (uint32_t i = 0; i < program->vertex_count; ++i)
                for (uint32_t a = 0; a < NV2A_VSH_INPUTS; ++a)
                    if (code->inputs & (1u << a)) memcpy((out++)->value, program->raw[i].attributes[a], 16);
        }
        memcpy(uniforms.c, program->constants, sizeof(uniforms.c));
        uniforms.fog = {{program->fog_params[0], program->fog_params[1], 0, 0}};
        uint32_t tex_coords = 0;
        if (s->use_rc) {
            for (unsigned stage = 0; stage < 4; ++stage) {
                uint32_t mode = (s->rc.stage_program >> (stage * 5)) & 31u;
                if (mode && mode != 15 && mode != 16) tex_coords |= 1u << stage;
                if (mode == 11) tex_coords |= 1u << 3;
                if (mode == 12) tex_coords |= 0xeu;
            }
        } else if (s->textured) tex_coords = 1;
        uniforms.flags = {{program->fog_enable, program->fog_mode, s->use_rc ? 1u : 0u, tex_coords}};
    } else if (!assemble(vertices, v, count, primitive, s, reason))
        return decline_draw(m, reason, s, v, count, primitive);
    Guest guest = {};
    TextureUpload uploads[4];
    if (shaded) {
        guest_constants(s, guest);
        if (!prepare_textures(s, texel, guest, uploads, reason)) {
            sample_texture_decline(m, s, reason);
            return decline(m, reason);
        }
    }
    // Culling never removes a line, as in the D3D11 backend.
    bool lines = is_line(primitive);
    if ((program ? indices.empty() : vertices.empty()) ||
        (!lines && s->cull_enable && s->cull_face == 0x408)) return 1;

    // Texture resolution can write resident surfaces back, so do it first.
    TextureResources resources;
    if (shaded) {
        int status = bind_textures(m, s, texel, uploads, resources);
        if (status < 0 || m->failed) return 1;
        if (!status) {
            sample_texture_decline(m, s, DeclineTextureDecode);
            return decline(m, DeclineTextureDecode);
        }
    }
    bool declined = false;
    Resident *target = resident(m, false, s->color_va, color_pitch(s, g), s->bpp, cformat, g.height,
                                nullptr, declined, g.swizzled,
                                surface_scale(m, g.width, g.height, g.swizzled));
    if (!target) return declined && !m->failed ? decline(m, DeclineSurface) : 1;
    Resident *depth = nullptr;
    if (needs_depth) {
        uint32_t bpp, pitch;
        depth_pitch(s, g, bpp, pitch);
        depth = resident(m, true, s->depth_va, pitch, bpp, zformat, g.height, target, declined,
                         false, target->scale);
        if (!depth) return declined && !m->failed ? decline(m, DeclineAlias) : 1;
    }
    __strong id<MTLBuffer> vertex_buffer = nil, index_buffer = nil;
    NSUInteger vertex_offset = 0, index_offset = 0;
    if (program && program->attrs) {
        uint8_t *out = reserve(m, fetch.bytes, vertex_buffer, vertex_offset);
        if (!out) return 1;
        for (unsigned i = 0; i < fetch.count; ++i)
            memcpy(out + fetch.spans[i].at, fetch.spans[i].source,
                   (size_t)(fetch.spans[i].hi - fetch.spans[i].lo));
        m->fetch_bytes += fetch.bytes;
        if (!upload(m, indices.data(), indices.size() * sizeof(uint32_t), index_buffer, index_offset))
            return 1;
    } else if (program) {
        if (!upload(m, attributes.data(), attributes.size() * sizeof(Float4), vertex_buffer, vertex_offset) ||
            !upload(m, indices.data(), indices.size() * sizeof(uint32_t), index_buffer, index_offset))
            return 1;
    } else if (!upload(m, vertices.data(), vertices.size() * sizeof(Vertex), vertex_buffer, vertex_offset))
        return 1;
    if (s->zpass_enable && !visibility_room(m)) return 1;
    // finish() may have released the pass but never a resident surface.
    if (!begin_pass(m, target, depth)) return 1;
    bool pass_depth = m->pass_depth != nullptr;
    MTLPixelFormat depth_format = pass_depth ? m->pass_depth->texture.pixelFormat
                                             : MTLPixelFormatInvalid;
    FragmentSpec spec = {};
    if (shaded) spec = fragment_spec(guest);
    bool building = false;
    id<MTLRenderPipelineState> state = pipeline(m, s, depth_format,
                                                program ? code->function : nil, program_hash,
                                                shaded ? &spec : nullptr, &building);
    if (!state && building && !m->failed) {
        if (!m->fetch_retry) ++m->generic_deferred;
        return decline(m, DeclineProgramPending);
    }
    id<MTLDepthStencilState> z_state = pass_depth ? depth_state(m, test) : nil;
    if (!state || (pass_depth && !z_state)) {
        if (!m->failed) fail(m, Failure::Pipeline, "triangle pipeline");
        return 1;
    }

    id<MTLRenderCommandEncoder> encoder = m->encoder;
    Viewport viewport = {(float)g.width, (float)g.height, max_depth, 0};
    set_visibility(m, s->zpass_enable != 0);
    [encoder setRenderPipelineState:state];
    if (z_state) [encoder setDepthStencilState:z_state];
    if (test.stencil) [encoder setStencilReferenceValue:s->stencil_ref & 255u];
    [encoder setVertexBuffer:vertex_buffer offset:vertex_offset atIndex:0];
    [encoder setVertexBytes:&viewport length:sizeof(viewport) atIndex:1];
    if (program) {
        [encoder setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:2];
        [encoder setVertexBuffer:vertex_buffer offset:vertex_offset atIndex:3];
        [encoder setVertexBytes:&fetch.uniforms length:sizeof(fetch.uniforms) atIndex:4];
    }
    if (shaded) {
        [encoder setFragmentBytes:&guest length:sizeof(guest) atIndex:1];
        for (unsigned stage = 0; stage < 4; ++stage) {
            [encoder setFragmentTexture:resources.textures[stage] atIndex:stage];
            [encoder setFragmentTexture:resources.cubes[stage] atIndex:4 + stage];
            [encoder setFragmentTexture:resources.volumes[stage] atIndex:8 + stage];
            [encoder setFragmentSamplerState:resources.samplers[stage] atIndex:stage];
        }
    }
    if (s->depth_test) [encoder setFragmentBytes:&viewport length:sizeof(viewport) atIndex:0];
    // Guest coordinates (Viewport) map onto the target's host pixels; the
    // scissor covers exactly the host pixels of the guest clip rectangle.
    const Scale &scale = target->scale;
    MTLViewport metal_viewport = {0, 0, scale.fx(g.width), scale.fy(g.height), 0, 1};
    uint32_t hx = scale.x(g.x), hy = scale.y(g.y);
    MTLScissorRect scissor = {hx, hy, scale.x(g.x + g.w) - hx, scale.y(g.y + g.h) - hy};
    [encoder setViewport:metal_viewport];
    [encoder setScissorRect:scissor];
    [encoder setDepthClipMode:s->z_clamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
    [encoder setFrontFacingWinding:s->front_face == 0x901 ? MTLWindingCounterClockwise : MTLWindingClockwise];
    [encoder setCullMode:!s->cull_enable ? MTLCullModeNone :
                         s->cull_face == 0x404 ? MTLCullModeFront : MTLCullModeBack];
    if (s->blend_enable) {
        uint32_t c = s->blend_color;
        [encoder setBlendColorRed:((c >> 16) & 255) / 255.0f
                            green:((c >> 8) & 255) / 255.0f
                             blue:(c & 255) / 255.0f
                            alpha:(c >> 24) / 255.0f];
    }
    MTLPrimitiveType type = lines ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle;
    if (program)
        [encoder drawIndexedPrimitives:type indexCount:indices.size()
                             indexType:MTLIndexTypeUInt32 indexBuffer:index_buffer
                     indexBufferOffset:index_offset];
    else
        [encoder drawPrimitives:type vertexStart:0 vertexCount:vertices.size()];
    if (s->color_mask & (cformat == kColorG8B8 ? 0x00000101u : 0x01010101u)) {
        target->dirty.add(g.x, g.y, g.w, g.h);
        ++target->version;
    }
    if (depth && ((s->depth_test && s->depth_mask) || writes_stencil(test))) {
        depth->dirty.add(g.x, g.y, g.w, g.h);
        ++depth->version;
    }
    after_draw(m);
    return 1;
}

// ---------------------------------------------------------------------------
// Backend callbacks

static int clear_callback(void *context, const Nv2aGpuState *s, uint32_t mask,
                          uint32_t color, float depth)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    @autoreleasepool {
        if (m->failed) return 1;
        try {
            @try {
                int accepted = clear_impl(m, s, mask, color, depth);
                report_operation(m, false, accepted);
                return accepted;
            }
            @catch (NSException *exception) {
                fail(m, Failure::Command, exception.reason.UTF8String);
                return 1;
            }
        } catch (const std::bad_alloc &) {
            fail(m, Failure::Memory, "clear");
            return 1;
        }
    }
}

static int draw_callback(void *context, const Nv2aGpuState *s, const Nv2aVshOutput *vertices,
                         uint32_t count, uint32_t primitive, Nv2aGpuTexel texel)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    @autoreleasepool {
        if (m->failed) return 1;
        try {
            @try {
                int accepted = draw_impl(m, s, vertices, count, primitive, texel);
                report_operation(m, true, accepted);
                return accepted;
            }
            @catch (NSException *exception) {
                fail(m, Failure::Command, exception.reason.UTF8String);
                return 1;
            }
        } catch (const std::bad_alloc &) {
            fail(m, Failure::Memory, "triangle batch");
            return 1;
        }
    }
}

static int program_callback(Ma2MetalRenderer *m, const Nv2aGpuState *s, const ProgramDraw &draw,
                            uint32_t primitive, Nv2aGpuTexel texel)
{
    bool fetch = draw.attrs != nullptr;
    // A batch declined with guest buffers returns at once with CPU-fetched
    // attributes: count its declines once.
    m->fetch_retry = !fetch && m->fetch_declined;
    m->fetch_declined = false;
    m->program_attempt = true;
    int accepted = 1;
    try {
        @try {
            accepted = draw_impl(m, s, nullptr, 0, primitive, texel, &draw);
        }
        @catch (NSException *exception) {
            fail(m, Failure::Command, exception.reason.UTF8String);
        }
    } catch (const std::bad_alloc &) {
        fail(m, Failure::Memory, "vertex program batch");
    }
    m->program_attempt = false;
    m->fetch_retry = false;
    if (m->failed) return 1;
    // A declined batch comes back through draw() once the CPU has
    // transformed it; count it there.
    if (accepted) {
        ++m->program_accepted;
        if (fetch) ++m->fetch_accepted;
        report_operation(m, true, accepted);
    } else if (fetch) {
        m->fetch_declined = true;
    } else {
        ++m->program_declined;
    }
    return accepted;
}

static int draw_program_callback(void *context, const Nv2aGpuState *s,
                                 const Nv2aGpuRawVertex *raw, uint32_t vertex_count,
                                 const uint32_t *indices, uint32_t index_count,
                                 uint32_t primitive, Nv2aGpuTexel texel,
                                 const Nv2aVshProgram *program,
                                 const float constants[NV2A_VSH_CONSTANTS][4],
                                 uint32_t fog_enable, uint32_t fog_mode, const float fog_params[2])
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    @autoreleasepool {
        if (m->failed) return 1;
        if (!m->gpu_programs || !program || (vertex_count && !raw)) return 0;
        ProgramDraw draw = {raw, vertex_count, indices, indices ? index_count : vertex_count,
                            program, constants, fog_enable, fog_mode, fog_params};
        return program_callback(m, s, draw, primitive, texel);
    }
}

/* draw_buffers: the guest's index list and vertex arrays, decoded on the GPU. */
static int draw_buffers_callback(void *context, const Nv2aGpuState *s,
                                 const Nv2aGpuVertexAttr attrs[16], const float immediate[16][4],
                                 const uint32_t *indices, uint32_t count,
                                 uint32_t primitive, Nv2aGpuTexel texel,
                                 const Nv2aVshProgram *program,
                                 const float constants[NV2A_VSH_CONSTANTS][4],
                                 uint32_t fog_enable, uint32_t fog_mode, const float fog_params[2])
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    @autoreleasepool {
        if (m->failed) return 1;
        if (!m->gpu_programs || !program || !attrs || !immediate || (count && !indices)) return 0;
        ProgramDraw draw = {nullptr, 0, indices, count, program, constants,
                            fog_enable, fog_mode, fog_params, attrs, immediate};
        return program_callback(m, s, draw, primitive, texel);
    }
}

template <typename F>
static int guarded(Ma2MetalRenderer *m, const char *operation, F &&body)
{
    @autoreleasepool {
        if (m->failed) return 0;
        try {
            @try {
                return body() && !m->failed;
            }
            @catch (NSException *exception) {
                fail(m, Failure::Command, exception.reason.UTF8String);
                return 0;
            }
        } catch (const std::bad_alloc &) {
            fail(m, Failure::Memory, operation);
            return 0;
        }
    }
}

static int sync_callback(void *context)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    return guarded(m, "synchronization", [&] { return sync_surfaces(m); });
}

static bool write_back_address(Ma2MetalRenderer *m, uint32_t va, Wait reason)
{
    for (auto &surface : m->surfaces)
        if (contains(*surface, va) && !write_back(m, *surface, reason)) return false;
    // The surface at va may extend over a deferred write-back; its extent is
    // unknown unless resident, so publish them all.
    return m->pending_writes.empty() || finish(m, reason);
}

static int readback_callback(void *context, uint32_t va)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    return guarded(m, "readback", [&] {
        if (!va || !ma2_metal_translate(va, 1)) {
            fail(m, Failure::Resource, "unmapped readback");
            return false;
        }
        return write_back_address(m, va, WaitReadback);
    });
}

/* The CPU path is about to write guest RAM at va. It may also rewrite the
 * bound depth buffer, which the executor does not name, so every resident
 * depth surface is reloaded on next use. */
static void invalidate_callback(void *context, uint32_t va)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    guarded(m, "invalidate", [&] {
        if (!finish(m, WaitInvalidate)) return false;
        for (auto &surface : m->surfaces) {
            if (!surface->depth && !contains(*surface, va)) continue;
            if (!write_back(m, *surface, WaitInvalidate)) return false;
            surface->stale = true;
        }
        ++m->epoch;
        return true;
    });
}

/* Scene surfaces' scale from the host's render extent. Surfaces at another
 * scale are replaced as they are next drawn. */
static void update_scene_scale(Ma2MetalRenderer *m)
{
    Scale scale;
    unsigned width = 0, height = 0;
    if (m->render_extent) m->render_extent(kPresentWidth, kPresentHeight, &width, &height);
    if (width >= kPresentWidth && height >= kPresentHeight &&
        width <= kMaxPixelExtent && height <= kMaxPixelExtent) {
        unsigned gx = std::gcd(width, (unsigned)kPresentWidth);
        unsigned gy = std::gcd(height, (unsigned)kPresentHeight);
        scale = {width / gx, kPresentWidth / gx, height / gy, kPresentHeight / gy};
    }
    if (scale == m->scene) return;
    m->scene = scale;
    fprintf(stderr, "[NV2A-METAL] scene surfaces render at %ux%u (guest %ux%u)\n",
            scale.x(kPresentWidth), scale.y(kPresentHeight), kPresentWidth, kPresentHeight);
}

/* The end of a frame: submit it, and wait only if the GPU is
 * kFramesInFlight frames behind. */
static void flip_callback(void *context, uint32_t, uint32_t)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    update_scene_scale(m);
    ++m->epoch;
    ++m->flips;
    if (m->memo.size() > 16384) m->memo.clear();
    save_store_later(m);
    guarded(m, "frame", [&] {
        commit(m);
        if (m->submissions > m->completed &&
            (m->frames.empty() || m->frames.back() != m->submissions))
            m->frames.push_back(m->submissions);
        retire(m);
        while (m->frames.size() > kFramesInFlight)
            if (!wait_for(m, m->frames.front(), WaitFrames)) return false;
        return true;
    });
}

static void failure_callback(void *context, const char *operation)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    fail(m, Failure::Interop, operation, nil, false);
}

static int present_callback(void *context, uint32_t va, uint32_t pitch)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    return guarded(m, "present", [&] {
        if (!pitch || !va || !ma2_metal_translate(va, pitch)) {
            fail(m, Failure::Resource, "unmapped scanout");
            return false;
        }
        return write_back_address(m, va, WaitPresent);
    });
}

/* Claim a present slot: a free one, else a finished frame the window has
 * not taken yet (this one replaces it). -1 when every slot is busy. */
static int claim_present_slot(Presenter &p, uint64_t &frame)
{
    std::lock_guard<std::mutex> hold(p.lock);
    int pick = -1;
    for (int i = 0; i < kPresentSlots && pick < 0; ++i)
        if (p.slots[i].state == PresentSlot::Free) pick = i;
    for (int i = 0; i < kPresentSlots && pick < 0; ++i)
        if (p.slots[i].state == PresentSlot::Ready) {
            pick = i;
            p.ready = -1;
        }
    if (pick >= 0) {
        p.slots[pick].state = PresentSlot::Writing;
        frame = ++p.frames;
    }
    return pick;
}

static void release_present_slot(Presenter &p, int slot)
{
    std::lock_guard<std::mutex> hold(p.lock);
    p.slots[slot].state = PresentSlot::Free;
}

/* Completion handler of a fingerprinted present, on a Metal thread: hash
 * the frame's samples and count it as a repeat when it matches the frame
 * presented just before. */
static void note_content(Presenter &p, int slot, uint64_t frame, double when)
{
    const uint32_t *samples = static_cast<const uint32_t *>(p.samples[slot].contents);
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t i = 0; i < kFingerprintWidth * kFingerprintHeight; ++i)
        hash = (hash ^ samples[i]) * 1099511628211ull;
    std::lock_guard<std::mutex> hold(p.lock);
    Presenter::Content &c = p.content;
    if (c.frames && frame == c.last_frame + 1 && hash == c.last_hash) {
        ++c.repeats;
        ++c.run;
    } else {
        c.run = 0;
        c.run_start = when;
    }
    ++c.frames;
    c.last_frame = frame;
    c.last_hash = hash;
    c.last_time = when;
    c.window_run = std::max(c.window_run, c.run);
    c.window_run_ms = std::max(c.window_run_ms, (when - c.run_start) * 1000.0);
}

/* Completion handler of a present copy, on a Metal thread. */
static void publish_frame(Presenter &p, int slot, uint64_t frame, bool ok)
{
    bool published = false;
    {
        std::lock_guard<std::mutex> hold(p.lock);
        if (ok && frame > p.ready_frame) {
            if (p.ready >= 0) p.slots[p.ready].state = PresentSlot::Free;
            p.slots[slot].state = PresentSlot::Ready;
            p.ready = slot;
            p.ready_frame = frame;
            published = true;
        } else {
            p.slots[slot].state = PresentSlot::Free;
        }
    }
    if (published) {
        ++p.published;
        if (p.frame_ready) p.frame_ready();
    }
}

/* Copy the finished scanout into a present texture for the main thread to
 * draw. false falls back to present_sync and the CPU presenter: no window
 * layer, or a scanout that is not a current resident A8R8G8B8 surface. */
static bool present_gpu(Ma2MetalRenderer *m, uint32_t va, uint32_t pitch)
{
    Presenter *p = m->presenter.get();
    if (!p) return false;
    Resident *source = nullptr;
    for (auto &surface : m->surfaces) {
        Resident &r = *surface;
        if (!r.depth && !r.swizzled && !r.stale && r.va == va && r.pitch == pitch &&
            r.format == kColorA8R8G8B8 && r.width >= kPresentWidth && r.height >= kPresentHeight) {
            source = &r;
            break;
        }
    }
    if (!source) {
        ++m->present_fallbacks;
        return false;
    }
    uint64_t frame = 0;
    int slot = claim_present_slot(*p, frame);
    if (slot < 0) {
        // Every slot is queued or on screen: let the GPU catch up.
        if (!finish(m, WaitPresent)) return false;
        if ((slot = claim_present_slot(*p, frame)) < 0) {
            ++m->present_fallbacks;
            return false;
        }
    }
    PresentSlot &target = p->slots[slot];  // Writing: this thread's alone
    // The scanout's host pixels: a scaled frame reaches the window whole.
    uint32_t width = source->scale.x(kPresentWidth), height = source->scale.y(kPresentHeight);
    if (target.texture && (target.texture.width != width || target.texture.height != height))
        target.texture = nil;
    if (!target.texture) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                        width:width height:height mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModePrivate;
        target.texture = [m->device newTextureWithDescriptor:desc];
        if (!target.texture) {
            release_present_slot(*p, slot);
            fail(m, Failure::Resource, "present texture");
            return false;
        }
    }
    id<MTLBlitCommandEncoder> blit = blit_encoder(m);
    if (!blit) {
        release_present_slot(*p, slot);
        return false;
    }
    [blit copyFromTexture:source->texture sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1)
                toTexture:target.texture destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    bool fingerprinted = false;
    if (p->fingerprint) {
        if (!p->samples[slot])
            p->samples[slot] = [m->device
                newBufferWithLength:kFingerprintWidth * kFingerprintHeight * sizeof(uint32_t)
                            options:MTLResourceStorageModeShared];
        id<MTLComputeCommandEncoder> encoder = p->samples[slot] ? compute_encoder(m) : nil;
        if (encoder) {
            [encoder setComputePipelineState:p->fingerprint];
            [encoder setTexture:target.texture atIndex:0];
            [encoder setBuffer:p->samples[slot] offset:0 atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(kFingerprintWidth, kFingerprintHeight, 1)
               threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
            [encoder endEncoding];
            fingerprinted = true;
        }
    }
    std::shared_ptr<Presenter> shared = m->presenter;
    [m->command addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        bool ok = buffer.status == MTLCommandBufferStatusCompleted;
        if (ok && fingerprinted) note_content(*shared, slot, frame, buffer.GPUEndTime);
        publish_frame(*shared, slot, frame, ok);
    }];
    commit(m);
    ++m->gpu_presents;
    return true;
}

static int present_gpu_callback(void *context, uint32_t va, uint32_t pitch)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    return guarded(m, "present", [&] { return present_gpu(m, va, pitch); });
}

static void visibility_reset_callback(void *context)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    m->visibility_pending.clear();
    m->visibility_resolved = 0;
    // Counted draws after the reset need a fresh slot, even in this pass.
    m->visibility_slot = -1;
}

static int visibility_count_callback(void *context, uint32_t *count)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    return guarded(m, "visibility", [&] {
        if (!finish(m, WaitVisibility)) return false;
        *count = (uint32_t)std::min<uint64_t>(m->visibility_resolved, UINT32_MAX);
        return true;
    });
}

/* GET_REPORT without waiting: the report is written by the completion
 * handler of the command buffer submitted here, or now if nothing counted
 * is still running and no earlier report is queued ahead of it. */
static int visibility_report_callback(void *context, void *report, uint32_t cpu_count,
                                      uint64_t timestamp)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    return guarded(m, "visibility", [&] {
        if (!report) {
            fail(m, Failure::Resource, "unmapped visibility report");
            return false;
        }
        commit(m);
        retire(m);
        if (m->failed) return false;
        Report r;
        r.serial = m->submissions;
        r.stamp = timestamp;
        r.base = (uint64_t)cpu_count + m->visibility_resolved;
        r.guest = static_cast<uint8_t *>(report);
        r.slots.reserve(m->visibility_pending.size());
        r.areas.reserve(m->visibility_pending.size());
        for (const VisibilitySlot &v : m->visibility_pending) {
            r.slots.push_back(v.slot);
            r.areas.push_back(v.area);
            uint64_t &busy = m->visibility_busy[v.slot / kVisibilityHalf];
            busy = std::max(busy, r.serial);
        }
        ++m->reports_async;
        Completions &c = *m->completions;
        std::lock_guard<std::mutex> hold(c.lock);
        if (c.reports.empty() && (r.slots.empty() || c.watermark >= r.serial))
            write_report(r, static_cast<const uint64_t *>(c.visibility.contents));
        else
            c.reports.push_back(std::move(r));
        return true;
    });
}

} // namespace

extern "C" Ma2MetalRenderer *ma2_metal_create(int console_fd, int log_fd)
{
    @autoreleasepool {
        Ma2MetalRenderer *m = new (std::nothrow) Ma2MetalRenderer;
        if (!m) return nullptr;
        m->perf = getenv("RECOMP_PERF") != nullptr;
        m->completions = std::make_shared<Completions>();
        // RECOMP_METAL_VISIBILITY=sync answers GET_REPORT after a full wait.
        // RECOMP_METAL_DEPTH=exact rounds every fragment's depth to the guest
        // format's integer step, as NV2A stores it, at the cost of early
        // depth testing.
        if (const char *mode = getenv("RECOMP_METAL_DEPTH"))
            m->exact_depth = strcmp(mode, "exact") == 0;
        if (const char *mode = getenv("RECOMP_METAL_VISIBILITY"))
            m->async_reports = strcmp(mode, "sync") != 0;
        // RECOMP_METAL_VERTEX_PROGRAMS=0 keeps vertex programs on the CPU
        // interpreter; =sync compiles each one before its first draw.
        // RECOMP_METAL_SPECIALISE=0 draws every combiner state with the generic
        // fragment shader; =sync compiles each variant before its first draw.
        if (const char *mode = getenv("RECOMP_METAL_SPECIALISE"))
            m->specialise = strcmp(mode, "0") == 0 ? 0 : strcmp(mode, "sync") == 0 ? 2 : 1;
        if (const char *mode = getenv("RECOMP_METAL_TEXTURE_ROWS"))
            m->row_decode = strcmp(mode, "0") != 0;
        if (const char *mode = getenv("RECOMP_METAL_VERTEX_PROGRAMS")) {
            m->gpu_programs = strcmp(mode, "0") != 0;
            m->sync_programs = strcmp(mode, "sync") == 0;
        }
        if ((console_fd >= 0 && (m->console_fd = dup(console_fd)) < 0) ||
            (log_fd >= 0 && (m->log_fd = dup(log_fd)) < 0)) {
            fail(m, Failure::Resource, "duplicate error log descriptors", nil, false);
            ma2_metal_destroy(m);
            return nullptr;
        }
        @try {
            m->device = MTLCreateSystemDefaultDevice();
            m->queue = [m->device newCommandQueue];
            if (!m->device || !m->queue) {
                fail(m, Failure::Device, "system device or command queue", nil, false);
                ma2_metal_destroy(m);
                return nullptr;
            }
            NSError *error = nil;
            MTLCompileOptions *options = [[MTLCompileOptions alloc] init];
            if (@available(macOS 15.0, *)) {
                options.mathMode = MTLMathModeSafe;
            } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                options.fastMathEnabled = NO;
#pragma clang diagnostic pop
            }
            NSString *source = [NSString stringWithFormat:@"%s%s", ma2_metal_prelude_source,
                                                          ma2_metal_shader_source];
            m->library = [m->device newLibraryWithSource:source options:options error:&error];
            m->compile_options = options;
            if (m->gpu_programs) m->programs = std::make_shared<ProgramCache>();
            if (m->specialise) m->special = std::make_shared<SpecialCache>();
            if (!m->library) {
                fail(m, Failure::Shader, "compile", error, false);
                ma2_metal_destroy(m);
                return nullptr;
            }
            m->vertex = [m->library newFunctionWithName:@"ma2_vertex"];
            m->color = [m->library newFunctionWithName:@"ma2_color"];
            m->color_depth = [m->library newFunctionWithName:@"ma2_color_depth"];
            // The generic combiner functions: every specialisation constant
            // undefined, so they read the words from the Guest buffer.
            MTLFunctionConstantValues *generic = [[MTLFunctionConstantValues alloc] init];
            m->shaded = [m->library newFunctionWithName:@"ma2_shaded" constantValues:generic
                                                  error:&error];
            m->shaded_depth = [m->library newFunctionWithName:@"ma2_shaded_depth"
                                               constantValues:generic error:&error];
            m->clear_vertex = [m->library newFunctionWithName:@"ma2_clear_vertex"];
            m->clear_color = [m->library newFunctionWithName:@"ma2_clear_color"];
            m->clear_depth = [m->library newFunctionWithName:@"ma2_clear_depth"];
            id<MTLFunction> clear = [m->library newFunctionWithName:@"ma2_clear"];
            if (clear) m->clear = [m->device newComputePipelineStateWithFunction:clear error:&error];
            id<MTLFunction> pack_depth = [m->library newFunctionWithName:@"ma2_pack_depth"];
            if (pack_depth)
                m->pack_depth = [m->device newComputePipelineStateWithFunction:pack_depth error:&error];
            auto kernel = [&](NSString *name) -> id<MTLComputePipelineState> {
                id<MTLFunction> function = [m->library newFunctionWithName:name];
                return function ? [m->device newComputePipelineStateWithFunction:function error:&error] : nil;
            };
            m->upscale_word = kernel(@"ma2_upscale_word");
            m->upscale_byte = kernel(@"ma2_upscale_byte");
            m->reduce_word = kernel(@"ma2_reduce_word");
            m->reduce_byte = kernel(@"ma2_reduce_byte");
            m->reduce_color = kernel(@"ma2_reduce_color");
            m->pipelines = [[NSMutableDictionary alloc] init];
            m->visibility = [m->device newBufferWithLength:kVisibilitySlots * sizeof(uint64_t)
                                                   options:MTLResourceStorageModeShared];
            m->completions->visibility = m->visibility;
            MTLTextureDescriptor *white = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1 height:1 mipmapped:NO];
            white.usage = MTLTextureUsageShaderRead;
            white.storageMode = MTLStorageModeShared;
            m->white = [m->device newTextureWithDescriptor:white];
            MTLTextureDescriptor *white_cube = [MTLTextureDescriptor
                textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm size:1 mipmapped:NO];
            white_cube.usage = MTLTextureUsageShaderRead;
            white_cube.storageMode = MTLStorageModeShared;
            m->white_cube = [m->device newTextureWithDescriptor:white_cube];
            MTLTextureDescriptor *white_volume = [[MTLTextureDescriptor alloc] init];
            white_volume.textureType = MTLTextureType3D;
            white_volume.pixelFormat = MTLPixelFormatBGRA8Unorm;
            white_volume.usage = MTLTextureUsageShaderRead;
            white_volume.storageMode = MTLStorageModeShared;
            m->white_volume = [m->device newTextureWithDescriptor:white_volume];
            m->white_sampler = [m->device newSamplerStateWithDescriptor:[[MTLSamplerDescriptor alloc] init]];
            if (!m->vertex || !m->color || !m->color_depth || !m->shaded ||
                !m->shaded_depth || !m->clear_vertex || !m->clear_color || !m->clear_depth ||
                !m->clear || !m->pack_depth || !m->upscale_word || !m->upscale_byte ||
                !m->reduce_word || !m->reduce_byte || !m->reduce_color ||
                !m->pipelines ||
                !m->visibility || !m->white || !m->white_cube ||
                !m->white_volume || !m->white_sampler) {
                fail(m, Failure::Shader, "entry points or renderer resources", error, false);
                ma2_metal_destroy(m);
                return nullptr;
            }
            uint32_t opaque_white = 0xffffffffu;
            [m->white replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0
                          withBytes:&opaque_white bytesPerRow:4];
            for (NSUInteger face = 0; face < 6; ++face)
                [m->white_cube replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:face
                                   withBytes:&opaque_white bytesPerRow:4 bytesPerImage:4];
            [m->white_volume replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1) mipmapLevel:0 slice:0
                                 withBytes:&opaque_white bytesPerRow:4 bytesPerImage:4];
            return m;
        } @catch (NSException *exception) {
            fail(m, Failure::Device, exception.reason.UTF8String, nil, false);
            ma2_metal_destroy(m);
            return nullptr;
        }
    }
}

extern "C" void ma2_metal_backend(Ma2MetalRenderer *m, Nv2aBackend *backend)
{
    if (!backend) return;
    memset(backend, 0, sizeof(*backend));
    if (!m) return;
    backend->version = NV2A_BACKEND_VERSION;
    backend->struct_size = sizeof(*backend);
    backend->context = m;
    backend->clear = clear_callback;
    backend->draw = draw_callback;
    if (m->programs) {
        backend->draw_program_indexed = draw_program_callback;
        backend->draw_buffers = draw_buffers_callback;
    }
    backend->sync = sync_callback;
    backend->readback = readback_callback;
    backend->invalidate = invalidate_callback;
    backend->flip = flip_callback;
    backend->present_sync = present_callback;
    backend->report_failure = failure_callback;
    backend->visibility_reset = visibility_reset_callback;
    backend->visibility_count = visibility_count_callback;
    if (m->async_reports) backend->visibility_report = visibility_report_callback;
    backend->present = present_gpu_callback;
}

extern "C" int ma2_metal_open_cache(Ma2MetalRenderer *m, const char *directory)
{
    if (!m || m->failed || m->store || !directory || (!m->programs && !m->special)) return 0;
    const char *mode = getenv("RECOMP_METAL_CACHE");
    if (mode && strcmp(mode, "0") == 0) return 0;
    @autoreleasepool {
        int fd = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat status;
        if (fd < 0 || fstat(fd, &status) != 0 || !S_ISDIR(status.st_mode) ||
            status.st_uid != geteuid()) {
            fprintf(stderr, "[NV2A-METAL] shader cache: cannot open its directory\n");
            if (fd >= 0) close(fd);
            return 0;
        }
        std::shared_ptr<ShaderStore> store = std::make_shared<ShaderStore>();
        store->directory = fd;
        store->queue = dispatch_queue_create("ma2.metal.shader-cache", DISPATCH_QUEUE_SERIAL);
        store->shader_hash = shader_source_hash();
        if (!store->queue) return 0;
        load_store(*store);
        m->store = store;
        m->store_saved = std::chrono::steady_clock::now();
        prewarm(m);
        return 1;
    }
}

extern "C" void ma2_metal_set_render_extent(Ma2MetalRenderer *m,
                                            void (*extent)(unsigned, unsigned, unsigned *, unsigned *))
{
    if (!m) return;
    m->render_extent = extent;
    update_scene_scale(m);
}

extern "C" int ma2_metal_attach_presenter(Ma2MetalRenderer *m, void *layer, void (*frame_ready)(void))
{
    if (!m || !layer || m->failed || m->presenter) return 0;
    const char *mode = getenv("RECOMP_METAL_PRESENT");
    if (mode && strcmp(mode, "0") == 0) return 0;
    @autoreleasepool {
        CAMetalLayer *target = (__bridge CAMetalLayer *)layer;
        if (target.device != m->device) {
            fprintf(stderr, "[NV2A-METAL] the window presents with another Metal device; "
                            "frames go through the CPU presenter\n");
            return 0;
        }
        auto p = std::make_shared<Presenter>();
        NSError *error = nil;
        id<MTLLibrary> library = [m->device newLibraryWithSource:@(kPresentSource)
                                                         options:m->compile_options error:&error];
        p->device = m->device;
        p->queue = [m->device newCommandQueue];
        p->vertex = [library newFunctionWithName:@"ma2_present_vertex"];
        p->fragment = [library newFunctionWithName:@"ma2_present_fragment"];
        MTLSamplerDescriptor *nearest = [[MTLSamplerDescriptor alloc] init];
        nearest.minFilter = nearest.magFilter = MTLSamplerMinMagFilterNearest;
        nearest.sAddressMode = nearest.tAddressMode = MTLSamplerAddressModeClampToEdge;
        p->sampler = [m->device newSamplerStateWithDescriptor:nearest];
        MTLSamplerDescriptor *linear = [[MTLSamplerDescriptor alloc] init];
        linear.minFilter = linear.magFilter = MTLSamplerMinMagFilterLinear;
        linear.sAddressMode = linear.tAddressMode = MTLSamplerAddressModeClampToEdge;
        p->linear = [m->device newSamplerStateWithDescriptor:linear];
        if (!p->queue || !p->vertex || !p->fragment || !p->sampler || !p->linear) {
            fprintf(stderr, "[NV2A-METAL] host presentation unavailable%s%s\n",
                    error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
            return 0;
        }
        const char *check = getenv("RECOMP_METAL_FINGERPRINT");
        if (check ? strcmp(check, "0") != 0 : m->perf) {
            id<MTLFunction> kernel = [library newFunctionWithName:@"ma2_present_fingerprint"];
            if (kernel) p->fingerprint = [m->device newComputePipelineStateWithFunction:kernel error:&error];
            if (!p->fingerprint)
                fprintf(stderr, "[NV2A-METAL] frame-content check unavailable%s%s\n",
                        error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
        }
        const char *upscale = getenv("RECOMP_METAL_UPSCALE");
        if (upscale && strcmp(upscale, "linear") != 0 && strcmp(upscale, "metalfx") != 0)
            fprintf(stderr, "[NV2A-METAL] RECOMP_METAL_UPSCALE=%s: expected metalfx or linear\n",
                    upscale);
        p->metalfx = !(upscale && strcmp(upscale, "linear") == 0);
        if (p->metalfx && ![MTLFXSpatialScalerDescriptor supportsDevice:m->device]) {
            fprintf(stderr, "[NV2A-METAL] MetalFX spatial upscaling unsupported on this device; "
                            "frames are stretched linearly\n");
            p->metalfx = false;
        }
        p->timing = m->perf;
        p->frame_ready = frame_ready;
        m->presenter = std::move(p);
        return 1;
    }
}

/* The MetalFX scaler and output texture for frame -> width x height, built
 * or rebuilt as needed; false keeps the linear stretch (and turns MetalFX
 * off when it cannot work at all). Main thread. */
static bool prepare_upscale(Presenter &p, id<MTLTexture> frame, NSUInteger width, NSUInteger height)
{
    id<MTLFXSpatialScaler> s = p.scaler;
    if (s && s.inputWidth == frame.width && s.inputHeight == frame.height &&
        s.outputWidth == width && s.outputHeight == height)
        return true;
    p.scaler = nil;
    p.upscaled = nil;
    auto start = std::chrono::steady_clock::now();
    MTLFXSpatialScalerDescriptor *desc = [[MTLFXSpatialScalerDescriptor alloc] init];
    desc.inputWidth = frame.width;
    desc.inputHeight = frame.height;
    desc.outputWidth = width;
    desc.outputHeight = height;
    desc.colorTextureFormat = frame.pixelFormat;
    desc.outputTextureFormat = frame.pixelFormat;
    // The frame holds display-encoded (sRGB-curve) values in a UNORM format.
    desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
    s = [desc newSpatialScalerWithDevice:p.device];
    if (!s || (s.colorTextureUsage & ~frame.usage)) {
        fprintf(stderr, "[NV2A-METAL] MetalFX spatial scaler %s; frames are stretched linearly\n",
                s ? "needs another present texture usage" : "creation failed");
        p.metalfx = false;
        return false;
    }
    MTLTextureDescriptor *out = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:frame.pixelFormat width:width height:height mipmapped:NO];
    out.usage = s.outputTextureUsage | MTLTextureUsageShaderRead;
    out.storageMode = MTLStorageModePrivate;
    p.upscaled = [p.device newTextureWithDescriptor:out];
    if (!p.upscaled) {
        fprintf(stderr, "[NV2A-METAL] MetalFX output %lux%lu unavailable; stretching linearly\n",
                (unsigned long)width, (unsigned long)height);
        p.metalfx = false;
        return false;
    }
    s.inputContentWidth = frame.width;
    s.inputContentHeight = frame.height;
    s.outputTexture = p.upscaled;
    p.scaler = s;
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (p.scaler_builds++ == 0)
        fprintf(stderr, "[NV2A-METAL] MetalFX spatial upscaling %lux%lu -> %lux%lu (built in %.1f ms)\n",
                (unsigned long)frame.width, (unsigned long)frame.height,
                (unsigned long)width, (unsigned long)height, ms);
    return true;
}

extern "C" int ma2_metal_draw_layer(void *context, void *layer)
{
    Ma2MetalRenderer *m = static_cast<Ma2MetalRenderer *>(context);
    if (!m || !m->presenter || !layer) return 0;
    Presenter &p = *m->presenter;
    @autoreleasepool {
        // The frame on screen is read until its draw completes.
        if (p.last) {
            [p.last waitUntilCompleted];
            p.last = nil;
        }
        id<MTLTexture> frame = nil;
        {
            std::lock_guard<std::mutex> hold(p.lock);
            if (p.ready < 0) return 0;
            if (p.shown >= 0) p.slots[p.shown].state = PresentSlot::Free;
            p.shown = p.ready;
            p.ready = -1;
            p.slots[p.shown].state = PresentSlot::Shown;
            frame = p.slots[p.shown].texture;
        }
        CAMetalLayer *target = (__bridge CAMetalLayer *)layer;
        if (!p.pipeline || p.pipeline_format != target.pixelFormat) {
            MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
            desc.vertexFunction = p.vertex;
            desc.fragmentFunction = p.fragment;
            desc.colorAttachments[0].pixelFormat = target.pixelFormat;
            NSError *error = nil;
            p.pipeline = [p.device newRenderPipelineStateWithDescriptor:desc error:&error];
            p.pipeline_format = target.pixelFormat;
            if (!p.pipeline) {
                fprintf(stderr, "[NV2A-METAL] present pipeline: %s\n",
                        error ? error.localizedDescription.UTF8String : "failed");
                return -1;
            }
        }
        CGSize size = target.drawableSize;
        if (size.width < 1 || size.height < 1) return 1;
        id<CAMetalDrawable> drawable = [target nextDrawable];
        if (!drawable) return 1;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLCommandBuffer> command = [p.queue commandBuffer];
        if (!command) return -1;
        double fw = (double)frame.width, fh = (double)frame.height;
        bool guest = frame.width == kPresentWidth && frame.height == kPresentHeight;
        double scale = std::min(size.width / fw, size.height / fh);
        double w = std::floor(fw * scale), h = std::floor(fh * scale);
        MTLViewport viewport = {std::floor((size.width - w) / 2), std::floor((size.height - h) / 2),
                                w, h, 0, 1};
        // A render-size frame that grows goes through MetalFX, then 1:1.
        bool upscale = p.metalfx && !guest && (w > fw || h > fh) &&
                       prepare_upscale(p, frame, (NSUInteger)w, (NSUInteger)h);
        if (upscale) {
            p.scaler.colorTexture = frame;
            [p.scaler encodeToCommandBuffer:command];
            frame = p.upscaled;
            ++p.upscales;
        } else if (p.scaler) {
            p.scaler = nil;  // the window shrank: free the output texture
            p.upscaled = nil;
        }
        id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return -1;
        [encoder setViewport:viewport];
        [encoder setRenderPipelineState:p.pipeline];
        [encoder setFragmentTexture:frame atIndex:0];
        [encoder setFragmentSamplerState:guest || upscale ? p.sampler : p.linear atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [command presentDrawable:drawable];
        if (p.timing) {
            std::shared_ptr<Presenter> shared = m->presenter;
            [command addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
                double gpu = buffer.GPUEndTime - buffer.GPUStartTime;
                if (gpu > 0) shared->window_gpu_ns += (uint64_t)(gpu * 1e9);
            }];
        }
        [command commit];
        p.last = command;
#ifdef MA2_METAL_TESTING
        p.last_drawable = drawable.texture;
#endif
        ++p.drawn;
        return 1;
    }
}

extern "C" void ma2_metal_drain(Ma2MetalRenderer *m)
{
    if (!m || !m->completions) return;
    Completions &c = *m->completions;
    std::unique_lock<std::mutex> hold(c.lock);
    c.done.wait(hold, [&] { return c.watermark >= c.committed; });
}

extern "C" const char *ma2_metal_last_error(const Ma2MetalRenderer *m)
{
    return m && m->failed ? m->error : nullptr;
}

extern "C" int ma2_metal_destroy(Ma2MetalRenderer *m)
{
    if (!m) return 1;
    @autoreleasepool {
        // Never leave the GPU writing textures that are about to be released.
        if (m->completions) {
            commit(m);
            ma2_metal_drain(m);
        }
        if (m->presenter && m->presenter->last) [m->presenter->last waitUntilCompleted];
    }
    if (m->store) {
        // Compiles still running are not waited for: the next launch has them.
        std::shared_ptr<ShaderStore> store = m->store;
        dispatch_sync(store->queue, ^{ save_store(*store); });
    }
    int ok = !m->failed;
    if (m->console_fd >= 0 && close(m->console_fd) != 0) ok = 0;
    if (m->log_fd >= 0 && close(m->log_fd) != 0) ok = 0;
    delete m;
    return ok;
}

#ifdef MA2_METAL_TESTING
extern "C" void ma2_metal_test_fail_next_submission(Ma2MetalRenderer *m)
{
    if (m) m->fail_next_submission = true;
}

extern "C" void ma2_metal_test_fail_next_depth_readback(Ma2MetalRenderer *m)
{
    if (m) m->fail_next_depth_readback = true;
}

extern "C" uint64_t ma2_metal_test_submission_count(const Ma2MetalRenderer *m)
{
    return m ? m->submissions : 0;
}

extern "C" uint64_t ma2_metal_test_wait_count(const Ma2MetalRenderer *m)
{
    return m ? m->waits : 0;
}

extern "C" uint64_t ma2_metal_test_command_count(const Ma2MetalRenderer *m)
{
    return m ? m->command_buffers : 0;
}

extern "C" uint64_t ma2_metal_test_depth_write_pipelines(const Ma2MetalRenderer *m)
{
    return m ? m->depth_write_pipelines : 0;
}

extern "C" uint64_t ma2_metal_test_program_draws(const Ma2MetalRenderer *m)
{
    return m ? m->program_accepted : 0;
}

extern "C" uint64_t ma2_metal_test_fetch_draws(const Ma2MetalRenderer *m)
{
    return m ? m->fetch_accepted : 0;
}

extern "C" void ma2_metal_test_sync_programs(Ma2MetalRenderer *m, int sync)
{
    if (m) m->sync_programs = sync != 0;
}

extern "C" uint64_t ma2_metal_test_special_draws(const Ma2MetalRenderer *m)
{
    return m ? m->special_draws : 0;
}

extern "C" uint64_t ma2_metal_test_generic_draws(const Ma2MetalRenderer *m)
{
    return m ? m->generic_draws : 0;
}

extern "C" uint64_t ma2_metal_test_generic_deferred(const Ma2MetalRenderer *m)
{
    return m ? m->generic_deferred : 0;
}

extern "C" int ma2_metal_test_wait_cache(Ma2MetalRenderer *m)
{
    if (!m || !m->store) return 0;
    for (int i = 0; i < 30000; ++i) {
        if (m->store->warming.load(std::memory_order_acquire) == 0) return 1;
        usleep(1000);
    }
    return 0;
}

extern "C" void ma2_metal_test_cache_size(Ma2MetalRenderer *m, uint64_t *programs, uint64_t *variants)
{
    *programs = *variants = 0;
    if (!m || !m->store) return;
    std::shared_ptr<ShaderStore> store = m->store;
    __block uint64_t p = 0, v = 0;
    dispatch_sync(store->queue, ^{
        p = store->programs.size();
        v = store->variants.size();
    });
    *programs = p;
    *variants = v;
}

extern "C" void *ma2_metal_test_layer(Ma2MetalRenderer *m, unsigned width, unsigned height)
{
    if (!m) return nullptr;
    @autoreleasepool {
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = m->device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.drawableSize = CGSizeMake(width, height);
        m->test_layer = layer;
        return (__bridge void *)layer;
    }
}

extern "C" uint64_t ma2_metal_test_gpu_presents(const Ma2MetalRenderer *m)
{
    return m ? m->gpu_presents : 0;
}

extern "C" int ma2_metal_test_frame_content(Ma2MetalRenderer *m, uint64_t *frames, uint64_t *repeats)
{
    if (!m || !m->presenter || !m->presenter->fingerprint) return 0;
    std::lock_guard<std::mutex> hold(m->presenter->lock);
    *frames = m->presenter->content.frames;
    *repeats = m->presenter->content.repeats;
    return 1;
}

extern "C" uint64_t ma2_metal_test_layer_draws(const Ma2MetalRenderer *m)
{
    return m && m->presenter ? m->presenter->drawn.load() : 0;
}

extern "C" void ma2_metal_test_upscale_counts(const Ma2MetalRenderer *m, uint64_t *upscales,
                                              uint64_t *builds)
{
    *upscales = m && m->presenter ? m->presenter->upscales.load() : 0;
    *builds = m && m->presenter ? m->presenter->scaler_builds : 0;
}

extern "C" void ma2_metal_test_set_upscale(Ma2MetalRenderer *m, int metalfx)
{
    if (m && m->presenter) m->presenter->metalfx = metalfx != 0;
}

extern "C" uint32_t ma2_metal_test_drawn_texel(Ma2MetalRenderer *m, unsigned x, unsigned y)
{
    if (!m || !m->presenter || !m->presenter->last_drawable) return 0;
    Presenter &p = *m->presenter;
    @autoreleasepool {
        if (p.last) [p.last waitUntilCompleted];
        id<MTLBuffer> out = [p.device newBufferWithLength:4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> command = [p.queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
        [blit copyFromTexture:p.last_drawable sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(1, 1, 1)
                     toBuffer:out destinationOffset:0 destinationBytesPerRow:4
      destinationBytesPerImage:4];
        [blit endEncoding];
        [command commit];
        [command waitUntilCompleted];
        uint32_t texel;
        memcpy(&texel, out.contents, 4);
        return texel;
    }
}

extern "C" int ma2_metal_test_decode_level(const Nv2aGpuTexture *t, uint32_t face_offset,
                                           Nv2aGpuTexel texel, int rows, uint32_t *out,
                                           uint32_t *whole_rows)
{
    const uint8_t *memory = rows && texel == nv2a_pb_guest_texel() ? ma2_metal_guest_memory() : nullptr;
    if (whole_rows) *whole_rows = 0;
    return t && texel && out && decode_level(*t, face_offset, texel, memory, out, whole_rows);
}

extern "C" uint64_t ma2_metal_test_texture_misses(const Ma2MetalRenderer *m)
{
    return m ? m->texture_misses : 0;
}
#endif
