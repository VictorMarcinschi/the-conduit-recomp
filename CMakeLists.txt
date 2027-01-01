cmake_minimum_required(VERSION 3.28)
project(TheConduitRecomp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT WIN32)
  message(FATAL_ERROR "Windows only (Win32 + Vulkan).")
endif()

# Strict FP: guest float semantics are emulated explicitly; the host compiler must not
# reassociate or contract across FPSCR / rounding-mode changes.
# Hardware FMA (AVX2 era CPUs) so std::fma is one instruction, not a CRT call.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(/fp:strict -mavx2 -mfma -Wno-unused-parameter -Wno-unused-function)
else()
  add_compile_options(/fp:strict /arch:AVX2 /permissive- /Zc:__cplusplus /utf-8)
endif()
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)

option(WRC_DEV_CHECKS "Development checks: unresolved guest calls fail with their address" ON)
option(WRC_TRACE_ENTRY "Function-entry trace hook in guest code (WRC_TRACE_FUNCS), dev tool" OFF)

option(WRC_THINLTO "Optimise across source files at link time (clang-cl + lld-link)" OFF)
if(WRC_THINLTO)
  add_compile_options(/clang:-flto=thin)
endif()
set(WRC_PGO "" CACHE STRING "Guest code: 'generate' = record a profile, a .profdata path = use it, empty = off")

find_package(Vulkan 1.3 QUIET)
if(Vulkan_FOUND)
  message(STATUS "Vulkan SDK: ${Vulkan_INCLUDE_DIRS}")
else()
  message(WARNING "Vulkan SDK not found: building without the renderer (install the LunarG SDK, set VULKAN_SDK).")
endif()

