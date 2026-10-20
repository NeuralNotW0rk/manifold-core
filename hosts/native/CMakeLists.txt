# Native host: SDL3 window + Vulkan 1.3 (loaded through volk) + Manifold.
find_package(SDL3 CONFIG REQUIRED)
find_package(volk CONFIG REQUIRED)

add_executable(manifold_native
  src/frame_constants.h
  src/main.cpp
  src/renderer.cpp
  src/renderer.h
)
target_link_libraries(manifold_native PRIVATE manifold SDL3::SDL3 volk::volk)
target_compile_definitions(manifold_native PRIVATE
  VK_NO_PROTOTYPES
  MANIFOLD_SHADER_DIR="${MANIFOLD_SHADER_DIR}"
)
add_dependencies(manifold_native manifold_shaders)
manifold_enable_warnings(manifold_native)

set_target_properties(manifold_native PROPERTIES
  VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:manifold_native>"
)
