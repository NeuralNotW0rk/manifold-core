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
  DEPENDS raymarch.slang ${MANIFOLD_SHARED_DIR}/sde_terrain.h
  COMMENT "slangc raymarch.slang -> SPIR-V"
  VERBATIM
)

add_custom_target(manifold_shaders DEPENDS ${raymarch_spv} SOURCES raymarch.slang)
