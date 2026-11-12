# The installation wizard (setup.exe): a small Win32 program with no dependency beyond Windows itself.
# Built by tools\installer\make_package.ps1 as its own project (cmake -S tools/wizard), because the user's PC may
# not have Visual Studio yet (it is one of the prerequisites the wizard checks). Not part of the main build.
# docs/PACKAGING.md.
cmake_minimum_required(VERSION 3.20)
project(wrc_setup LANGUAGES CXX RC)

add_executable(conduit-setup WIN32 wizard.cpp wizard.rc setup.manifest)
set_target_properties(conduit-setup PROPERTIES
  CXX_STANDARD 20
  CXX_STANDARD_REQUIRED ON
  # static C runtime: setup.exe must start on a PC without the Visual C++ redistributable
  MSVC_RUNTIME_LIBRARY "MultiThreaded")
target_compile_definitions(conduit-setup PRIVATE UNICODE _UNICODE)
if(MSVC)
  target_compile_options(conduit-setup PRIVATE /W3 /utf-8)
endif()
