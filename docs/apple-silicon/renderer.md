# Metal renderer

[nv2a_metal.mm](../../kit/source/game/src/apple/metal/nv2a_metal.mm) runs the
Xbox GPU's command stream on the Mac's GPU. It plugs into the pushbuffer
executor through the `Nv2aBackend` seam described in
[runtime.md](runtime.md#downstream-backend-contract). The executor's own CPU
rasterizer stays as the correctness reference and as the fallback for anything
the Metal backend declines.

In the title menu, the Main Hub and the first mission nothing is declined in
steady state. Measurements and the reasoning behind each step are in
[ROADMAP.md](../../ROADMAP.md); this page describes the renderer as it is now.
The switches named here are listed in [settings.md](settings.md#renderer).

## How a frame is drawn

1. The game writes NV2A commands. The pushbuffer thread decodes them and calls
   the backend for each clear and draw.
2. Colour and depth surfaces live in Metal textures, keyed by guest address.
   Work is encoded into command buffers without waiting for the GPU.
3. Guest RAM is updated only when something needs it: a CPU read, a frame dump,
   or a CPU fallback. After the CPU writes a surface, the GPU copy is marked
   stale and reloaded on its next use.
4. At a flip, the finished frame is copied on the GPU into one of four present
   textures. The main thread draws the newest one into the window's
   `CAMetalLayer`.
5. The pushbuffer thread may run at most two frames ahead of the GPU. That cap
   is the only regular wait.

## What runs on the GPU

| Part | How it works |
|---|---|
| Vertex programs | [nv2a_metal_vsh.cpp](../../kit/source/game/src/apple/metal/nv2a_metal_vsh.cpp) translates each NV2A program to a Metal shader, following the CPU interpreter's rules. It compiles in the background with safe math; until it is ready the CPU interpreter transforms the batch. |
| Vertex data | The byte ranges a batch uses are copied out of guest RAM, and the shader decodes every NV2A attribute format. They are copies because the game may rewrite an array before the GPU reads it. |
| Register combiners | One generic fragment shader handles every state. Each state the game uses is also compiled into a specialised variant in the background, which replaces the generic one when ready. |
| Textures | Cached by descriptor and content hash. 2D, cube and volume textures, anisotropic filtering and custom border colours are supported. |
| Render to texture | A texture that is exactly a resident surface is copied on the GPU, in command order. This covers linear colour, G8B8 and depth surfaces, and swizzled colour. |
| Depth and stencil | `Depth32Float_Stencil8`, using the hardware's interpolated depth. |
| Occlusion queries | Exact sample counts. The command buffer's completion handler writes the report into guest RAM, so `GET_REPORT` doesn't wait. |
| Lines | Metal line lists. Culling never removes a line. |
| Overlapping surfaces | When the game reuses the same memory for a different surface, the old one is written back on the GPU and reaches guest RAM later. |

## Resolution and the window

Scene surfaces at least 640 guest pixels wide, and their depth buffers, are
drawn at the render size: 1920x1080 by default. The game's camera and HUD widen
to 16:9, or keep the original 4:3 view with `RECOMP_PRESERVE_ASPECT=0`. In
widescreen, menu button icons are moved next to their captions (AS-025 in
[issues.md](issues.md)). Data going back to guest RAM is reduced to guest size,
and visibility counts are reported in guest pixels.

The window letterboxes the frame. When the drawable is larger than the frame, a
MetalFX spatial scaler enlarges it first; `RECOMP_METAL_UPSCALE=linear` uses a
plain stretch instead. The default 960x540-point window is a 1920x1080 drawable
on a 2x display, so nothing is upscaled until you enlarge it or go fullscreen.
A GPU without MetalFX uses the plain stretch.
On an M5, MetalFX cost about 1.9 ms more GPU time per drawn window frame than
the linear stretch.

MetalFX temporal upscaling and frame interpolation aren't planned. They need
per-pixel motion vectors, camera matrices and a HUD separate from the scene,
and none of those exist at the NV2A command level.

## Shader cache

`~/Library/Caches/MechAssault2/metal-shaders.bin` lists every vertex program
and fragment variant compiled so far. At launch they all start compiling before
the game does, so a scene you have already seen doesn't start on slow paths.
The file is saved at most every ten seconds while it changes, and again when
the renderer is destroyed. A damaged file, or one from a different combiner
shader source, is ignored and replaced.

The file is derived from game data. Don't commit or share it. Deleting it is
safe: it's rebuilt as you play.

The compiled code itself stays in Metal's own per-app cache. The project
doesn't use `MTLBinaryArchive`; [ROADMAP.md](../../ROADMAP.md) explains why.

## What still falls back to the CPU

A declined draw makes the CPU wait for the GPU, write the surface back, draw,
and reload, so one per frame can cost more than the rest of the frame. These
are declined:

- polygon offset;
- points;
- colour targets other than A8R8G8B8 and G8B8, such as R5G6B5;
- stencil testing with a depth format other than Z24S8;
- depth or stencil testing with a swizzled colour target;
- a depth surface that overlaps the colour surface;
- cube maps that aren't square, or that are stored as linear textures;
- linear volume textures, and volume textures outside the `PROJECT3D` stage
  mode;
- custom borders on mipmapped, cube, volume or anisotropic textures, or with
  different minifying and magnifying filters;
- textures the shared decoder can't read. It handles palettized, YUV and DXT
  formats.

Some cases only move vertex work to the CPU, while the GPU still draws the
pixels:

- a vertex program, or the first pipeline that uses it, is still compiling;
- the vertex program writes constants;
- the batch uses flat legacy colour;
- the batch's vertex data is too large or too scattered to copy.

A finished frame also goes to the window through the CPU when it isn't an
A8R8G8B8 surface of at least 640x480 that is current on the GPU.

`RECOMP_PERF=1` logs declines by reason (`declines:`) and samples of the first
few of each kind. It also logs every kind of GPU wait (`waits:`).

## Known differences and limits

- **Depth rounding.** NV2A stores depth in integer steps; the hardware path
  keeps the float. A fragment compared with cleared or reloaded depth can land
  the other way when it is within one step. `RECOMP_METAL_DEPTH=exact` restores
  the rounding, at a cost: 7.5 ms against 6.0 ms of GPU time per title-menu
  frame at 640x480, measured before the specialised shaders.
- **Fences.** Semaphores and notifiers are released in command order, not when
  the GPU finishes. No problem has been seen from this.
- **Thin purple and yellow lines** around lamps and vehicles haven't been
  classified as intended glow or a fault (AS-018 in [issues.md](issues.md)).
- **White blocks in cutscenes** come from the video decoder, not from here
  (AS-007).

## Tests

The `metal_backend*` tests in
[the runtime test project](../../kit/source/runtime/tests/apple_silicon/CMakeLists.txt)
draw synthetic scenes and compare pixels with the CPU path. They cover
textures, vertex programs, aliased surfaces, scaled rendering, async reports,
presentation, the shader cache and injected failures. See
[build.md](build.md#runtime-and-renderer-tests) for the commands.

Two things to know when changing the renderer:

- A pixel match doesn't prove the GPU drew it, because a declined draw falls
  back to the CPU and matches too. Check the draw counters as well.
- Every Metal function constant needs its own `is_function_constant_defined`
  test, and the generic function must be created with
  `newFunctionWithName:constantValues:` and no values set.
