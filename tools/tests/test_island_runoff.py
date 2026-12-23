"""Regression checks for optional vertex runoff on terrain-fitted stone."""
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
try:
    import numpy as np
    from island_blade import apply_runoff, blade, _rainfall, _split_runoff
    from island_rock import welded_boundary
except ModuleNotFoundError as e:
    if e.name != "numpy":
        raise
    np = None
finally:
    sys.path.pop(0)


def ground(p):
    return 17.+.12*p[:, 0]-.21*p[:, 1]+.28*np.sin(.38*p[:, 0]+.13*p[:, 1])


@unittest.skipIf(np is None, "Install NumPy for island tools")
class IslandRunoffTests(unittest.TestCase):
    def setUp(self):
        self.origin = (47., float(ground(np.array([[47., -81.]]))[0]), -81.)
        self.args = (self.origin, .73, 5.3, .92, ground)

    def test_split_crease_preserves_both_charts_and_normals(self):
        # The second face shares an edge in space only. A single cut on
        # that side must still produce two chart-specific midpoint records.
        p = np.array([[0., 0., 0.], [1., 0., 0.], [0., 1., 0.],
                      [1., 0., 0.], [0., 0., 0.], [0., 0., 1.]])
        n = np.repeat([[0., 0., 1.], [0., 1., 0.]], 3, axis=0)
        uv = np.array([[0., 0.], [1., 0.], [0., 1.],
                       [2., 2.], [3., 2.], [2., 3.]])
        k = np.arange(6).reshape(2, 3)
        rgba = np.tile([.1, .2, .3, .7], (6, 1))
        mesh = p, n, uv, k, rgba
        a, b, c, faces, tint = _split_runoff(mesh, [True, False])
        self.assertEqual(len(faces), 6)
        mid = np.flatnonzero(np.all(a == [.5, 0., 0.], axis=1))
        np.testing.assert_array_equal(b[mid], n[[0, 3]])
        np.testing.assert_array_equal(c[mid], [[.5, 0.], [2.5, 2.]])
        np.testing.assert_array_equal(tint[mid], rgba[:2])
        self.assertTrue(np.all(np.linalg.det(c[faces][:, 1:]-c[faces][:, 0, None]) > 0.))

    def test_contact_and_geometry_across_all_transition_edges(self):
        dry = blade(*self.args, weathering=True)
        for actual, expected in zip(blade(*self.args, weathering=True, runoff=False), dry):
            np.testing.assert_array_equal(actual, expected)
        small = self.origin, .73, 2.1, .54, ground
        for actual, expected in zip(blade(*small, runoff=True), blade(*small)):
            np.testing.assert_array_equal(actual, expected)
        wet = blade(*self.args, weathering=True, runoff=True)
        p, n, uv, tri, tint = wet
        self.assertLess(len(dry[3]), len(tri))
        self.assertLess(len(tri), 4*len(dry[3]))
        for data, original in zip(wet[:3], dry[:3]):
            np.testing.assert_array_equal(data[:len(original)], original)
        _, faces, _, counts = welded_boundary(p.astype("f"), tri)
        self.assertTrue(np.all(counts == 2))
        edges = faces[:, [[0, 1], [1, 2], [2, 0]]].reshape(-1, 2)
        self.assertEqual(set(map(tuple, edges)), set(map(tuple, edges[:, ::-1])))
        a, b, c = p[tri].transpose(1, 0, 2)
        area = np.cross(b-a, c-a)
        size = np.linalg.norm(area, axis=1)
        self.assertTrue(np.all(np.linalg.det(uv[tri][:, 1:]-uv[tri][:, 0, None])/size > .25))
        self.assertTrue(np.all(np.einsum("ni,nji->nj", area/size[:, None], n[tri]) > .78999))
        np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1., atol=1.e-6)
        angle = self.args[1]
        rotation = np.array([[np.cos(angle), -np.sin(angle)], [np.sin(angle), np.cos(angle)]])
        xyz = dry[0]+self.origin
        height = xyz[:, 1]-ground(dry[0][:, ::2]@rotation+np.array(self.origin)[::2])
        foot = height <= .19
        self.assertTrue(foot.any())
        np.testing.assert_array_equal(tint[:len(foot)][foot], dry[-1][foot])
        self.assertTrue(np.any(tint[:len(foot)][~foot] != dry[-1][~foot]))
        np.testing.assert_array_equal(tint[:, 3], 1.)

    def test_opt_out_of_subdivision_and_preserve_linear_alpha(self):
        mesh = blade(*self.args)
        mesh[-1][:, 3] = .37
        backup = mesh[-1].copy()
        wet = apply_runoff(mesh, self.origin, .73, ground, subdivide=False)
        for actual, expected in zip(wet[:4], mesh[:4]):
            np.testing.assert_array_equal(actual, expected)
        np.testing.assert_array_equal(mesh[-1], backup)
        np.testing.assert_array_equal(wet[-1][:, 3], .37)
        self.assertTrue(np.all(np.isfinite(wet[-1])))
        self.assertTrue(np.all((wet[-1] >= 0.) & (wet[-1] <= 1.)))
        with self.assertRaises(ValueError):
            apply_runoff(mesh, self.origin, .73, lambda p: np.nan)

    def test_runoff_reaches_lower_wall_and_stops_at_ground(self):
        # One horizontal shelf and a 6 m vertical wall. Only the shelf
        # receives any rain. Crossing more than 25 mesh edges is required.
        levels = np.linspace(6., 0., 35)
        p = np.column_stack((np.tile([0., 1.], len(levels)), np.repeat(levels, 2),
                             np.zeros(2*len(levels))))
        p = np.vstack((p, [0., 6., 1.]))
        j = np.arange(0, 2*len(levels)-2, 2)
        faces = np.vstack((np.c_[j, j+1, j+2], np.c_[j+1, j+3, j+2], [0, len(p)-1, 1]))
        mask = np.ones(len(p))
        flow, _ = _rainfall(p, faces, mask)
        self.assertGreater(flow[-3:-1].sum(), 0.)
        mask[p[:, 1] < .6] = 0.
        flow, _ = _rainfall(p, faces, mask)
        self.assertFalse(flow[-3:-1].any())
        mask.fill(0.)
        self.assertFalse(_rainfall(p, faces, mask)[0].any())

    def test_obj_rgb_extension_keeps_stable_seam_colors(self):
        p, n, uv, tri, tint = blade(*self.args, runoff=True)
        for actual, expected in zip(blade(*self.args, runoff=True), (p, n, uv, tri, tint)):
            np.testing.assert_array_equal(actual, expected)
        _, first, ids = np.unique(p, axis=0, return_index=True, return_inverse=True)
        np.testing.assert_array_equal(tint, tint[first][ids.ravel()])
        # OBJ's optional vertex RGB extension omits alpha. Nine significant
        # digits preserve each float32 component even across split records.
        text = io.StringIO()
        np.savetxt(text, np.c_[p, tint[:, :3]].astype("f"), fmt="v %.9g %.9g %.9g %.9g %.9g %.9g")
        text.seek(0)
        np.testing.assert_array_equal(np.loadtxt(text, dtype="f", usecols=(4, 5, 6)),
                                      tint[:, :3].astype("f"))

    def test_gltf_writer_keeps_color_0(self):
        sys.path.insert(0, str(TOOLS))
        try:
            from nvforest_scene import Model
        except ModuleNotFoundError as e:
            if e.name != "cv2":
                raise
            self.skipTest("Install OpenCV for the optional island glTF writer")
        finally:
            sys.path.pop(0)
        p, n, uv, tri, tint = blade(*self.args, runoff=True)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"rock.gltf"
            model = Model(path, canopy=False)
            model.doc["materials"].append({"name": "stone"})
            model.mesh("rock", 0, p, n, uv, tri, colors=tint)
            model.save()
            doc = json.loads(path.read_text(encoding="utf-8"))
            attrs = doc["meshes"][0]["primitives"][0]["attributes"]
            accessor = doc["accessors"][attrs["COLOR_0"]]
            self.assertEqual((accessor["count"], accessor["type"], accessor["componentType"]),
                             (len(p), "VEC4", 5126))
            view = doc["bufferViews"][accessor["bufferView"]]
            actual = np.fromfile(path.with_suffix(".bin"), dtype="<f4", count=len(p)*4,
                                 offset=view["byteOffset"])
            np.testing.assert_array_equal(actual.reshape(-1, 4), tint.astype("f"))
