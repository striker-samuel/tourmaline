"""Guard the indexed temporal shaders against PSO-bin ABI drift."""
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class IndexedTemporalBinContract(unittest.TestCase):
    def test_command_capacity_matches_raster_classes(self):
        raster = (ROOT / "engine/include/Engine/Renderer/gpu_scene_raster.h").read_text(
            encoding="utf-8"
        )
        count = int(re.search(r"kRasterPipelineClassCount\s*=\s*(\d+)", raster).group(1))
        for name in (
            "gpu_scene_raster_work_drawbuild.cs.hlsl",
            "gpu_scene_raster_seed.cs.hlsl",
            "gpu_scene_raster_history.cs.hlsl",
            "gpu_scene_raster_hiz_cull.cs.hlsl",
        ):
            with self.subTest(shader=name):
                source = (ROOT / "engine/shaders" / name).read_text(encoding="utf-8")
                match = re.search(
                    r"#define\s+GS_(?:RASTER_)?MAX_COMMANDS\s+\((\d+)u\s*\*\s*GS_(?:RASTER_)?MAX_WORK\)",
                    source,
                )
                self.assertIsNotNone(match)
                self.assertEqual(int(match.group(1)), count)
