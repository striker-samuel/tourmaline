// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_editor_tests: headless tests for the placement graph editor
// model (editor/src/editor_placement.cpp — engine-only TU, no ImGui).
// Covers: scaffold validity, compile, serialize round-trip, link rules,
// cycle detection, error cases, eval sanity, undo/redo.
//
// Hand-rolled runner (repo convention): PASS/FAIL lines, nonzero exit.

#include <cmath>
#include <iostream>
#include <string>

#include "editor_commands.h"
#include "editor_placement.h"
#include "editor_ray_placement.h"
#include "editor_surface_brush.h"
#include <Engine/Audio/placement_mix.h>
#include <Engine/Placement/placement_audio_runtime.h>
#include <glm/gtc/matrix_transform.hpp>

namespace {
int g_failures = 0;
int g_checks = 0;
void Check(bool cond, const char* name) {
    ++g_checks;
    if (cond)
        std::cout << "PASS " << name << "\n";
    else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}
using namespace editor::placement;
using namespace tour;
} // namespace

void TestPlacementAudio() {
    EditorDoc ed;
    const auto graph = ed.addGraph("Wetland");
    Check(ed.attachAudio(false, "content/audio/bird.wav") &&
              ed.attachAudio(true, "content/audio/reed bed.wav"),
          "audio.attach");
    auto c = CompileGraph(*ed.current(), graph);
    Check(c.ok && c.audioOutputs.size() == 2 && c.hasLayer && c.gpuOk, "audio.graph-dual-outputs");
    if (!c.ok || c.audioOutputs.size() != 2)
        return;
    PNode back;
    auto& bed = *ed.current()->find(c.audioOutputs[1].node);
    Check(ParseNode(SerializeNode(bed), back) &&
              GetAttrS(back, "sound") == "content/audio/reed bed.wav",
          "audio.dg-roundtrip");
    WriteKnob(bed, "inner", 80.f);
    Check(!CompileGraph(*ed.current(), graph).ok, "audio.radius-order");
    WriteKnob(bed, "inner", 10.f);
    WriteKnob(bed, "prototype", 99);
    Check(!CompileGraph(*ed.current(), graph).ok, "audio.row-bounds");
    WriteKnob(bed, "prototype", 1);
    WriteKnob(bed, "offset", 3.f);
    WriteKnob(bed, "limit", 9);
    c = CompileGraph(*ed.current(), graph);
    PlacementSystem::LayerBinding layer;
    layer.program = c.program;
    layer.grid = &c.grid;
    layer.config = c.config;
    layer.prototypes = c.prototypes;
    AudioTileInput tile{};
    std::vector<PlacedSound> outputs;
    std::string packed;
    std::vector<glm::vec3> resolved, repeated;
    auto testDomain = [&](const char* name, size_t count) {
        outputs.clear();
        Check(CompilePlacementAudio(graph, layer, {&tile, 1}, c.audioOutputs, outputs) &&
                  outputs.size() == 2 && PackPlacementAudio(outputs[0].program, packed) &&
                  ResolvePlacementAudio(packed, resolved) && resolved.size() == count,
              name);
    };
    testDomain("audio.runtime-grid", 32);
    if (outputs.size() != 2)
        return;
    Check(ResolvePlacementAudio(packed, repeated) && repeated == resolved,
          "audio.deterministic-runtime");
    const auto reference = EvaluateTile(layer, {}, nullptr);
    Check(PackPlacementAudio(outputs[1].program, packed) &&
              ResolvePlacementAudio(packed, resolved) && resolved.size() == 9 &&
              std::all_of(resolved.begin(),
                          resolved.end(),
                          [&](auto v) {
                              return std::any_of(reference.begin(), reference.end(), [&](auto& p) {
                                  return p.prototypeId == 1 && p.position + glm::vec3(0, 3, 0) == v;
                              });
                          }),
          "audio.layer-prototype-budget-and-offset");
    const auto before = resolved;
    if (!packed.empty())
        packed.pop_back();
    Check(!ResolvePlacementAudio(packed, resolved) && before == resolved &&
              !PackPlacementAudio("zzzzzzzzzz", packed),
          "audio.reject-corrupt-program");
    std::vector<PlacedSound> full(MaxPlacedSounds);
    Check(!CompilePlacementAudio(graph, layer, {&tile, 1}, c.audioOutputs, full) &&
              full.size() == MaxPlacedSounds,
          "audio.layer-limit-atomic");
    layer.program.instrs = {OpConst(1)};
    layer.program.acceptIndex = 0;
    layer.config = {};
    PlacementPointCloudData cloud;
    cloud.positions = {{1, 2, 3}, {4, 5, 6}};
    layer.domainKind = DomainKind::PointCloud;
    layer.pointCloud = &cloud;
    layer.config.candidatesPerTile = 2;
    testDomain("audio.painted-cloud", 2);
    PlacementMeshData surface;
    surface.positions = {{0, 0, 0}, {0, 0, 1}, {1, 0, 1}};
    surface.indices = {0, 1, 2};
    layer.mesh = &surface;
    layer.domainKind = DomainKind::MeshSurface;
    testDomain("audio.mesh", 2);
    HeightfieldData field{2, 2, {}, {1, 1}, {1, 2, 3, 4}};
    tile.terrain = {&field, {0, 0}, {1, 1}};
    layer.domainKind = DomainKind::Heightfield;
    EcotopeMaskData mask{2, 2, 1, {}, {1, 1}, {0, 0, 0, 0}};
    tile.mask = &mask;
    layer.program.instrs.front().op = FieldOp::EcotopeMask;
    layer.program.instrs.front().params[0] = 0;
    testDomain("audio.silent-mask", 0);
    mask.weights.assign(4, 1);
    testDomain("audio.painted-terrain", 2);
    tile.tile.x = 2;
    AudioTileInput adjacent[] = {tile, tile};
    adjacent[1].tile.x = 3;
    layer.config.minSpacing = 10;
    outputs.clear();
    Check(CompilePlacementAudio(graph, layer, adjacent, c.audioOutputs, outputs) &&
              PackPlacementAudio(outputs[0].program, packed) &&
              ResolvePlacementAudio(packed, resolved) && resolved.size() == 1,
          "audio.cross-cell-spacing");
    Check(ed.undo() && CompileGraph(*ed.current(), graph).audioOutputs.size() == 1 && ed.redo() &&
              CompileGraph(*ed.current(), graph).audioOutputs.size() == 2,
          "audio.output-history");
    PlacementMix mix;
    auto add = [&](uint32_t id, bool spatial, float x) {
        mix.consider(1, id, spatial, {x, 0, 0}, {1, 0, 0}, .6f, 2, 12);
    };
    add(1, false, 12);
    add(2, true, 17);
    Check(!mix.count, "audio.out-of-range");
    add(1, false, 7);
    add(2, false, 8);
    Check(mix.count == 1 && mix.entries[0].gain == .3f && mix.entries[0].pan == 0,
          "audio.bed-max-fade");
    add(3, false, 0);
    add(4, true, -2);
    add(5, true, 2);
    Check(mix.count == 3 && mix.entries[0].gain == .6f && mix.entries[1].pan == -1 &&
              mix.entries[2].pan == 1,
          "audio.bed-coalesces-points-pan");
    for (unsigned i = 10; i < 500; ++i)
        add(i, true, 6);
    mix.normalize();
    float energy = 0;
    for (const auto& entry : mix.entries)
        energy += entry.gain * entry.gain;
    Check(mix.count == PlacementMix::Capacity && std::abs(energy - 1) < .00001f,
          "audio.fixed-mix-budget");
}

void TestScaffoldCompiles() {
    Check(MatchesNodeSearch(NodeKind::Slope, "Slope", "sLoPe field") &&
              MatchesNodeSearch(NodeKind::RayWorld, "RT world", "RT wOr") &&
              MatchesNodeSearch(NodeKind::Mul, "mul", "multiply") &&
              MatchesNodeSearch(NodeKind::Density, "Density", "") &&
              !MatchesNodeSearch(NodeKind::Noise, "Noise", "noise terrain"),
          "pe.palette.label-category-alias");
    GraphDoc doc;
    BuildDefaultGraph(doc);
    Check(doc.nodes.size() == 7, "pe.scaffold.node-count");
    CompileResult cr = CompileGraph(doc, 1);
    Check(cr.ok, "pe.scaffold.compiles");
    if (!cr.ok)
        std::cout << "  err: " << cr.error << "\n";
    Check(cr.program.valid(), "pe.scaffold.program-valid");
    Check(cr.gpuOk, "pe.scaffold.gpu-ok");
    Check(cr.prototypes.size() == 2, "pe.scaffold.two-protos");
    const auto mask = doc.addNode(NodeKind::EcotopeMask, 0, 0);
    const auto disconnected = CompileGraph(doc, 1);
    Check(disconnected.ok && !disconnected.usesPaintMask, "pe.mask.disconnected");
    for (auto& [id, link] : doc.links) {
        if (link.toPin == "density" && doc.find(link.to)->kind == NodeKind::Accept)
            link.from = mask;
    }
    const auto connected = CompileGraph(doc, 1);
    Check(connected.ok && connected.usesPaintMask, "pe.mask.reachable");
    // Default program at a flat sample: Density 0.5 x scale 1.
    ::tour::DomainSample s;
    s.p = glm::vec3(0, 0, 0);
    s.n = glm::vec3(0, 1, 0);
    std::vector<float> v = ::tour::EvaluateProgram(cr.program, s);
    Check(std::abs(v[cr.program.acceptIndex] - 0.5f) < 1e-5f, "pe.scaffold.density-half");
}

