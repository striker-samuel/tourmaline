# Warm textures for a camera cut

Schedule the next shot from the game frame thread before rendering.
For example, start this once when a cinematic enters the lead-in to a cut.

```cpp
auto& settings = ctx.renderSettings();
const bool scheduled = settings.WarmTextureStreaming(
    nextView, nextProjection, 1.0f, 45);
```

This allows up to 45 rendered frames of preparatory work, with a soft CPU
budget of 1 ms per frame. Use the unjittered camera matrices in world space
with Vulkan clip depth. You can also pass `nextProjection * nextView` as a
single matrix. Omit the frame count to request one frame. Scheduling a new
view replaces the previous request. Call `CancelTextureWarmup()` if the
cut changes. Invalid inputs return false and leave the existing request
intact.

The renderer projects the loaded world's mesh bounds using the current
render extent. It scans large draw lists incrementally, then spends spare
upload slots and residency budget on the largest visible texture footprints.
It can take an intermediate mip when the full texture would crowd out the
current shot. Decoding and uploading one texture is indivisible, so the last
operation can exceed the requested time. The budget excludes ordinary
streaming and GPU execution.

`TextureWarmupFramesLeft()` reports the remaining scheduling window. Zero
does not guarantee full residency. The request only affects registered
streamed material textures on resident draw items. Load the destination
scene or pages ahead of time. The renderer keeps the current camera,
visibility, exposure and temporal history untouched.
