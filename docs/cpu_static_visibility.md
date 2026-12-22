# CPU visibility for streamed settlements

Use the existing scene cook for a town, a city district or any other
independently streamed WorldPage. Mark stationary mesh subtrees static
with `tour::MarkSubtreeStatic(scene, root)` before cooking. Keep animated
doors, vehicles and other moving nodes outside those subtrees. Recook
after changing the static layout. The scene serializer writes the tree
into the scene blob automatically. No separate visibility file is needed.

A single page can adopt its baked bounding volume hierarchy (BVH) after
the existing scene hash check. Streaming a second page preserves the first
root. Each added page maps its baked leaves to current mesh rows and refits
the bounds using merged transforms and the union of all detail levels.
Missing or incompatible trees take the normal runtime build path.
Unloading removes the page root from traversal.

The Forward+ CPU depth and occluder passes share one visibility mask for
matching camera planes within a frame. At 4,096 stored primitives the
renderer can split a large tree or distribute independent page roots across
the calling thread and up to three workers. Small scenes and unavailable
workers use the calling thread. Dynamic nodes retain their per-item checks.

This is frustum rejection. A building behind another building can still
pass the CPU test. GPU occlusion and shadow views retain their own tests.
The threshold and worker cap are initial tuning values. Profile them with
the target content before drawing performance conclusions.

Run the standalone traversal check from the repository root with

```sh
g++ -std=c++20 -pthread -Iengine/include tests/test_static_visibility.cpp -o /tmp/static_visibility
/tmp/static_visibility
```

The WorldEntityTests target also checks that streaming preserves the first
tree and remaps a second baked page into world slots.
