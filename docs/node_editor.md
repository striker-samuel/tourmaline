# Node Editor

Open **View → Node Editor** and choose a graph. Each window keeps its own
selection, zoom and inspector. The same toolbar and mouse gestures work
across the six editors.

| Graph | What you can edit | Where the layout lives |
| --- | --- | --- |
| [State machine](state_machine_graph_editor.md) | States, entry, wildcard transitions, parameters and priorities | Comments in the `.statemachine` source |
| [Procedural](procedural_graphs.md) | Typed inputs, math, producers and renderers with live preview | Node positions and optional annotations in the `.procedural` source |
| Placement | Scatter domains, fields, prototypes and output. Right-click the background to add a node. | Scene editor settings per placement graph |
| Particle sources | Point sources, height filters and emitters. Use **Add** to insert a source or a filter. | Scene editor settings |
| Scene plugs | Select objects in the Outliner and click **Add selection**. Only attributes present on each object appear. | Scene editor settings. Connections use the scene's typed plug table. |
| Audio | In Assets, select an `.audiograph` and click **Edit audio graph**. Wire nodes on the canvas. Edit declarations, parameters and cues in the source panel and click **Apply source**. | A comment in the project audio source |

## Navigate and connect

Middle-drag to pan and use the wheel to zoom around the pointer. **Fit**
frames visible nodes. Node headers show their role. Entry states are green,
ordinary states blue and the wildcard purple. Plugs and their wires share
a color by data type. Hover over a plug to read its type. Filled plugs
have connections.

Drag an output to a matching input, or click the output and then the input.
Escape cancels a pending connection. Select a wire to inspect or disconnect
it. Each graph owns its connection rules. For example, state transitions
can form cycles. Placement rejects cycles and keeps the previous input if
a replacement fails validation. Audio routing must stay valid and reach
the output. Connect the new route before removing an old one.

## Organize nodes

- Shift-click or Ctrl-click to toggle a node in the selection. Drag a
  rectangle from empty space to select enclosed nodes. Drag any selected
  node to move the selection together.
- **+ Box** frames the selection or creates an empty box. Drag its title
  to move everything fully enclosed at the start of the drag, including
  nested boxes and notes. Drag the bottom-right corner to resize.
- **+ Note** opens a multiline sticky note. Right-click or double-click a
  title to edit text and color. Removing a box leaves its contents intact.

## Focus the view

**Simple** shows titles, **Connected** shows wired plugs and **All plugs**
restores every plug. These buttons apply to selected nodes, or the whole
graph with no selection. Switch to **All plugs** to wire an unused port.

**Inputs** follows dependencies upstream. **Outputs** follows consumers
downstream. **Both** combines those sets. **Isolate** shows just the
selection. **Hide** removes the selection from the view. **Show all**
restores the graph. Filtering never removes a connection or changes
evaluation. Visibility, selection and plug modes last for the editing
session. Boxes, notes and positions are saved with the document.

## Integrating another graph

Project the graph onto a `tour::Document` with stable nonzero node and
link IDs, and typed ports. Keep one `editor::graphui::CanvasState` per open
document. `DrawCanvas` returns connection requests and layout events.
The adapter validates edits, owns undo and persists annotations. Supply
a before-edit callback to capture one undo snapshot per layout gesture.
Reset transient selection and filters when IDs change. The runtime
compiler only sees the topology and domain attributes.
