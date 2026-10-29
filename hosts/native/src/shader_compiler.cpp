#include "shader_compiler.h"

#include <slang-com-ptr.h>
#include <slang.h>

#include <cstring>
#include <fstream>
#include <stdexcept>

namespace {

std::string text(slang::IBlob* blob)
{
    return blob ? std::string(static_cast<const char*>(blob->getBufferPointer()), blob->getBufferSize()) : std::string();
}

} // namespace

struct ShaderCompiler::Impl {
    Slang::ComPtr<slang::IGlobalSession> global;
    // Where fractal_generated.h is written; first on the include path.
    std::filesystem::path generatedDir = std::filesystem::temp_directory_path() / "manifold_native";
};

ShaderCompiler::ShaderCompiler()
    : impl_(std::make_unique<Impl>())
{
    if (SLANG_FAILED(slang::createGlobalSession(impl_->global.writeRef())))
        throw std::runtime_error("Slang: createGlobalSession failed");
    std::filesystem::create_directories(impl_->generatedDir);
}

ShaderCompiler::~ShaderCompiler() = default;

std::vector<uint32_t> ShaderCompiler::compileRaymarch(const std::string& fractalSource, std::string& errors)
{
    {
        std::ofstream file(impl_->generatedDir / "fractal_generated.h", std::ios::binary);
        file << fractalSource;
        if (!file) {
            errors = "could not write " + (impl_->generatedDir / "fractal_generated.h").string();
            return {};
        }
    }

    // The same options CMake gives slangc for the build's copy.
    slang::CompilerOptionEntry entryPointNames{};
    entryPointNames.name = slang::CompilerOptionName::VulkanUseEntryPointName;
    entryPointNames.value.kind = slang::CompilerOptionValueKind::Int;
    entryPointNames.value.intValue0 = 1;
    slang::TargetDesc target{};
    target.format = SLANG_SPIRV;
    target.profile = impl_->global->findProfile("spirv_1_5");
    target.compilerOptionEntries = &entryPointNames;
    target.compilerOptionEntryCount = 1;

    const std::string generated = impl_->generatedDir.string();
    const char* searchPaths[] = {generated.c_str(), MANIFOLD_SHADER_SOURCE_DIR, MANIFOLD_SHARED_SOURCE_DIR};
    const slang::PreprocessorMacroDesc macro{"MANIFOLD_FRACTAL_GENERATED", "1"};
    slang::SessionDesc desc{};
    desc.targets = &target;
    desc.targetCount = 1;
    desc.searchPaths = searchPaths;
    desc.searchPathCount = 3;
    desc.preprocessorMacros = &macro;
    desc.preprocessorMacroCount = 1;

    // A fresh session each time, so it rereads the files.
    Slang::ComPtr<slang::ISession> session;
    Slang::ComPtr<slang::IBlob> diagnostics;
    if (SLANG_FAILED(impl_->global->createSession(desc, session.writeRef()))) {
        errors = "Slang: createSession failed";
        return {};
    }
    slang::IModule* module = session->loadModule("raymarch", diagnostics.writeRef());
    if (!module) {
        errors = text(diagnostics);
        return {};
    }
    Slang::ComPtr<slang::IEntryPoint> vs, fs;
    if (SLANG_FAILED(module->findEntryPointByName("vsMain", vs.writeRef()))
        || SLANG_FAILED(module->findEntryPointByName("fsMain", fs.writeRef()))) {
        errors = "raymarch.slang: missing vsMain or fsMain";
        return {};
    }
    slang::IComponentType* parts[] = {module, vs, fs};
    Slang::ComPtr<slang::IComponentType> program, linked;
    Slang::ComPtr<slang::IBlob> code;
    if (SLANG_FAILED(session->createCompositeComponentType(parts, 3, program.writeRef(), diagnostics.writeRef()))
        || SLANG_FAILED(program->link(linked.writeRef(), diagnostics.writeRef()))
        || SLANG_FAILED(linked->getTargetCode(0, code.writeRef(), diagnostics.writeRef()))) {
        errors = text(diagnostics);
        return {};
    }

    std::vector<uint32_t> spirv(code->getBufferSize() / sizeof(uint32_t));
    std::memcpy(spirv.data(), code->getBufferPointer(), spirv.size() * sizeof(uint32_t));
    return spirv;
}
