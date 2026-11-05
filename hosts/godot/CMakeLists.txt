# Godot host: a GDExtension (C++ against godot-cpp) that links Manifold and
# exposes it to Godot as nodes. Godot loads the extension from the project in
# hosts/godot/project, where the build copies it. godot-cpp itself is
# fetched by godot_cpp.cmake, before Manifold's targets exist.
if(MANIFOLD_SHARED)
  message(FATAL_ERROR "The Godot host links Manifold statically into the extension; configure with MANIFOLD_SHARED=OFF")
endif()

set(MANIFOLD_GODOT_PROJECT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/project)

add_library(manifold_godot SHARED
  src/manifold_chunks.cpp
  src/manifold_chunks.h
  src/manifold_fractal.cpp
  src/manifold_fractal.h
  src/manifold_scatter.cpp
  src/manifold_scatter.h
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
  # And with its rock guessed from samples instead of proven solid.
  add_test(NAME godot_player_selftest_interior
    COMMAND ${MANIFOLD_GODOT_EXECUTABLE} --headless --path ${MANIFOLD_GODOT_PROJECT_DIR}
            -- --selftest --world 4 --interior-spacing 2
  )
  # Fractals authored as ManifoldFractal/ManifoldFold resources.
  add_test(NAME godot_fractal_resources
    COMMAND ${MANIFOLD_GODOT_EXECUTABLE} --headless --path ${MANIFOLD_GODOT_PROJECT_DIR}
            --script res://tests/fractal_resources.gd
  )
  # Instances scattered over the ground by ManifoldScatter.
  add_test(NAME godot_scatter
    COMMAND ${MANIFOLD_GODOT_EXECUTABLE} --headless --path ${MANIFOLD_GODOT_PROJECT_DIR}
            --script res://tests/scatter.gd
  )
  # Baked planet erosion, on a worker.
  add_test(NAME godot_erosion
    COMMAND ${MANIFOLD_GODOT_EXECUTABLE} --headless --path ${MANIFOLD_GODOT_PROJECT_DIR}
            --script res://tests/erosion.gd
  )
  set_tests_properties(godot_import godot_extension_loads godot_player_selftest godot_player_selftest_fractal
    godot_player_selftest_interior godot_fractal_resources godot_scatter godot_erosion PROPERTIES
    FIXTURES_REQUIRED godot_project
  )
  set_tests_properties(godot_extension_loads godot_player_selftest godot_player_selftest_fractal
    godot_player_selftest_interior godot_fractal_resources godot_scatter godot_erosion PROPERTIES
    DEPENDS godot_import)
  set_tests_properties(godot_erosion PROPERTIES
    PASS_REGULAR_EXPRESSION "EROSION TEST PASS"
    FAIL_REGULAR_EXPRESSION "EROSION TEST FAIL|ERROR"
    TIMEOUT 120
  )
  set_tests_properties(godot_fractal_resources PROPERTIES
    PASS_REGULAR_EXPRESSION "FRACTAL TEST PASS"
    FAIL_REGULAR_EXPRESSION "FRACTAL TEST FAIL|ERROR"
    TIMEOUT 60
  )
  set_tests_properties(godot_scatter PROPERTIES
    PASS_REGULAR_EXPRESSION "SCATTER TEST PASS"
    FAIL_REGULAR_EXPRESSION "SCATTER TEST FAIL|ERROR"
    TIMEOUT 120
  )
  set_tests_properties(godot_extension_loads PROPERTIES
    PASS_REGULAR_EXPRESSION "Manifold API v[0-9]+ ready"
    FAIL_REGULAR_EXPRESSION "ERROR|Can't open dynamic library"
  )
  set_tests_properties(godot_player_selftest godot_player_selftest_fractal godot_player_selftest_interior PROPERTIES
    PASS_REGULAR_EXPRESSION "SELFTEST PASS"
    FAIL_REGULAR_EXPRESSION "SELFTEST FAIL|ERROR"
    TIMEOUT 60
  )
endif()
