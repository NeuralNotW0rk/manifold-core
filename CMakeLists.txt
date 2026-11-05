cmake_minimum_required(VERSION 3.25)
project(manifold_core VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# Executables and DLLs side by side, so a shared Manifold library is found at runtime.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

option(MANIFOLD_SHARED "Build Manifold as a shared library (for Godot, .NET or UE hosts)" OFF)
option(MANIFOLD_BUILD_TESTS "Build the Manifold tests" ON)
option(MANIFOLD_BUILD_TOOLS "Build Manifold's command-line tools (manifold_erode)" ON)
option(MANIFOLD_BUILD_NATIVE_HOST "Build the SDL3 + Vulkan native host" ON)
option(MANIFOLD_BUILD_GODOT_HOST "Build the Godot GDExtension host (fetches godot-cpp; needs Python)" OFF)

function(manifold_enable_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /utf-8 $<$<COMPILE_LANGUAGE:CXX>:/permissive->)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

if(MANIFOLD_BUILD_TESTS)
  enable_testing()
endif()

if(MANIFOLD_BUILD_GODOT_HOST)
  include(hosts/godot/godot_cpp.cmake) # first: it sets the MSVC runtime for the targets after it
endif()

add_subdirectory(manifold)

if(MANIFOLD_BUILD_NATIVE_HOST)
  add_subdirectory(shaders)
  add_subdirectory(hosts/native)
  set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT manifold_native)
endif()

if(MANIFOLD_BUILD_GODOT_HOST)
  add_subdirectory(hosts/godot)
endif()
