# Native host: SDL3 window + Vulkan 1.3 (loaded through volk) + Manifold.
find_package(SDL3 CONFIG REQUIRED)
find_package(volk CONFIG REQUIRED)

# Slang's compiler library (vcpkg's shader-slang has no CMake config), for
# recompiling the raymarch shader with each fractal baked in.
find_path(SLANG_INCLUDE_DIR slang.h REQUIRED)
find_library(SLANG_LIBRARY slang REQUIRED)
get_filename_component(slang_lib_dir ${SLANG_LIBRARY} DIRECTORY)
file(GLOB slang_dlls ${slang_lib_dir}/../bin/slang*.dll)
list(FILTER slang_dlls EXCLUDE REGEX "slang-llvm") # 70 MB, only for CPU targets

add_executable(manifold_native
  src/frame_constants.h
  src/main.cpp
  src/renderer.cpp
  src/renderer.h
  src/shader_compiler.cpp
  src/shader_compiler.h
)
target_include_directories(manifold_native PRIVATE ${SLANG_INCLUDE_DIR})
target_link_libraries(manifold_native PRIVATE manifold SDL3::SDL3 volk::volk ${SLANG_LIBRARY})
target_compile_definitions(manifold_native PRIVATE
  VK_NO_PROTOTYPES
  MANIFOLD_SHADER_DIR="${MANIFOLD_SHADER_DIR}"
  MANIFOLD_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/shaders"
  MANIFOLD_SHARED_SOURCE_DIR="${MANIFOLD_SHARED_DIR}"
)
add_dependencies(manifold_native manifold_shaders)
manifold_enable_warnings(manifold_native)

# Slang loads some of its DLLs itself (glslang for SPIR-V tools), so vcpkg's
# app-local copy, which follows imports only, can miss them.
if(slang_dlls)
  add_custom_command(TARGET manifold_native POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${slang_dlls} $<TARGET_FILE_DIR:manifold_native>
    VERBATIM)
endif()

set_target_properties(manifold_native PROPERTIES
  VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:manifold_native>"
)
