// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <Engine/Rendergraph/ShaderSwap.h>

#include <array>
#include <cassert>
#include <string>

namespace tour {
// Indexed by the number of attachments passed to SetColor, less one.
// Only module handles are prepared here. Pipelines use the normal shared cache.
struct AoComposeShaders {
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 3> fragments;
    std::array<smvk::ShaderProgram, 3> programs;

    static std::string Path(const std::string& base, size_t i) {
        if (i == 2)
            return base;
        auto path = base;
        path.insert(path.ends_with(".spv") ? path.size() - 4 : path.size(),
                    i == 0 ? ".hdr" : ".spec");
        return path;
    }

    bool Ensure(smvk::ResourceManager& ctx,
                const std::string& base,
                smvk::ShaderModuleHandle vertex) {
        if (vertex.empty())
            return false;
        for (size_t i = 0; i < fragments.size(); ++i) {
            if (fragments[i].empty())
                fragments[i] = ctx.CreateShaderModule(Read(Path(base, i)), "aoComposeFrag");
            if (fragments[i].empty())
                return false;
            programs[i].shaders[0] = {
                .module = vertex, .entryPoint = "mainVS", .stage = smvk::ShaderStage::Vertex};
            programs[i].shaders[1] = {.module = fragments[i],
                                      .entryPoint = "mainPS",
                                      .stage = smvk::ShaderStage::Fragment};
            programs[i].shaderCount = 2;
        }
        return true;
    }

    bool Ready() const {
        return programs.back().shaderCount != 0;
    }

    void ClearPrograms() {
        for (auto& program : programs)
            program = smvk::ShaderProgram();
    }

    void Reset() {
        ClearPrograms();
        for (auto& module : fragments)
            module = {};
    }

    bool Reload(smvk::ResourceManager& ctx,
                const char* base,
                std::vector<smvk::ShaderModuleHandle>& retired) {
        bool changed = false;
        for (size_t i = 0; i < fragments.size(); ++i)
            changed |= smvk::SwapShaderModule(
                ctx, Path(base, i).c_str(), "aoComposeFrag", fragments[i], retired);
        return changed;
    }

    const smvk::ShaderProgram* Select(size_t colors) const {
        assert(colors && colors <= programs.size());
        return &programs[colors - 1];
    }
};
} // namespace tour