# --- GX uber-shaders -> SPIR-V headers (AOT, Phase 6) ---------------------------------------
set(WRC_SHADER_OUT "${CMAKE_BINARY_DIR}/shaders")
set(WRC_SHADER_HEADERS)
if(Vulkan_FOUND)
  find_program(WRC_GLSLANG glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)
  # The built-in material table (ray-traced reflections): the per-title text file as a string literal.
  set(WRC_MATERIALS_TXT "${CMAKE_SOURCE_DIR}/tools/recomp/config/RCJP8P/materials.txt")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${WRC_MATERIALS_TXT}")
  file(READ "${WRC_MATERIALS_TXT}" WRC_MATERIALS_TEXT)
  file(WRITE "${WRC_SHADER_OUT}/materials_table.h" "R\"wrcmat(${WRC_MATERIALS_TEXT})wrcmat\"
")
  foreach(stage vert frag)
    set(src "${CMAKE_SOURCE_DIR}/runtime/gpu/shaders/gx_uber.${stage}")
    set(out "${WRC_SHADER_OUT}/gx_uber_${stage}.h")
    add_custom_command(OUTPUT "${out}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WRC_SHADER_OUT}"
      COMMAND "${WRC_GLSLANG}" -V --target-env vulkan1.3 --vn gx_uber_${stage} -o "${out}" "${src}"
      DEPENDS "${src}" "${CMAKE_SOURCE_DIR}/runtime/gpu/shaders/gx_common.glsl"
      COMMENT "glslang gx_uber.${stage}")
    list(APPEND WRC_SHADER_HEADERS "${out}")
    # the same shader with a second colour output: view-space normals (ray tracing, runtime/gpu/rt.cpp)
    set(out "${WRC_SHADER_OUT}/gx_uber_g_${stage}.h")
    add_custom_command(OUTPUT "${out}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WRC_SHADER_OUT}"
      COMMAND "${WRC_GLSLANG}" -V --target-env vulkan1.3 -DWRC_GBUF --vn gx_uber_g_${stage} -o "${out}" "${src}"
      DEPENDS "${src}" "${CMAKE_SOURCE_DIR}/runtime/gpu/shaders/gx_common.glsl"
      COMMENT "glslang gx_uber.${stage} (normals)")
    list(APPEND WRC_SHADER_HEADERS "${out}")
  endforeach()
  # the fragment shader with a fourth output on top: the draw's material (ray-traced reflections)
  set(src "${CMAKE_SOURCE_DIR}/runtime/gpu/shaders/gx_uber.frag")
  set(out "${WRC_SHADER_OUT}/gx_uber_m_frag.h")
  add_custom_command(OUTPUT "${out}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${WRC_SHADER_OUT}"
    COMMAND "${WRC_GLSLANG}" -V --target-env vulkan1.3 -DWRC_GBUF -DWRC_MAT --vn gx_uber_m_frag -o "${out}" "${src}"
    DEPENDS "${src}" "${CMAKE_SOURCE_DIR}/runtime/gpu/shaders/gx_common.glsl"
    COMMENT "glslang gx_uber.frag (normals + material)")
  list(APPEND WRC_SHADER_HEADERS "${out}")
  foreach(name efb_encode efb_decode efb_tile efb_down efb_down_z efb_copy_hi efb_down_lin efb_encode_z
               rt_ao_trace rt_ao_blur rt_ao_apply rt_refl_trace rt_refl_blur
               overlay_blend)
    set(src "${CMAKE_SOURCE_DIR}/runtime/gpu/shaders/${name}.comp")
    set(out "${WRC_SHADER_OUT}/${name}_comp.h")
    add_custom_command(OUTPUT "${out}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WRC_SHADER_OUT}"
      COMMAND "${WRC_GLSLANG}" -V --target-env vulkan1.3 --vn ${name}_comp -o "${out}" "${src}"
      DEPENDS "${src}" "${CMAKE_SOURCE_DIR}/runtime/gpu/shaders/rt_surface.glsl"
      COMMENT "glslang ${name}.comp")
    list(APPEND WRC_SHADER_HEADERS "${out}")
  endforeach()
  add_custom_target(wrc_shaders DEPENDS ${WRC_SHADER_HEADERS})
  set(WRC_GPU_SOURCES runtime/gpu/renderer.cpp runtime/gpu/materials.cpp runtime/gpu/rt.cpp runtime/gpu/swapchain.cpp runtime/gpu/overlay_vk.cpp runtime/gpu/prompts.cpp
      runtime/gpu/vertex_loader.cpp runtime/gpu/texture_decode.cpp)
endif()

# --- Host tool: PowerPC (Broadway) -> C++ recompiler -------------------------------------
add_executable(wrc_recomp
  tools/recomp/src/main.cpp
  tools/recomp/src/dol.cpp
  tools/recomp/src/ppc_decode.cpp
  tools/recomp/src/ppc_disasm.cpp
  tools/recomp/src/analysis.cpp
  tools/recomp/src/codegen.cpp
)
target_include_directories(wrc_recomp PRIVATE tools/recomp/src)

# --- Runtime -----------------------------------------------------------------------------
add_library(wrc_runtime STATIC
  runtime/core/log.cpp
  runtime/core/memory.cpp
  runtime/core/loader.cpp
  runtime/core/crash.cpp
  runtime/core/profiler.cpp
  runtime/cpu/cpu_helpers.cpp
  runtime/cpu/dispatch.cpp
  runtime/cpu/system.cpp
  runtime/hw/timebase.cpp
  runtime/os/threads.cpp
  runtime/os/interrupts.cpp
  runtime/os/boot.cpp
  runtime/os/report.cpp
  runtime/os/hle_os.cpp
  runtime/os/corpses.cpp
  runtime/cpu/native_fns.cpp
  runtime/os/frame_rate.cpp
  runtime/os/quit_menu.cpp
  runtime/ios/ipc.cpp
  runtime/ios/devices.cpp
  runtime/ios/disc.cpp
  runtime/ios/bluetooth.cpp
  runtime/input/wiimote.cpp
  runtime/input/input.cpp
  runtime/core/settings.cpp
  runtime/input/bindings.cpp
  runtime/input/pads.cpp
  runtime/input/controls_overlay.cpp
  runtime/hw/vi.cpp
  runtime/hw/ai.cpp
  runtime/hw/dsp.cpp
  runtime/audio/ax_hle.cpp
  runtime/audio/audio_out.cpp
  runtime/gx/command_processor.cpp
  runtime/gx/gx_core.cpp
  runtime/gx/capture.cpp
  runtime/gx/present.cpp
  runtime/core/png.cpp
  ${WRC_GPU_SOURCES}
)
target_include_directories(wrc_runtime PUBLIC runtime)
# Hot paths are optimised in every configuration (Debug otherwise spent 25 ms per frame
# converting the EFB copy to YUYV, run perf1): renderer, GX parser, presenting, PNG.
set(WRC_HOT_SOURCES runtime/cpu/cpu_helpers.cpp runtime/cpu/native_fns.cpp runtime/cpu/dispatch.cpp runtime/cpu/system.cpp
    runtime/hw/timebase.cpp runtime/os/interrupts.cpp runtime/os/threads.cpp
    runtime/audio/ax_hle.cpp runtime/gx/gx_core.cpp runtime/gx/present.cpp runtime/gx/command_processor.cpp
    runtime/core/png.cpp ${WRC_GPU_SOURCES})
# /Ob2: RelWithDebInfo passes /Ob1, which inlines only functions marked inline.
set_source_files_properties(${WRC_HOT_SOURCES} PROPERTIES COMPILE_OPTIONS "/O2;/Ob2")
target_link_libraries(wrc_runtime PUBLIC xinput ole32 user32 gdi32)
target_compile_definitions(wrc_runtime PUBLIC WRC_TRACE_ENTRY=$<BOOL:${WRC_TRACE_ENTRY}> WRC_DEV_CHECKS=$<BOOL:${WRC_DEV_CHECKS}>
                                              WRC_HAVE_VULKAN=$<BOOL:${Vulkan_FOUND}>)
if(Vulkan_FOUND)
  target_link_libraries(wrc_runtime PUBLIC Vulkan::Vulkan)
  target_include_directories(wrc_runtime PRIVATE "${WRC_SHADER_OUT}")
  add_dependencies(wrc_runtime wrc_shaders)
endif()

# --- Generated guest code (git-ignored, produced from your own main.dol / RELs) -------
set(WRC_GENERATED_DIR "${CMAKE_SOURCE_DIR}/generated" CACHE PATH "Recompiler output")
string(REPLACE "[" "[[]" WRC_GENERATED_GLOB "${WRC_GENERATED_DIR}")  # a [ in the folder's name is not a pattern
file(GLOB WRC_GENERATED_SOURCES CONFIGURE_DEPENDS "${WRC_GENERATED_GLOB}/*.cpp")

if(WRC_GENERATED_SOURCES)
  add_library(wrc_guest STATIC ${WRC_GENERATED_SOURCES})
  target_include_directories(wrc_guest PRIVATE ${WRC_GENERATED_DIR})
  target_link_libraries(wrc_guest PUBLIC wrc_runtime)
  # Guest code is always optimised (unoptimised it is far too slow to run); labels and
  # temporaries the generator emits unconditionally are not warnings.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(wrc_guest PRIVATE /O2 -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)
    # Profile-guided guest code (docs/PERFORMANCE.md): WRC_PGO=generate counts what runs (written at the end of a
    # --seconds run, LLVM_PROFILE_FILE), WRC_PGO=<file.profdata> optimises with it. Empty: neither.
    if(WRC_PGO STREQUAL "generate")
      target_compile_options(wrc_guest PRIVATE /clang:-fprofile-generate)
      execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:-print-resource-dir OUTPUT_VARIABLE WRC_CLANG_RES
                      OUTPUT_STRIP_TRAILING_WHITESPACE)
      file(TO_CMAKE_PATH "${WRC_CLANG_RES}" WRC_CLANG_RES)
      target_link_libraries(wrc_guest PUBLIC "${WRC_CLANG_RES}/lib/windows/clang_rt.profile-x86_64.lib")
      target_compile_definitions(wrc_guest PUBLIC WRC_PGO_GENERATE=1)
    elseif(WRC_PGO)
      # A clang older than the one that wrote the profile may not read it: then the normal build.
      set(WRC_PGO_CHECK "${CMAKE_BINARY_DIR}/wrc_pgo_check.cpp")
      file(WRITE "${WRC_PGO_CHECK}" "int wrc_pgo_check() { return 0; }\n")
      file(REMOVE "${WRC_PGO_CHECK}.obj")
      execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /c /O2 "/clang:-fprofile-use=${WRC_PGO}" "/Fo${WRC_PGO_CHECK}.obj" "${WRC_PGO_CHECK}"
                      RESULT_VARIABLE WRC_PGO_RESULT OUTPUT_VARIABLE WRC_PGO_TEXT ERROR_VARIABLE WRC_PGO_TEXT)
      if("${WRC_PGO_RESULT}" STREQUAL "0" AND EXISTS "${WRC_PGO_CHECK}.obj")
        message(STATUS "Guest code: tuned with ${WRC_PGO}")
        target_compile_options(wrc_guest PRIVATE "/clang:-fprofile-use=${WRC_PGO}" -Wno-profile-instr-unprofiled
                               -Wno-profile-instr-out-of-date)
        set_source_files_properties(${WRC_GENERATED_SOURCES} PROPERTIES OBJECT_DEPENDS "${WRC_PGO}")
      else()
        if(WRC_PGO_TEXT MATCHES "error: ([^\r\n]+)")
          set(WRC_PGO_TEXT "${CMAKE_MATCH_1}")
        else()
          set(WRC_PGO_TEXT "it stopped while reading it")
        endif()
        message(STATUS "Guest code: not tuned, this compiler cannot use the recording (${WRC_PGO_TEXT})")
      endif()
    endif()
  else()
    target_compile_options(wrc_guest PRIVATE /O2 /bigobj)
  endif()
