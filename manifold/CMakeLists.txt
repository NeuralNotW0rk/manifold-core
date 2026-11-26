# Manifold: engine-agnostic game core. No engine, window or graphics
# dependencies allowed here; hosts provide those.

# Manifold's queries (surface cells, meshing) run every few frames, and are
# ~25x slower unoptimised, which makes Debug hosts unusable. Optimise it even in
# Debug; hosts keep their own settings and debug info is still generated.
# MSVC won't combine /O2 with the /RTC1 runtime checks Debug adds by default,
# so those are dropped for the targets in this directory.
if(MSVC)
  string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
  string(REPLACE "/RTC1" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
  set(manifold_debug_opt /O2)
else()
  set(manifold_debug_opt -O2)
endif()

if(MANIFOLD_SHARED)
  set(lib_type SHARED)
else()
  set(lib_type STATIC)
endif()

add_library(manifold ${lib_type}
  include/manifold.h
  shared/sde_carve_grid.h
  shared/sde_fractal.h
  shared/sde_fractal_interpreter.h
  shared/sde_world.h
  shared/sde_terrain.h
  src/drainage.cpp
  src/drainage.h
  src/erosion.cpp
  src/erosion.h
  src/parallel.h
  src/manifold.cpp
  src/sde/sde_cpu.h
)
target_include_directories(manifold
  PUBLIC include
  PRIVATE src shared
)
target_compile_definitions(manifold PRIVATE MF_BUILDING)
if(NOT MANIFOLD_SHARED)
  target_compile_definitions(manifold PUBLIC MF_STATIC)
endif()
set_target_properties(manifold PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
manifold_enable_warnings(manifold)
target_compile_options(manifold PRIVATE $<$<CONFIG:Debug>:${manifold_debug_opt}>)

# Shaders include the shared SDE source from here.
set(MANIFOLD_SHARED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shared CACHE INTERNAL "")

if(MANIFOLD_BUILD_TESTS)
  add_executable(manifold_tests tests/test_manifold.cpp tests/c_abi_check.c)
  target_link_libraries(manifold_tests PRIVATE manifold)
  manifold_enable_warnings(manifold_tests)
  add_test(NAME manifold_tests COMMAND manifold_tests)
endif()

if(MANIFOLD_BUILD_TOOLS)
  add_executable(manifold_erode tools/erode_tile.cpp tools/png.h)
  target_link_libraries(manifold_erode PRIVATE manifold)
  manifold_enable_warnings(manifold_erode)
  add_executable(manifold_lab tools/erosion_lab.cpp tools/png.h tools/text.h)
  target_link_libraries(manifold_lab PRIVATE manifold)
  manifold_enable_warnings(manifold_lab)
endif()
