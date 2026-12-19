// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/WorldFields/SurfaceCompression.h>
#include <Engine/WorldPartition/CloudCoverChannel.h>
#include <Engine/WorldPartition/NavMeshChannel.h>
#include <Engine/WorldPartition/WindChannel.h>
#include <iostream>
#include <limits>
#include <memory>
#include <vector>

namespace wc = tour::worldchannels;
namespace wp = tour::worldpartition;
int main() {
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::cout << (ok ? "PASS " : "FAIL ") << name << '\n';
        if (!ok)
            ++failures;
    };
    {
        using Wind = wc::WindChannel;
        wc::WorldChannels channels(17);
        wc::WindMap map;
        map.side = 2;
        map.gust = .4f;
        check(map.Sample(0, 0) == glm::vec2(0.f), "incomplete wind sample is calm");
        check(!map.Add(0.f, -1) && !map.Add(0.f, 33) &&
                  !map.Add(std::numeric_limits<float>::infinity(), 3.f) &&
                  !Wind::Install(channels, 0, 0, 100, map),
              "reject invalid or incomplete wind");
        check(map.Add(359, 16) && map.Add(1, 16) && map.Add(90, 32) && map.Add(270, 32) &&
                  !map.Add(0, 1) && map.velocity.size() * sizeof(wc::WindMap::Texel) == 8,
              "wind RG8 signed encoding");
        check(Wind::Install(channels, -50, -20, 100, map) &&
                  !Wind::Install(channels, -50, -20, 100, map),
              "install one wind per world");
        const auto* w = channels.Get<Wind>(Wind::Id);
        check(w && channels.Find("wind") == w && w->Descriptor().world == 17 &&
                  w->Descriptor().values == wc::ValueKind::Vector2,
              "discover horizontal wind");
        if (w) {
            const auto v = w->Velocity(0, -20);
            check(std::abs(v.x - 16.f) < .13f && std::abs(v.y) < .01f,
                  "heading wraps through east");
            check(glm::length(w->Velocity(0, 80)) < .001f && w->Velocity(-60, 100).y == 32.f &&
                      w->Velocity(55, 80).y == -32.f,
                  "opposite winds cancel and edge clamps");
            check(w->Velocity(0, -20, 1).x < v.x && w->Velocity(0, -20, 1).x >= v.x * .6f &&
                      w->Velocity(0, 80, 2) == glm::vec2(0.f),
                  "bounded gusts preserve calm");
        }
        channels.Unregister(Wind::Id);
        map.gust = 1.1f;
        check(!Wind::Install(channels, 0, 0, 1, map), "invalid gust");
    }
    {
        wc::WorldChannels channels(21, {.world = wc::Resolution::Half});
        wc::WindMap map;
        map.side = 5;
        for (int i = 0; i < 25; ++i)
            map.Add(0, float(i));
        using Wind = wc::WindChannel;
        check(Wind::Install(channels, 0, 0, 100, map) &&
                  channels.Get<Wind>(Wind::Id)->Map().side == 3,
              "wind inherits world resolution");
        channels.Unregister(Wind::Id);
        map.resolution = wc::Resolution::Quarter;
        check(Wind::Install(channels, 0, 0, 100, map) &&
                  channels.Get<Wind>(Wind::Id)->Map().side == 2 &&
                  std::abs(channels.Get<Wind>(Wind::Id)->Velocity(100, 100).x - 24.f) < .13f,
              "wind override preserves footprint and endpoints");
    }
    {
        wc::WorldChannels channels(17);
        wc::CloudCover map;
        using Clouds = wc::CloudCoverChannel;
        map.side = 2;
        map.coverage = {0, 255, 64, 128};
        check(Clouds::Install(channels, -40, -20, 80, map) &&
                  !Clouds::Install(channels, -40, -20, 80, map),
              "cloud coverage registers once per world");
        const auto* c = channels.Get<Clouds>(Clouds::Id);
        check(c && channels.Find("cloudCover") == c && c->Descriptor().world == 17 &&
                  c->Descriptor().streamLayer == wp::StreamLayer::Environment &&
                  c->Coverage(-40, -20) == 0 && c->Coverage(40, -20) == 1 &&
                  c->Coverage(-50, 90) == 64.f / 255.f &&
                  std::abs(c->Coverage(0, 20) - 447.f / 1020.f) < 1e-6f,
              "cloud samples clamp outside the map and interpolate in world XZ");
        channels.Unregister(Clouds::Id);
        map.upperY = map.lowerY;
        check(!Clouds::Install(channels, 0, 0, 80, map), "reject coincident cloud sheets");
        map.upperY += 100;
        map.coverage.pop_back();
        check(!Clouds::Install(channels, 0, 0, 80, map), "reject partial cloud maps");
    }
    {
        wc::WorldChannels channels(42);
        tour::SurfaceCompressionDesc terrain;
        terrain.tessellation = tour::SurfaceTessellation::Terrain;
        terrain.origin = {-462., 0., -5021.};
        terrain.width = 192;
        terrain.texels = 512;
        terrain.collision = true;
        check(!tour::SurfaceCompression::Create(channels, terrain),
              "terrain fields cannot register planar collision");
        terrain.collision = false;
        terrain.rotation = glm::angleAxis(.4f, glm::vec3(1, 0, 0));
        check(!tour::SurfaceCompression::Create(channels, terrain),
              "terrain fields must use world XZ");
        terrain.rotation = {1, 0, 0, 0};
        auto* field = tour::SurfaceCompression::Create(channels, terrain);
        check(field && field->StampAt({-366., 4110., -4925.}, 1.f, .2f) &&
                  field->Pending(0).count == 1 && glm::vec2(field->Contacts()[0]) == glm::vec2(96),
              "terrain fields use terrain material and ignore contact altitude");
    }
    {
        using Field = tour::SurfaceCompression;
        wc::WorldChannels registry(11, {.world = wc::Resolution::Half});
        tour::SurfaceCompressionDesc desc;
        desc.material = 0;
        desc.texels = 6;
        desc.origin = {1000000.0, 3.0, -1000000.0};
        desc.width = 3;
        auto* field = Field::Create(registry, desc);
        check(field && field->Descriptor().samplesPerAxis == 3 &&
                  registry.Find("surface.compression") == field,
              "compression resolves channel profile");
        if (!field)
            return 1;
        check(!Field::Create(registry, desc), "one compression overlay per world");
        const auto centre = glm::dvec2(desc.origin.x, desc.origin.z) + 1.5;
        check(!field->Stamp(centre, 0, .1f) && !field->Stamp(centre, 1, -1) &&
                  !field->Stamp(centre, 1, std::numeric_limits<float>::infinity()),
              "invalid contacts rejected");
        check(field->Stamp({0, 0}, 1, 1) && field->Contacts().empty(), "disjoint ignored");
        check(field->Stamp(centre, 1, .125f) && field->Stamp(centre, 1, .05f), "overlap");
        auto batch = field->Pending(0);
        check(batch.clear && batch.count == 2, "first publication clears");
        for (int z = 0; z < 3; ++z)
            for (int x = 0; x < 3; ++x)
                check(Field::ReferenceDepth({x + .5f, z + .5f}, 0, field->Contacts()) ==
                          (x == 1 && z == 1 ? .125f : 0.f),
                      "3x3 centre stamp");
        auto receipt = std::make_shared<bool>(false);
        field->TrackSubmission(batch, receipt);
        check(field->Stamp(centre, 1, .5f) && field->Pending(0).count == 3,
              "abandoned recording retains all stamps");
        *receipt = true;
        check(field->Pending(batch.epoch).count == 1 &&
                  Field::ReferenceDepth({1.5f, 1.5f}, .125f, field->Contacts()) == .25f,
              "cutoff retains subsequent stamps and clamps depth");
        auto old = std::make_shared<bool>(false);
        field->TrackSubmission(field->Pending(batch.epoch), old);
        field->Reset();
        *old = true;
        check(field->Stamp(centre, 1, .1f) && field->Pending(batch.epoch).clear &&
                  field->Pending(batch.epoch).count == 1,
              "reset invalidates the old prefix");
        batch = field->Pending(batch.epoch);
        field->TrackSubmission(batch, std::make_shared<bool>(true));
        check(!field->Pending(batch.epoch).Dirty(), "no work on a clean frame");
        check(!field->StampFootprint(centre, {}, false), "zero heading rejected");
        check(field->StampFootprint(centre, {0, 1}, true) && field->Contacts().size() == 16,
              "complete footprint");
        field->Reset();
        for (uint32_t i = 0; i < Field::MaxStamps; ++i) {
            if (i == Field::MaxStamps - 1)
                check(!field->StampFootprint(centre, {0, 1}, false) &&
                          field->Contacts().size() == i,
                      "no partial footprint on overflow");
            check(field->Stamp(centre, 1, .1f), "capacity");
        }
        check(!field->Stamp(centre, 1, .1f) && field->Rejected() == 2 &&
                  field->Contacts().size() == Field::MaxStamps,
              "overflow preserves queued contacts");
        check(registry.Unregister(Field::Id), "unregister compression");
        desc.texels = Field::MaxSide + 1;
        check(!Field::Create(registry, desc), "bounded surface size");
        desc.texels = 256;
        desc.resolution = wc::Resolution::Quarter;
        check(!Field::Create(registry, desc), "reject collapsed grid at a large float origin");
        desc.origin = {0, 0, std::numeric_limits<double>::quiet_NaN()};
        check(!Field::Create(registry, desc), "reject non-finite world origin");
        desc.origin = {0, 1.e8, 0};
        check(!Field::Create(registry, desc), "reject unrepresentable maximum depth");
        desc.origin = {};
        auto* quarter = Field::Create(registry, desc);
        check(quarter && quarter->Surface().texels == 64, "per-channel quarter resolution");
        if (quarter) {
            const glm::dvec2 heel(1, 1);
            check(quarter->StampFootprint(heel, {2, 0}, false), "normalize heading");
            auto contacts = quarter->Contacts();
            if (contacts.size() != 16)
                return 1;
            const float arch = Field::ReferenceDepth({1.07f, 1}, 0, contacts);
            const float toe = Field::ReferenceDepth({1.16f, 1}, 0, contacts);
            check(arch > 0 && toe > arch && Field::ReferenceDepth({1, 1.16f}, 0, contacts) == 0,
                  "rotated sole with a shallow arch");
            const float right = contacts[4].y;
            quarter->Reset();
            check(quarter->StampFootprint(heel, {1, 0}, true) && quarter->Contacts().size() == 16 &&
                      std::abs(quarter->Contacts()[4].y + right - 2.f) < 1.e-6f,
                  "left and right soles mirror about the travel direction");
        }
    }
    wc::WorldChannels channels(11);
    wc::ChannelDesc height{100,
                           11,
                           "terrain.height",
                           wc::Domain::Surface2D,
                           wc::ValueKind::Float32,
                           wp::StreamLayer::Terrain,
                           256.0,
                           3,
                           true};
    wc::ChannelDesc biome{200,
                          11,
                          "ecology.biome",
                          wc::Domain::Surface2D,
                          wc::ValueKind::UInt8,
                          wp::StreamLayer::Terrain,
                          64.0,
                          2,
                          true};
    check(!channels.Register(nullptr), "null channel rejected");
    auto wrong = height;
    wrong.world = 12;
    check(!channels.Register(std::make_unique<wc::HeightfieldChannel>(wrong)),
          "foreign world rejected");
    check(channels.Register(std::make_unique<wc::HeightfieldChannel>(height)), "height registered");
    check(!channels.Register(std::make_unique<wc::HeightfieldChannel>(height)),
          "duplicate ID rejected");
    auto dup = biome;
    dup.name = height.name;
    check(!channels.Register(std::make_unique<wc::BiomeChannel>(dup)), "duplicate name rejected");
    check(channels.Register(std::make_unique<wc::BiomeChannel>(biome)), "biome registered");
    check(channels.Count() == 2 && channels.Find("terrain.height") == channels.Find(100),
          "lookup by stable ID and name");
    check(channels.Get<wc::BiomeChannel>(100) == nullptr, "typed mismatch rejected");
    auto* h = channels.Get<wc::HeightfieldChannel>(100);
    auto* b = channels.Get<wc::BiomeChannel>(200);
    check(h && b, "typed lookup");
    if (h && b) {
        check(h->SetTile({-1, 0}, {1, 2, 3, 4, 5, 6, 7, 8, 9}), "height tile resident");
        check(!h->SetTile({0, 0}, {1}), "invalid tile sample count rejected");
        check(b->SetTile({-4, 0}, {4, 5, 6, 7}), "independent biome tile resident");
        auto lhs = h->At(-256.0, 0.0);
        auto rhs = h->At(-1.0, 0.0);
        check(lhs.status == wc::SampleStatus::Ready && lhs.value == 1,
              "negative cell floor at boundary");
        check(rhs.status == wc::SampleStatus::Ready && rhs.value == 2,
              "height sample at right edge");
        check(b->At(-256.0, 0.0).value == 4, "biome independent cell dimensions");
        check(h->At(10, 10).status == wc::SampleStatus::NotResident,
              "missing tile not height zero");
        check(h->SetSample({-1, 0}, 0, 0, 0.0f), "edit sample");
        check(h->At(-256.0, 0.0).status == wc::SampleStatus::Ready &&
                  h->At(-256.0, 0.0).value == 0.0f,
              "zero height is valid");
        check(h->Revision({-1, 0}) == 1, "dirty revision tracked");
        check(!h->SetSample({-1, 0}, 3, 0, 1.0f), "out-of-range edit rejected");
        check(h->EvictTile({-1, 0}) && h->Revision({-1, 0}) == 1, "eviction preserves revision");
        check(h->At(-256.0, 0.0).status == wc::SampleStatus::NotResident,
              "eviction removes resident sample");
    }
    check(channels.Unregister(100) && channels.Find(100) == nullptr &&
              channels.Find("terrain.height") == nullptr,
          "unregister clears both indexes");
    check(!channels.Unregister(100) && channels.Count() == 1, "unknown unregister no-op");
    wc::ResolutionProfile settings;
    settings.world = wc::Resolution::Half;
    settings.overrides[size_t(wc::Surface::Height)] = wc::Resolution::Full;
    wc::WorldChannels reduced(11, settings);
    auto sample = height;
    sample.samplesPerAxis = 65;
    check(reduced.SurfaceDescriptor(sample).samplesPerAxis == 65, "surface named override");
    sample.name = "custom.field";
    check(reduced.SurfaceDescriptor(sample).samplesPerAxis == 33 &&
              reduced.SurfaceDescriptor(sample, wc::Resolution::Quarter).samplesPerAxis == 17,
          "arbitrary surface inherits or overrides the world scale");
    using Nav = wc::NavMeshChannel;
    using Column = Nav::Column;
    for (auto scale : {wc::Resolution::Full, wc::Resolution::Half, wc::Resolution::Quarter}) {
        wc::ResolutionProfile profile;
        profile.overrides[size_t(wc::Surface::Navigation)] = scale;
        Nav patch(11, profile);
        const auto n = Nav::Cells / unsigned(scale);
        check(patch.Build(0, 0, [](double, double) { return Column{0}; }) &&
                  patch.Descriptor().samplesPerAxis == n + 1 &&
                  patch.Mesh().triangles.size() == size_t(n) * n * 2 &&
                  patch.Mesh().vertices.front().x == -32 && patch.Mesh().vertices.back().z == 32,
              "navigation scales independently at fixed footprint");
    }
    check(channels.Register(std::make_unique<Nav>(11)), "CPU navigation registered");
    auto* nav = channels.Get<Nav>(Nav::Id);
    check(nav && channels.Find("navigation.walkable") == nav &&
              nav->Descriptor().streamLayer == wp::StreamLayer::Navigation &&
              !nav->StreamProvider(),
          "CPU navigation lookup");
    if (nav) {
        const auto low = [](double x, double) { return Column{0, x < 0.5 ? 2.0 : 1.99}; };
        check(!Nav::Probe(low, 0, 0) && Nav::Probe(low, -0.01, 0),
              "2 m headroom over the full 1 m footprint");
        const auto step = [](double rise) {
            return [=](double x, double) { return Column{x > 0 ? rise : 0}; };
        };
        check(Nav::Probe(step(0.30), 0, 0) == 0.30 && !Nav::Probe(step(0.31), 0, 0),
              "separate 30 cm support probe");
        check(!Nav::Probe([](double x, double) { return Column{x > 0 ? 0.2 : 0, 2.1}; }, 0, 0),
              "body above highest support needs full clearance");
        check(!Nav::Probe(
                  [](double x, double z) -> std::optional<Column> {
                      if (x > 0.3 && z > 0.3)
                          return std::nullopt;
                      return Column{0};
                  },
                  0,
                  0),
              "diagonal footprint rejects missing ground");
        // A strip of unavailable ground splits the patch, except at one end.
        auto ground = [](double x, double z) -> std::optional<Column> {
            if (std::abs(x + 64) < 1 && z < 5)
                return std::nullopt;
            return Column{0.1 * z};
        };
        std::vector<tour::NavPoint> route;
        const tour::NavPoint from{-71, -50, 0}, to{-57, 50, 0};
        check(nav->Build(-64, 0, ground) && nav->FindPath(from, to, route) && route.size() > 2 &&
                  std::abs(route.front().y - 0.05) < 1e-6 &&
                  std::any_of(route.begin(), route.end(), [](auto p) { return p.z >= 5; }),
              "nav route projects to dry support and detours around water");
        check(!nav->FindPath({-64, 0, 0}, to, route) && route.empty(),
              "off-mesh query clears old path");
        check(nav->Build(-64,
                         0,
                         [](double x, double) {
                             return Column{0, std::abs(x + 64) < 0.2 ? 1.9 : 10.0};
                         }) &&
                  !nav->FindPath(from, to, route),
              "low ceiling disconnects mesh");
        check(!nav->Build(0, 0, [](double x, double) { return Column{x}; }) &&
                  nav->Mesh().triangles.empty(),
              "steep rebuild drops previous patch");
    }
    std::cout << failures << " failures\n";
    return failures ? 1 : 0;
}
