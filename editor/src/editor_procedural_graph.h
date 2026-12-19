// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <glm/glm.hpp>
#include <memory>
#include <optional>
#include <string>

namespace tour {
struct ProceduralFrame;
}
namespace editor {
class ProceduralGraphEditor {
  public:
    bool show = false;
    bool Dirty() const;
    bool Focused() const;
    void Open(const std::string& path);
    bool Save();
    void Draw();
    // Borrowed until the next preview update. Called before particle submission.
    const tour::ProceduralFrame* BuildPreview(glm::vec3 eye,
                                              glm::vec3 forward,
                                              glm::vec3 right,
                                              size_t available,
                                              std::optional<glm::vec2> worldWind = {},
                                              std::optional<float> ground = {});
    void ParkPreview();

  private:
    struct State;
    std::shared_ptr<State> state_;
};
} // namespace editor