void TestRayOutputs() {
    EditorDoc editorDoc;
    Check(editorDoc.openRayGraph() && !editorDoc.openRayGraph() && editorDoc.graphs.size() == 1,
          "pe.rt.author-once");
    const auto [id, output] = editorDoc.firstRayOutput();
    Check(id && output && editorDoc.selected == int(output), "pe.rt.select-output");
    Check(editorDoc.editRayBundle(output, "stone_2") == KnobEdit::Changed &&
              editorDoc.editRayBundle(output, "../invalid") == KnobEdit::Invalid &&
              editorDoc.editRayBundle(output, "COM1") == KnobEdit::Invalid &&
              editorDoc.editRayBundle(output, "stone_2") == KnobEdit::Unchanged,
          "pe.rt.project-bundle");
    Check(editorDoc.editKnob(output, "density", .625f) == KnobEdit::Changed &&
              editorDoc.editKnob(output, "tileLimit", 5) == KnobEdit::Changed &&
              editorDoc.editKnob(output, "representation", 2) == KnobEdit::Changed &&
              editorDoc.undo() && !CompileRayPlan(editorDoc.graphs).measured && editorDoc.redo(),
          "pe.rt.typed-history");
    GraphDoc graph;
    Check(ParseGraph(SerializeGraph(*editorDoc.current()), graph) &&
              graph.nodes == editorDoc.current()->nodes &&
              graph.links == editorDoc.current()->links,
          "pe.rt.serialized-typed-output");
    auto compiled = CompileGraph(graph, id);
    Check(compiled.ok && !compiled.hasLayer && !compiled.gpuOk && compiled.rayOutputs.size() == 1 &&
              compiled.rayOutputs.front().crown && compiled.rayOutputs.front().tileLimit == 5 &&
              compiled.rayOutputs.front().bundle == "stone_2" &&
              compiled.rayOutputs.front().density == .625f &&
              CompileRayPlan(editorDoc.graphs).measured,
          "pe.rt.canopy-bake-only");
    Check(!CompileRayPlan({{1, graph}, {2, graph}}).error.empty(), "pe.rt.no-double-canopy");
    editorDoc.rememberRayInputs();
    Check(editorDoc.moveNode(output, {42, 42}, true) && !editorDoc.rayInputsChanged(),
          "pe.rt.canvas-keeps-bake");
    Check(editorDoc.editKnob(output, "density", 0.f) == KnobEdit::Changed &&
              editorDoc.rayInputsChanged() && editorDoc.undo() && !editorDoc.rayInputsChanged() &&
              editorDoc.redo() && editorDoc.rayInputsChanged() && editorDoc.undo(),
          "pe.rt.zero-undo-redo");
    Check(editorDoc.editKnob(output, "representation", 0) == KnobEdit::Changed &&
              editorDoc.rayInputsChanged() && editorDoc.undo() && !editorDoc.rayInputsChanged(),
          "pe.rt.disabled-pending");
    editorDoc.current()->removeNode(output);
    Check(editorDoc.rayInputsChanged(), "pe.rt.removed-pending");
    editorDoc.graphs[id] = graph;
    editorDoc.forgetRayInputs();
    Check(!editorDoc.rayInputsKnown() && editorDoc.rayInputsChanged(), "pe.rt.external-unverified");
    auto second = graph;
    WriteKnob(*graph.find(output), "prototype", 0);
    WriteKnob(*second.find(output), "prototype", 1);
    Check(CompileRayPlan({{1, graph}, {2, second}}).error.empty(), "pe.rt.per-species");
    PNode parsed;
    Check(!ParseNode("n placement.rtWorld density=nan", parsed) &&
              !ParseNode("n placement.rtWorld tileLimit=1.5", parsed) &&
              !ParseNode("n placement.rtWorld representation=3", parsed),
          "pe.rt.reject-invalid");
    graph.links.clear();
    Check(!CompileGraph(graph, id).ok, "pe.rt.require-source");
    WriteKnob(*graph.find(output), "representation", 0);
    Check(CompileGraph(graph, id).ok && CompileRayPlan({{id, graph}}).graphs.empty(),
          "pe.rt.off-excludes-samples");
    BuildDefaultGraph(graph);
    const auto original = CompileGraph(graph, id);
    const auto sink = graph.addNode(NodeKind::RayWorld, 0, 0);
    for (const auto& [node, data] : graph.nodes) {
        if (data.kind == NodeKind::Layer)
            Check(graph.addLink(node, "instances", sink, "source") != 0, "pe.rt.layer-link");
    }
    WriteKnob(*graph.find(sink), "density", .05f);
    editorDoc.graphs[id] = graph;
    editorDoc.appendPaint(PaintStamp{1, 2, 1, .9f});
    editorDoc.finishPaint(false);
    editorDoc.rememberRayInputs();
    editorDoc.appendPaint(PaintStamp{2, 2, 1, .9f});
    Check(editorDoc.rayInputsChanged() && editorDoc.finishPaint(true) &&
              !editorDoc.rayInputsChanged(),
          "pe.rt.cancel-restores-paint");
    compiled = CompileGraph(graph, id);
    Check(compiled.ok && compiled.gpuOk && compiled.hasLayer && compiled.rayOutputs.size() == 1 &&
              compiled.config.densityScale == original.config.densityScale &&
              compiled.program.acceptIndex == original.program.acceptIndex &&
              compiled.program.graphSeed == original.program.graphSeed &&
              compiled.program.instrs.size() == original.program.instrs.size(),
          "pe.rt.raster-unaffected");
    WriteKnob(*graph.find(sink), "prototype", 99);
    Check(!CompileGraph(graph, id).ok, "pe.rt.invalid-prototype");
    graph.links.erase(graph.inputLink(sink, "source")->id);
    const auto field = graph.addNode(NodeKind::Density, 0, 0);
    const auto cloud = graph.addNode(NodeKind::Clouds, 0, 0);
    Check(!graph.addLink(field, "out", sink, "source") &&
              graph.addLink(cloud, "instances", sink, "source") && CompileGraph(graph, id).ok,
          "pe.rt.typed-source");
}

void TestRayBake() {
    namespace hulls = tour::ray_hulls;
    const hulls::Plan plan{1, 0, 0, 0, 1};
    RayOutput rule{2, NodeKind::Layer, RayShape::Bounds, true, -1, .7f, 4, .5f};
    RayPrototype bounds{{-.5f, 0, -.5f}, {.5f, 8, .5f}, nullptr, 0};
    auto bakeOrder = [&](bool reverse) {
        RaySelection filter{rule, plan};
        for (int j = 0; j < 256; ++j) {
            const auto i = reverse ? 255 - j : j;
            RenderInstance inst;
            inst.position = {float(i) * .25f - 32.f, 2, 8};
            inst.stableLow = uint32_t(i);
            if (!filter.consider(inst, bounds))
                Check(false, "pe.rt.selection");
        }
        Check(filter.eligible == 256 && filter.kept == 8, "pe.rt.cap-per-root-tile");
        hulls::Bake bake;
        editor::crowns::Projector projector;
        std::vector<uint8_t> bytes;
        const std::string palette[] = {"tree"};
        Check(filter.emit(bake, projector) && bake.stats.stamps == 8 &&
                  bake.entries.front().s.bottom == 6 && bake.entries.front().s.top == 10 &&
                  bake.Build(plan.lod, plan.openings) && !bake.stats.lower && bake.stats.upper &&
                  hulls::Encode(bake, plan, palette, bytes),
              "pe.rt.trim-once-and-encode");
        return bytes;
    };
    auto bytes = bakeOrder(true);
    hulls::Asset result;
    Check(bytes == bakeOrder(false) && hulls::Decode(bytes, result) && result.stats.stamps == 8,
          "pe.rt.stable-order-and-decode");
    rule.shape = RayShape::Isosurface;
    rule.crown = false;
    rule.density = 1;
    editor::crowns::Shape shape{{{0, 0, 1, 3, 1}}, 1};
    RenderInstance inst;
    inst.position = {5, 0, 5};
    inst.scale = {2, 3, 1};
    RaySelection missing{rule, plan};
    hulls::Bake bake;
    editor::crowns::Projector projector;
    Check(missing.consider(inst, bounds) && !missing.emit(bake, projector) && bake.entries.empty(),
          "pe.rt.no-bounds-fallback");
    RaySelection samples{rule, plan};
    bounds.samples = &shape;
    Check(samples.consider(inst, bounds) && samples.emit(bake, projector) &&
              bake.stats.stamps == 1 && bake.entries.front().s.bottom == 3 &&
              bake.entries.front().s.top == 9 && bake.Build(plan.lod, plan.openings) &&
              bake.stats.lower && !bake.stats.upper,
          "pe.rt.scaled-samples-lower-layer");
}

void TestTypedGrid() {
    GraphDoc doc;
    BuildDefaultGraph(doc);
    for (auto& [id, node] : doc.nodes) {
        if (node.kind != NodeKind::Grid)
            continue;
        WriteKnob(node, "origin", editor::placement::Float3{3, 5, 7});
        WriteKnob(node, "extent", editor::placement::Float2{21, 33});
        WriteKnob(node, "cells", editor::placement::Int2{9, 12});
        const auto cr = CompileGraph(doc, 1);
        Check(cr.ok && cr.grid.origin == glm::vec3(3, 5, 7) &&
                  cr.grid.extent == glm::vec2(21, 33) && cr.grid.cellsX == 9 &&
                  cr.grid.cellsZ == 12,
              "pe.grid.typed-compilation");
        SetAttr(node, "cellsX", -1);
        Check(!CompileGraph(doc, 1).ok, "pe.grid.reject-invalid-storage");
        return;
    }
    Check(false, "pe.grid.missing");
}

void TestAcceptScale() {
    {
        EditorDoc e;
        const auto id = e.addGraph("Preview");
        auto& pv = e.preview;
        e.editKnob(3, "scale", .5f);
        const auto saved = *e.current();
        const auto history = e.undoStack.size();
        pv.beginRefresh(id);
        pv.compiled = CompileGraph(saved, id);
        pv.ok = true;
        pv.dirty = false;
        pv.grid = pv.compiled.grid;
        pv.accepted.resize(1);
        pv.rejected.resize(1);
        Check(e.setFieldView(2) && !e.setFieldView(4) && pv.viewNode == 2 && e.showOverlay,
              "pe.field.select-only-compiled");
        Check(pv.prepareFieldView() && pv.acceptedField.front() == .5f &&
                  pv.rejectedField.front() == .5f,
              "pe.field.density");
        pv.viewNode = 3;
        Check(pv.prepareFieldView() && pv.acceptedField.front() == .25f, "pe.field.accept-product");
        Check(pv.pinRejected(0) && !pv.traced() &&
                  pv.traceValues().at(pv.compiled.program.acceptIndex) == .25f,
              "pe.field.trace-rejected-product");
        pv.viewNode = 999;
        Check(!pv.prepareFieldView() && pv.viewNode == -1, "pe.field.deleted");
        pv.viewNode = 2;
        pv.beginRefresh(id + 1);
        Check(pv.viewNode == -1 && e.undoStack.size() == history && *e.current() == saved,
              "pe.field.view-is-transient");
    }
    GraphDoc doc;
    BuildDefaultGraph(doc);
    for (auto& [id, n] : doc.nodes)
        if (n.kind == NodeKind::Accept)
            n.f[0] = 2.0f;
    CompileResult cr = CompileGraph(doc, 1);
    Check(cr.ok, "pe.scale.compiles");
    ::tour::DomainSample s;
    s.n = glm::vec3(0, 1, 0);
    std::vector<float> v = ::tour::EvaluateProgram(cr.program, s);
    Check(std::abs(v[cr.program.acceptIndex] - 1.0f) < 1e-5f, "pe.scale.folds");
}

