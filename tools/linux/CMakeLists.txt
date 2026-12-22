# Linux compile check of the runtime and the game layer (GCC or Clang).
#
#   cmake -G Ninja -S tools/linux -B <build> [-DMA2_LIFTED_TUS="recomp_0010.c;..."]
#
# It compiles every translation unit the Windows game build compiles, with the host compiler, and links nothing.
# tools/linux_check.py drives it (in WSL from Windows), counts the failing units and errors, and compares them
# with tools/linux_baseline.json. Measuring only: the port itself fixes the errors, not this file.
#
# Windows headers: <windows.h> resolves to shim/windows.h, the platform layer's Win32 vocabulary
# (platform/xbox_winnt.h + platform/win32_compat.h, the upstream Linux approach). d3d11, dxgi, xaudio2 and dsound
# have no stand-in, so a unit that includes them stops there until the renderer and audio routes are ported.
#
# Generated code (recomp/gen) is never in the repository. Without it, units that include it fail on the missing
# header and linux_check.py counts them as skipped. With it copied to game/src/recomp/gen, MA2_LIFTED_TUS adds
# chosen generated units to the build.
cmake_minimum_required(VERSION 3.20)
project(ma2_linux_check C CXX)

get_filename_component(_ma2_default_kit "${CMAKE_CURRENT_SOURCE_DIR}/../../kit/source" ABSOLUTE)
set(MA2_KIT_SOURCE "${_ma2_default_kit}" CACHE PATH "The kit/source folder")
set(MA2_LIFTED_TUS "" CACHE STRING "Generated units under game/src/recomp/gen to compile too (file names)")
option(MA2_SYNTAX_ONLY "Check syntax and types only (-fsyntax-only), no objects" ON)

set(RT "${MA2_KIT_SOURCE}/runtime")
set(GM "${MA2_KIT_SOURCE}/game")
set(IMGUI "${GM}/vendor/imgui-1.92.5")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_EXTENSIONS ON)

add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)
add_compile_options(-w -fdiagnostics-color=never)
if(MA2_SYNTAX_ONLY)
    add_compile_options(-fsyntax-only)
endif()

# The Windows build gives every runtime library its own folder as a public include path, and the game links them
# all, so every unit sees every folder. Same here.
include_directories(BEFORE "${CMAKE_CURRENT_SOURCE_DIR}/shim")
include_directories(
    "${RT}/include" "${RT}/src" "${RT}/src/platform" "${RT}/src/kernel" "${RT}/src/d3d" "${RT}/src/audio"
    "${RT}/src/apu" "${RT}/src/apu/libsamplerate" "${RT}/src/nv2a" "${RT}/src/usb" "${RT}/src/input"
    "${RT}/src/video"
    "${GM}/src" "${GM}/src/bots" "${GM}/src/recomp" "${IMGUI}")

