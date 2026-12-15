# Native blendshape animation (.tourAnim / .anim)

The existing version-1 text grammar accepts an independent scalar track:

```text
// .tourAnim 1
source -p "face.gltf";
clip -name "expression" -duration 1 -fps 30;
blendshape -node 12 -target 0 -name "jawOpen" -interp linear;
  0 0;
  0.5 0.8;
  1 0;
blendshape -node 12 -target 1 -name "smile" -interp cubicspline;
  0 0 0 2;
  1 1 0 0;
```

- Node IDs use the same cooked cluster-space mapping as skeletal tracks.
- Target indices are zero-based mesh morph target indices. Names are optional metadata, not identity. Exporters should preserve mesh target order and map authored node IDs to the cooked node IDs.
- Values are finite scalar weights, not percentages or normalized vectors. Negative and greater-than-one weights are allowed.
- Step, linear and catmullrom keys contain time and weight. Cubicspline keys contain time, weight, incoming derivative, outgoing derivative, in units per second. Times are seconds, strictly ascending and nonnegative.
- Native sampling clamps outside the key range. Initialize the palette with the mesh/node defaults before calling SampleBlendShapePalette; untracked targets remain unchanged. Separate instances should own separate palettes.

Standard glTF 2.0 animation channels with target.path = "weights" are decoded into one scalar track per target, including STEP, LINEAR and CUBICSPLINE. Optional mesh.extras.targetNames supplies display names. No custom glTF extension is needed. Invalid or unsupported accessor layouts are skipped rather than partially publishing a channel. Sparse-only animation accessors are not added by this change.

This PR is animation-format and CPU sampling support only: it does not import/cook morph geometry deltas, persist default mesh weights, bind palettes to a runtime animator or deform vertices on the GPU. No editor changes are included. A Maya exporter can emit this grammar directly or use ordinary glTF morph-weight animation.
