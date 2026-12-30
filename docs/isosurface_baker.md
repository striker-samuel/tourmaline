# Asset isosurfaces

Use one asset-local density field for a lighting reference, a closed proxy and
placement stamps. The tree generator is the first consumer. The core accepts
points and triangle soups, including open and inconsistently wound cards.

## Try it without a scan library

Run from the repository root in a Python environment with NumPy, SciPy and
scikit-image. The island pipeline also uses OpenCV. A tested Python 3.12 setup
uses `pip install numpy==2.3.5 scipy==1.16.3 scikit-image==0.26.0 opencv-python-headless==5.1.0.95`.

```sh
printf '0 3 0\n1 3 0\n0 4 0\n0 3 1\n' > crown.xyz
python tools/touriso.py crown.xyz out/crown --pitch 0.25 --radius 3
python tools/touriso.py out/crown/field.npz out/pair --stamp out/crown/field.npz 1 0 0 90 1
python tools/touriso.py out/crown/hull.obj out/mesh --resolution 32
```

Choose fresh destinations. XYZ has exactly three whitespace-separated
coordinates per row. OBJ needs triangulated faces. Position references may be
positive or relative. The shaded copy replaces corner normals with one normal
per position, keeps UV indices, and retains material references verbatim.
Keep referenced material files accessible relative to the new OBJ. OBJ sampling
treats faces as opaque. Use the Python API for UV alpha tests.

| Output | Use |
| --- | --- |
| field.npz | Version 1 with XYZ float32 density, XYZ origin at sample zero, uniform pitch and level. Load trusted local bakes with Field.load. |
| hull.obj | Right-handed indexed marching cubes surface with outward normals. Can contain disconnected components and concavities. |
| shaded.obj or shaded.xyz | Source geometry with transferred normals. XYZ output has six columns. Only produced for the corresponding source type. |
| columns.inc | C++ column initializers in local metres for the CPU placement hull baker. |

## Scanned trees

Add `--canopy-iso 0.55 --export-crowns` to an existing
`tools/forest_descent.py --scanned-trees --library ...` build. Either flag
can be used alone. Zero blend preserves the current normal path and export
is off by default. Per-species bundles go to `<out>/crowns/oak_0` etc.,
outside the imported model directory. There is no new runtime file dependency.

The fitted boughs and needle beds of the detailed tier supply the reference.
The alpha test uses the packed atlas, top-left UV convention and the same
32/255 cutoff as the card fitter. A 24-cell longest axis favors broad lobes
over individual needles. Both drawing tiers query this one surface before glTF
serialization and impostor cooking. The existing roundness control sets the
starting normals. Inverse squared distance to four nearby hull vertices
provides a smooth direction inside dense clumps where the density gradient
can vanish. Keep the original direction when the result faces the opposite
hemisphere. This limits flips near opposing sheets. Trunks, roots, litter,
solid snow, UVs, colors, indices and species order stay intact.

## Field operations

With tools on the Python path, reuse a bake as a brush or occupancy test.

```python
import numpy as np
from isosurface import Field, bake

brush = bake([[0, 0, 0]], pitch=.1, radius=6)
volume = Field([-4, -4, -4], .1, np.zeros((81, 81, 81)))
volume.stamp(brush, scale=3)
volume.stamp(brush, offset=(1.5, 0, 0), subtract=True)
inside = volume.sample([[0, 0, 0], [1.5, 0, 0]]) >= volume.level
volume.surface().write_obj("cut.obj")
```

Stamp transforms use positive uniform scale, right-handed Y rotation around
the asset origin, then translation. Python uses radians and the CLI uses
degrees. Repeated CLI stamps union into the first field's fixed extent.
Samples outside that extent are discarded. Extraction rejects an occupied
boundary. Reserve a larger destination for groups. Matching levels are
required. Union takes maximum density. Subtraction maps the brush's interior
below the threshold and takes the minimum. Sample positions outside the
field read zero. These operations also support rock exclusion masks, shrub
clusters and probe clearance tests. Density is dimensionless and cannot
supply an exact collision distance.

