// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Headless regression gate for the actual module admission policy.
#include <Engine/Renderer/spirv_reflection.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
void Require(bool condition, const std::string& reason) {
    if (!condition)
        throw std::runtime_error(reason);
}

void CheckPolicy() {
    using namespace smvk;
    std::string error;
    SpirvReflection module;
    module.valid = true;
    module.entryPoints.emplace_back("fixture");
    module.stage = ShaderStage::Compute;
    for (const auto& slot : EngineBindingSlots(true)) {
        const ShaderResource valid{0,
                                   static_cast<uint32_t>(slot.binding),
                                   slot.capacity,
                                   slot.kind,
                                   slot.shape,
                                   false,
                                   slot.writable};
        module.resources = {valid};
        Require(ValidateEngineShader(module, true, error), "valid slot rejected " + error);
        const auto reject = [&](ShaderResource bad, const char* message) {
            module.resources = {valid, bad};
            Require(!ValidateEngineShader(module, true, error) &&
                        error.find(message) != std::string::npos,
                    "expected diagnostic " + std::string(message) + ", got " + error);
        };
        auto bad = valid;
        bad.set = 1;
        reject(bad, "outside");
        bad = valid;
        bad.binding = kBinding_NumBindings;
        reject(bad, "outside");
        bad = valid;
        bad.kind = BindingKind::Unknown;
        reject(bad, "kind");
        bad = valid;
        ++bad.count;
        reject(bad, "count");
        bad = valid;
        bad.shape = ImageShape::Unknown;
        reject(bad, "shape");
        if (!valid.writable) {
            bad = valid;
            bad.writable = true;
            reject(bad, "write access");
        }
        bad = valid;
        bad.count = 0;
        bad.runtimeArray = true;
        module.resources = {bad};
        Require(ValidateEngineShader(module, true, error) == (valid.count > 1), "runtime extent");
        module.resources = {valid};
        Require(ValidateEngineShader(module, false, error) ==
                    (slot.binding != kBinding_RayTracingScene),
                "optional ray slot");
        Require(BindingStages(slot.binding, false) == BindlessStages, "non-mesh layout");
        const bool surface = slot.binding == kBinding_Textures || slot.binding == kBinding_Samplers;
        for (auto stage : {ShaderStage::Task, ShaderStage::Mesh}) {
            module.stage = stage;
            Require(((BindingStages(slot.binding, true) & stage) != ShaderStage::None) == surface,
                    "mesh layout visibility");
            Require(ValidateEngineShader(module, true, error) == surface, "mesh shader admission");
            if (!surface)
                Require(error.find("stage") != std::string::npos, "expected stage diagnostic");
        }
        module.stage = ShaderStage::Geometry;
        reject(valid, "stage");
        module.stage = ShaderStage::Compute;
    }
    module.resources.clear();
    PushConstantRange range{};
    range.stages = module.stage;
    range.offset = kEnginePushConstantSize;
    range.size = 4;
    module.pushConstants = {range};
    Require(!ValidateEngineShader(module, true, error), "oversized push range accepted");
}

bool Inspect(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<char> code{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const auto shader = smvk::ReflectShaderInterface(std::span<const char>(code));
    std::string error;
    // The terrain helper uses the same scene camera as the clay fragment
    // shader at byte 64, then a height buffer at 72. Its old two-address
    // block passed the general upper-bound check but left the camera unset.
    if (path.filename() == "editor_light_ground.vert.hlsl.spv" &&
        smvk::PushConstantFootprint(shader.pushConstants) != 80) {
        std::cerr << "editor_light_ground needs the 80-byte scene push prefix\n";
        return false;
    }
    if (!smvk::ValidateEngineShader(shader, true, error)) {
        std::cerr << path.filename().string() << " " << error << '\n';
        return false;
    }
    return true;
}
} // namespace

int main(int argc, char** argv) {
    CheckPolicy();
    unsigned checked = 0, failed = 0;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--list") {
            Require(++i < argc, "missing shader list");
            std::ifstream list(argv[i]);
            const unsigned before = checked;
            for (std::string line; std::getline(list, line);) {
                if (line.empty() || line[0] == '#')
                    continue;
                ++checked;
                failed += !Inspect(line);
            }
            Require(list.eof() && checked > before, "invalid or empty shader list");
            continue;
        }
        const std::filesystem::path root(argv[i]);
        if (!std::filesystem::is_directory(root)) {
            ++checked;
            failed += !Inspect(root);
            continue;
        }
        const unsigned before = checked;
        for (const auto& file : std::filesystem::directory_iterator(root)) {
            if (file.path().extension() == ".spv") {
                ++checked;
                failed += !Inspect(file.path());
            }
        }
        Require(checked > before, "no SPIR-V files in " + root.string());
    }
    std::cout << "Shader binding policy checked, " << checked << " modules, " << failed
              << " failures\n";
    return failed ? 1 : 0;
}
