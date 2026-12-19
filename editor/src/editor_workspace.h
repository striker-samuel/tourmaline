// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <memory>
#include <string>
#include <string_view>

struct SDL_Window;
namespace editor {
// The renderer gets pixel rectangles, never window handles. Tool identities
// stay stable when a window is moved, hidden, or temporarily parked.
class Workspace {
  public:
    enum Tool {
        Outliner,
        Assets,
        Overrides,
        Inspector,
        Material,
        Reference,
        WorldMap,
        Console,
        Count
    };
    enum Side { Left, Right, Bottom, Detached, SideCount = Detached };
    enum Command {
        Mesh,
        Face,
        Vertex,
        Frame,
        Clear,
        Move,
        Rotate,
        Scale,
        Transpose,
        Layout,
        Light,
        Test,
        Profile,
        GI,
        Graph,
        Lab,
        Task,
        Commands,
        None
    };
    struct Rect {
        int x = 0, y = 0, w = 0, h = 0;
        bool usable() const {
            return w > 0 && h > 0;
        }
    };
    struct Settings {
        std::array<int, 3> extent{260, 320, 174};
        std::array<Side, Count> dock{Left, Left, Left, Right, Right, Right, Right, Bottom};
        std::array<Tool, 3> tab{Outliner, Inspector, Console};
    } settings;
    using Flags = std::array<bool*, Count>;
    static constexpr std::array<const char*, Count> Labels{"Outliner",
                                                           "Assets",
                                                           "Overrides",
                                                           "Inspector",
                                                           "Material",
                                                           "Reference",
                                                           "World Map",
                                                           "Console"};
    static Tool Find(std::string_view title);
    bool Attach(SDL_Window*);
    void Detach();
    bool Active() const {
        return bool(host);
    }
    void Reset();
    void Restore(const std::string&);
    std::string Save() const;
    void MoveTool(Tool, Side);
    void Focus(Tool);
    void Arrange(Flags flags, Rect bounds, bool tools, bool blocked);
    Rect Stage() const {
        return stage;
    }
    Rect Body(Tool) const;
    bool Draw(Tool) const;
    bool Dragging() const;
    int ToolbarHeight() const;
    int StatusHeight() const;
    Command Toolbar(bool show, unsigned checks, bool giEnabled);
    void Status(const std::string&, bool task, float progress);
    struct Host;

  private:
    std::shared_ptr<Host> host;
    Rect stage;
    std::array<Rect, SideCount> bodies{};
    std::array<bool, Count> visible{};
    Tool focus = Count;
    bool initialized = false;
};
} // namespace editor
