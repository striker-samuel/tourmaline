// SPDX-License-Identifier: MIT
// CPU-only round-trip + validation contract for the DDGI baked-page payload
// (ddgi_bake_page.h): the immutable, world-space, versioned on-disk form the
// interactive bake persists and the non-RT / far-cascade reader reloads.
#include "../engine/shaders/ddgi_visibility.hlsl.h"
#include <Engine/GI/ddgi_emitters.h>
#include <Engine/GI/ddgi_far_field.h>
#include <Engine/GI/ddgi_page.h>
#include <Engine/GI/ddgi_page_output.h>
#include <Engine/GI/ddgi_page_plan.h>
#include <Engine/GI/ddgi_prototype_plan.h>
#include <Engine/GI/ddgi_residency.h>
#include <Engine/Rendergraph/ddgi_bake_pages.h>
#include <Engine/Rendergraph/ddgi_types.h>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

using namespace smvk::ddgi;

static void TestFarField(BakePageHeader h) {
    namespace farGrid = tour::gi::far_ddgi;
    const auto keyCount = h.Solar() ? tour::gi::SolarKeyCount : 1u;
    std::vector<Irradiance> light(512 * kIrrStride * keyCount);
    std::vector<DistanceMoments> geometry(512 * kDistanceBins, {192.f, 192.f * 192.f});
    for (unsigned k = 0; k < keyCount; ++k)
        for (auto tap : farGrid::Axis(5, kIrrResolution))
            light[512 * kIrrStride * k + tap] = {{1024.f * (k + 1), 0.f, 4096.f}, 1.f};
    light[kIrrBins].rgb[0] = 3.5f;
    std::vector<uint8_t> data;
    auto append = [&] {
        return farGrid::Append(data,
                               h,
                               reinterpret_cast<const uint8_t*>(light.data()),
                               reinterpret_cast<const uint8_t*>(geometry.data()));
    };
    assert(!append()); // fine pages never supply horizon data
    h.spacing = tour::gi::DdgiPageSpacing(3);
    for (float& axis : h.origin)
        axis *= h.spacing / 2;
    assert(append());
    const auto accept = [](const auto&) { return true; };
    const auto rows = farGrid::BuildIndex(data, accept);
    assert(rows.size() == 4);
    const auto& item = rows[farGrid::Hash(2, -1, 5) & 3];
    assert(item.x == 2 && item.y == -1 && item.z == 5 && item.word);
    const auto probe =
        farGrid::Read<farGrid::Probe>(data.data() + item.word * 4 - rows.size() * sizeof(item));
    assert(probe.valid == 32 && probe.offset[0] == 3.5f);
    assert((probe.visibility[0] & 65535) == 16384);
    for (unsigned k = 0; k < keyCount; ++k) {
        const auto rgb = probe.irradiance[k][5];
        assert(std::ldexp(float(rgb & 511), int(rgb >> 27) - 20) == 1024.f * (k + 1));
        assert(std::ldexp(float((rgb >> 18) & 511), int(rgb >> 27) - 20) == 4096.f);
    }
    assert(farGrid::BuildIndex(data, [](const auto&) { return false; }).empty());
    assert(append() && farGrid::BuildIndex(data, accept).empty()); // duplicate cell
    data.pop_back();
    assert(farGrid::BuildIndex(data, accept).empty());
}

