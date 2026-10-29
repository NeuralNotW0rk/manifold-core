#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// Recompiles shaders/raymarch.slang at run time with a fractal's steps baked
// in (mf_fractal_source), through Slang's compiler library. This host reads
// the shader sources from the source tree, so it's for development builds.
class ShaderCompiler {
public:
    ShaderCompiler();
    ~ShaderCompiler();
    ShaderCompiler(const ShaderCompiler&) = delete;
    ShaderCompiler& operator=(const ShaderCompiler&) = delete;

    // SPIR-V for the raymarch pass with fractalSource as fractal_generated.h,
    // or empty with Slang's diagnostics in errors.
    std::vector<uint32_t> compileRaymarch(const std::string& fractalSource, std::string& errors);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
