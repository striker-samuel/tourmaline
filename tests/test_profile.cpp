// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// CPU-side tests for the frame-time histogram and compact GPU trace.
// The trace exercises Dear ImGui draw data without a renderer or GPU.
//
// What it pins down:
//   1. disabled: RecordFrameTime records nothing (the zero-cost path —
//      one compare-and-return).
//   2. enable: fresh history; recorded frames land in the right 0.5 ms
//      buckets; avg/max/percentiles follow the bucket-midpoint estimate.
//   3. gaps: >= 1 s deltas (startup/loading) are dropped, not spiked.
//   4. ring: past 1024 frames the oldest contribution retires (count
//      caps, avg tracks the last 1024 only).
//   5. re-enable: the history resets (stale buckets never leak in).

#include <Engine/Profile/gpu_trace.h>
#include <Engine/Profile/profile.h>
#include <Engine/RHI/swapchain.h>

#include <cmath>
#include <imgui.h>
#include <iostream>
#include <limits>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    ++g_checks;
    if (cond) {
        std::cout << "PASS " << name << "\n";
    } else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

constexpr size_t kRing = 1024; // mirror of the engine's ring (profile.cpp)

using Trace = tour::profiler::GpuTrace;
constexpr int Newest = Trace::Capacity - 1;

void TestGpuTracePasses() {
    Trace trace;
    trace.ToggleFreeze();
    Check(!trace.Held(), "trace.empty");
    const smvk::GpuPassTiming passes[] = {{"Main", 4, true},
                                          {"Main", .5, true},
                                          {"MainDepth", 10, true},
                                          {"ShadowCascade0Batch1", 1, true},
                                          {"EvsmBlurV", .5, true},
                                          {"PointShadow0F3", .125, true},
                                          {"SunContactShadows", .25, true},
                                          {"SSR", 2, true},
                                          {"SSRBlur", .5, true},
                                          {"PlanarReflectionCapture", 1, true},
                                          {"VolumetricShadowSPD", .25, true},
                                          {"Volumetric", 1, true},
                                          {"VolumetricComposite", .5, true},
                                          {"Volumetric", 77, false},
                                          {"SSR", std::numeric_limits<double>::quiet_NaN(), true},
                                          {"Main", -1, true}};
    trace.Push({8, passes});
    const auto& s = trace.At(Newest);
    Check(s[Trace::Frame] == 8 && s[Trace::Main] == 4.5f, "trace.independent-frame-and-main");
    Check(s[Trace::Shadows] == 1.875f && s[Trace::Reflections] == 3.5f &&
              s[Trace::Volumetrics] == 1.75f,
          "trace.pass-families");
    Check(s[Trace::Depth] == 10 && trace.SelectedPasses().size() == 13,
          "trace.retain-repeats-skip-invalid");
    const smvk::GpuPassTiming partial[] = {{"Main", 0, true}, {"SSR", 1, false}};
    trace.Push({7, partial});
    Check(trace.At(Newest)[Trace::Main] == 0 && trace.At(Newest)[Trace::Reflections] < 0 &&
              trace.At(Newest)[Trace::Shadows] < 0,
          "trace.zero-distinct-from-missing");
    trace.Push({});
    Check(trace.At(Newest)[Trace::Frame] < 0 && trace.At(Newest)[Trace::Main] < 0,
          "trace.no-stale-timings");
    trace.HoldPeak();
    Check(trace.Held() && trace.Index() == Newest - 2, "trace.peak-skips-gaps");
    trace.ToggleFreeze();
    const smvk::GpuPassTiming island[] = {{"TerrainDepth", 1, true},
                                          {"PlacementMaskZ", .5, true},
                                          {"PlacementDepth", 1, true},
                                          {"GpuSceneTaskTemporalSeed", 3, true},
                                          {"GpuSceneTaskMeshDepth", .5, true},
                                          {"TerrainHiz", .25, true},
                                          {"GpuScenePackSeed", .125, true},
                                          {"GpuScenePackRemainder", .125, true},
                                          {"GpuScenePackVisible", .25, true},
                                          {"MotionCameraSeed", .25, true},
                                          {"MotionVectors", 2, true},
                                          {"DDGITrace", .5, true},
                                          {"GodraysFilter", .125, true}};
    trace.Push({10, island});
    const auto& view = trace.At(Newest);
    Check(view[Trace::Depth] == 3.5f && view[Trace::TerrainDepth] == 1.f &&
              view[Trace::PlacementDepth] == 1.5f && view[Trace::Culling] == .75f &&
              view[Trace::Motion] == 2.25f && view[Trace::GI] == .5f &&
              view[Trace::Post] == .125f && view[Trace::Other] < 0.f,
          "trace.island-pass-families");
}