void TestFieldChain() {
    {
        EditorDoc e;
        const auto id = e.addGraph("Hillside");
        auto& g = *e.current();
        const auto extra = g.addNode(NodeKind::Invert, 20, 400);
        g.addLink(2, "out", extra, "x");
        const auto before = g;
        const auto wire = g.inputLink(3, "density")->id;
        Check(!e.insertField(g.inputLink(4, "domain")->id, NodeKind::Slope) &&
                  !e.insertField(g.inputLink(4, "density")->id, NodeKind::Clamp) && g == before &&
                  e.undoStack.empty(),
              "pe.insert.failed-drop");
        Check(e.insertField(wire, NodeKind::Slope) && CompileGraph(g, id).ok &&
                  g.nodes.size() == before.nodes.size() + 2 && g.inputLink(extra, "x")->from == 2 &&
                  g.find(uint32_t(e.selected))->kind == NodeKind::Slope,
              "pe.insert.slope");
        const auto after = g;
        Check(e.undo() && *e.current() == before && !e.insertField(wire, NodeKind::Grid) &&
                  e.redo() && *e.current() == after,
              "pe.insert.atomic");
        Check(e.undo() && e.insertField(wire, NodeKind::Remap) &&
                  CompileGraph(*e.current(), id).ok && !e.redo(),
              "pe.insert.remap");
    }
    // Density(0.25) -> Mul(Smoothstep(Noise)) -> Accept; hand-check eval.
    GraphDoc doc;
    const uint32_t grid = doc.addNode(NodeKind::Grid, 0, 0);
    const uint32_t dens = doc.addNode(NodeKind::Density, 0, 0);
    Check(WriteKnob(doc.nodes[dens], "value", 0.25f), "pe.chain.typed-density");
    const uint32_t noise = doc.addNode(NodeKind::Noise, 0, 0);
    Check(WriteKnob(doc.nodes[noise], "frequency", 0.125f) &&
              WriteKnob(doc.nodes[noise], "offset", editor::placement::Float2{3, -2}),
          "pe.chain.typed-noise");
    const uint32_t ss = doc.addNode(NodeKind::Smoothstep, 0, 0);
    const uint32_t mul = doc.addNode(NodeKind::Mul, 0, 0);
    const uint32_t acc = doc.addNode(NodeKind::Accept, 0, 0);
    const uint32_t layer = doc.addNode(NodeKind::Layer, 0, 0);
    const uint32_t protos = doc.addNode(NodeKind::Prototypes, 0, 0);
    Check(doc.addLink(grid, "domain", layer, "domain") != 0, "pe.chain.wire-domain");
    Check(doc.addLink(noise, "out", ss, "x") != 0, "pe.chain.wire-noise");
    Check(doc.addLink(dens, "out", mul, "a") != 0, "pe.chain.wire-a");
    Check(doc.addLink(ss, "out", mul, "b") != 0, "pe.chain.wire-b");
    Check(doc.addLink(mul, "out", acc, "density") != 0, "pe.chain.wire-acc");
    Check(doc.addLink(acc, "out", layer, "density") != 0, "pe.chain.wire-layer");
    Check(doc.addLink(protos, "protos", layer, "protos") != 0, "pe.chain.wire-protos");
    CompileResult cr = CompileGraph(doc, 7);
    Check(cr.ok, "pe.chain.compiles");
    if (!cr.ok)
        std::cout << "  err: " << cr.error << "\n";
    ::tour::DomainSample s;
    s.p = glm::vec3(10, 0, 20);
    s.n = glm::vec3(0, 1, 0);
    std::vector<float> v = ::tour::EvaluateProgram(cr.program, s);
    const float n = ::tour::ValueNoise2D(10 * 0.125f + 3, 20 * 0.125f - 2, cr.program.graphSeed);
    const float ssv = n * n * (3.0f - 2.0f * n); // smoothstep(0,1,n)
    const float expect = 0.25f * ssv;
    Check(std::abs(v[cr.program.acceptIndex] - expect) < 1e-5f, "pe.chain.eval-matches");
    // instrToNode covers every instruction.
    Check(cr.instrToNode.size() == cr.program.instrs.size(), "pe.chain.trace-map");
}

void TestLinkRules() {
    GraphDoc doc;
    const uint32_t grid = doc.addNode(NodeKind::Grid, 0, 0);
    const uint32_t dens = doc.addNode(NodeKind::Density, 0, 0);
    const uint32_t acc = doc.addNode(NodeKind::Accept, 0, 0);
    const uint32_t layer = doc.addNode(NodeKind::Layer, 0, 0);
    // Type clash: domain -> field input.
    Check(doc.addLink(grid, "domain", acc, "density") == 0, "pe.link.type-clash");
    // Unknown pin.
    Check(doc.addLink(dens, "nope", acc, "density") == 0, "pe.link.bad-pin");
    // Self link.
    Check(doc.addLink(acc, "out", acc, "density") == 0, "pe.link.self");
    // Dangling node.
    Check(doc.addLink(9999, "out", acc, "density") == 0, "pe.link.dangling");
    // Valid link, then a second writer on the same input is rejected.
    Check(doc.addLink(dens, "out", acc, "density") != 0, "pe.link.ok");
    const uint32_t dens2 = doc.addNode(NodeKind::Density, 0, 0);
    Check(doc.addLink(dens2, "out", acc, "density") == 0, "pe.link.single-writer");
    // Unlinked field input errors at compile.
    GraphDoc doc2;
    const uint32_t g2 = doc2.addNode(NodeKind::Grid, 0, 0);
    const uint32_t m2 = doc2.addNode(NodeKind::Mul, 0, 0);
    const uint32_t a2 = doc2.addNode(NodeKind::Accept, 0, 0);
    const uint32_t l2 = doc2.addNode(NodeKind::Layer, 0, 0);
    doc2.addLink(g2, "domain", l2, "domain");
    doc2.addLink(m2, "out", a2, "density");
    doc2.addLink(a2, "out", l2, "density");
    CompileResult cr = CompileGraph(doc2, 1);
    Check(!cr.ok, "pe.link.missing-input-errors");
}

void TestCanvasMove() {
    EditorDoc e;
    e.addGraph("Forest");
    auto* g = e.current();
    const auto before = *g;
    const auto id = g->nodes.begin()->first;
    const auto& original = g->nodes.at(id);
    e.preview.dirty = false;
    Check(!e.moveNode(id, {original.pos[0], original.pos[1]}, true) && e.undoStack.empty(),
          "pe.canvas.unchanged");
    Check(e.moveNode(id, {11, 12}, true) && e.moveNode(id, {51, -90}, false) && !e.preview.dirty &&
              e.undoStack.size() == 1,
          "pe.canvas.drag-skips-preview");
    const auto after = *g;
    Check(e.undo() && *e.current() == before && e.redo() && *e.current() == after,
          "pe.canvas.atomic-history");
}

void TestKnobHistory() {
    {
        EditorDoc ed;
        ed.addGraph("Forest");
        ed.preview.dirty = false;
        Check(ed.exposeKnob(2, "value", true) && !ed.exposeKnob(2, "value", true) &&
                  !ed.exposeKnob(2, "out", true) && !ed.preview.dirty,
              "pe.controls.pin");
        GraphDoc loaded;
        Check(ParseGraph(SerializeGraph(*ed.current()), loaded) && loaded.find(2)->exposes("value"),
              "pe.controls.reopen");
        PNode duplicate;
        Check(ParseNode("n placement.density control=value control=bad control=value", duplicate) &&
                  duplicate.controls.size() == 1,
              "pe.controls.schema");
        Check(ed.editKnob(2, "value", .25f) == KnobEdit::Changed &&
                  ed.exposeKnob(2, "value", false) && !ed.current()->find(2)->exposes("value") &&
                  ReadKnobAs<float>(*ed.current()->find(2), "value") == .25f && ed.undo() &&
                  ed.current()->find(2)->exposes("value") && ed.undo() &&
                  ReadKnobAs<float>(*ed.current()->find(2), "value") == .5f,
              "pe.controls.undo-and-unpin");
        ed.current()->removeNode(2);
        const auto replacement = ed.current()->addNode(NodeKind::Density, 10, 10);
        Check(replacement == 2 && ed.current()->find(replacement)->controls.empty(),
              "pe.controls.reused-id");
    }
    EditorDoc e;
    e.addGraph("Forest");
    auto* g = e.current();
    const auto density = g->addNode(NodeKind::Density, 0, 0);
    const auto accept = g->addNode(NodeKind::Accept, 0, 0);
    const auto grid = g->addNode(NodeKind::Grid, 0, 0);
    const auto before = *g;
    e.preview.dirty = false;
    Check(e.editKnob(density, "value", .5f) == KnobEdit::Unchanged &&
              e.editKnob(accept, "scale", 3.f) == KnobEdit::Invalid &&
              e.editKnob(accept, "scale", Float2{1, 2}) == KnobEdit::Invalid &&
              e.editKnob(accept, "out", 1.f) == KnobEdit::Invalid &&
              e.editKnob(grid, "cells", Int2{4, 65}) == KnobEdit::Invalid &&
              !DecodeKnob(*PlacementType(NodeKind::Grid)->findKnob("cells"), {1.5f, 4, 0}) &&
              !e.preview.dirty && e.undoStack.empty() && *g == before,
          "pe.knob.reject-noop");
    Check(e.editKnob(density, "value", .17f) == KnobEdit::Changed &&
              e.editKnob(density, "value", .49f, false) == KnobEdit::Changed && e.preview.dirty,
          "pe.knob.drag");
    const auto middle = *g;
    Check(e.editKnob(accept, "scale", .35f) == KnobEdit::Changed &&
              e.editKnob(accept, "scale", .99f, false) == KnobEdit::Changed &&
              e.undoStack.size() == 2,
          "pe.knob.two-drags");
    const auto after = *g;
    Check(e.undo() && *e.current() == middle && e.undo() && *e.current() == before &&
              e.editKnob(accept, "scale", 1.f) == KnobEdit::Unchanged &&
              e.editKnob(accept, "scale", -1.f) == KnobEdit::Invalid && e.redo() &&
              *e.current() == middle && e.redo() && *e.current() == after,
          "pe.knob.history-preserves-redo");
}

