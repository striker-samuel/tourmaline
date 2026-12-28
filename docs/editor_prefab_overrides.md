# Prefab overrides and variants

Right-click an instance or one of its children in the Outliner and choose
**Reference > Prefab overrides…**. The Reference editor has the same
**Overrides…** button. Load the reference first if it was unloaded.

The heading identifies the occurrence and the file it references. Local
property overrides appear first with a star and an orange left edge.
Inherited rows are violet and read-only. Hover over the file name in
**Inherited from** to see the value that would take over after a revert.
**Imported** means the property has no explicit source command.
Click a node to select it in the Outliner. Choose **Selected node** to
check only its overrides. Refresh after making another edit.

| Goal | Action |
|---|---|
| Keep this instance different | Save the parent scene normally. The override stays in the scene. |
| Inherit a value again | Check the property and choose **Revert selected**. |
| Share a change | Choose a destination layer, check the properties and choose **Apply to source**. This changes every instance inheriting those properties. |
| Keep the base unchanged | Enter an unused name and choose **Create variant**. The new asset inherits the old source and receives only the checked overrides. Choose **None** first for an empty variant. |

Review the confirmation before continuing. Applying and creating publish
the source file immediately. Reloading resets the command undo history.
The parent stays dirty. **Save the parent scene** to keep its new binding
or removal of local overrides. Other instances keep their own overrides.
For a source edit hidden by a closer variant, apply to that variant first.
A changed source on disk must be reloaded before applying. Close a
destination that is open for prefab editing first.

## What gets transferred

Positions, Euler rotations, scales, visibility, bake and shadow flags,
static marks, and supported typed attributes transfer as individual
properties. The transfer preserves source-local identity across repeated
instances and temporarily unloaded siblings. The placement transform on
the reference itself, structural commands, scene-owned creates, names,
cookies and material pool indices remain in the scene. A node renamed in
the parent cannot be applied until the rename is undone.

A variant is an ordinary `.tour` asset beside its source. Its root
reference points to that source by registry GUID and project-relative
path. Only the selected occurrence is rebound, preserving its name,
namespace and placement. Names may contain 1–64 letters from A–Z or a–z,
digits, underscores or hyphens. Chains are limited to 16 authored files.
The editor stages and reparses the output, checks source revisions and
publishes the new file without replacing an existing variant. No cooked
package or game-side change is needed.

[Editor TCP commands](editor_tcp.md#prefab-overrides) use the same operations.
