"""Guard GPU Scene geometry and indexed temporal PSO-bin capacities."""
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class IndexedTemporalBinContract(unittest.TestCase):
    def test_blend_sort_capacity_and_count_slot(self):
        headers = ROOT / "engine/include/Engine/Renderer"
        candidates = (headers / "gpu_scene_candidates.h").read_text(encoding="utf-8")
        shader = (ROOT / "engine/shaders/gpu_scene_blend_order.cs.hlsl").read_text(
            encoding="utf-8"
        )
        maximum = int(re.search(r"MaxPassedInstanceCandidates\s*=\s*(\d+)", candidates)[1])
        capacity = int(re.search(r"#define MAX_BLEND (\d+)u", shader)[1])
        block = int(re.search(r"#define BLOCK (\d+)u", shader)[1])
        self.assertEqual(maximum, capacity)
        self.assertEqual(block, 256)  # BlendScratch and the eight 32-bit rank masks.
        self.assertEqual(capacity % block, 0)
        self.assertRegex(
            shader, r"struct\s+Commands\s*\{\s*Draw\s+rows\s*\[\s*MAX_BLEND\s*\+\s*1u\s*\]\s*;\s*\}"
        )
        self.assertIn("rows[pc.count].indexCount = offset", shader)

    def test_visibility_scratch_reserved_for_all_flights_before_uploads(self):
        source = (ROOT / "engine/src/Renderer/gfx_types.cpp").read_text(encoding="utf-8")
        create = source.split("static bool CreateSlotBuffers(", 1)[1].split("\n}", 1)[0]
        # With one flight of space left, no GPU upload should have started
        # when the second index region fails to fit.
        reservation, upload = create.split("\n    }\n    for (uint32_t f", 1)
        self.assertIn("AllocIndexRegion(", reservation)
        self.assertNotIn("ctx.CreateBuffer(", reservation)
        self.assertIn("ZeroFillBuffer(", upload)
        rollback = source.split("static void RollbackSlotBuffers(", 1)[1].split("\n}", 1)[0]
        self.assertIn("smvk::limits::MaxFramesInFlight", rollback)
        self.assertIn("FreeIndexRegion(v.filteredAllocBits[f])", rollback)

    def test_geometry_capacity_matches_host_across_draw_paths(self):
        raster = (ROOT / "engine/include/Engine/Renderer/gpu_scene_raster.h").read_text(
            encoding="utf-8"
        )
        capacity = int(re.search(r"kMaxRasterDrawGroups\s*=\s*(\d+)", raster).group(1))
        shaders = ROOT / "engine/shaders"
        limits = (shaders / "gpu_scene_geometry_limits.hlsli").read_text(encoding="utf-8")
        self.assertEqual(int(re.search(r"#define GS_MAX_GEO (\d+)u", limits).group(1)), capacity)
        # A transient alias and its persistent slot can independently exceed
        # 16 bits. Count, scatter and command generation must agree.
        for suffix in (
            "raster_drawbuild.cs.hlsl",
            "raster_work_drawbuild.cs.hlsl",
            "meshlet_candidate_count.cs.hlsl",
            "meshlet_candidate_scatter.cs.hlsl",
            "pso_prefix_count.cs.hlsl",
            "pso_prefix_scatter.cs.hlsl",
            "task_group_count.cs.hlsl",
            "task_group_append.cs.hlsl",
            "task_group_scatter.cs.hlsl",
            "task_mesh.hlsli",
        ):
            with self.subTest(shader=suffix):
                source = (shaders / f"gpu_scene_{suffix}").read_text(encoding="utf-8")
                self.assertRegex(source, r"gpu::Table<\w+,\s*GS_MAX_GEO>")
                self.assertNotRegex(source, r"#define\s+GS_MAX_GEO\b")

    def test_directional_shadow_bins_match_host(self):
        raster = (ROOT / "engine/include/Engine/Renderer/gpu_scene_raster.h").read_text(
            encoding="utf-8"
        )
        shader = (ROOT / "engine/shaders/gpu_scene_raster_work_drawbuild.cs.hlsl").read_text(
            encoding="utf-8"
        )
        classes = [
            int(re.search(rf"k{path}PipelineClassCount\s*=\s*(\d+)", raster).group(1))
            for path in ("Shadow", "Raster")
        ]
        bins = re.search(r"bins\s*=\s*shadow\s*\?\s*(\d+)u\s*:\s*(\d+)u", shader)
        self.assertIsNotNone(bins)
        self.assertEqual(list(map(int, bins.groups())), classes)
        # Dense mode reserves one tail counter per depth class. The shader
        # array has to address those even at maximum shadow occupancy.
        self.assertGreater(classes[1], classes[0])
        self.assertRegex(shader, rf"i < {classes[0]}u && pc.commandCapacity <=")
        self.assertRegex(shader, rf"b\s*<\s*{classes[0]}u;")
        self.assertRegex(shader, r"rows\[pc.commandCapacity\s*\+\s*b\]\.indexCount")

    def test_command_capacity_matches_raster_classes(self):
        raster = (ROOT / "engine/include/Engine/Renderer/gpu_scene_raster.h").read_text(
            encoding="utf-8"
        )
        count = int(re.search(r"kRasterPipelineClassCount\s*=\s*(\d+)", raster).group(1))
        threads = int(re.search(r"kRasterCommandThreads\s*=\s*(\d+)", raster).group(1))
        self.assertLessEqual((count * 1048576 + threads - 1) // threads, 65535)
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
                self.assertIn(f"[numthreads({threads}, 1, 1)]", source)


if __name__ == "__main__":
    unittest.main()