void TestRewire() {
    {
        EditorDoc canvas;
        canvas.addGraph("Forest");
        const auto initial = *canvas.current();
        auto id = canvas.placeNode(NodeKind::Noise, {129.f, -12.f});
        const auto placed = *canvas.current();
        Check(id && canvas.selected == int(id) && canvas.preview.dirty && canvas.undo() &&
                  *canvas.current() == initial && canvas.redo() && *canvas.current() == placed,
              "pe.palette.undo-redo");
    }
    EditorDoc e;
    e.addGraph("Forest");
    auto* g = e.current();
    const auto a = g->addNode(NodeKind::Add, 10, 10);
    const auto b = g->addNode(NodeKind::Mul, 70, 10);
    const auto src = g->addNode(NodeKind::Density, 20, 10);
    const auto domain = g->addNode(NodeKind::Grid, 90, 50);
    g->addLink(a, "out", b, "a");
    g->addLink(src, "out", a, "a");
    const auto before = *g;
    e.preview.dirty = false;
    using Hint = WireTargets::Hint;
    const PinDef field{"a", PinType::Field};
    Check(WireTargets(*g, b, "out").hint(a, field) == Hint::Cycle &&
              WireTargets(*g, domain, "domain").hint(a, field) == Hint::WrongType &&
              WireTargets(*g, src, "out").hint(a, field) == Hint::Same &&
              WireTargets(*g, src, "out").hint(b, field) == Hint::Replace &&
              WireTargets(*g, src, "out").hint(b, {"b", PinType::Field}) == Hint::Connect &&
              WireTargets(*g, 3, "out").hint(b, field) == Hint::Terminal,
          "pe.wire.predict-drop");
    {
        GraphDoc audio;
        const auto clouds = audio.addNode(NodeKind::Clouds, 0, 0);
        const auto emitter = audio.addNode(NodeKind::AudioEmitter, 0, 0);
        Check(
            WireTargets(audio, clouds, "instances").hint(emitter, {"source", PinType::Instances}) ==
                Hint::Terminal,
            "pe.wire.audio-requires-layer");
    }
    Check(e.wire(a, "a", 3, "out") == WireEdit::InvalidGraph,
          "pe.wire.terminal-blocked-when-submitted");
    Check(e.wire(a, "a", src, "out") == WireEdit::Unchanged &&
              e.wire(a, "a", domain, "domain") == WireEdit::InvalidPin &&
              e.wire(a, "missing", src, "out") == WireEdit::InvalidPin &&
              e.wire(a, "a", b, "out") == WireEdit::InvalidGraph &&
              e.wire(a, "a", a, "out") == WireEdit::InvalidPin,
          "pe.wire.reject-cycle-and-type");
    Check(*g == before && e.undoStack.empty() && !e.preview.dirty, "pe.wire.no-effects-on-reject");
    Check(e.wire(b, "a", src, "out") == WireEdit::Changed && e.preview.dirty &&
              g->inputLink(b, "a")->from == src && g->links.size() == before.links.size(),
          "pe.wire.replace-in-incomplete-graph");
    const auto after = *g;
    Check(e.undo() && *e.current() == before, "pe.wire.atomic-undo");
    Check(e.wire(b, "a", domain, "domain") == WireEdit::InvalidPin &&
              e.wire(b, "a", a, "out") == WireEdit::Unchanged && e.redo() && *e.current() == after,
          "pe.wire.redo-survives-miss");
    Check(e.wire(b, "a") == WireEdit::Changed && !e.current()->inputLink(b, "a") &&
              e.wire(b, "a") == WireEdit::Unchanged && e.undo() && *e.current() == after,
          "pe.wire.disconnect");
}

void TestCycle() {
    GraphDoc doc;
    const uint32_t grid = doc.addNode(NodeKind::Grid, 0, 0);
    const uint32_t a = doc.addNode(NodeKind::Add, 0, 0);
    const uint32_t b = doc.addNode(NodeKind::Add, 0, 0);
    const uint32_t acc = doc.addNode(NodeKind::Accept, 0, 0);
    const uint32_t layer = doc.addNode(NodeKind::Layer, 0, 0);
    doc.addLink(grid, "domain", layer, "domain");
    doc.addLink(a, "out", b, "a");
    doc.addLink(b, "out", a, "a"); // cycle (b also missing "b", cycle hits first)
    doc.addLink(a, "out", acc, "density");
    doc.addLink(acc, "out", layer, "density");
    CompileResult cr = CompileGraph(doc, 1);
    Check(!cr.ok, "pe.cycle.errors");
}

void TestErrors() {
    { // no layer
        GraphDoc doc;
        doc.addNode(NodeKind::Grid, 0, 0);
        Check(!CompileGraph(doc, 1).ok, "pe.err.no-layer");
    }
    { // two layers
        GraphDoc doc;
        BuildDefaultGraph(doc);
        doc.addNode(NodeKind::Layer, 900, 120);
        Check(!CompileGraph(doc, 1).ok, "pe.err.two-layers");
    }
    { // unbound mesh
        GraphDoc doc;
        BuildDefaultGraph(doc);
        for (auto& [id, n] : doc.nodes)
            if (n.kind == NodeKind::Grid) {
                n.kind = NodeKind::Mesh;
                n.f.clear();
                n.i = {-1};
            }
        // Rewire: mesh out pin is "domain", same as grid — links survive.
        CompileResult cr = CompileGraph(doc, 1);
        Check(!cr.ok, "pe.err.unbound-mesh");
    }
    { // >8 prototypes
        GraphDoc doc;
        BuildDefaultGraph(doc);
        for (auto& [id, n] : doc.nodes)
            if (n.kind == NodeKind::Prototypes) {
                for (int k = 0; k < 8; ++k) {
                    n.s.push_back("Extra" + std::to_string(k));
                    n.f.push_back(1.0f);
                    n.f.push_back(0.5f);
                }
            }
        Check(!CompileGraph(doc, 1).ok, "pe.err.too-many-protos");
    }
    { // empty seed
        GraphDoc doc;
        BuildDefaultGraph(doc);
        for (auto& [id, n] : doc.nodes)
            if (n.kind == NodeKind::Layer)
                n.s[0].clear();
        Check(!CompileGraph(doc, 1).ok, "pe.err.empty-seed");
    }
}

void TestRoundTrip() {
    GraphDoc doc;
    BuildDefaultGraph(doc);
    // Exercise strings with spaces + non-default params.
    for (auto& [id, n] : doc.nodes) {
        if (n.kind == NodeKind::Prototypes) {
            n.s[0] = "Big Oak";
            n.f[2] = 2.5f;
        }
        if (n.kind == NodeKind::Grid)
            n.pos[0] = 33.5f;
        if (n.kind == NodeKind::Layer)
            n.s[0] = "987654321012345";
    }
    const std::string text = SerializeGraph(doc);
    GraphDoc back;
    Check(ParseGraph(text, back), "pe.rt.parses");
    Check(back.nodes.size() == doc.nodes.size(), "pe.rt.node-count");
    Check(back.links.size() == doc.links.size(), "pe.rt.link-count");
    bool same = back.name == doc.name && back.nextId == doc.nextId;
    for (const auto& [id, n] : doc.nodes) {
        const PNode* m = back.find(id);
        if (!m || m->kind != n.kind || m->f != n.f || m->i != n.i || m->s != n.s ||
            m->pos[0] != n.pos[0] || m->pos[1] != n.pos[1]) {
            same = false;
            break;
        }
    }
    for (const auto& [id, l] : doc.links) {
        auto it = back.links.find(id);
        if (it == back.links.end() || it->second.from != l.from ||
            it->second.fromPin != l.fromPin || it->second.to != l.to ||
            it->second.toPin != l.toPin) {
            same = false;
            break;
        }
    }
    Check(same, "pe.rt.identical");
    // Round-trip compiles identically.
    CompileResult a = CompileGraph(doc, 3);
    CompileResult b = CompileGraph(back, 3);
    Check(a.ok && b.ok, "pe.rt.both-compile");
    Check(a.program.instrs.size() == b.program.instrs.size() &&
              a.program.graphSeed == b.program.graphSeed,
          "pe.rt.same-program");
    Check(!ParseGraph("N 3 99\n", back), "pe.rt.garbage-rejected");
}

void TestPrototypeRows() {
    EditorDoc e;
    e.addGraph("Forest");
    uint32_t id = 0;
    for (const auto& [key, node] : e.current()->nodes)
        if (node.kind == NodeKind::Prototypes)
            id = key;
    Check(id != 0, "pe.prototype.scaffold");
    using Action = PrototypeAction;
    auto& p = e.current()->nodes.at(id);
    Check(e.editPrototype(id, Action::Remove, 0) == KnobEdit::Changed && p.s[0] == "Rock" &&
              p.f[2] == .25f && p.f[3] == 1.2f,
          "pe.prototype.shift-asset-values");
    Check(e.editPrototype(id, Action::Remove, 0) == KnobEdit::Invalid &&
              e.editPrototype(id, Action::Set, 0, {.25f, 1.2f}) == KnobEdit::Unchanged &&
              e.editPrototype(id, Action::Set, 0, {1, -1}) == KnobEdit::Invalid &&
              e.editPrototype(id, Action::Set, 1, {1, 1}) == KnobEdit::Invalid &&
              e.undoStack.size() == 1,
          "pe.prototype.min-atomic");
    for (size_t count = 1; count <= kPrototypeRows; ++count) {
        if (count > 1)
            Check(e.editPrototype(id, Action::Add) == KnobEdit::Changed, "pe.prototype.add");
        p.s.back() = "Tree species " + std::to_string(count);
        Check(
            e.editPrototype(id, Action::Set, count - 1, {float(count) + .1f, float(count) * .5f}) ==
                KnobEdit::Changed,
            "pe.prototype.params");
        GraphDoc back;
        Check(ParseGraph(SerializeGraph(*e.current()), back) && back.nodes == e.current()->nodes &&
                  back.links == e.current()->links,
              "pe.prototype.graph-roundtrip");
        const auto compiled = CompileGraph(back, 1);
        Check(compiled.ok && compiled.prototypes.size() == count, "pe.prototype.recompile");
        if (compiled.prototypes.size() == count)
            for (size_t i = 0; i < count; ++i) {
                const auto& row = compiled.prototypes.at(uint32_t(i));
                Check(row.assetUri == p.s[i] && row.weight == p.f[2 + 2 * i] &&
                          row.collisionRadius == p.f[3 + 2 * i],
                      "pe.prototype.compiled-row");
            }
    }
    const auto full = *e.current();
    Check(e.editPrototype(id, Action::Add) == KnobEdit::Invalid && *e.current() == full,
          "pe.prototype.limit");
    Check(e.editPrototype(id, Action::Remove, 2) == KnobEdit::Changed && e.undo() &&
              *e.current() == full && e.editPrototype(id, Action::Add) == KnobEdit::Invalid &&
              e.redo() && e.current()->nodes.at(id).s[2] == "Tree species 4",
          "pe.prototype.middle-history");
    PNode back;
    Check(ParseNode("n placement.prototypes weight1=0.25 | uri1=Old rock", back) &&
              back.s.size() == 2 && back.s[1] == "Old rock",
          "pe.prototype.named-pair");
    for (auto line : {"rows=0",
                      "rows=9",
                      "rows=8.5",
                      "rows=2 rows=3",
                      "rows=1 weight1=5",
                      "rows=1 | uri1=Tree"})
        Check(!ParseNode(std::string("n placement.prototypes ") + line, back),
              "pe.prototype.invalid-count");
}

void TestTerrainSource() {
    EditorDoc e;
    e.addGraph("Forest");
    auto* g = e.current();
    const auto id = g->addNode(NodeKind::Terrain, 0, 0);
    auto& t = g->nodes.at(id);
    t.i.clear();
    PNode back;
    Check(ParseNode(SerializeNode(t), back) && back.terrainSource() == -1 && back.i[0] == 1,
          "pe.source.missing-int-defaults");
    e.preview.dirty = false;
    Check(e.bindTerrain(id, -2) == KnobEdit::Invalid &&
              e.bindTerrain(id, -1) == KnobEdit::Unchanged &&
              e.bindTerrain(g->nodes.begin()->first, kSceneTerrain) == KnobEdit::Invalid &&
              !e.preview.dirty && e.undoStack.empty(),
          "pe.source.invalid-noop");
    Check(e.editKnob(id, "resolution", 128) == KnobEdit::Changed &&
              e.editKnob(id, "resolution", 128.5f) == KnobEdit::Invalid &&
              e.editKnob(id, "resolution", 512) == KnobEdit::Invalid,
          "pe.source.resolution");
    const auto analytic = *g;
    Check(e.bindTerrain(id, kSceneTerrain) == KnobEdit::Changed && e.preview.dirty && t.i[0] == 1 &&
              t.terrainSource() == kSceneTerrain && !ReadKnob(t, "resolution") &&
              e.editKnob(id, "resolution", 64) == KnobEdit::Invalid &&
              ParseNode(SerializeNode(t), back) && back.terrainSource() == kSceneTerrain,
          "pe.source.scene");
    const auto scene = *g;
    Check(e.bindTerrain(id, 0) == KnobEdit::Changed && t.terrainSource() == 0 &&
              e.bindTerrain(id, -1) == KnobEdit::Changed && ReadKnobAs<int>(t, "resolution") == 128,
          "pe.source.group-zero");
    e.selected = int(id);
    Check(e.undo() && e.current()->find(id)->terrainSource() == 0 && e.undo() &&
              *e.current() == scene && e.undo() && *e.current() == analytic && e.redo() &&
              *e.current() == scene && e.selected == int(id),
          "pe.source.undo-redo");
    e.pushUndo();
    auto added = e.current()->addNode(NodeKind::Density, 0, 0);
    e.selected = int(added);
    Check(e.undo() && e.selected == -1, "pe.source.removed-selection");
}