# The runtime: the Windows source lists of runtime/src/*/CMakeLists.txt, with the Linux platform library
# (win32_compat.c) added. d3d8_gl.c, upstream's OpenGL backend, is left out: the Linux route keeps the D3D11
# renderer (plans: DXVK-native). pc_cpu_topo.c is compiled inside main.c.
set(RUNTIME_SOURCES
    src/platform/pc_frontend.c src/platform/win32_compat.c
    src/kernel/kernel_path.c src/kernel/kernel_pool.c src/kernel/kernel_rtl.c src/kernel/kernel_memory.c
    src/kernel/kernel_file.c src/kernel/kernel_thread.c src/kernel/kernel_sync.c src/kernel/kernel_hal.c
    src/kernel/kernel_xbox.c src/kernel/kernel_ob.c src/kernel/kernel_io.c src/kernel/kernel_crypto.c
    src/kernel/kernel_thunks.c src/kernel/kernel_bridge.c src/kernel/xbox_memory_layout.c src/kernel/guest_vmem.c
    src/kernel/icall_feedback.c src/kernel/recomp_trace.c src/kernel/nv2a_pb_scan.c src/kernel/nv2a_pb_exec.c
    src/kernel/nv2a_pb_objects.c src/kernel/nv2a_vsh_interp.c src/kernel/nv2a_combiner.c
    src/kernel/nv2a_gpu_d3d11.c src/kernel/nv2a_gpu_vsh.c src/kernel/nv2a_gpu_memory.c src/kernel/nv2a_gpu_wait.c
    src/kernel/nv2a_texture.c src/kernel/nv2a_shader_cache.c
    src/kernel/nv2a_texture_pack.cpp src/kernel/vendor/directxtex/DDSTextureLoader11.cpp
    src/d3d/d3d8_device.c src/d3d/d3d8_gamma.c src/d3d/d3d8_resources.c src/d3d/d3d8_shaders.c
    src/d3d/d3d8_states.c src/d3d/d3d8_combiners.c src/d3d/d3d8_vsh.c
    src/audio/dsound_device.c src/audio/wma_decoder.c
    src/apu/apu_core.c src/apu/apu_vp.c src/apu/apu_dsp.c src/apu/apu_dsp_runtime.c src/apu/dsp/interp/dsp_cpu.c
    src/apu/dsp/dsp_dma.c src/apu/apu_mmio_hook.c src/apu/apu_xaudio2.c
    src/apu/libsamplerate/samplerate.c src/apu/libsamplerate/src_sinc.c src/apu/libsamplerate/src_linear.c
    src/apu/libsamplerate/src_zoh.c
    src/nv2a/nv2a_core.c src/nv2a/nv2a_pgraph_d3d11.c src/nv2a/nv2a_pb_replay.c src/nv2a/nv2a_mmio_hook.c
    src/nv2a/nv2a_pb_test.c
    src/usb/ohci.c src/usb/usb_gamepad.c
    src/input/xinput_device.c
    src/video/video_player.c src/video/video_pump.c src/video/fb_present.c)
list(TRANSFORM RUNTIME_SOURCES PREPEND "${RT}/")
add_library(ma2_runtime OBJECT ${RUNTIME_SOURCES})
target_include_directories(ma2_runtime PRIVATE "${RT}/src/kernel/vendor/directxtex")

# The game layer: GAME_SOURCES of game/CMakeLists.txt without the resource script. The Windows launcher stub
# (launcher.c) is a separate Windows-only program and stays out.
set(GAME_SOURCES
    src/main.c src/recomp_manual.c src/audio_lifetime.c src/pc_native_settings.cpp src/pc_draw_distance.c
    src/pc_gui_bridge.c src/pc_prompts.cpp src/pc_storage.c src/bink_native.c
    src/ma2_tank_fixedstep.c src/ma2_tank_trace.c src/ma2_cinematic.c
    src/bots/ma2_bots_core.c src/bots/ma2_bot_mapid.c src/bots/ma2_bot_nav.c src/bots/ma2_bot_brain.c
    src/bots/ma2_bots_ui.c src/bots/ma2_bot_content.c src/bots/ma2_bot_terrain.c src/bots/ma2_bot_path.c
    src/scenario/ma2_scenario.c src/scenario/ma2_scenario_audio.cpp
    vendor/imgui-1.92.5/imgui.cpp vendor/imgui-1.92.5/imgui_draw.cpp vendor/imgui-1.92.5/imgui_tables.cpp
    vendor/imgui-1.92.5/imgui_widgets.cpp vendor/imgui-1.92.5/backends/imgui_impl_win32.cpp
    vendor/imgui-1.92.5/backends/imgui_impl_dx11.cpp)
foreach(f ${MA2_LIFTED_TUS})
    list(APPEND GAME_SOURCES "src/recomp/gen/${f}")
endforeach()
list(TRANSFORM GAME_SOURCES PREPEND "${GM}/")
add_library(ma2_game OBJECT ${GAME_SOURCES})
set_property(SOURCE "${IMGUI}/backends/imgui_impl_win32.cpp" APPEND PROPERTY COMPILE_DEFINITIONS
    IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