void TestGpuTraceDetails() {
    Trace trace;
    smvk::GpuPassTiming passes[] = {{"GpuSceneTaskMeshDepth", 2, true},
                                    {"ForwardPlusCull", 1, true},
                                    {"GfxHizSpd", .5, true},
                                    {"SsgiHzb", .25, true},
                                    {"BloomDown0", .5, true},
                                    {"PlacementShadowCull", .125, true},
                                    {"Custom", 3, true},
                                    {"Custom", 1, true}};
    trace.Push({6, passes});
    passes[0].name = "reused";
    const auto& s = trace.At(Newest);
    Check(s[Trace::Depth] == 2 && s[Trace::Culling] == 1.5f && s[Trace::GI] == .25f &&
              s[Trace::Post] == .5f && s[Trace::Shadows] == .125f && s[Trace::Other] == 4,
          "trace.exclusive-categories-and-measured-other");
    trace.Push({});
    trace.HoldPeak();
    for (int i = 0; i < Trace::Capacity; ++i)
        trace.Push({});
    const auto rows = trace.SelectedPasses();
    Check(rows.size() == 8 && rows.front().name == "GpuSceneTaskMeshDepth" &&
              rows.back().lane == Trace::Other && rows.back().ms == 1,
          "trace.peak-owns-pass-names-after-wrap");
    trace.Select(Newest);
    Check(trace.SelectedPasses().empty(), "trace.scrub-to-gap");
    trace.ToggleFreeze();
    Check(trace.SelectedPasses().empty() && trace.At(Newest)[Trace::Other] < 0,
          "trace.clear-reused-slot");
}

void TestGroupedPasses() {
    Trace trace;
    const smvk::GpuPassTiming passes[] = {{"SSR", .006, true},
                                          {"SSRBlur", .01, true},
                                          {"SSR", .006, true},
                                          {"Main", .02, true},
                                          {"SSR", 1, false}};
    trace.Push({1, passes});
    const auto rows = trace.GroupedPasses(false);
    Check(rows.size() == 3 && rows[0].name == "SSR" && rows[0].lane == Trace::Reflections &&
              std::abs(rows[0].ms - .012) < 1e-9 && rows[1].name == "SSRBlur" &&
              rows[2].name == "Main",
          "trace.group-before-rounding-in-first-seen-order");
    const auto sorted = trace.GroupedPasses(true);
    Check(sorted.size() == 3 && sorted[0].name == "Main" && sorted[1].name == "SSR" &&
              sorted[2].name == "SSRBlur",
          "trace.sort-by-unrounded-total");
}

void TestGpuTraceFreeze() {
    Trace trace;
    trace.Push({18, {}});
    trace.Push({7, {}});
    trace.ToggleFreeze();
    for (int i = 0; i <= Trace::Capacity; ++i)
        trace.Push({double(i), {}});
    Check(trace.Held() && trace.At(trace.Index())[Trace::Frame] == 7 &&
              trace.At(Newest - 1)[Trace::Frame] == 18,
          "trace.held-snapshot-survives-wrap");
    trace.Select(-1);
    Check(trace.Index() == Newest - 1, "trace.scrub-clamp-to-oldest");
    trace.ToggleFreeze();
    Check(!trace.Held() && trace.At(0)[Trace::Frame] == 1 &&
              trace.At(Newest)[Trace::Frame] == Trace::Capacity,
          "trace.resume-with-current-history");
}

void TestGpuTraceUi() {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1024, 600};
    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    Trace trace;
    const smvk::GpuPassTiming passes[] = {{"Main", .18, true}, {"SSR", .04, true}};
    trace.Push({19, passes});
    trace.Push({8, passes});
    const auto draw = [&](bool interactive) {
        ImGui::NewFrame();
        trace.Draw(interactive);
        ImGui::Render();
    };
    draw(false);
    Check(ImGui::GetDrawData()->TotalVtxCount > 0, "trace.draw-live");
    draw(true);
    const auto click = [&](float x, float y) {
        io.AddMousePosEvent(x, y);
        draw(true);
        io.AddMouseButtonEvent(0, true);
        draw(true);
        io.AddMouseButtonEvent(0, false);
        draw(true);
    };
    // At default DPI the panel ends 10 px from the bottom left corner.
    click(272, 574);
    Check(trace.Held() && trace.Index() == Newest - 1, "trace.peak-button");
    click(321, 574);
    Check(!trace.Held(), "trace.live-button");
    click(246, 500);
    Check(trace.Held() && trace.Index() == Newest - 1, "trace.scrub");
    const int compactVertices = ImGui::GetDrawData()->TotalVtxCount;
    click(216, 574);
    draw(true);
    Check(ImGui::GetDrawData()->TotalVtxCount > compactVertices, "trace.draw-pass-list");
    ImGui::DestroyContext();
}

void TestDisabledRecordsNothing() {
    tour::profiler::SetFrameHistogramEnabled(false);
    tour::profiler::RecordFrameTime(8.0);
    tour::profiler::RecordFrameTime(9.0);
    const tour::profiler::FrameHistogramData d = tour::profiler::GetFrameHistogramData();
    Check(d.count == 0 && d.avgMs == 0.0, "profile.hist.disabled-records-nothing");
}