void TestTerrain() {
    // Swap the scaffold's Grid for a Terrain node and rewire.
    GraphDoc doc;
    BuildDefaultGraph(doc);
    uint32_t gridId = 0, layerId = 0;
    for (const auto& [id, n] : doc.nodes) {
        if (n.kind == NodeKind::Grid)
            gridId = id;
        if (n.kind == NodeKind::Layer)
            layerId = id;
    }
    Check(gridId != 0 && layerId != 0, "pe.terrain.scaffold-ids");
    doc.removeNode(gridId);
    const uint32_t terr = doc.addNode(NodeKind::Terrain, 20, 120);
    Check(doc.addLink(terr, "domain", layerId, "domain") != 0, "pe.terrain.rewire");
    CompileResult cr = CompileGraph(doc, 11);
    Check(cr.ok, "pe.terrain.compiles");
    if (!cr.ok)
        std::cout << "  err: " << cr.error << "\n";
    Check(cr.domainKind == ::tour::DomainKind::Heightfield, "pe.terrain.kind");
    Check(cr.terrain.res == 64, "pe.terrain.default-res");
    Check(cr.terrain.size == 64.0f, "pe.terrain.default-size");
    // Field generation: dims, range, determinism.
    ::tour::HeightfieldData a = ::tour::BuildTerrainHeights(cr.terrain);
    ::tour::HeightfieldData b = ::tour::BuildTerrainHeights(cr.terrain);
    Check(a.valid(), "pe.terrain.valid");
    Check(a.width == 64 && a.height == 64, "pe.terrain.dims");
    bool inRange = true, varies = false;
    for (size_t k = 0; k < a.heights.size(); ++k) {
        if (a.heights[k] != b.heights[k]) {
            inRange = false;
            break;
        }
        if (a.heights[k] < 0.0f || a.heights[k] > cr.terrain.height)
            inRange = false;
        if (k > 0 && a.heights[k] != a.heights[0])
            varies = true;
    }
    Check(inRange, "pe.terrain.range-deterministic");
    Check(varies, "pe.terrain.hills-vary");
    // Res clamp: tiny -> 8, huge -> 256.
    ::tour::TerrainParams lo = cr.terrain;
    lo.res = 0;
    Check(::tour::BuildTerrainHeights(lo).width == 2, "pe.terrain.clamp-lo");
    ::tour::TerrainParams hi = cr.terrain;
    hi.res = 100000;
    Check(::tour::BuildTerrainHeights(hi).width == 512, "pe.terrain.clamp-hi");
    // Domain sampling lands on the field.
    ::tour::HeightfieldDomain dom;
    dom.field = &a;
    dom.extentMin = glm::vec2(0, 0);
    dom.extentMax = glm::vec2(64, 64);
    ::tour::StableID id = ::tour::MakeStableID(1, 0, ::tour::TileID{}, 0, 0);
    ::tour::DomainSample s = dom.sample(id);
    Check(std::abs(s.p.y - a.sampleHeight(s.p.x, s.p.z)) < 1e-5f, "pe.terrain.sample-on-field");
    // Round-trip preserves the Terrain node (kind 20 + seed int).
    const std::string text = SerializeGraph(doc);
    GraphDoc back;
    Check(ParseGraph(text, back), "pe.terrain.roundtrip-parses");
    const PNode* tn = back.find(terr);
    Check(tn && tn->kind == NodeKind::Terrain, "pe.terrain.roundtrip-kind");
    CompileResult cr2 = CompileGraph(back, 11);
    Check(cr2.ok && cr2.domainKind == ::tour::DomainKind::Heightfield,
          "pe.terrain.roundtrip-compiles");
}

void TestUndo() {
    EditorDoc ed;
    const uint64_t gid = ed.addGraph("Undo");
    PaintStamp stamp;
    stamp.tip.alpha = std::make_shared<tour::brush::Alpha>();
    stamp.tip.angle = -20;
    ed.paintStamps[gid] = {stamp, stamp};
    ed.pushUndo(); // baseline
    GraphDoc* g = ed.current();
    Check(g && g->nodes.size() == 7, "pe.undo.baseline");
    const uint32_t extra = g->addNode(NodeKind::Noise, 5, 5);
    ed.pushUndo();
    Check(ed.current()->nodes.size() == 8, "pe.undo.added");
    Check(ed.undo(), "pe.undo.steps-back");
    Check(ed.current()->nodes.size() == 7, "pe.undo.restored");
    Check(ed.paintStamps[gid].size() == 2 && ed.paintStamps[gid][1].tip.angle == -20 &&
              ed.paintStamps[gid][0].tip.alpha &&
              ed.paintStamps[gid][1].tip.alpha == ed.paintStamps[gid][0].tip.alpha,
          "pe.undo.alpha");
    Check(ed.current()->find(extra) == nullptr, "pe.undo.node-gone");
    Check(ed.redo(), "pe.undo.steps-forward");
    Check(ed.current()->nodes.size() == 8, "pe.undo.redone");
    // Dedup: pushing an unchanged snapshot is a no-op.
    const int pos = ed.undoPos;
    ed.pushUndo();
    Check(ed.undoPos == pos, "pe.undo.dedup");
    // Redo cleared by a new edit.
    Check(ed.undo(), "pe.undo.back-again");
    g = ed.current();
    g->addNode(NodeKind::Invert, 0, 0);
    ed.pushUndo();
    Check(!ed.redo(), "pe.undo.redo-cleared");
    // removeNode drops attached links; allocId reuses freed ids.
    GraphDoc* h = ed.current();
    size_t linksBefore = h->links.size();
    uint32_t victim = 0;
    for (const auto& [id, n] : h->nodes)
        if (n.kind == NodeKind::Density)
            victim = id;
    Check(victim != 0, "pe.undo.found-density");
    Check(h->removeNode(victim), "pe.undo.remove");
    Check(h->links.size() < linksBefore, "pe.undo.links-dropped");
    const uint32_t reused = h->addNode(NodeKind::Density, 0, 0);
    Check(reused == victim, "pe.undo.id-reuse");
    (void)gid;
}

void TestPaintedCloudGraphDomain() {
    using namespace editor::placement;
    GraphDoc doc;
    BuildDefaultGraph(doc);
    uint32_t layer = 0;
    uint32_t gridLink = 0;
    for (const auto& [id, n] : doc.nodes)
        if (n.kind == NodeKind::Layer)
            layer = id;
    for (const auto& [id, l] : doc.links)
        if (l.to == layer && l.toPin == "domain")
            gridLink = id;
    Check(layer != 0 && gridLink != 0, "pe.cloud.scaffold-domain-found");
    if (gridLink)
        doc.removeLink(gridLink);
    const uint32_t cloudId = doc.addNode(NodeKind::PointCloud, 10, 80);
    Check(doc.addLink(cloudId, "domain", layer, "domain") != 0, "pe.cloud.domain-wire");
    CompileResult compiled = CompileGraph(doc, 51);
    Check(compiled.ok && compiled.domainKind == ::tour::DomainKind::PointCloud &&
              compiled.pointStroke == -1 && compiled.gpuOk,
          "pe.cloud.compiles-as-gpu-domain");
    doc.nodes[cloudId].i[0] = 2;
    compiled = CompileGraph(doc, 51);
    Check(compiled.ok && compiled.pointStroke == 2, "pe.cloud.stroke-binding");
    const std::string saved = SerializeGraph(doc);
    GraphDoc copy;
    Check(ParseGraph(saved, copy) && copy.find(cloudId) &&
              copy.find(cloudId)->kind == NodeKind::PointCloud &&
              GetAttrI(*copy.find(cloudId), "strokeIndex") == 2,
          "pe.cloud.graph-roundtrip");
    doc.nodes[cloudId].i[0] = -2;
    Check(!CompileGraph(doc, 51).ok, "pe.cloud.reject-negative-index");
}

void TestSurfaceBrush() {
    using namespace editor::surface;
    Stroke s;
    s.mode = Mode::Spline;
    s.parentUuid = "f73a209d";
    const glm::mat4 parent = glm::translate(glm::mat4(1.0f), glm::vec3(4, 5, 6));
    Check(AppendWorldHit(s, glm::vec3(5, 7, 9), parent), "pe.surface.append");
    Check(s.points.size() == 1 && glm::length(s.points[0] - glm::vec3(1, 2, 3)) < 1e-5f,
          "pe.surface.local-parent-frame");
    Check(!AppendWorldHit(s, glm::vec3(5, 7, 9), parent), "pe.surface.reject-duplicate");
    Check(AppendWorldHit(s, glm::vec3(6, 7, 9), parent), "pe.surface.second");
    const glm::vec3 moved = glm::vec3(glm::translate(glm::mat4(1.0f), glm::vec3(10, 0, 0)) *
                                      glm::vec4(s.points[0], 1.0f));
    Check(glm::length(moved - glm::vec3(11, 2, 3)) < 1e-5f, "pe.surface.follows-parent-transform");
    const glm::mat4 degenerate(0.0f);
    Check(!AppendWorldHit(s, glm::vec3(0), degenerate), "pe.surface.reject-singular-parent");
    Stroke copy;
    Check(ParseMeta(SerializeMeta(s), copy) && copy.mode == Mode::Spline &&
              copy.parentUuid == s.parentUuid,
          "pe.surface.meta-roundtrip");
    Check(!ParseMeta("v1 3 f73a209d", copy) && !ParseMeta("v0 1 uuid", copy),
          "pe.surface.invalid-meta");
    glm::vec3 p;
    Check(ParsePoint(SerializePoint(s.points[0]), p) && glm::length(p - s.points[0]) < 1e-6f,
          "pe.surface.point-roundtrip");
    Check(!ParsePoint("inf 0 0", p) && !ParsePoint("1 2 3 trailing", p),
          "pe.surface.reject-invalid-point");
    Stroke capped;
    capped.points.resize(kMaxPointsPerStroke);
    Check(!AppendWorldHit(capped, glm::vec3(1), parent), "pe.surface.capacity-limit");
}

