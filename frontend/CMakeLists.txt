# TheConduit.exe: the launcher (docs/LAUNCHER.md), and the program recomplauncher.json starts. Part of the main
# build, and built on its own by tools\installer\make_package.ps1 (cmake -S frontend): no game code. It shares the
# settings table, the bindings and the controller code with the game. Needs the Vulkan SDK to build.
cmake_minimum_required(VERSION 3.20)
project(wrc_frontend LANGUAGES CXX)
get_filename_component(WRC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
find_package(Vulkan REQUIRED)
find_program(WRC_UI_GLSLANG glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)

set(headers)
foreach(stage vert frag)
  set(src "${CMAKE_CURRENT_SOURCE_DIR}/shaders/ui.${stage}")
  set(out "${CMAKE_CURRENT_BINARY_DIR}/shaders/ui_${stage}.h")
  add_custom_command(OUTPUT "${out}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/shaders"
    COMMAND "${WRC_UI_GLSLANG}" -V --target-env vulkan1.1 --vn ui_${stage} -o "${out}" "${src}"
    DEPENDS "${src}"
    COMMENT "glslang launcher ui.${stage}")
  list(APPEND headers "${out}")
endforeach()

add_executable(wrc_frontend WIN32 main.cpp game.cpp prepare.cpp vk_ui.cpp font.cpp ${headers}
  "${WRC_ROOT}/runtime/core/png.cpp" "${WRC_ROOT}/runtime/core/log.cpp" "${WRC_ROOT}/runtime/core/settings.cpp"
  "${WRC_ROOT}/runtime/input/bindings.cpp" "${WRC_ROOT}/runtime/input/pads.cpp")
set_target_properties(wrc_frontend PROPERTIES
  OUTPUT_NAME TheConduit
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  # static C runtime: it must start on a PC without the Visual C++ redistributable
  MSVC_RUNTIME_LIBRARY "MultiThreaded")
target_compile_definitions(wrc_frontend PRIVATE UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_include_directories(wrc_frontend PRIVATE . "${WRC_ROOT}/runtime" "${CMAKE_CURRENT_BINARY_DIR}/shaders")
target_link_libraries(wrc_frontend PRIVATE Vulkan::Vulkan xinput user32 gdi32 shell32 ole32 delayimp)
target_link_options(wrc_frontend PRIVATE /ENTRY:wWinMainCRTStartup /DELAYLOAD:vulkan-1.dll)
target_compile_options(wrc_frontend PRIVATE /W3 /utf-8)