static void TestPagePublication(BakePageHeader page) {
    TestFarField(page);
    namespace fs = std::filesystem;
    using File = tour::io::StagedOutput;
    using namespace tour::gi;
    const auto root = fs::temp_directory_path() /
                      ("tourmaline-ddgi-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    assert(fs::create_directory(root));
    const auto read = [](const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        assert(in);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
    };

    std::string manifest, error;
    const auto dir = root / "bake";
    std::vector<uint8_t> irr(page.irradianceBytes, 1), dist(page.distanceBytes, 2), bytes;
    const auto save = [&](const fs::path& destination) {
        assert(PackBakePage(page, irr.data(), dist.data(), nullptr, bytes));
        return SaveDdgiPage(destination, page, bytes, manifest, error);
    };
    assert(save({}) && manifest.empty() && fs::is_empty(root));
    const auto blocked = root / "blocked";
    std::ofstream(blocked) << "file";
    assert(!save(blocked) && !error.empty() && manifest.empty() && fs::is_regular_file(blocked));

    assert(save(dir));
    const auto file = dir / DdgiPageName(page);
    const auto index = dir / "ddgimanifest";
    const auto before = read(file);
    const auto original = read(index);
    const auto previous = manifest;
    assert(before == bytes && manifest == file.filename().string() + "\n");

    irr.front() = 3;
    ++page.revision;
    const auto priorIntact = [&] {
        assert(read(index) == original && read(file) == before && manifest == previous);
        assert(std::distance(fs::directory_iterator(dir), fs::directory_iterator{}) == 2);
    };
    File::testFault = [](File::Step op, const fs::path& name) {
        return op == File::Step::Close && name.extension() == ".ddgipage"
                   ? std::make_error_code(std::errc::no_space_on_device)
                   : std::error_code{};
    };
    // A new name forces the close failure on the payload itself, before
    // any previous version would have to be backed up.
    ++page.keyZ;
    page.origin[2] += 14;
    assert(!save(dir) && !error.empty());
    priorIntact();
    File::testFault = [](File::Step op, const fs::path& name) {
        return op == File::Step::Install && name.filename() == "ddgimanifest"
                   ? std::make_error_code(std::errc::permission_denied)
                   : std::error_code{};
    };
    assert(!save(dir) && !error.empty());
    priorIntact();
    --page.keyZ;
    page.origin[2] -= 14;
    assert(!save(dir) && error.find("ddgimanifest") != error.npos);
    priorIntact();
    File::testFault = nullptr;

    assert(save(dir) && manifest == previous && read(file) == bytes && bytes != before);
    ++page.keyZ;
    page.origin[2] += 14;
    assert(save(dir));
    size_t loaded = 0;
    std::ifstream stream(index);
    for (std::string name; std::getline(stream, name);) {
        const auto blob = read(dir / name);
        BakePageHeader h{};
        const uint8_t *i, *d, *o;
        assert(UnpackBakePage(blob.data(), blob.size(), h, i, d, o));
        assert(DdgiPageLayoutMatches(h) && DdgiPageName(h) == name);
        assert(h.Solar() == page.Solar() && h.revision == page.revision && i[0] == 3);
        ++loaded;
    }
    assert(loaded == 2);
    stream.close();
    fs::remove_all(root);
}

static void TestDdgiHierarchy() {
    using tour::gi::ProbeRegion;
    const auto region = ProbeRegion(-0.1, 0, 15.9, 6, 16, 120);
    assert(region.x == -8 && region.y == 8 && region.z == 8);
    assert(region.extent == 182);
    assert(region == ProbeRegion(-16, 15, 0, 6, 16, 120));
    assert(region != ProbeRegion(0, 0, 15.9, 6, 16, 120));
    assert(region != ProbeRegion(-0.1, 0, 15.9, 6, 16, 180));
    assert(ProbeRegion(NAN, 0, 0, 6, 16, 120).extent == 0);

    tour::gi::DdgiPrototypePlan<unsigned> plan;
    int builds = 0;
    const auto pair = [&](auto& out) {
        ++builds;
        out = {10, 11};
    };
    plan.Admit(8, 0, 5, pair);
    plan.Admit(9, 0, 5, pair);
    plan.Admit(10, 0, 5, pair); // Skip both surfaces, leaving room for a smaller placement.
    plan.Admit(11, 2, 5, [](auto& out) { out.push_back(20); });
    plan.Admit(12, 3, 5, [](auto&) {});
    assert(builds == 1 && plan.emitted == 5 && plan.dropped == 1);
    assert(plan.placements.size() == 3 && plan.placements.back().slot == 11);
    assert(plan.prototypes.at(plan.placements[1].prototype)[1] == 11);
}

static void TestDdgiPageMasks() {
    using Masks = tour::gi::DdgiPageMasks;
    Masks mask{};
    auto hits = [&](float x, float y, float z) {
        return mask.axes[0][Masks::Bucket(x)] & mask.axes[1][Masks::Bucket(y)] &
               mask.axes[2][Masks::Bucket(z)];
    };
    VolumeDesc d{};
    for (auto& dim : d.dims)
        dim = 8;
    for (uint32_t i = 0; i < 32; ++i) {
        d.spacing = tour::gi::DdgiPageSpacing(i % 4);
        const float side = 7.f * d.spacing;
        d.origin[0] = (int(i) - 16) * side;
        d.origin[1] = -side;
        d.origin[2] = 3.f * side;
        mask.Add(d, i);
        for (int k = 0; k <= 64; ++k) {
            const float t = float(k) / 64;
            assert(hits(d.origin[0] + side * t, -side * t, d.origin[2] + side * t) & (1u << i));
        }
    }
    // Shared endpoints must retain both bits, including the sign bit.
    mask = {};
    d.spacing = 2.f;
    d.origin[0] = -14.f;
    d.origin[1] = d.origin[2] = 0.f;
    mask.Add(d, 1);
    d.origin[0] = 0.f;
    mask.Add(d, 31);
    assert(hits(0, 0, 0) == 0x80000002u);
    assert(hits(-.001f, 0, 0) == 2u);
    assert(hits(0, 32, 0) == 0u);
}

static void TestDdgiEmitters() {
    Grid grid{};
    grid.origin[0] = 100.f;
    grid.spacing = 2.f;
    grid.bounces = 1;
    grid.maxDistance = 10.f;
    tour::gi::DdgiEmitter lamp{};
    lamp.range = 3.f;
    lamp.position[0] = 74.f;
    assert(!tour::gi::CanLightGrid(lamp, grid));
    lamp.position[0] = 75.f;
    assert(tour::gi::CanLightGrid(lamp, grid));
    tour::gi::DdgiEmitterSet table;
    assert(table.Add(lamp) && table.count == 1 && table.low[0] == 72.f && table.high[0] == 78.f);
    lamp.position[0] = -9.f;
    lamp.range = 0.f;
    assert(tour::gi::CanLightGrid(lamp, grid));
    while (table.count < table.Capacity) {
        if (!table.Add(lamp))
            break;
    }
    assert(table.unlimited && table.count == table.Capacity && !table.Add(lamp));
    assert(table.Bytes() == sizeof(table));
}

static void TestSurfaceConfidence() {
    using tour::gi::DdgiSurfaceConfidence;
    // Probe just outside a window. The ray crosses the jamb but its
    // filtered mean (1.414 m) exceeds the distance to the ceiling.
    for (float scale : {.125f, 1.f, 4.f, 32.f}) {
        const float mean = 1.414f * scale;
        const float sigma = 1.186f * scale;
        const float second = mean * mean + sigma * sigma;
        assert(DdgiSurfaceConfidence(mean, second, 1.263f * scale) < .005f);
        assert(DdgiSurfaceConfidence(mean, second, .45f * mean) == 1.f);
        assert(DdgiSurfaceConfidence(mean, mean * mean * 1.04f, 2.f * mean) == 1.f);
        float previous = 1.f;
        for (int i = 0; i <= 100; ++i) {
            const float cap = DdgiSurfaceConfidence(mean, second, .01f * i * mean);
            assert(cap <= previous && cap >= 1.f / 256.f);
            previous = cap;
        }
    }
    assert(std::isfinite(DdgiSurfaceConfidence(0.f, 0.f, 0.f)));
}

static void TestVisibilityRange() {
    Grid grid{};
    for (float spacing : {.25f, 1.5f, 2.f, 6.f, 16.f, 192.f}) {
        grid.spacing = spacing;
        grid.maxDistance = 500.f;
        const float range = VisibilityRange(grid);
        assert(range >= (std::sqrt(3.f) + .45f) * spacing);
        assert(range <= 2.21f * spacing);
        assert(grid.maxDistance == 500.f);
        grid.maxDistance = spacing;
        assert(VisibilityRange(grid) == spacing);
    }

    // A mostly occluded bin near a wall with one percent of sky rays.
    // The full 60 m tail used to give a 1 m receiver nearly full light.
    grid.spacing = 2.f;
    grid.maxDistance = 60.f;
    const auto visibility = [](float far) {
        const float mean = .99f * .1f + .01f * far;
        const float variance = .99f * .01f + .01f * far * far - mean * mean;
        const float delta = 1.f - mean;
        const float v = variance / (variance + delta * delta);
        return v * v * v;
    };
    assert(visibility(grid.maxDistance) > .98f);
    assert(visibility(VisibilityRange(grid)) < .01f);
}

static void TestClimateLattice() {
    using namespace tour::gi;
    const auto columns = [](int x, int z, float spacing) {
        std::array<std::array<float, 2>, kDdgiPageDim * kDdgiPageDim> p{};
        DdgiPageColumns({x, 0, z}, spacing, [&](uint32_t i, float a, float b) {
            assert(i < p.size());
            p[i] = {a, b};
        });
        return p;
    };
    for (float spacing : {2.f, 4.f, 16.f, 192.f}) {
        const auto page = columns(-1, -3, spacing);
        const auto east = columns(0, -3, spacing);
        const auto north = columns(-1, -2, spacing);
        for (unsigned i = 0; i < kDdgiPageDim; ++i) {
            assert(page[8 * i + 7] == east[8 * i]);
            assert(page[56 + i] == north[i]);
            assert(page[i][0] == (float(i) - 7.f) * spacing);
            assert(page[i * 8][1] == (float(i) - 21.f) * spacing);
        }
    }
}

int main() {
    TestVisibilityRange();
    TestSurfaceConfidence();
    TestClimateLattice();
    TestDdgiEmitters();
    TestDdgiPageMasks();
    {
        using Index = tour::gi::DdgiResidency;
        Index world;
        BakePageHeader h{};
        h.spacing = tour::gi::DdgiPageSpacing(3);
        h.origin[0] = h.origin[2] = -1344;
        world.Add(h, 300);
        // The opposite corner is twelve 112 m hash buckets away.
        assert(world.HasCandidate({-1, 200, -1}, 128));
        assert(!world.HasCandidate({-1, 200, -1}, 128, true));
        assert(world.Select({-1, 2, -1}, 512, 0, true).page == Index::Empty);
        for (unsigned i = 0; i < Index::Capacity; ++i) {
            h.spacing = 2;
            h.origin[0] = -14 * (1.f + float(i));
            h.origin[2] = -14;
            world.Add(h, i);
        }
        auto first = world.Select({-1, 2, -1}, 512, 0);
        assert(first.page == 300);
        world.Commit(first);
        auto second = world.Select({-1, 2, -1}, 512, 1);
        assert(second.page == 0 && world.Slots()[first.slot].active);
        world.Commit(second);
        world.Publish(1);
        world.Select({-1, 2, -1}, 512, 0, true);
        assert(!world.Slots()[first.slot].active && world.Slots()[second.slot].active);
        assert(BakeTraceDistance(60, 192) >= 192 * std::sqrt(3.f));
        assert(BakeTraceDistance(60, 16) == 60);
        std::istringstream plan("-1 0 -1 3\n-1 0 -1 2\n");
        assert(tour::gi::ReadDdgiPagePlan(plan).size() == 2);
    }
    {
        using Index = tour::gi::DdgiResidency;
        Index cells;
        // The global catalog may exceed the shader table and the VRAM window.
        for (int i = -600; i <= 600; ++i) {
            BakePageHeader h{};
            h.spacing = 4;
            h.origin[0] = float(i * 28);
            cells.Add(h, uint32_t(i + 600));
        }
        auto r = cells.Select({-13, 1, 1}, 2, 0);
        assert(r.page == 599);
        cells.Commit(r);
        cells.Publish(0);
        assert(cells.HasCandidate({-13, 1, 1}, 2));
        assert(cells.HasCandidate({0, 30, 0}, 2));
        assert(!cells.HasCandidate({0, 30.1f, 0}, 2));
        assert(!cells.HasCandidate({0, 0, 0}, 0));
        assert(cells.Slots()[r.slot].active && cells.Slots()[r.slot].readers == 1);
        const auto next = cells.Select({13, 1, 1}, 2, 1);
        assert(next.page == 600 && r.slot != next.slot);
        cells.Commit(next);
        cells.Publish(1);
        assert(cells.Select({13, 999, 1}, 2, 0).page == Index::Empty);
        auto reuse = cells.Select({-1110, 1, 1}, 2, 1);
        assert(reuse.page == 560 && reuse.slot == r.slot);
        cells.Commit(reuse);
        cells.Publish(1);
        assert(cells.Select({-1110, 1, 1}, 2, 0).page == Index::Empty);
    }
    {
        using Index = tour::gi::DdgiResidency;
        Index window;
        for (uint32_t i = 0; i <= Index::Capacity; ++i) {
            BakePageHeader h{};
            h.spacing = 2;
            h.origin[0] = 14.f * i;
            window.Add(h, i);
        }
        // Fill the table while one flight is reading. A new neighborhood
        // cannot overwrite that flight, even though no old pages are active.
        for (uint32_t i = 0; i < Index::Capacity; ++i) {
            auto req = window.Select({1, 0, 0}, 1024, 0);
            assert(req.page == i);
            window.Commit(req);
        }
        window.Publish(0);
        const std::array<float, 3> eye{14.f * Index::Capacity + 1, 0, 0};
        assert(window.Select(eye, .5f, 1).page == Index::Empty);
        auto req = window.Select(eye, .5f, 0);
        assert(req.page == Index::Capacity && req.slot < Index::Capacity);
        window.Commit(req);
        window.Publish(0);
        assert(window.Select(eye, .5f, 1).page == Index::Empty);
    }
    {
        std::istringstream plan("# forest\n-11 33 -317 1\n-11 33 -317 0\n-11 33 -317 1 # shared\n");
        auto keys = tour::gi::ReadDdgiPagePlan(plan);
        assert(keys.size() == 2 && keys.contains({-11, 33, -317, 0}) &&
               keys.contains({-11, 33, -317, 1}));
        std::string huge;
        for (unsigned i = 0; i <= kDdgiMaxBakedPages; ++i)
            huge += std::to_string(i) + " 0 0 1\n";
        for (const auto* bad : {"",
                                "# empty",
                                "1 2 3",
                                "1 2 3 -1",
                                "1 2 3 4",
                                "1 2 3 0 extra",
                                "1 2 3 0\n4 a 5 1",
                                huge.c_str()}) {
            bool refused = false;
            try {
                std::istringstream input(bad);
                (void)tour::gi::ReadDdgiPagePlan(input);
            } catch (const std::runtime_error&) {
                refused = true;
            }
            assert(refused);
        }
    }
    static_assert(tour::gi::DdgiPoolChunk(0, 1, false) == 8);
    static_assert(tour::gi::DdgiPoolChunk(0, 1, true) == 1);
    static_assert(tour::gi::DdgiPoolChunk(0, 65, false) == 64);
    static_assert(tour::gi::DdgiPoolChunk(64, 65, false) == 8);
    static_assert(tour::gi::DdgiPoolChunk(kDdgiMaxBakedPages - 1, kDdgiMaxBakedPages, false) == 1);
    static_assert(tour::gi::DdgiPageBytes(true) > tour::gi::DdgiPageBytes(false));
    TestDdgiHierarchy();
    // A carried cell must be refreshed once every four updates even if the
    // camera moves exactly one probe per frame in either direction.
    for (int step : {-1, 0, 1}) {
        for (int x = -2; x < 2; ++x) {
            unsigned updates = 0;
            for (int frame = 0; frame < 4; ++frame) {
                const int32_t scroll[3] = {-8 + step * frame, -4, -8};
                const unsigned local = unsigned(x - scroll[0]);
                const auto mask = TracePhaseMask(frame, scroll, kDdgiFineDims, false);
                updates += (mask >> (local % 4)) & 1u;
                assert(TracePhaseMask(frame, scroll, kDdgiFineDims, true) == 0xfu);
            }
            assert(updates == 1);
        }
    }

    // Open view to interior, then back outside. Rounding up to half a metre
    // used to erase the first 34 cm of contraction from 44 m.
    assert(std::abs(UpdateFarDistance(44.0f, 10.0f) - 43.66f) < 0.0001f);
    for (float start : {44.0f, 80.0f, 160.0f}) {
        float distance = start;
        for (int frame = 0; frame < 600; ++frame) {
            const float next = UpdateFarDistance(distance, 10.0f);
            assert(next >= 10.0f && next < distance);
            distance = next;
        }
        assert(distance < 10.4f);
        assert(CoarseSpacing(distance, 1.5f) == 3.0f);
        assert(UpdateFarDistance(distance, start) == start);
        assert(CoarseSpacing(start, 1.5f) == 6.0f);
    }
    assert(UpdateFarDistance(10.0f, 10.0f) == 10.0f);
    assert(CoarseSpacing(30.0f, 1.5f) == 4.0f);
    assert(CoarseSpacing(30.1f, 1.5f) == 4.5f);

    // Both endpoints of the live hysteresis slider must survive a rebuild.
    Grid grid{};
    Sizes sizes{};
    grid.hysteresis = 0.0f;
    assert(CalculateSizes(grid, 128u << 20, sizes));
    grid.hysteresis = 1.0f;
    assert(CalculateSizes(grid, 128u << 20, sizes));
    grid.bounces = 6;
    assert(CalculateSizes(grid, 128u << 20, sizes));
    grid.bounces = 7;
    assert(!CalculateSizes(grid, 128u << 20, sizes));
    grid.bounces = 0;
    grid.hysteresis = 1.1f;
    assert(!CalculateSizes(grid, 128u << 20, sizes));

    // A 2x2x2 page (8 probes).
    constexpr uint32_t probes = 8;
    const size_t irrBytes = probes * kIrrStride * sizeof(Irradiance);
    const size_t distBytes = probes * kDistanceBins * sizeof(DistanceMoments);
    const size_t offBytes = probes * 4 * sizeof(float);

    // Fill each section with a deterministic, probe-dependent pattern so the
    // round-trip proves bytes are preserved verbatim (no re-layout).
    std::vector<uint8_t> irr(irrBytes), dist(distBytes), off(offBytes);
    for (size_t i = 0; i < irrBytes; ++i)
        irr[i] = static_cast<uint8_t>((i * 131 + 7) & 0xff);
    for (size_t i = 0; i < distBytes; ++i)
        dist[i] = static_cast<uint8_t>((i * 17 + 3) & 0xff);
    for (size_t i = 0; i < offBytes; ++i)
        off[i] = static_cast<uint8_t>((i * 29 + 11) & 0xff);

    BakePageHeader h{};
    h.keyX = 2;
    h.keyY = -1;
    h.keyZ = 5;
    h.origin[0] = 32.0f;
    h.origin[1] = -2.0f;
    h.origin[2] = 80.0f;
    h.spacing = 2.0f;
    h.dims[0] = 2;
    h.dims[1] = 2;
    h.dims[2] = 2;
    h.probeCount = probes;
    h.revision = 42;
    h.sceneHash = BakePageHash64("abc123");
    h.envHash = BakePageHash64("sun:0.9:sky:0.5");
    h.lightsHash = BakePageHash64("lights:static");
    h.configHash = BakePageHash64("transport:v1");
    h.irradianceBytes = irrBytes;
    h.distanceBytes = distBytes;
    h.offsetBytes = offBytes;

    // Pack.
    std::vector<uint8_t> blob;
    assert(PackBakePage(h, irr.data(), dist.data(), off.data(), blob));
    assert(blob.size() == sizeof(BakePageHeader) + irrBytes + distBytes + offBytes);

    // Unpack + compare.
    BakePageHeader out{};
    const uint8_t* oIr = nullptr;
    const uint8_t* oDist = nullptr;
    const uint8_t* oOff = nullptr;
    assert(UnpackBakePage(blob.data(), blob.size(), out, oIr, oDist, oOff));
    assert(std::memcmp(&h, &out, sizeof(BakePageHeader)) == 0);
    assert(std::memcmp(oIr, irr.data(), irrBytes) == 0);
    assert(std::memcmp(oDist, dist.data(), distBytes) == 0);
    assert(std::memcmp(oOff, off.data(), offBytes) == 0);

    // Validation failures.
    BakePageHeader bad = h;
    bad.magic = 0xDEADBEEF;
    std::vector<uint8_t> b2;
    assert(!PackBakePage(bad, irr.data(), dist.data(), off.data(), b2));

    BakePageHeader badProbes = h;
    badProbes.probeCount = 9; // != 2*2*2
    assert(!PackBakePage(badProbes, irr.data(), dist.data(), off.data(), b2));

    // A null section with a nonzero byte count is a caller bug, not a miss.
    assert(!PackBakePage(h, nullptr, dist.data(), off.data(), b2));

    // Truncated blob fails unpack.
    assert(!UnpackBakePage(blob.data(), blob.size() - 1, out, oIr, oDist, oOff));

    // Reject invalid counts even if wrapping arithmetic would produce
    // the expected dimensions or total payload size.
    const auto reject = [&](const BakePageHeader& invalid) {
        std::memcpy(blob.data(), &invalid, sizeof(invalid));
        assert(!UnpackBakePage(blob.data(), blob.size(), out, oIr, oDist, oOff));
    };
    reject(badProbes);
    bad = h;
    bad.dims[0] = (1u << 30) + 2;
    reject(bad);
    bad = h;
    bad.irradianceBytes = UINT64_MAX;
    bad.distanceBytes += irrBytes + 1;
    reject(bad);

    // Runtime and pak assembly require the production grid, even for
    // structurally valid blobs such as the small round-trip above.
    assert(!tour::gi::DdgiPageLayoutMatches(h));
    assert(tour::gi::DdgiPageName(h) == "2_-1_5.ddgipage");
    for (auto& dim : h.dims)
        dim = 8;
    h.probeCount = 512;
    h.origin[0] = 28;
    h.origin[1] = -14;
    h.origin[2] = 70;
    h.irradianceBytes = 512 * kIrrStride * sizeof(Irradiance);
    h.distanceBytes = 512 * kDistanceBins * sizeof(DistanceMoments);
    h.offsetBytes = 0;
    assert(tour::gi::DdgiPageLayoutMatches(h));
    TestPagePublication(h);
    {
        auto coarse = h;
        coarse.spacing = 4.f;
        for (auto& axis : coarse.origin)
            axis *= 2;
        assert(tour::gi::DdgiPageLayoutMatches(coarse));
        assert(tour::gi::DdgiPageName(coarse) == "c1_2_-1_5.ddgipage");
        for (uint32_t level : {2u, 3u}) {
            auto outside = h;
            outside.spacing = tour::gi::DdgiPageSpacing(level);
            for (float& axis : outside.origin)
                axis *= outside.spacing / 2;
            assert(tour::gi::DdgiPageLayoutMatches(outside));
            assert(tour::gi::DdgiPageName(outside) ==
                   "c" + std::to_string(level) + "_2_-1_5.ddgipage");
        }
        coarse.spacing = 3.f;
        assert(!tour::gi::DdgiPageLayoutMatches(coarse));
        BakePageQueue queue;
        assert(queue.Register({1, 0, 0}));
        assert(queue.Register({1, 0, 0, 1}));
        assert(!queue.Register({1, 0, 0, 4}));
        assert(queue.Size() == 2);
        for (int i = 0; i < 2; ++i) {
            auto job = queue.Acquire({}, 1);
            assert(job && queue.Complete(*job, true));
        }
        queue.InvalidateRegion({57, 0, 0}, {57, 0, 0}, 14, 0, 2);
        auto dirty = queue.Acquire({}, 1);
        assert(dirty && dirty->key.cascade == 1 && queue.DirtyCount(1) == 1);
    }
    bad = h;
    bad.origin[1] = 0;
    assert(!tour::gi::DdgiPageLayoutMatches(bad));
    bad = h;
    --bad.distanceBytes;
    assert(!tour::gi::DdgiPageLayoutMatches(bad));
    bad = h;
    bad.offsetBytes = 4;
    assert(!tour::gi::DdgiPageLayoutMatches(bad));
    bad = h;
    bad.version = 3;
    assert(!tour::gi::DdgiPageLayoutMatches(bad));

    // A solar page shares geometry between all irradiance keys. Reject a
    // mismatched trace instead of silently publishing invalid visibility.
    tour::gi::SolarDdgiBake solar;
    std::vector<uint8_t> key(h.irradianceBytes), geometry(h.distanceBytes);
    assert(solar.Append(key, geometry));
    ++geometry.back();
    assert(!solar.Append(key, geometry));
    --geometry.back();
    ++key.back();
    assert(!solar.Append(key, geometry));
    --key.back();
    ++key[offsetof(Irradiance, valid)];
    assert(!solar.Append(key, geometry));
    --key[offsetof(Irradiance, valid)];
    assert(solar.key == 1);
    for (uint8_t k = 1; k < tour::gi::SolarKeyCount; ++k) {
        key[0] = k;
        assert(solar.Append(key, geometry));
    }
    assert(!solar.Append(key, geometry));
    h.version = BakePageHeader::kSolarVersion;
    assert(!tour::gi::DdgiPageLayoutMatches(h)); // single key is incomplete
    h.irradianceBytes = solar.irradiance.size();
    assert(tour::gi::DdgiPageLayoutMatches(h));
    TestPagePublication(h);
    assert(PackBakePage(h, solar.irradiance.data(), solar.distance.data(), nullptr, blob));
    assert(UnpackBakePage(blob.data(), blob.size(), out, oIr, oDist, oOff));
    assert(out.Solar() && oDist - oIr == static_cast<std::ptrdiff_t>(h.irradianceBytes));
    for (uint8_t k = 0; k < tour::gi::SolarKeyCount; ++k)
        assert(oIr[k * key.size()] == k);
    assert(!UnpackBakePage(blob.data(), blob.size() - 1, out, oIr, oDist, oOff));
    h.version = BakePageHeader::kVersion;
    assert(!tour::gi::DdgiPageLayoutMatches(h));

    // The pair changes at a shared endpoint. Check interpolation on each
    // side, including the rising/setting transition at the zenith.
    auto sample = [](float angle, float azimuth) {
        tour::daynight::Lighting light{};
        light.active = true;
        light.sun = {azimuth, angle};
        auto pair = tour::gi::SolarPair(light);
        return std::lerp(float(pair.a), float(pair.b), pair.weight);
    };
    for (float angle : tour::gi::SolarElevations) {
        for (float azimuth : {90.f, 270.f}) {
            const float a = sample(angle - .0001f, azimuth);
            const float b = sample(angle + .0001f, azimuth);
            assert(std::abs(a - b) < .001f);
        }
    }
    assert(sample(75.f, 90.f) == sample(75.f, 270.f));
    assert(sample(7.5f, 90.f) == 3.5f && sample(7.5f, 270.f) == 8.5f);
    return 0;
}