Triangle edge spacing is at most half a cell along the barycentric lattice.
Binary occupancy keeps overlapping cards from biasing density by triangle
count. Euclidean dilation joins close samples, enclosed voids fill unless
`--no-fill` is set, and Gaussian smoothing softens the boundary.
Radius and sigma are in cells. Increase radius to join gaps, decrease pitch
to keep smaller features, and raise level to pull the envelope inward.
Thin alpha features can fall between samples. Dilation may close real
openings. Inspect coverage before using a proxy for visibility. The grid
limit is eight million samples and the triangle sampling limit is 32 million.
For large worlds bake individual assets and reuse them.

## Native placement hulls

For the editor, `--export-crowns` also writes `bakes/canopy.crowns`
under the output root. Other generators can call
`isosurface.write_crowns(path, {mesh_uri: field})`. Use the same keys
as the canopy placement collection, including mesh and primitive suffixes.
The editor tries the full URI first, then its content-relative form.
Choose **View → Ray scene**, set the cell size and click **New canopy graph**
or **Edit RT graph**. Select the **RT world** output, choose **Isosurface**
and enter the sample bundle stem. For `bakes/canopy.crowns`, enter
`canopy`. Click **Rebuild hulls** and save the result explicitly. Neither
moving the camera nor opening the file runs the baker. Only the finished
`.rayhulls` payload goes into a package.

The editor reads the checksummed TCRN v1 bundle only on request. The
limits are 16 MiB, 4096 mesh keys, 65536 columns per key, 32 m scaled
horizontal reach and 32 million input columns per bake. Missing canopy
keys, malformed data or an exhausted budget leave the previous result
intact. Reduce the region or the source resolution and retry.

For a separate native baker, a small asset can use the generated include
directly. The material parameter indexes the offline URI palette.

```cpp
#include <Engine/Renderer/ray_hulls.h>
using namespace tour::ray_hulls;
constexpr Column oak[] = {
#include "crowns/oak_0/columns.inc"
};

bool BakeOak(Bake& bake, uint32_t material) {
    bake.Reset();
    bake.AddColumns(oak, {-5,0,10}, .3f, 1.f, material, true);
    return bake.Build(1, 0);
}
```

Use a project include path containing the exported crowns. Set the final flag false for lower-layer rocks. Each occupied XZ
sample contributes a circumscribed circle and the full lowest-to-highest
occupied interval including half-cell margins. Vertical gaps collapse.
Measured columns bypass the conventional 55% crown crop and height clustering.
The existing tile budget, quantization and opening controls still apply.
Check Build before encoding. The **Bounds** output uses one stamp per
retained placement. The **Isosurface** output combines the columns
of each tree per target cell before sorting, retaining distinct tree
materials and separate height intervals between trees. This keeps the
raw samples out of the shared million-entry budget.
See [placement hulls](rt_placement_hulls.md) for renderer diagnostics.

## Acceptance checks

```sh
python -m unittest discover -s tools/tests -p 'test_isosurface.py' -v
g++ -std=c++20 -Iengine/include tests/ray_hulls_cpu.cpp -o ray_hulls_cpu
./ray_hulls_cpu
```

- A sampled sphere must have two faces per edge, Euler characteristic two,
  positive outward face tests, unit normals and radial error within one pitch.
  This detects seams, axis swaps and reversed winding.
- A transparent half-card must leave empty space. A rotated and rescaled
  pair must keep the central gap. Subtraction must remove only its target.
- Re-export a saved field and compare hull bytes in the same environment.
  Reject clipped, empty and oversized inputs before publishing a CLI bundle.
- Compare both tiers with blend zero and 0.55 under a fixed grazing light.
  Inspect leaf edges, trunk shadows, snow contacts and the impostor transition.
  Reject inverted shading or new silhouette changes. Compare with the same
  wind phase, lighting, exposure and camera. This requires local scans and a GPU.
- For RT use, compare the bounds stamp and measured columns at 2, 4 and 8 m.
  Inspect the underside and clearings with openings at 0 and 100. Record
  tile entries, triangle counts, memory and build time before enabling at scale.
