# Fetches godot-cpp for the Godot host. The top-level CMakeLists.txt includes
# this before defining any target: godot-cpp picks the MSVC runtime library
# by caching CMAKE_MSVC_RUNTIME_LIBRARY, which only reaches targets created
# after it, and Manifold must link against the same runtime.
include(FetchContent)

# godot-cpp generates its bindings with Python at configure time; fail early with a clear message.
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# godot-cpp 10.x is versioned independently of Godot; GODOTCPP_API_VERSION picks the
# Godot API it targets. Extensions run on that Godot version and later minor versions.
set(GODOTCPP_API_VERSION "4.7" CACHE STRING "Godot API version the extension targets")
set(GODOTCPP_TARGET "template_debug" CACHE STRING "godot-cpp target (template_debug works in the editor)")
# Manifold is built with exceptions; keep the whole DLL consistent.
set(GODOTCPP_DISABLE_EXCEPTIONS OFF CACHE BOOL "" FORCE)
# Our /W4 shouldn't report warnings from inside godot-cpp's headers.
set(GODOTCPP_SYSTEM_HEADERS ON CACHE BOOL "" FORCE)
FetchContent_Declare(godot-cpp
  GIT_REPOSITORY https://github.com/godotengine/godot-cpp.git
  GIT_TAG 10.0.0-stable
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(godot-cpp)
