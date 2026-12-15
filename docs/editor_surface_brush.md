# Legacy surface-stroke data

The surface sketch brush is no longer an authoring tool in the editor.
Brush input is reserved for heightfield painting and point-scatter density
painting from viewport depth. Existing `surface.stroke.*` settings remain
loadable so older `.tour` documents keep their authored samples and existing
PointCloud placement graphs can still resolve them.

New scene content should be authored with the scene tools or the point-scatter
brush. Surface-stroke persistence is retained for compatibility; it is not a
mesh-editing or geometry-brush workflow.
