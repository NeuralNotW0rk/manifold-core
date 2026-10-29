# Godot host: a GDExtension (C++ against godot-cpp) that links Manifold and
# exposes it to Godot as nodes. Godot loads the extension from the project in
# hosts/godot/project, where the build copies it.
include(FetchContent)

if(MANIFOLD_SHARED)
  message(FATAL_ERROR "The Godot host links Manifold statically into the extension; configure with MANIFOLD_SHARED=OFF")
endif()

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

set(MANIFOLD_GODOT_PROJECT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/project)

add_library(manifold_godot SHARED
  src/manifold_world.cpp
  src/manifold_world.h
  src/register_types.cpp
)
target_link_libraries(manifold_godot PRIVATE manifold godot::cpp)
manifold_enable_warnings(manifold_godot)

# Godot loads res://bin/manifold_godot.dll (see project/manifold.gdextension).
# Seeding the extension list works around a Godot crash on first open; see the script.
set(seed_extension_list ${CMAKE_COMMAND} -DPROJECT_DIR=${MANIFOLD_GODOT_PROJECT_DIR}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/seed_extension_list.cmake)
add_custom_command(TARGET manifold_godot POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory ${MANIFOLD_GODOT_PROJECT_DIR}/bin
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:manifold_godot> ${MANIFOLD_GODOT_PROJECT_DIR}/bin/
  COMMAND ${seed_extension_list}
  VERBATIM
)

# terrain.gdshader includes Manifold's shared SDE source as-is; Godot only
# includes .gdshaderinc files from inside the project, so copy them in.
set(godot_shared_dir ${MANIFOLD_GODOT_PROJECT_DIR}/shared)
add_custom_target(manifold_godot_shared_shaders ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory ${godot_shared_dir}
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MANIFOLD_SHARED_DIR}/sde_terrain.h ${godot_shared_dir}/sde_terrain.gdshaderinc
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MANIFOLD_SHARED_DIR}/sde_carve_grid.h ${godot_shared_dir}/sde_carve_grid.gdshaderinc
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MANIFOLD_SHARED_DIR}/sde_fractal.h ${godot_shared_dir}/sde_fractal.gdshaderinc
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MANIFOLD_SHARED_DIR}/sde_world.h ${godot_shared_dir}/sde_world.gdshaderinc
  VERBATIM
)
add_dependencies(manifold_godot manifold_godot_shared_shaders)

# With Godot's console executable known (from the GODOT environment variable
# on first configure, then remembered in the cache so a later reconfigure from
# a shell without GODOT keeps the tests), check that the extension loads and
# talks to Manifold by running the project headless.
set(MANIFOLD_GODOT_EXECUTABLE "$ENV{GODOT}" CACHE FILEPATH "Godot console executable for the Godot host tests")
if(NOT MANIFOLD_GODOT_EXECUTABLE AND DEFINED ENV{GODOT})
  set(MANIFOLD_GODOT_EXECUTABLE "$ENV{GODOT}" CACHE FILEPATH "Godot console executable for the Godot host tests" FORCE)
endif()
if(MANIFOLD_BUILD_TESTS AND MANIFOLD_GODOT_EXECUTABLE)
  add_test(NAME godot_seed_extension_list COMMAND ${seed_extension_list})
  set_tests_properties(godot_seed_extension_list PROPERTIES FIXTURES_SETUP godot_project)
  add_test(NAME godot_import
    COMMAND ${MANIFOLD_GODOT_EXECUTABLE} --headless --path ${MANIFOLD_GODOT_PROJECT_DIR} --import
  )
  add_test(NAME godot_extension_loads
    COMMAND ${MANIFOLD_GODOT_EXECUTABLE} --headless --path ${MANIFOLD_GODOT_PROJECT_DIR} --quit-after 10
  )
  # The player lands on the mesh through Jolt, then falls into a hole carved
  # beneath it (carve -> remesh -> new collision shape); see player.gd.
  add_test(NAME godot_player_selftest
    COMMAND ${MANIFOLD_GODOT_EXECUTABLE} --headless --path ${MANIFOLD_GODOT_PROJECT_DIR} -- --selftest
  )
  # The same on a fractal world (the tree planet preset).
  add_test(NAME godot_player_selftest_fractal
    COMMAND ${MANIFOLD_GODOT_EXECUTABLE} --headless --path ${MANIFOLD_GODOT_PROJECT_DIR} -- --selftest --world 4
  )
  set_tests_properties(godot_import godot_extension_loads godot_player_selftest godot_player_selftest_fractal PROPERTIES
    FIXTURES_REQUIRED godot_project
  )
  set_tests_properties(godot_extension_loads godot_player_selftest godot_player_selftest_fractal PROPERTIES
    DEPENDS godot_import)
  set_tests_properties(godot_extension_loads PROPERTIES
    PASS_REGULAR_EXPRESSION "Manifold API v[0-9]+ ready"
    FAIL_REGULAR_EXPRESSION "ERROR|Can't open dynamic library"
  )
  set_tests_properties(godot_player_selftest godot_player_selftest_fractal PROPERTIES
    PASS_REGULAR_EXPRESSION "SELFTEST PASS"
    FAIL_REGULAR_EXPRESSION "SELFTEST FAIL|ERROR"
    TIMEOUT 60
  )
endif()
