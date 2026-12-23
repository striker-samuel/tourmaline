"""Source-only checks for the powder relief cooker. Blender is optional."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_drift
except ModuleNotFoundError as e:
    if e.name != 'numpy':
        raise
    island_drift = None
finally:
    sys.path.pop(0)


@unittest.skipIf(island_drift is None, "Install NumPy for terrain tests")
class IslandDriftTests(unittest.TestCase):
    def test_nonperiodic_height_field_has_matching_edges(self):
        y, x = np.indices((512,512))/512.
        source = .7*x + .3*y + .05*np.sin(x*63.1 + y*3.1)
        p = np.linspace(0.,1.,257)
        for u, v in ((p,np.zeros_like(p)), (np.zeros_like(p),p)):
            a = island_drift.fold_height(source,u,v)
            np.testing.assert_allclose(a,island_drift.fold_height(source,u+1,v+1),atol=1.e-6)
            # Sample both sides of each seam with a small, identical step.
            def edge(d):
                return island_drift.fold_height(source,u+d,v+d)
            np.testing.assert_allclose(edge(.0001)-a,a-edge(-.0001),atol=2.e-5)
        height = island_drift.drift(source)
        self.assertEqual(height.shape, (512,512))
        self.assertTrue(np.all(np.abs(height) < .072))
        self.assertGreater(height.std(), .007)
        np.testing.assert_array_equal(height,island_drift.drift(source))

    def test_source_has_usable_relief(self):
        with self.assertRaises(ValueError):
            island_drift.drift(np.ones((512,512)))
        for bad in (np.zeros((16,16)), np.ones((512,540)),np.full((512,512), np.nan)):
            with self.assertRaises(ValueError):
                island_drift.fold_height(bad, np.zeros(2),np.zeros(2))
