# Editor interaction states

The control shows what is active. The field shows what will change. On a
selected row with edits, keep the selection background and add the field
marker over it. Leave space between the marker and the first character.

| State | Visible cue | sRGB |
| --- | --- | --- |
| Normal | Near-white text on a dark field | `#F5F6F7` on `#15181B` |
| Active tool | White underline and neutral pressed background | `#FFFFFF` on `#515C66` |
| Selected row | Slate fill with a readable label | `#3F5163` |
| Pending change | Orange bar on the left edge, asterisk on the name | `#FFAD54` |
| Inherited property | Violet label naming the source layer | `#C4ABFF` |
| Conflict | Coral warning beside the action with recovery text | `#FF897F` |
| Unavailable | Dim control, no marker | `#9CA6AE` |

## Save and apply

- A changed animation tag belongs to the animation file. **Add tag**,
  **Update tag** and **Remove tag** edit the draft. **Save changes to asset**
  writes all pending takes in that file. A removed row leaves the take and
  asset marked until the draft is saved or discarded.
- A prefab instance can have changes relative to its source even after
  saving the scene. The source name identifies where **Apply to source**
  will write. Reverting the override reveals the inherited value.
- A preview camera, playback speed, temporary selection or playhead change
  never marks the source dirty. Sound and effect lanes have separate labels
  and marker colours. Those colours describe event types.

Use `ui::PendingChange`, `ui::PendingBar` and `ui::SaveChanges` from
`editor_change_ui.h`. Draw the bar after the item so its hit rectangle,
keyboard focus and tab order stay intact. The style converts authored
swatches once for the current swapchain. Keep ImGui IDs stable when a
name gains or loses its asterisk.
