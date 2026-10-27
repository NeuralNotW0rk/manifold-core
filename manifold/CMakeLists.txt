# Manifold: engine-agnostic game core. No engine, window or graphics
# dependencies allowed here; hosts provide those.

if(MANIFOLD_SHARED)
  set(lib_type SHARED)
else()
  set(lib_type STATIC)
endif()

add_library(manifold ${lib_type}
  include/manifold.h
  shared/sde_carve_grid.h
  shared/sde_terrain.h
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

# Shaders include the shared SDE source from here.
set(MANIFOLD_SHARED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shared CACHE INTERNAL "")

if(MANIFOLD_BUILD_TESTS)
  add_executable(manifold_tests tests/test_manifold.cpp tests/c_abi_check.c)
  target_link_libraries(manifold_tests PRIVATE manifold)
  manifold_enable_warnings(manifold_tests)
  add_test(NAME manifold_tests COMMAND manifold_tests)
endif()
