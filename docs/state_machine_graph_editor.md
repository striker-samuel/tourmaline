# State Machine Graph Editor

Open **View → Node Editor → State machine** to author a
`.statemachine` asset. The [shared node editor](node_editor.md) draws
`tour::StateMachineTopology` and the inspector edits the typed asset.

## Open / create

Select a `.statemachine` file in the **Assets** panel and click
**Edit state machine graph...** in its Inspector, or open the graph
window from **View → Node Editor**, then press **New**. Enter a
`.statemachine` destination in the path box and save the source file.

Save changes before opening another file or reloading. The window
also provides **Discard & new** and **Discard & reload**.
The file is strictly parsed on open (1 MiB limit), validated against the
runtime parser before save, and written through a sibling temporary
file followed by atomic replacement. The original stays intact if
validation or writing fails.

## Canvas / inspection

- Drag nodes or boxes to reposition them. Middle-drag to pan and use the wheel to zoom.
- Drag an output to a compatible input to create a transition. You can
  also click each plug in sequence. New transitions use the first
  parameter, so create a parameter first.
- Click a wire to inspect its condition, choose the parameter,
  comparison, and threshold. **Priority up/down** changes evaluation
  order (first successful transition wins). Delete removes the wire.
- Add, rename, delete and select the entry state. The **Any state**
  node represents wildcard transitions.
- Create typed **bool/int/float/trigger** parameters, edit their
  defaults and remove them (referencing transitions are removed).
- Undo and Redo cover structural changes, parameters, layout drags and annotations.
- Graph-specific Delete/Backspace takes precedence over scene-object
  deletion while this window is focused.

## Storage compatibility

Graph syntax remains the source of truth:

```text
statemachine 1
param speed float 0
param jump trigger
state idle
state moving
entry idle
transition idle moving speed > 0.1
transition * idle jump fired
# editor-pos idle 24 40
# editor-pos moving 290 100
```

Saving rewrites declarations in canonical order and appends
`# editor-pos <state> x y` and optional `# editor-boxes` comments.
The runtime ignores these comments. Saving discards other hand-written
comments and custom formatting.

`GameplayAssetTests` checks transition priorities, parameters and runtime
evaluation. `ProceduralGraphEditorTests` exercises canvas mouse gestures,
wildcards, cycles and annotated source round trips.