void TestTerrainRepaint() {
    editor::SceneTerrain scene;
    scene.edited = {{1, 10}, {3, 30}, {5, 50}, {8, 80}, {9, 90}};
    const auto original = scene.edited;
    const auto* storage = scene.edited.data();
    const editor::TerrainChange repaint[] = {{3, 30, 31, true}, {8, 80, 81, true}};
    scene.applyOverrides(repaint, true);
    Check(scene.edited.data() == storage && scene.edited[1].second == 31 &&
              scene.edited[2].second == 50 && scene.edited[3].second == 81,
          "terrain repaint reuses storage across untouched samples");
    scene.applyOverrides(repaint, false);
    Check(scene.edited.data() == storage && scene.edited == original,
          "terrain repaint undo restores values in place");
    const editor::TerrainChange mixed[] = {{3, 30, 31, true}, {4, 0, 40, false}};
    scene.applyOverrides(mixed, true);
    Check(scene.edited.size() == 6 && scene.hasOverride(4), "mixed stroke inserts new override");
    scene.applyOverrides(mixed, false);
    Check(scene.edited == original, "mixed stroke undo removes only the new override");
}

void TestLongTerrainStroke() {
    using namespace editor;
    tour::TerrainGroupData grid;
    grid.params.origin = {-32, -32};
    grid.params.size = 64;
    grid.params.res = 65;
    grid.params.height = 8;
    grid.params.freq = .05f;
    grid.tilesX = grid.tilesZ = 2;
    grid.heights = tour::BuildTerrainHeights(grid.params);
    const auto original = grid.heights.heights;
    editor::brush::GroupStroke stroke;
    using Op = tour::TerrainBrushOp;
    for (int i = 0; i <= 320; ++i) {
        const auto start = stroke.dabs.size();
        stroke.dabs.push_back({i % 3 == 0 ? Op::Smooth : Op::Raise,
                               {i * .2f - 32.f, i * .2f - 32.f, 3.25f, 0.f},
                               .021f,
                               {}});
        stroke.apply(grid, start);
    }
    const auto result = grid.heights.heights;
    size_t samples = 0;
    for (const auto& [key, b] : stroke.before)
        samples += b.samples.size();
    Check(result != original && samples <= original.size(),
          "overlapping stamps capture each original sample at most once");
    stroke.restore(grid);
    Check(grid.heights.heights == original, "whole-stroke undo across seams and partial edges");
    stroke.apply(grid);
    Check(grid.heights.heights == result, "whole-stroke redo preserves smooth order");
    stroke.restore(grid);
    editor::brush::GroupStroke decoded;
    for (size_t i = 0; i < stroke.dabs.size(); ++i) {
        tour::Command command;
        stroke.write(command, i);
        Check(command.flag == (i > 0) && decoded.read(command), "terrain dab continuation");
    }
    decoded.apply(grid);
    Check(grid.heights.heights == result, "decoded stamps reconstruct the float grid");

    std::vector<EditCmd> log(1);
    log[0].verb = EditVerb::CreateTerrain;
    for (size_t i = 0; i < kUndoLimit + 2; ++i) {
        auto& cmd = log.emplace_back();
        cmd.verb = EditVerb::TerrainPaint;
        cmd.groupStroke.dabs.push_back({tour::TerrainBrushOp::Rake, {}, 1, {}});
        cmd.groupStroke.before[0].samples = {1};
        cmd.landscapePatch.push_back({0, 0, 5, false});
        ExpireUndo(log.data(), log.size());
    }
    Check(log.front().verb == EditVerb::CreateTerrain &&
              log[1].groupStroke.dabs[0].op == tour::TerrainBrushOp::Rake &&
              log[1].groupStroke.before.empty() && !log.back().groupStroke.before.empty() &&
              log[1].landscapePatch.empty() && !log.back().landscapePatch.empty(),
          "long stroke keeps create and stamps, releases expired patches");
    Check(UndoableCount(log.data(), log.size()) == kUndoLimit &&
              UndoableCount(log.data(), log.size() - kUndoLimit) == 0,
          "long stroke undo boundary");
}

void TestScatterGestures() {
    EditorDoc ed;
    const auto id = ed.addGraph("Paint");
    Check(ed.appendPaint({1, 0}) && ed.appendPaint({2, 0}) && ed.finishPaint(false) &&
              ed.paintStamps[id].size() == 2,
          "pe.stroke.commit");
    Check(ed.undo() && ed.paintStamps[id].empty(), "pe.stroke.undo");
    Check(ed.appendPaint({3, 0}) && !ed.redo() && ed.finishPaint(true) &&
              ed.paintStamps[id].empty(),
          "pe.stroke.cancel");
    Check(ed.redo() && ed.paintStamps[id].size() == 2 && ed.paintStamps[id][0].x == 1,
          "pe.stroke.cancel-preserves-redo");
    Check(ed.undo() && ed.appendPaint({5, 0}) && ed.finishPaint(false) && !ed.redo() &&
              ed.paintStamps[id].size() == 1 && ed.paintStamps[id][0].x == 5,
          "pe.stroke.branch-replaces-redo");
    Check(!ed.finishPaint(false) && ed.undo() && ed.paintStamps[id].empty(),
          "pe.stroke.noop-no-history");

    const glm::vec2 camera(-90, -8), end(2000, 0);
    Check(ed.appendPaint({end.x, end.y}) && ed.scatterCenter(camera) == end &&
              ed.finishPaint(false, camera) && ed.scatterCenter(camera) == end,
          "pe.stroke.release-holds-endpoint");
    Check(ed.appendPaint({-2000, 30}) && ed.scatterCenter(camera) == glm::vec2(-2000, 30) &&
              ed.finishPaint(true, camera) && ed.scatterCenter(camera) == end,
          "pe.stroke.cancel-restores-focus");
    Check(ed.undo() && ed.redo() && ed.scatterCenter({-1, -1}) == end,
          "pe.stroke.redo-in-camera-tile");
    Check(ed.scatterCenter({0, -1}) == glm::vec2(0, -1) && ed.scatterCenter(camera) == camera,
          "pe.stroke.camera-resumes-preview");
    ed.appendPaint({end.x, end.y});
    ed.finishPaint(false, camera);
    ed.addGraph("Other");
    Check(ed.scatterCenter(camera) == camera, "pe.stroke.focus-per-graph");
}

void TestScatterHistory() {
    EditorDoc ed;
    const auto id = ed.addGraph("Large mask");
    PaintStamp stamp{1, 2, 4, .8f};
    stamp.tip.angle = -37.5f;
    stamp.tip.alpha = std::make_shared<tour::brush::Alpha>();
    // 72 closely spaced passes of a four-metre brush. Stroke 65 crosses
    // the former 8192-dab cut-off in the middle of the line.
    constexpr size_t dabs = 127, rows = 72;
    bool complete = true;
    for (size_t r = 0; r < rows; ++r) {
        stamp.z = -8870.f + 2.f * float(r);
        stamp.erase = r == 70;
        for (size_t i = 0; i < dabs; ++i) {
            stamp.x = -480.f + float(r % 2 ? dabs - 1 - i : i);
            complete &= ed.appendPaint(stamp);
        }
        complete &= ed.finishPaint(false);
    }
    const auto expected = ed.paintStamps.at(id);
    Check(complete && expected.size() == rows * dabs && expected.back().x == -480.f &&
              expected.back().z == -8728.f,
          "pe.stroke.long-session-complete");
    Check(ed.undo() && ed.paintStamps.at(id).size() == (rows - 1) * dabs &&
              ed.paintStamps.at(id).back().erase,
          "pe.stroke.full-undo");
    const auto& a = ed.undoStack[ed.undoPos].paint.at(id);
    const auto& b = ed.undoStack[ed.undoPos + 1].paint.at(id);
    Check(a.size() == 36 && a.front() == b.front() && a.back() != b.back(),
          "pe.stroke.shared-history");
    Check(ed.redo() && ed.paintStamps.at(id) == expected, "pe.stroke.full-redo");
    ed.undo();
    ed.pushUndo();
    ed.current()->name = "Edited";
    Check(!ed.redo() && ed.current()->name == "Edited", "pe.stroke.edit-after-undo");
    for (int i = 0; i < 75; ++i) {
        ed.pushUndo();
        ed.current()->name = std::to_string(i);
    }
    int undos = 0;
    while (ed.undo())
        ++undos;
    Check(undos == 49 && ed.current()->name == "25" && ed.undoStack.size() == 50,
          "pe.stroke.bounded-history");
}

void TestScatterPersistence() {
    // A long drag, a pen pressure change and an eraser must keep their
    // order, including mixed orientations and reused brush images.
    std::vector<PaintStamp> paint;
    for (int i = 0; i < 9144; ++i) {
        auto& stamp = paint.emplace_back();
        stamp.x = float(i % 127) * .013f - .505f;
        stamp.z = float(i / 127) * -.021f;
        stamp.radius = .5f;
        stamp.opacity = .07f;
        stamp.tip.angle = float(i % 360);
    }
    auto image = std::make_shared<tour::brush::Alpha>();
    image->pixels.fill(211);
    PaintStamp stamp{.0123456789f, -.3f, 1.23456789f, .8f};
    stamp.tip.alpha = image;
    stamp.tip.texture = image;
    for (int i = 0; i < 8; ++i) {
        if (i == 2)
            stamp.radius *= .75f;
        if (i == 3)
            stamp.opacity /= 3.f;
        if (i == 4)
            stamp.erase = true;
        if (i == 6)
            stamp.tip.angle = 40.f;
        stamp.z += .1f;
        paint.push_back(stamp);
    }
    std::vector<std::pair<std::string, std::string>> rows;
    tour::brush::TipStream writer, reader;
    SavePaintRuns(rows, 19, paint, writer);
    Check(rows.size() == 38 && rows[1].first == "place.paint.19.256" &&
              rows.back().first == "place.paint.19.9148" &&
              rows.back().second.find('~') != std::string::npos,
          "pe.paint.group-by-parameters");
    std::vector<PaintStamp> restored;
    bool ok = true;
    for (const auto& row : rows)
        ok &= LoadPaintRun(row.second, restored, reader);
    Check(ok && restored.size() == paint.size(), "pe.paint.restore-long-session");
    if (!ok || restored.size() != paint.size())
        return;
    const auto& last = restored.back().tip;
    Check(last.alpha && last.texture && last.alpha == restored[9144].tip.alpha &&
              last.texture == restored[9144].tip.texture && last.alpha->pixels == image->pixels &&
              last.texture->pixels == image->pixels,
          "pe.paint.restore-shared-images");
    ScatterMask before, after;
    before.update(paint, {-1, -2}, {3, 3});
    after.update(restored, {-1, -2}, {3, 3});
    Check(before.mask.weights == after.mask.weights, "pe.paint.exact-density");
    for (auto& s : paint) {
        if (!s.tip.patterned())
            s.tip = {};
        else {
            s.tip.alpha = last.alpha;
            s.tip.texture = last.texture;
        }
    }
    Check(restored == paint, "pe.paint.exact-coordinates-and-order");
    bool rejected = true;
    for (auto bad : {"1 2 4 .5 0|3 4|",
                     "1 2 4 .5 0|nan 1",
                     "1 2 4 .5 0|0 inf",
                     "1 2 4 .5 0|3 4oops",
                     "1 2 4 .5 0|0",
                     "1 2 4 .5 0~3 4",
                     "1 2 4 .5 0~3 4 2 .25",
                     "1 2 4 .5 0~3 4 2 .25 361",
                     "1 2 4 .5 0~3 4 2 1.1 0",
                     "1 2 4 .5 0~3 4 .4 .5 0",
                     "1 2 4 .5 0~3 4 2 nan 0",
                     "1 2 4 .5 0~3 4 2 .5 0|5",
                     "1 2 .3 .5 0|1 2"})
        rejected &= !LoadPaintRun(bad, restored, reader);
    rejected &= !LoadPaintRun(rows.front().second + "|1 2", restored, reader);
    Check(rejected && restored == paint, "pe.paint.reject-incomplete-without-appending");

    // Every contact changes strength, radius or orientation. Keep the
    // image reference and every pressure transition across row boundaries.
    rows.clear();
    paint.clear();
    restored.clear();
    stamp.erase = false;
    for (int i = 0; i < 2048; ++i) {
        stamp.radius = .5f + float(i % 64) / 17.f;
        stamp.opacity = float(i % 33) / 32.f;
        stamp.tip.angle = float(i % 360) - 180.f;
        stamp.x = float(i) / 3.f;
        paint.push_back(stamp);
    }
    SavePaintRuns(rows, 20, paint, writer);
    ok = rows.size() == 8;
    for (const auto& row : rows)
        ok &= LoadPaintRun(row.second, restored, reader);
    if (ok && !restored.empty()) {
        for (auto& s : paint) {
            s.tip.alpha = restored.front().tip.alpha;
            s.tip.texture = restored.front().tip.texture;
        }
    }
    Check(ok && restored == paint, "pe.paint.dense-pressure-and-rotation");
}

