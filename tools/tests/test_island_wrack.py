"""Asset-free checks for the matted seaweed drifts on Windward Strand."""
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_wrack as wrack
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "cv2", "scipy"}:
        raise
    wrack = None
finally:
    sys.path.pop(0)


@unittest.skipIf(wrack is None, "Install NumPy, OpenCV and SciPy for the optional island tools")
class WrackTests(unittest.TestCase):
    def test_fronds_have_relief_and_valid_opaque_triangles(self):
        pale = []
        for i in range(wrack.VARIANTS):
            p, n, uv, faces, tint = wrack.tangle(i)
            self.assertLessEqual(len(faces), 256)
            self.assertLess(np.linalg.norm(p, axis=1).max(), .9)
            self.assertLess(p[:, 1].min(), 0.)
            self.assertTrue(.055 < p[:, 1].max() < .09)
            self.assertLess(np.median(p[:, 1]), .034)
            self.assertGreater(np.mean(p[:, 1] < .005), .2)
            self.assertLess(np.median(tint[:, 0]), .16)
            np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1., atol=1e-5)
            a, b, c = faces.T
            normal = np.cross(p[b]-p[a], p[c]-p[a])
            self.assertTrue((np.sum(normal*n[faces].mean(axis=1), axis=1) > 1e-7).all())
            self.assertTrue(np.isfinite(uv).all())
            self.assertTrue(((0 <= tint) & (tint <= 1)).all())
            self.assertTrue((tint[:, 3] == 1.).all())
            pale.extend(tint[:, 2] > .5)
            for left, right in zip((p, n, uv, faces, tint), wrack.tangle(i)):
                np.testing.assert_array_equal(left, right)
        self.assertGreater(np.mean(pale), .005)
        self.assertLess(np.mean(pale), .05)

    def setUp(self):
        self.logs = [(i, 3020., -100.-19.*i, 2.8) for i in range(24)]
        self.sand = np.full((32, 32), 255, dtype="u1")
        self.route = dict(origin=[0., 0., 0.], lateral=[0., 0.], spacing=800., length=800.)
        self.bed = lambda p: 29.+.135*(p[:, 0]-3000.)

    def sites(self, **changes):
        params = dict(timber=self.logs, bed_sample=self.bed, sand=self.sand, canopy=self.sand*0,
                      route=self.route, sea=29.)
        return list(wrack.deposits(**{**params, **changes}))

    def test_broken_dry_groups_are_stable_and_seated(self):
        rows = self.sites()
        self.assertEqual(self.sites(timber=self.logs[::-1]), rows)
        self.assertGreater(len(rows), len(self.logs))
        self.assertLessEqual(len(rows), 4*len(self.logs))
        p = np.asarray([s[1] for s in rows])
        self.assertGreater(np.ptp(p[:, 1]), .55)
        self.assertGreater(np.max(np.diff(np.sort(p[:, 2]))), 9.)
        self.assertTrue((p[:, 1] > 30.65).all())
        # The seating offset is bounded by the local buried skirt.
        scale = np.array([s[2] for s in rows])
        offset = (p[:, 1]-self.bed(p))/scale
        self.assertTrue((abs(offset) < .056).all())
        np.testing.assert_allclose(np.linalg.norm([s[3] for s in rows], axis=1), 1.)
        self.assertEqual(len(set(s[0] for s in rows)), len(rows))

    def test_mats_straddle_the_near_and_distant_beds(self):
        from scipy.spatial.transform import Rotation
        meshes = [wrack.tangle(i)[0] for i in range(wrack.VARIANTS)]
        for name, pos, scale, rotation, variant in self.sites():
            p = Rotation.from_quat(rotation).apply(meshes[variant]*scale) + pos
            bed = self.bed(p[:, ::2])
            relief = wrack._sand_relief(p[:, ::2], bed-29.)
            for fade in (0., .5, 1.):
                with self.subTest(name=name, fade=fade):
                    clearance = p[:, 1] - bed - fade*relief
                    self.assertLess(clearance.min(), 0.)
                    self.assertGreater(clearance.max(), 0.)
                    self.assertLess(clearance.max(), .16)

    def test_rejects_wet_inland_obstructed_or_unseeded_ground(self):
        self.assertFalse(self.sites(timber=[]))
        self.assertFalse(self.sites(canopy=self.sand))
        self.assertFalse(self.sites(sand=self.sand*0))
        self.assertFalse(self.sites(bed_sample=lambda p: self.bed(p)-3.))
        self.assertFalse(self.sites(bed_sample=lambda p: self.bed(p)+3.))
        self.assertFalse(self.sites(levels=np.full_like(self.sand, 6900, dtype="u2")))
        self.assertFalse(self.sites(route=dict(self.route, lateral=[3020., 3020.])))
        roads = Mock()
        roads.query.side_effect = lambda p, margin: (np.zeros(len(p)), None, None)
        self.assertFalse(self.sites(roads=roads))

    def test_instances_share_meshes_and_the_existing_opaque_material(self):
        model = Mock(doc={"nodes": []})
        model.mesh.side_effect = range(410, 410+wrack.VARIANTS)
        model.instance.side_effect = lambda *a, **kw: model.doc["nodes"].append({})
        rows = self.sites()
        ids = set(wrack.emit(model, 72, rows))
        self.assertEqual(len(ids), len(set(row[4] for row in rows)))
        self.assertEqual(model.mesh.call_count, len(ids))
        self.assertTrue(all(c.args[1] == 72 and c.kwargs["instanced"] for c in model.mesh.call_args_list))
        self.assertEqual([n["rotation"] for n in model.doc["nodes"]], [s[3] for s in rows])
        model.material.assert_not_called()
