# Compiles Slang shaders to SPIR-V. slangc comes from vcpkg (shader-slang),
# falling back to the Vulkan SDK if one is installed.
find_program(MANIFOLD_SLANGC slangc
  HINTS
    "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/tools/shader-slang"
    "$ENV{VULKAN_SDK}/Bin"
    "$ENV{VULKAN_SDK}/bin"
  REQUIRED
)

set(MANIFOLD_SHADER_DIR ${CMAKE_CURRENT_BINARY_DIR} CACHE INTERNAL "")

set(raymarch_spv ${CMAKE_CURRENT_BINARY_DIR}/raymarch.spv)
add_custom_command(
  OUTPUT ${raymarch_spv}
  COMMAND ${MANIFOLD_SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/raymarch.slang
          -target spirv -fvk-use-entrypoint-name
          -entry vsMain -stage vertex
          -entry fsMain -stage fragment
          -I ${MANIFOLD_SHARED_DIR}
          -o ${raymarch_spv}
  DEPENDS raymarch.slang ${MANIFOLD_SHARED_DIR}/sde_terrain.h ${MANIFOLD_SHARED_DIR}/sde_carve_grid.h
          ${MANIFOLD_SHARED_DIR}/sde_fractal.h ${MANIFOLD_SHARED_DIR}/sde_fractal_interpreter.h
          ${MANIFOLD_SHARED_DIR}/sde_world.h
  COMMENT "slangc raymarch.slang -> SPIR-V"
  VERBATIM
)

add_custom_target(manifold_shaders DEPENDS ${raymarch_spv}
  SOURCES raymarch.slang tests/portable_sde.slang tests/generated_fractal.slang)

# The shared SDE code must stay usable by hosts that aren't Vulkan. Slang
# exits nonzero on errors; the GLSL target also rejects pointer types, which
# the HLSL target would otherwise emit silently.
if(MANIFOLD_BUILD_TESTS)
  foreach(target hlsl glsl wgsl metal)
    add_test(NAME shared_shader_${target}
      COMMAND ${MANIFOLD_SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/tests/portable_sde.slang
              -target ${target} -entry main -stage compute
              -I ${MANIFOLD_SHARED_DIR}
              -o ${CMAKE_CURRENT_BINARY_DIR}/portable_sde.${target}
    )
  endforeach()

  # mf_fractal_source's output for every preset (and the planet stub),
  # compiled the way a host specialising its shader would.
  set(generated_dir ${CMAKE_CURRENT_BINARY_DIR}/generated_fractals)
  add_test(NAME generated_fractal_sources
    COMMAND manifold_tests --write-fractal-sources ${generated_dir})
  set_tests_properties(generated_fractal_sources PROPERTIES FIXTURES_SETUP generated_fractals)
  foreach(world planet 0 1 2 3 4 5 6)
    foreach(target hlsl glsl wgsl metal)
      add_test(NAME generated_fractal_${world}_${target}
        COMMAND ${MANIFOLD_SLANGC} ${CMAKE_CURRENT_SOURCE_DIR}/tests/generated_fractal.slang
                -target ${target} -entry main -stage compute
                -I ${generated_dir}/${world} -I ${MANIFOLD_SHARED_DIR}
                -o ${generated_dir}/${world}/generated.${target}
      )
      set_tests_properties(generated_fractal_${world}_${target} PROPERTIES FIXTURES_REQUIRED generated_fractals)
    endforeach()
  endforeach()
endif()