void TestEnableResetsAndRecords() {
    tour::profiler::SetFrameHistogramEnabled(true);
    tour::profiler::FrameHistogramData d = tour::profiler::GetFrameHistogramData();
    Check(d.count == 0, "profile.hist.enable-fresh");
    for (int i = 0; i < 100; ++i)
        tour::profiler::RecordFrameTime(1.0); // bucket 2 [1.0,1.5), mid 1.25
    for (int i = 0; i < 5; ++i)
        tour::profiler::RecordFrameTime(10.0); // bucket 20, mid 10.25
    tour::profiler::RecordFrameTime(2.0);      // bucket 4, mid 2.25 — the max
    d = tour::profiler::GetFrameHistogramData();
    Check(d.count == 106, "profile.hist.count");
    Check(d.buckets[2] == 100 && d.buckets[20] == 5 && d.buckets[4] == 1, "profile.hist.buckets");
    const double avg = (100 * 1.0 + 5 * 10.0 + 2.0) / 106.0;
    Check(std::abs(d.avgMs - avg) < 1e-9, "profile.hist.avg");
    Check(d.maxMs == 10.0, "profile.hist.max");
    // p50 sits in the 100-frame majority (bucket 2, midpoint 1.25); the
    // 95th of 106 frames is the single 2.0 ms one (bucket 4, mid 2.25);
    // p99 sits in the 10 ms tail (bucket 20, midpoint 10.25).
    Check(d.p50Ms == 1.25, "profile.hist.p50");
    Check(d.p95Ms == 2.25 && d.p99Ms == 10.25, "profile.hist.p95-p99");
    // Bucket sum equals the frame count (nothing double-counted).
    size_t sum = 0;
    for (size_t b = 0; b < tour::profiler::FrameHistogramData::kBucketCount; ++b)
        sum += d.buckets[b];
    Check(sum == d.count, "profile.hist.bucket-sum");
}

void TestOverflowAndGaps() {
    // Fresh history: SetFrameHistogramEnabled(true) only resets on the
    // false -> true transition (idempotent otherwise) — cycle it.
    tour::profiler::SetFrameHistogramEnabled(false);
    tour::profiler::SetFrameHistogramEnabled(true);
    tour::profiler::RecordFrameTime(1000.0); // >= 1 s: dropped (a gap)
    tour::profiler::RecordFrameTime(2000.0);
    tour::profiler::RecordFrameTime(-1.0); // non-positive: dropped
    tour::profiler::RecordFrameTime(64.0); // >= 16 ms: overflow bucket
    tour::profiler::RecordFrameTime(4.0);
    const tour::profiler::FrameHistogramData d = tour::profiler::GetFrameHistogramData();
    Check(d.count == 2, "profile.hist.gaps-dropped");
    Check(d.buckets[tour::profiler::FrameHistogramData::kBucketCount - 1] == 1,
          "profile.hist.overflow-bucket");
    Check(d.maxMs == 64.0, "profile.hist.overflow-max");
    Check(d.p50Ms == 4.25 && d.p99Ms == 16.0, "profile.hist.overflow-percentiles");
}

void TestRingEviction() {
    // Fresh history (idempotent Set — cycle false -> true to reset).
    tour::profiler::SetFrameHistogramEnabled(false);
    tour::profiler::SetFrameHistogramEnabled(true);
    for (int i = 0; i < kRing; ++i)
        tour::profiler::RecordFrameTime(1.0); // bucket 2, mid 1.25
    // Push 512 frames of 3.0 ms (bucket 6): the oldest 512 x 1.0 ms retire.
    for (int i = 0; i < 512; ++i)
        tour::profiler::RecordFrameTime(3.0);
    const tour::profiler::FrameHistogramData d = tour::profiler::GetFrameHistogramData();
    Check(d.count == kRing, "profile.hist.ring-capped");
    Check(d.buckets[2] == 512 && d.buckets[6] == 512, "profile.hist.ring-eviction-buckets");
    const double avg = (512 * 1.0 + 512 * 3.0) / double(kRing);
    Check(std::abs(d.avgMs - avg) < 1e-9, "profile.hist.ring-avg");
    Check(d.p50Ms == 1.25 || d.p50Ms == 3.25, "profile.hist.ring-p50");
}

void TestReEnableResets() {
    tour::profiler::SetFrameHistogramEnabled(true);
    for (int i = 0; i < 50; ++i)
        tour::profiler::RecordFrameTime(2.0);
    tour::profiler::SetFrameHistogramEnabled(false);
    tour::profiler::SetFrameHistogramEnabled(true);
    const tour::profiler::FrameHistogramData d = tour::profiler::GetFrameHistogramData();
    Check(d.count == 0 && d.maxMs == 0.0, "profile.hist.reenable-fresh");
    // Leave disabled for the next suite user (the zero-cost default).
    tour::profiler::SetFrameHistogramEnabled(false);
}

} // namespace

int main() {
    TestDisabledRecordsNothing();
    TestEnableResetsAndRecords();
    TestOverflowAndGaps();
    TestRingEviction();
    TestReEnableResets();
    TestGpuTracePasses();
    TestGpuTraceDetails();
    TestGroupedPasses();
    TestGpuTraceFreeze();
    TestGpuTraceUi();
    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
