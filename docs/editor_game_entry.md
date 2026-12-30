# Optional static game entry in the editor

A game can supply a C++ entry or opt in to a scoped C11 interface. The editor does
not mandate an ECS, gameplay reflection, scripting language, or
GameBehaviour subclass. It also does not call the standalone RunGame
startup path (which can load a different, cooked scene).

## Existing C++ entry

```cpp
#include <TourmalineEditorEntry.h>
#include <Engine/App/world.h>
#include <memory>

editor::GameSession TourmalineEditorEntry(
    const editor::GameEntryContext& ctx) {
    // Unsaved editor changes are visible here, read-only.
    const tour::World& source = ctx.authoredWorld;
    (void)source;
    // The game chooses how to build its own mutable simulation.
    struct State { float time = 0; };
    auto game = std::make_shared<State>();
    return {
        .onUpdate = [game](float dt) { game->time += dt; },
        .onStop = [game] { /* optional shutdown */ }
    };
}
```

## Explicit static linking

In a **top-level Tourmaline build**, after the Editor target exists:

```cmake
add_library(MyEditorGame STATIC game/editor_entry.cpp game/game.cpp)
target_link_libraries(MyEditorGame PUBLIC tourmaline::editor_entry engine)
tourmaline_editor_link_game(MyEditorGame)
```

Exactly one `TourmalineEditorEntry(const editor::GameEntryContext&)`
definition is needed. Missing entries fail at link time. A generic editor
without `tourmaline_editor_link_game` builds without referencing any game
symbol. The current subproject build intentionally skips the Editor, so
external game repos need a top-level build including Editor for this helper.

## Opt in to the C11 Play interface

Use this entry to read just one placement, or to let the game interpret a
recording. Include [tour_play_v1.h](../editor/include/tour_play_v1.h) in a C11
or C++20 translation unit. The candidate interface assumes the host ABI,
packing and pointer width. The [small C game](../tests/play_v1/game.c) shows
the complete lifecycle.

```cmake
add_library(MyPlay STATIC game/play.c)
target_link_libraries(MyPlay PRIVATE tourmaline::editor_entry)
set_target_properties(MyPlay PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)
tourmaline_editor_link_play_v1(MyPlay)
```

Choose one link helper. Registering both entries, even from the same
library, fails configuration. A generic editor links neither game.

## Use Play and Replay

1. Open a scene. For the C interface, choose **Mode > Play scene** and
   select **Whole document** or one loaded reference. Numbers beside the
   choices are the instance IDs used by the game and by
   [editor TCP](editor_tcp.md#linked-game-control). The C++ entry receives
   the complete authored world.
2. Select **Mode > Play**, or **Replay recording** to open a game-specific
   file of 1 byte to 64 MiB with the C interface. The editor retains a copy
   until entry returns. It never interprets the file. The game validates
   its format and scene compatibility. A refused recording leaves Play idle.
3. **Restart** starts ordinary Play with no recording. **Stop** cancels a
   pending start or ends a running session. Scene reload, project change and
   editor shutdown also stop gameplay. Check the Mode menu and Console for
   the outcome and the Console for preparation, entry and first tick times.

The editor resolves the selected occurrence again after reference updates,
at the next synchronized frame boundary. Changes to the target or document
cancel the request. Ordinary unsaved edits are visible at entry. A reference
includes its placement node in world space and its descendants in local
space. Deleted subtrees are omitted. The host builds an eight-byte index
per enumerated node and reads matrices on demand. Index capacity can exceed
the count for a growing subtree. No world clone or cook is required.

## C entry contract

- Check `tour_play_valid_v1(request, out)` before reading the records. The
  version and minimum prefix are mandatory. Leave larger trailing fields
  untouched. Return `TOUR_UNSUPPORTED` for unsupported modes, `TOUR_BAD_REQUEST`
  for invalid data or `TOUR_GAME_ERROR` for game errors. Release partial
  state before declining. No callback from a declined request is used.
- `node_at` takes a zero-based ordinal. IDs start at 1 in parent-first
  order. Parent 0 denotes a root. Transforms are column-major and retain
  authored double precision. Neither instance ID, node ID nor revision
  identifies a recording across loads. Use a game-defined scene signature.
- `asset_at` takes a node ID and a zero-based binding ordinal. It enumerates
  sound slots first, then the selected source reference, mesh and material
  where present. Only resolved catalog IDs return `TOUR_OK`. Loose bindings
  return `TOUR_UNSUPPORTED` for that ordinal. `TOUR_FINISHED` ends iteration.
  No editor GUID or local row index is treated as a release catalog ID.
- Scene and recording data are borrowed through entry. Host logging remains
  available on the editor thread through Stop. Copy any data workers need
  before returning. A successful entry may leave callbacks empty, use ticks
  or run its own workers. Return a Stop callback for any state or workers.
- The first tick runs in the entry frame. Return `TOUR_OK` to continue or
  `TOUR_FINISHED` to end. A failed tick also ends the session. Stop runs once
  after the current callback returns and must join all workers. Invalid
  successful output disables the integration for the rest of the session.

Both entries execute trusted, statically linked native code in the editor
process. A crash or blocked callback affects the editor. Rebuild and relink
after game code changes. The game owns its simulation. These entries do
not create a second game viewport.
