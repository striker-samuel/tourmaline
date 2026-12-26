// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/WorldPartition/NavMeshChannel.h>
#include <iostream>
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
    {
        wc::WorldChannels existing(11), staged(11);
        existing.Register(std::make_unique<wc::HeightfieldChannel>(height));
        staged.Register(std::make_unique<wc::BiomeChannel>(dup));
        auto* prior = existing.Find(height.id);
        check(!existing.Adopt(staged) && staged.Count() == 1 && existing.Count() == 1,
              "failed channel set adoption preserves both registries");
        staged.Unregister(dup.id);
        staged.Register(std::make_unique<wc::BiomeChannel>(biome));
        auto* added = staged.Find(biome.id);
        check(existing.Adopt(staged) && !staged.Count() && existing.Count() == 2 &&
                  existing.Find(height.id) == prior && existing.Find(biome.name) == added,
              "stage world effects without replacing existing providers");
    }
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
