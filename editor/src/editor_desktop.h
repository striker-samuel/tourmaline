// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>
struct SDL_Window;
namespace editor {

// Native commands are consumed on the UI frame, never from a window
// procedure during resize, a system menu loop or a file dialog.
class Desktop {
  public:
    enum class Dock { Left, Right, Floating };
    enum class Action { None, Lab, Graph, Pause, Restart, Reset, Step, Select, Frame };
    struct Control {
        bool lab = false, paused = false, step = false, reset = false, graph = false;
        float orbit = 0, zoom = 1, rate = 1;
        unsigned streams = 0;
        std::string status;
    } control;
    bool Attach(SDL_Window*);
    void Detach();
    bool Active() const {
        return bool(host);
    }
    void Layout(bool panels, int top, int bottom);
    void Tree(const void* world,
              unsigned long long revision,
              unsigned count,
              unsigned selected,
              const std::function<std::string(unsigned)>& name,
              const std::function<int(unsigned)>& parent);
    int TakeSelection();
    Action TakeAction();
    void ShowLab();
    void ShowTree();
    void SetDock(Dock);
    int Left() const;
    int Right() const;
    Dock Side() const;
    bool Visible() const;
    void Hide();
    bool Sizing() const;
    // A single menu declaration supplies all command enablement, shortcuts
    // and checkmarks. Native IDs refer to the displayed snapshot.
    bool BeginMenu(const char* label, bool enabled = true);
    void EndMenu();
    bool MenuItem(const char* label,
                  const char* keys = nullptr,
                  bool checked = false,
                  bool enabled = true);
    bool MenuItem(const char* label, const char* keys, bool* checked, bool enabled = true);
    void Separator();
    void TextDisabled(const char* format, ...);
    void Publish();
    bool BeginFrame(bool blocked);
    struct Host;

  private:
    std::shared_ptr<Host> host;
};
} // namespace editor