void TestPlacementMarkers() {
    MarkerSample small{4000}, half{8000}, quarter{16000};
    StableID last{{UINT32_MAX, 0, 0, 0}};
    Check(small.includes(last) && !half.includes(last), "pe.dots.no-thinning-small");
    const StableID edge{{0x80000000u, 0, 0, 0}};
    Check(!half.includes(edge) && half.includes({{0x7fffffffu, 0, 0, 0}}), "pe.dots.rank-boundary");
    unsigned shown = 0;
    bool subset = true;
    for (uint32_t i = 0; i < quarter.count; ++i) {
        const auto id = MakeStableID(227, 3, {-5, 0, -68}, 0, i);
        const auto reversed =
            MakeStableID(227, 3, {-5, 0, -68}, 0, uint32_t(quarter.count - 1 - i));
        shown += quarter.includes(id);
        subset &= !quarter.includes(reversed) || half.includes(reversed);
    }
    Check(subset && shown >= 3500 && shown <= 4500, "pe.dots.nested-stable-sample");

    const glm::mat4 m(1.f);
    Check(ProjectMarker(m, {0, 0, .5f}) == glm::vec2(.5f, .5f) &&
              ProjectMarker(m, {1, -1, 0}) == glm::vec2(1.f, 0.f) &&
              ProjectMarker(m, {-1, 1, 1}) == glm::vec2(0.f, 1.f),
          "pe.dots.uv");
    Check(!ProjectMarker(m, {0, 0, 1.01f}) && !ProjectMarker(m, {0, 0, -.01f}) &&
              !ProjectMarker(glm::mat4(0.f), {0, 0, 0}),
          "pe.dots.depth-clip");

    PreviewCache pv;
    pv.beginRefresh(42);
    pv.ok = true;
    pv.dirty = false;
    pv.accepted = {{{0, 0, .5f}, 1, 2, last}, {{.1f, 0, .5f}, 1, 3, edge}};
    Check(!pv.traced() && !pv.traceId && !pv.pin(2), "pe.pin.no-implicit-first");
    const glm::vec2 size{200.f, 100.f};
    Check(pv.viewportMarker(m, size, {97, 50}) == 0 && pv.viewportMarker(m, size, {108, 50}) == 1 &&
              pv.viewportMarker(m, size, {99, 58}) == -1 &&
              pv.viewportMarker(m, {28, 40}, {14, 20}) == -1,
          "pe.pin.viewport-radius");
    Check(pv.mapMarker({.02f, .5f}, 4.f, {-1, -1}, {1, 1}) == 0 &&
              pv.mapMarker({.02f, .5f}, 4.f, {.05f, -1}, {1, 1}) == 1 &&
              pv.mapMarker({.02f, .5f}, 4096.f, {-1, -1}, {1, 1}) == -1,
          "pe.pin.map-clip-and-zoom");
    Check(pv.pin(0) && !pv.pin(-1) && pv.traced()->id == last, "pe.pin.miss-preserves");
    pv.beginRefresh(42);
    std::swap(pv.accepted[0], pv.accepted[1]);
    pv.restoreTrace();
    Check(pv.picked == 1 && pv.traced()->id == last, "pe.pin.reorder");
    pv.beginRefresh(42);
    const auto saved = pv.accepted.back();
    pv.accepted.pop_back();
    pv.restoreTrace();
    Check(!pv.traced() && pv.picked == -1 && pv.traceId == last, "pe.pin.evicted");
    pv.rejected = {saved, pv.accepted.front()};
    Check(pv.rejectedIndex() == 0 && !pv.pinRejected(9) && pv.traceId == last,
          "pe.trace.kept-to-rejected");
    std::swap(pv.rejected[0], pv.rejected[1]);
    Check(pv.rejectedIndex() == 1 && pv.pinRejected(1) && !pv.traced(),
          "pe.trace.rejected-reorder");
    pv.rejected.clear();
    Check(pv.rejectedIndex() < 0 && pv.traceId == last, "pe.trace.unknown-outside-sample");
    pv.beginRefresh(42);
    pv.accepted.push_back(saved);
    pv.restoreTrace();
    Check(pv.traced() && pv.traced()->id == last, "pe.pin.restore");
    pv.dirty = true;
    Check(!pv.traced() && !pv.pin(0), "pe.pin.stale");
    pv.dirty = false;
    pv.beginRefresh(43);
    pv.restoreTrace();
    Check(!pv.traced() && !pv.traceId, "pe.pin.graph-switch");
    pv.accepted.resize(8000, saved);
    Check(pv.viewportMarker(m, size, {100, 50}) == -1, "pe.pin.skip-thinned");
    pv.accepted[2].id.w[0] = 0;
    Check(pv.viewportMarker(m, size, {100, 50}) == 2, "pe.pin.shown");
    pv.accepted[2].p.z = -1;
    Check(pv.viewportMarker(m, size, {100, 50}) == -1, "pe.pin.skip-clipped");
}

void TestScatterMask() {
    ScatterMask cache;
    std::vector<PaintStamp> stamps;
    glm::vec2 origin(-80.f, -80.f), extent(160.f, 160.f);
    auto compare = [&](size_t expected, const char* label) {
        const auto count = cache.update(stamps, origin, extent);
        ScatterMask fresh;
        fresh.update(stamps, origin, extent);
        Check(count == expected && cache.mask.weights == fresh.mask.weights, label);
    };
    compare(0, "pe.mask.empty");
    stamps.push_back({2, 4, 25, .75f});
    compare(1, "pe.mask.first");
    stamps.push_back({3, 5, 23, .95f});
    stamps.push_back({1, 3, 22, .45f, true});
    compare(2, "pe.mask.saturate-and-erase");
    Check(cache.mask.Sample(0, 2, 4) > .54f && cache.mask.Sample(0, 2, 4) < .57f,
          "pe.mask.clamp-between-dabs");
    compare(0, "pe.mask.unchanged");
    origin.x += 3.f;
    compare(3, "pe.mask.reproject-origin");
    extent.y *= 2.f;
    compare(3, "pe.mask.reproject-spacing");
    stamps.pop_back();
    compare(2, "pe.mask.undo");
    stamps[0].tip.alpha = std::make_shared<tour::brush::Alpha>();
    compare(2, "pe.mask.new-tip");
    stamps[0].tip.invert = true;
    compare(2, "pe.mask.invert");
    stamps[1].x += 7.f;
    compare(2, "pe.mask.branch-same-size");
    stamps.clear();
    compare(0, "pe.mask.clear");
    Check(cache.mask.Sample(0, 2, 4) == 0.f, "pe.mask.no-residue");

    // Dense tiles can restore two recent prefixes. Check through a
    // checkpoint boundary, branching and reprojecting without losing
    // saturation, erase order, or a sparse cell's index mapping.
    for (int i = 0; i < 2049; ++i) {
        auto& v = stamps.emplace_back();
        v.x = float(i % 41) - 25;
        v.z = float((i / 41) % 38) - 19;
        v.radius = 3.5f;
        v.opacity = .4f;
        v.erase = (i / 100) % 3 == 2;
    }
    compare(2049, "pe.mask.dense");
    const auto full = stamps;
    stamps.pop_back();
    compare(256, "pe.mask.undo-to-block");
    stamps = full;
    compare(1, "pe.mask.redo-across-block");
    stamps.resize(1950);
    compare(158, "pe.mask.undo-across-block");
    stamps[1920].tip.stencil = tour::brush::Stencil::Chisel;
    compare(158, "pe.mask.branch-since-checkpoint");
    stamps[0].x = -46;
    compare(stamps.size(), "pe.mask.branch-replaces-checkpoint");
    stamps.resize(1890);
    compare(98, "pe.mask.undo-after-branch");
    origin.y -= 5;
    compare(stamps.size(), "pe.mask.reproject-dense");
    stamps.pop_back();
    compare(97, "pe.mask.undo-after-reproject");
    std::vector<size_t> bin;
    stamps.clear();
    for (size_t i = 1; i < full.size(); i += 2) {
        bin.push_back(i);
        stamps.push_back(full[i]);
    }
    ScatterMask sparse;
    sparse.update(full, origin, extent, bin);
    bin.resize(950);
    stamps.resize(950);
    cache.update(stamps, origin, extent);
    Check(sparse.update(full, origin, extent, bin) == 182 &&
              sparse.mask.weights == cache.mask.weights,
          "pe.mask.indexed-undo");
    bin[903] = 1808;
    stamps[903] = full[bin[903]];
    cache.update(stamps, origin, extent);
    Check(sparse.update(full, origin, extent, bin) == 182 &&
              sparse.mask.weights == cache.mask.weights,
          "pe.mask.indexed-branch");
    stamps.resize(125);
    compare(125, "pe.mask.deep-undo");

    // Compare the smooth fast path against the general influence function.
    // Include saturation, repeated erase, a clipped edge and an angled tip.
    stamps = {{-13, 2, 96, .8f},
              {-10, 5, 96, .9f},
              {3, 0, 36, 1, true},
              {3, 0, 36, 1, true},
              {56, 1, 21, .5f}};
    stamps.back().tip.stencil = tour::brush::Stencil::Chisel;
    stamps.back().tip.angle = 45;
    cache.update(stamps, origin, extent);
    std::vector<float> reference(256 * 256);
    for (const auto& stamp : stamps) {
        const auto center = (glm::vec2(stamp.x, stamp.z) - origin) / cache.mask.spacing;
        tour::brush::TipSampler sampler(stamp.tip);
        for (int z = 0; z < 256; ++z) {
            for (int x = 0; x < 256; ++x) {
                const glm::vec2 p(x, z);
                const auto world = origin + p * cache.mask.spacing;
                const auto delta = (p - center) * cache.mask.spacing;
                const float w = stamp.opacity * sampler.influence(glm::length(delta) / stamp.radius,
                                                                  delta.x / stamp.radius,
                                                                  delta.y / stamp.radius,
                                                                  world.x,
                                                                  world.y);
                auto& v = reference[z * 256 + x];
                v = std::clamp(v + (stamp.erase ? -w : w), 0.f, 1.f);
            }
        }
    }
    Check(cache.mask.weights == reference, "pe.mask.smooth-and-angled-reference");
}

