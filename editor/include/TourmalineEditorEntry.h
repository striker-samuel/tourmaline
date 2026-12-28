// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Optional game-authored entry, invoked by the statically linked Editor.
// No required ECS, scripting runtime, or GameBehaviour inheritance.
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

namespace tour {
class App;
struct World;
} // namespace tour
namespace editor {

// Authored state, including unsaved edits, is borrowed READ-ONLY.
// The game owns any mutable gameplay state it chooses to construct.
struct GameEntryContext {
    const tour::World& authoredWorld;
    tour::App& host;
    std::string_view projectRoot; // copy if retained
};

struct GameSession {
    std::function<void(float)> onUpdate;
    std::function<void()> onStop;
};

// Lifecycle is CPU-only and independently testable.
class GameSessionRunner {
  public:
    bool Start(GameSession session) {
        return StartWith([&] { return std::optional<GameSession>(std::move(session)); });
    }

    // Entry, tick and cleanup are serialized. A callback can request Stop
    // without destroying its own executing function or freeing its state.
    template <class Factory> bool StartWith(Factory&& entry) {
        if (m_active || m_inCallback)
            return false;
        m_stopPending = false;
        std::optional<GameSession> accepted;
        {
            CallbackScope scope(m_inCallback);
            accepted = entry();
        }
        if (!accepted)
            return false;
        m_session = std::move(*accepted);
        m_active = true;
        if (m_stopPending)
            Stop();
        return m_active;
    }

    void Tick(float dt) {
        if (!m_active || m_inCallback || !m_session.onUpdate)
            return;
        try {
            CallbackScope scope(m_inCallback);
            m_session.onUpdate(dt);
        } catch (...) {
            Stop();
            throw;
        }
        if (m_stopPending)
            Stop();
    }

    void Stop() {
        if (m_inCallback) {
            m_stopPending = true;
            return;
        }
        if (!m_active)
            return;
        m_active = false;
        m_stopPending = false;
        GameSession previous = std::move(m_session);
        m_session = {};
        if (previous.onStop) {
            CallbackScope scope(m_inCallback);
            previous.onStop();
        }
    }

    [[nodiscard]] bool Active() const {
        return m_active;
    }
    [[nodiscard]] bool Busy() const {
        return m_active || m_inCallback;
    }

  private:
    struct CallbackScope {
        bool& active;
        explicit CallbackScope(bool& flag) : active(flag) {
            active = true;
        }
        ~CallbackScope() {
            active = false;
        }
    };
    bool m_active = false;
    bool m_inCallback = false;
    bool m_stopPending = false;
    GameSession m_session;
};
} // namespace editor

// The game supplies EXACTLY this named C++ symbol when opted in.
//
// Example (MyGame and its methods are defined by the game, not Tourmaline):
//
//   editor::GameSession TourmalineEditorEntry(
//       const editor::GameEntryContext& ctx)
//   {
//       auto game = std::make_shared<MyGame>();
//
//       // The GAME decides how to interpret editor content.
//       game->initializeFromEditor(
//           ctx.authoredWorld,
//           std::string(ctx.projectRoot)
//       );
//
//       return {
//           .onUpdate = [game](float dt) {
//               game->update(dt);
//           },
//           .onStop = [game] {
//               game->shutdown();
//           }
//       };
//   }
//
// The implementation file needs <memory> and <string> for this example.
editor::GameSession TourmalineEditorEntry(const editor::GameEntryContext& context);
