# TheConduit.exe: the program a release ships for RecompLauncher (tools/play/main.cpp, docs/PACKAGING.md
# "RecompLauncher"). Built by tools\installer\make_package.ps1 as its own project (cmake -S tools/play), like the
# wizard: no game code, no dependency beyond Windows. Not part of the main build.
cmake_minimum_required(VERSION 3.20)
project(wrc_play LANGUAGES CXX)

add_executable(TheConduit WIN32 main.cpp)
set_target_properties(TheConduit PROPERTIES
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  # static C runtime: it must start on a PC without the Visual C++ redistributable
  MSVC_RUNTIME_LIBRARY "MultiThreaded")
target_compile_definitions(TheConduit PRIVATE UNICODE _UNICODE)
target_link_libraries(TheConduit PRIVATE shell32 user32)
if(MSVC)
  target_compile_options(TheConduit PRIVATE /W3 /utf-8)
endif()