void TestSceneScatter() {
    smvk::terrain::TerrainHField terrain;
    auto& m = terrain.meta;
    m.baseY = -40;
    m.range = 420;
    m.worldSize = 4096;
    m.originX = m.originZ = -2048;
    m.hTileSize = 1024;
    m.hRes = 32;
    terrain.tiles.resize(16, std::vector<uint8_t>(32 * 32 * 4, 128));
    PlacementSystem::LayerBinding layer;
    layer.domainKind = DomainKind::Heightfield;
    layer.config.candidatesPerTile = 4096;
    layer.program.graphSeed = 1;
    layer.program.nodeId = 1;
    FieldInstr mask{};
    mask.op = FieldOp::EcotopeMask;
    layer.program.instrs = {mask};
    std::vector<PaintStamp> stamps{{-64, -64, 25, 1}};
    SceneScatterPreview preview;
    GraphDoc graph;
    BuildDefaultGraph(graph);
    std::vector<PreviewPoint> accepted, rejected;
    auto update = [&](glm::vec2 focus = {-64, -64}) {
        return preview.update(terrain, stamps, focus, graph, layer, false, accepted, rejected);
    };
    Check(update() && !accepted.empty() && preview.rebuilt == 1, "pe.scene.first-mask");
    auto first = accepted;
    const auto sample = preview.sample({-64, -64});
    Check(sample.tile == SceneScatterPreview::Key{-1, -1} && sample.weight > .99f &&
              sample.accepted == first.size() && sample.candidates == 4096 &&
              !sample.outsidePreview,
          "pe.scene.inspect-painted");
    const auto bare = preview.sample({2, 2});
    Check(!bare.candidates && !bare.accepted && !bare.outsidePreview && bare.weight == 0,
          "pe.scene.inspect-unpainted");
    Check(update() && !preview.rebuilt && preview.sample({-64, -64}).accepted == first.size(),
          "pe.scene.reuse");
    for (auto& [id, node] : graph.nodes) {
        node.pos[0] += 28;
        node.pos[1] += 22;
    }
    Check(update() && !preview.rebuilt && accepted.size() == first.size(), "pe.scene.layout-reuse");
    for (auto& [id, node] : graph.nodes)
        if (node.kind == NodeKind::Density)
            node.f[0] = std::nextafter(node.f[0], 2.f);
    Check(update() && preview.rebuilt == 1, "pe.scene.graph-value-below-display-precision");
    stamps[0].radius = 64;
    Check(update() && preview.cells.size() == 1, "pe.scene.half-open-bin");
    stamps[0] = {128, 128, 12, 1};
    Check(update() && preview.cells.size() == 4 && !preview.cells.contains({-1, -1}),
          "pe.scene.replace-same-length");
    stamps[0] = {-64, -64, 25, 1};
    Check(update() && preview.cells.size() == 1 && accepted.size() == first.size(),
          "pe.scene.replace-original");
    stamps.push_back({1600, 1600, 25, 1});
    Check(update() && accepted.size() > first.size() && preview.rebuilt == 1,
          "pe.scene.distant-stroke-rebuilds-only-new-cell");
    auto same = [&](const PreviewPoint& a) {
        return std::any_of(accepted.begin(), accepted.end(), [&](const PreviewPoint& b) {
            return a.id == b.id && a.p == b.p;
        });
    };
    Check(std::all_of(first.begin(), first.end(), same),
          "pe.scene.distant-stroke-preserves-positions");
    stamps.pop_back();
    Check(update() && !preview.rebuilt && accepted.size() == first.size() &&
              std::all_of(first.begin(), first.end(), same),
          "pe.scene.undo-removes-only-distant");
    stamps.push_back({0, -64, 25, 1});
    layer.config.minSpacing = 3.f;
    layer.program.graphSeed++;
    Check(update() && preview.rebuilt == 2 && !accepted.empty(), "pe.scene.seam");
    bool valid = true;
    for (size_t i = 0; i < accepted.size(); ++i) {
        const auto& a = accepted[i];
        const auto& cell = preview.cells.at({a.tile.x, a.tile.z});
        valid &= cell.domain().sample(a.id).p == a.p;
        for (size_t j = 0; j < i; ++j)
            valid &= glm::distance(a.p, accepted[j].p) >= 3.f;
    }
    Check(valid, "pe.scene.trace-and-min-spacing-across-seam");
    const auto left = preview.sample({-.001f, -64});
    const auto right = preview.sample({0, -64});
    Check(left.tile.first == -1 && right.tile.first == 0 &&
              left.accepted + right.accepted == accepted.size() &&
              std::abs(left.weight - right.weight) < .001f,
          "pe.scene.sample-after-spacing-across-seam");
    for (int i = -15; i < 15; ++i)
        stamps.push_back({128.f * i + 64, 64, 15, 1});
    layer.config.candidatesPerTile = 128;
    Check(update() && preview.limited && preview.cells.size() == SceneScatterPreview::MaxCells,
          "pe.scene.bounded-cache");
    SceneScatterPreview offline;
    std::vector<RenderInstance> full;
    Check(offline.update(terrain, stamps, {}, graph, layer, false, accepted, rejected, &full) &&
              !offline.limited && offline.cells.size() > SceneScatterPreview::MaxCells &&
              !full.empty(),
          "pe.scene.rt-all-painted-cells");
    PaintStamp eraser{-58.1f, -65.2f, 19, .25f, true};
    stamps.push_back(eraser);
    Check(update(), "pe.scene.map-erase-before-eviction");
    std::vector<std::pair<glm::vec2, float>> readings;
    for (float dx : {-7.8f, .3f, 10.1f}) {
        for (float dz : {-3.6f, .2f, 8.3f}) {
            const glm::vec2 p(-64 + dx, -64 + dz);
            readings.emplace_back(p, preview.sample(p).weight);
        }
    }
    const auto overview = [&]() -> const auto& {
        return preview.overview({-2048, -128}, {2048, 128});
    };
    Check(overview().Sample(0, -64, -64) > .7f && overview().Sample(0, -64, -64) < .99f &&
              overview().Sample(0, 1856, 64) > .99f,
          "pe.scene.map-spans-preview-limit");
    Check(update({1840, 64}) && preview.cells.contains({14, 0}) &&
              !preview.cells.contains({-1, -1}),
          "pe.scene.move-preview-interest");
    Check(preview.sample({-64, -64}).outsidePreview &&
              !preview.sample({-1280, -1400}).outsidePreview,
          "pe.scene.inspect-evicted-distinct-from-empty");
    bool exact = true;
    for (const auto& [p, weight] : readings) {
        const auto evicted = preview.sample(p);
        exact &= weight > 0 && evicted.weight == weight && evicted.outsidePreview &&
                 !evicted.candidates && !evicted.accepted;
    }
    Check(exact && !preview.cells.contains({-1, -1}), "pe.scene.inspect-evicted-exact-mask");
    stamps = {{2048, 2048, 32, 1}};
    Check(update({2048, 2048}) && preview.sample({2048, 2048}).weight > .99f,
          "pe.scene.inspect-closed-upper-edge");
    Check(overview().Sample(0, -64, -64) == 0.f, "pe.scene.map-clears-replaced-strokes");

    // Paint one cell per refresh, then generate the same 16 cells at
    // once. The spacing filter, graph trace and rejection cap all depend
    // on identical merge order regardless of worker completion order.
    SceneScatterPreview serial, batch;
    std::vector<PreviewPoint> placed, skipped;
    stamps.clear();
    layer.config.minSpacing = 9;
    layer.config.candidatesPerTile = 192;
    bool ok = true;
    for (int z = -2; z < 2; ++z) {
        for (int x = -2; x < 2; ++x) {
            const float cx = x * 128.f + 64, cz = z * 128.f + 64;
            stamps.push_back({cx, cz, 64, 1});
            stamps.push_back({cx, cz, 42, .65f, true});
            ok &= serial.update(terrain, stamps, {}, graph, layer, true, placed, skipped);
            ok &= serial.rebuilt == 1;
        }
    }
    Check(ok && !placed.empty() && skipped.size() == 1500, "pe.scene.serial-cells");
    auto equal = [](const PreviewPoint& a, const PreviewPoint& b) {
        return a.id == b.id && a.p == b.p && a.tile == b.tile && a.proto == b.proto &&
               a.candidate == b.candidate;
    };
    Check(batch.update(terrain, stamps, {}, graph, layer, true, accepted, rejected) &&
              batch.rebuilt == 16 &&
              std::equal(placed.begin(), placed.end(), accepted.begin(), accepted.end(), equal) &&
              std::equal(skipped.begin(), skipped.end(), rejected.begin(), rejected.end(), equal),
          "pe.scene.parallel-order");
    bool sameCells = serial.cells.size() == batch.cells.size();
    for (const auto& [key, a] : serial.cells) {
        const auto it = batch.cells.find(key);
        sameCells &= it != batch.cells.end() && it->second.accepted == a.accepted &&
                     it->second.paint.mask.weights == a.paint.mask.weights;
    }
    Check(sameCells, "pe.scene.parallel-masks-and-counts");
}

int main() {
    TestRayOutputs();
    TestRayBake();
    TestSceneScatter();
    TestScatterGestures();
    TestScatterHistory();
    TestScatterPersistence();
    TestPlacementMarkers();
    TestScatterMask();
    TestTerrainRepaint();
    TestLongTerrainStroke();
    TestTypedGrid();
    TestPaintedCloudGraphDomain();
    TestSurfaceBrush();
    TestPlacementAudio();
    TestScaffoldCompiles();
    TestAcceptScale();
    TestFieldChain();
    TestLinkRules();
    TestCanvasMove();
    TestKnobHistory();
    TestRewire();
    TestCycle();
    TestErrors();
    TestRoundTrip();
    TestPrototypeRows();
    TestTerrainSource();
    TestTerrain();
    TestUndo();
    std::cout << (g_failures == 0 ? "ALL PASS " : "FAILURES ") << g_checks << " checks\n";
    return g_failures == 0 ? 0 : 1;
}
