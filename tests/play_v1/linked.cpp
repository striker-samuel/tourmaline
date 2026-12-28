// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/App/world.h>
#include <TourmalineEditorEntry.h>
#include <memory>

editor::GameSession TourmalineEditorEntry(const editor::GameEntryContext& ctx) {
    // Unsaved editor changes are visible here, read-only.
    const tour::World& source = ctx.authoredWorld;
    (void)source;
    // The game chooses how to build its own mutable simulation.
    struct State {
        float time = 0;
    };
    auto game = std::make_shared<State>();
    return {.onUpdate = [game](float dt) { game->time += dt; },
            .onStop = [game] { /* optional shutdown */ }};
}