endif()

# --- The game executable -----------------------------------------------------------------
add_executable(conduit launcher/main.cpp launcher/selftest.cpp launcher/window.cpp)
target_link_libraries(conduit PRIVATE wrc_runtime user32 gdi32 msimg32)
if(WRC_GENERATED_SOURCES)
  target_link_libraries(conduit PRIVATE wrc_guest)
endif()
target_compile_definitions(conduit PRIVATE WRC_HAVE_GENERATED=$<BOOL:${WRC_GENERATED_SOURCES}>)

# --- Instruction semantics tests (tests/ppc/semantics.py writes generated_tests/) -------------
set(WRC_TESTS_GENERATED_DIR "${CMAKE_SOURCE_DIR}/generated_tests/ppc")
string(REPLACE "[" "[[]" WRC_TESTS_GENERATED_GLOB "${WRC_TESTS_GENERATED_DIR}")
file(GLOB WRC_TEST_GENERATED_SOURCES CONFIGURE_DEPENDS "${WRC_TESTS_GENERATED_GLOB}/*.cpp")
if(WRC_TEST_GENERATED_SOURCES)
  add_executable(ppc_semantics tests/ppc/driver.cpp ${WRC_TEST_GENERATED_SOURCES})
  target_include_directories(ppc_semantics PRIVATE ${WRC_TESTS_GENERATED_DIR})
  target_link_libraries(ppc_semantics PRIVATE wrc_runtime)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set_source_files_properties(${WRC_TEST_GENERATED_SOURCES} PROPERTIES COMPILE_OPTIONS
      "/O2;-Wno-unused-label;-Wno-unused-variable;-Wno-unused-but-set-variable")
  endif()
endif()

# Standalone GX capture replay (Phase 5): same parser as the game, no guest code.
# With Vulkan it also renders: the same renderer as the game, PNG of every EFB->XFB copy.
add_executable(gxreplay tools/gxreplay/main.cpp runtime/gx/gx_core.cpp runtime/core/log.cpp runtime/core/png.cpp
               runtime/input/bindings.cpp runtime/input/controls_overlay.cpp ${WRC_GPU_SOURCES})
target_include_directories(gxreplay PRIVATE runtime)
target_link_libraries(gxreplay PRIVATE user32 gdi32 ole32)
if(Vulkan_FOUND)
  target_link_libraries(gxreplay PRIVATE Vulkan::Vulkan)
  target_include_directories(gxreplay PRIVATE "${WRC_SHADER_OUT}")
  target_compile_definitions(gxreplay PRIVATE WRC_HAVE_VULKAN=1)
  add_dependencies(gxreplay wrc_shaders)
endif()

# --- TheConduit.exe: the launcher (frontend/, docs/LAUNCHER.md) ---------------------------
if(Vulkan_FOUND)
  add_subdirectory(frontend)
endif()
