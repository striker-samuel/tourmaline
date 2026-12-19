// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <memory>
#include <string>

namespace editor {
class ProceduralGraphEditor {
  public:
    bool show = false;
    bool Dirty() const;
    bool Focused() const;
    void Open(const std::string& path);
    bool Save();
    void Draw();

  private:
    struct State;
    std::shared_ptr<State> state_;
};
} // namespace editor
