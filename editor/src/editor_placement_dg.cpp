// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// editor_placement_dg.cpp — the placement graph ON the Maya-style DG
// core (editor_dg.h). Every NodeKind registers a TYPE here (the
// initialize()/addAttribute() pattern): pin attributes (connectable,
// channel-typed) and parameter attributes (keyable, storable, with
// defaults) in EXACT storage-slot order — the PNode f/i/s vectors ARE
// the per-instance DataBlock, so the registry is the single source of
// truth for pins, defaults, names AND the tour's named-attribute lines.
//
// attributeAffects: every authored value dirties the type's output plug
// — the metadata the DirtySet walk uses (params -> out -> connections
// -> downstream inputs).

#include "editor_placement.h"

#include "editor_dg.h"

#include <cmath>
#include <limits>
#include <unordered_map>

namespace editor::placement {
namespace {

using namespace tour;
namespace dg = editor::dg;

dg::NodeType MakeType(std::string name,
                      const char* category,
                      std::vector<dg::AttributeDef> attrs,
                      std::vector<dg::KnobDef> knobs = {}) {
    dg::NodeType t;
    t.name = std::move(name);
    t.category = category;
    t.knobs = std::move(knobs);
    t.attrs = std::move(attrs);
    // attributeAffects: every authored attr -> every output pin.
    std::vector<std::string> outputs;
    for (const dg::AttributeDef& a : t.attrs)
        if (a.is(dg::kAttrOutput))
            outputs.push_back(a.longName);
    for (const dg::AttributeDef& a : t.attrs) {
        if (a.is(dg::kAttrOutput))
            continue;
        for (const std::string& o : outputs)
            t.affects.push_back({a.longName, o});
    }
    return t;
}

const dg::NodeType* Register(dg::NodeType t) {
    return dg::RegisterType(std::move(t));
}

struct KindType {
    NodeKind kind;
    const dg::NodeType* type;
};

// The full schema table. Attribute order = slot order = the historical
// positional f/i/s layout (slot-compatible: legacy files and the
// compiler keep working; the DG only adds NAMES + semantics on top).
std::vector<KindType> BuildAll() {
    std::vector<KindType> all;
    auto add = [&](NodeKind k, dg::NodeType t) { all.push_back({k, Register(std::move(t))}); };
    using dg::Int;
    using dg::Num;
    using dg::Pin;
    using dg::Str;
    using K = dg::KnobType;
    using C = dg::Channel;

    add(NodeKind::Grid,
        MakeType("placement.grid",
                 "Domain",
                 {Num("originX", "ox", 0.0),
                  Num("originY", "oy", 0.0),
                  Num("originZ", "oz", 0.0),
                  Num("extentX", "ex", 64.0),
                  Num("extentZ", "ez", 64.0),
                  Num("cellsX", "cx", 8.0),
                  Num("cellsZ", "cz", 8.0),
                  Pin("domain", "dom", C::Domain, true)},
                 {{"origin",
                   "Origin",
                   "The grid's world origin (m)",
                   K::Vec3,
                   {"originX", "originY", "originZ"},
                   0.5f,
                   "%.3f"},
                  {"extent",
                   "Extent XZ",
                   "The grid's X/Z extents (m)",
                   K::Vec2,
                   {"extentX", "extentZ"},
                   0.5f,
                   "%.1f",
                   1,
                   512},
                  {"cells",
                   "Cells XZ",
                   "The cell counts per axis",
                   K::IVec2,
                   {"cellsX", "cellsZ"},
                   1,
                   "%d",
                   1,
                   64}}));

    add(NodeKind::Mesh,
        MakeType("placement.mesh",
                 "Domain",
                 {Int("worldNodeId", "wnode", -1), Pin("domain", "dom", C::Domain, true)}));

    add(NodeKind::Density,
        MakeType("placement.density",
                 "Field",
                 {Num("value", "v", 0.5), Pin("out", "o", C::Field, true)},
                 {{"value",
                   "Density",
                   "The per-cell spawn probability",
                   K::Float,
                   {"value"},
                   0.01f,
                   "%.2f",
                   0,
                   1,
                   dg::KnobWidget::Slider}}));

    add(NodeKind::Noise,
        MakeType("placement.noise",
                 "Field",
                 {Num("frequency", "freq", 0.02),
                  Num("offsetX", "ox", 0.0),
                  Num("offsetZ", "oz", 0.0),
                  Pin("out", "o", C::Field, true)},
                 {{"frequency",
                   "Frequency",
                   "The value-noise frequency",
                   K::Float,
                   {"frequency"},
                   0.002f,
                   "%.4f",
                   0.0005f,
                   1},
                  {"offset",
                   "Offset",
                   "The noise coordinate offset",
                   K::Vec2,
                   {"offsetX", "offsetZ"},
                   0.5f,
                   "%.1f"}}));

    add(NodeKind::Slope,
        MakeType("placement.slope",
                 "Field",
                 {Num("flatDegrees", "flat", 0.0),
                  Num("steepDegrees", "steep", 40.0),
                  Pin("out", "o", C::Field, true)},
                 {{"flatDegrees",
                   "Flat deg",
                   "Slope below this passes fully",
                   K::Float,
                   {"flatDegrees"},
                   0.5f,
                   "%.0f",
                   0,
                   90},
                  {"steepDegrees",
                   "Steep deg",
                   "Slope above this rejects fully",
                   K::Float,
                   {"steepDegrees"},
                   0.5f,
                   "%.0f",
                   0,
                   90}}));

    add(NodeKind::Altitude,
        MakeType(
            "placement.altitude",
            "Field",
            {Num("low0", "lo0", 0.0),
             Num("low1", "lo1", 5.0),
             Num("high0", "hi0", 15.0),
             Num("high1", "hi1", 25.0),
             Pin("out", "o", C::Field, true)},
            {{"low0", "Lo in", "Altitude band edge (m)", K::Float, {"low0"}, 0.5f, "%.1f"},
             {"low1", "Lo full", "Altitude band edge (m)", K::Float, {"low1"}, 0.5f, "%.1f"},
             {"high0", "Hi full", "Altitude band edge (m)", K::Float, {"high0"}, 0.5f, "%.1f"},
             {"high1", "Hi out", "Altitude band edge (m)", K::Float, {"high1"}, 0.5f, "%.1f"}}));

    for (NodeKind k : {NodeKind::Add, NodeKind::Mul, NodeKind::Min, NodeKind::Max})
        add(k,
            MakeType(std::string("placement.") + (k == NodeKind::Add   ? "add"
                                                  : k == NodeKind::Mul ? "mul"
                                                  : k == NodeKind::Min ? "min"
                                                                       : "max"),
                     "Field",
                     {Pin("a", "a", C::Field, false),
                      Pin("b", "b", C::Field, false),
                      Pin("out", "o", C::Field, true)}));

    add(NodeKind::Clamp,
        MakeType("placement.clamp01",
                 "Field",
                 {Pin("x", "x", C::Field, false), Pin("out", "o", C::Field, true)}));

    add(NodeKind::Remap,
        MakeType("placement.remap",
                 "Field",
                 {Pin("x", "x", C::Field, false),
                  Num("in0", "in0", 0.0),
                  Num("in1", "in1", 1.0),
                  Num("out0", "out0", 0.0),
                  Num("out1", "out1", 1.0),
                  Pin("out", "o", C::Field, true)},
                 {{"in0", "In min", "Remap range edge", K::Float, {"in0"}, 0.05f, "%.3f"},
                  {"in1", "In max", "Remap range edge", K::Float, {"in1"}, 0.05f, "%.3f"},
                  {"out0", "Out min", "Remap range edge", K::Float, {"out0"}, 0.05f, "%.3f"},
                  {"out1", "Out max", "Remap range edge", K::Float, {"out1"}, 0.05f, "%.3f"}}));

    add(NodeKind::Smoothstep,
        MakeType(
            "placement.smoothstep",
            "Field",
            {Pin("x", "x", C::Field, false),
             Num("edge0", "e0", 0.0),
             Num("edge1", "e1", 1.0),
             Pin("out", "o", C::Field, true)},
            {{"edges", "Edges", "Smoothstep edges", K::Vec2, {"edge0", "edge1"}, 0.05f, "%.3f"}}));

    add(NodeKind::Power,
        MakeType("placement.power",
                 "Field",
                 {Pin("x", "x", C::Field, false),
                  Num("exponent", "exp", 2.0),
                  Pin("out", "o", C::Field, true)},
                 {{"exponent",
                   "Exponent",
                   "Power curve exponent",
                   K::Float,
                   {"exponent"},
                   0.05f,
                   "%.2f",
                   0.01f,
                   8}}));

    add(NodeKind::Invert,
        MakeType("placement.invert",
                 "Field",
                 {Pin("x", "x", C::Field, false), Pin("out", "o", C::Field, true)}));

    add(NodeKind::Accept,
        MakeType("placement.accept",
                 "Flow",
                 {Pin("density", "dens", C::Field, false),
                  Num("scale", "scale", 1.0),
                  Pin("out", "o", C::Field, true)},
                 {{"scale",
                   "Scale",
                   "Raising density reveals new stable instances",
                   K::Float,
                   {"scale"},
                   0.01f,
                   "%.2f",
                   0,
                   2,
                   dg::KnobWidget::Slider}}));

    add(NodeKind::Prototypes,
        MakeType("placement.prototypes",
                 "Flow",
                 {Num("slopeRock", "slope", 0.0),
                  Num("threshold", "thr", 35.0),
                  Num("weight0", "w0", 1.0),
                  Num("radius0", "r0", 0.6),
                  Num("weight1", "w1", 0.25),
                  Num("radius1", "r1", 1.2),
                  Num("weight2", "w2", 1.0),
                  Num("radius2", "r2", 0.5),
                  Num("weight3", "w3", 1.0),
                  Num("radius3", "r3", 0.5),
                  Num("weight4", "w4", 1.0),
                  Num("radius4", "r4", 0.5),
                  Num("weight5", "w5", 1.0),
                  Num("radius5", "r5", 0.5),
                  Num("weight6", "w6", 1.0),
                  Num("radius6", "r6", 0.5),
                  Num("weight7", "w7", 1.0),
                  Num("radius7", "r7", 0.5),
                  Str("uri0", "u0", "Oak"),
                  Str("uri1", "u1", "Rock"),
                  Str("uri2", "u2", "Proto2"),
                  Str("uri3", "u3", "Proto3"),
                  Str("uri4", "u4", "Proto4"),
                  Str("uri5", "u5", "Proto5"),
                  Str("uri6", "u6", "Proto6"),
                  Str("uri7", "u7", "Proto7"),
                  Pin("protos", "protos", C::Protos, true)}));

    add(NodeKind::Transform,
        MakeType("placement.transform",
                 "Flow",
                 {Num("minScale", "minS", 0.8),
                  Num("maxScale", "maxS", 1.2),
                  Pin("xform", "xform", C::Xform, true)},
                 {{"minScale",
                   "Min scale",
                   "Instance scale range floor",
                   K::Float,
                   {"minScale"},
                   0.02f,
                   "%.2f",
                   0.01f,
                   32},
                  {"maxScale",
                   "Max scale",
                   "Instance scale range ceiling",
                   K::Float,
                   {"maxScale"},
                   0.02f,
                   "%.2f",
                   0.01f,
                   32}}));

    add(NodeKind::Spacing,
        MakeType("placement.spacing",
                 "Flow",
                 {Num("minSpacing", "minD", 0.0), Pin("spacing", "spacing", C::Spacing, true)},
                 {{"minSpacing",
                   "Min spacing",
                   "Spacing solver radius (m, 0 disables spacing)",
                   K::Float,
                   {"minSpacing"},
                   0.1f,
                   "%.1f",
                   0,
                   64}}));

    add(NodeKind::Layer,
        MakeType("placement.layer",
                 "Output",
                 {Pin("domain", "dom", C::Domain, false),
                  Pin("density", "dens", C::Field, false),
                  Pin("protos", "protos", C::Protos, false),
                  Pin("xform", "xform", C::Xform, false),
                  Pin("spacing", "spacing", C::Spacing, false),
                  Pin("instances", "out", C::Instances, true),
                  Num("candidates", "cand", 4096.0),
                  Str("seed", "seed", "1234")},
                 {{"candidates",
                   "Candidates",
                   "Candidate cap per tile",
                   K::Integer,
                   {"candidates"},
                   1,
                   "%d",
                   1,
                   65536}}));

    add(NodeKind::Canopy,
        MakeType("placement.canopy", "RT world", {Pin("instances", "out", C::Instances, true)}));
    add(NodeKind::Clouds,
        MakeType("placement.clouds", "RT world", {Pin("instances", "out", C::Instances, true)}));
    add(NodeKind::RayWorld,
        MakeType("placement.rtWorld",
                 "RT world",
                 {Pin("source", "in", C::Instances, false),
                  Num("representation", "rep", 1),
                  Num("band", "band", 0),
                  Num("prototype", "proto", -1),
                  Num("density", "dens", 1),
                  Num("tileLimit", "cap", 0),
                  Num("trim", "trim", 0),
                  Str("bundle", "bundle", "canopy")},
                 {{"representation",
                   "Representation",
                   "Offline geometry source",
                   K::Integer,
                   {"representation"},
                   1,
                   "%d",
                   0,
                   2},
                  {"band",
                   "Layer",
                   "Upper crowns receive the openings filter",
                   K::Integer,
                   {"band"},
                   1,
                   "%d",
                   0,
                   1},
                  {"prototype",
                   "Prototype",
                   "Zero-based prototype row. -1 selects all rows.",
                   K::Integer,
                   {"prototype"},
                   1,
                   "%d",
                   -1,
                   65535},
                  {"density",
                   "Keep fraction",
                   "Stable subset of accepted placements for rays only",
                   K::Float,
                   {"density"},
                   .01f,
                   "%.3f",
                   0,
                   1,
                   dg::KnobWidget::Slider},
                  {"tileLimit",
                   "Max per tile",
                   "Per output and 32 m root tile. Zero is unlimited.",
                   K::Integer,
                   {"tileLimit"},
                   1,
                   "%d",
                   0,
                   65536},
                  {"trim",
                   "Base trim",
                   "Fraction removed from the bottom of bounds",
                   K::Float,
                   {"trim"},
                   .01f,
                   "%.2f",
                   0,
                   .95f,
                   dg::KnobWidget::Slider}}));

    for (const auto kind : {NodeKind::AudioEmitter, NodeKind::Soundscape}) {
        const bool bed = kind == NodeKind::Soundscape;
        add(kind,
            MakeType(
                bed ? "placement.soundscape" : "placement.audioEmitter",
                "Audio",
                {Pin("source", "in", C::Instances, false),
                 Str("sound", "wav", ""),
                 Num("gain", "gain", .35),
                 Num("inner", "near", bed ? 12 : 2),
                 Num("outer", "far", bed ? 60 : 25),
                 Num("offset", "y", 0),
                 Num("density", "dens", 1),
                 Num("prototype", "proto", -1),
                 Num("limit", "max", 32)},
                {{"gain", "Gain", "Loop level", K::Float, {"gain"}, .01f, "%.2f", 0, 1},
                 {"inner", "Inner (m)", "Full volume", K::Float, {"inner"}, .1f, "%.1f", 0, 99999},
                 {"outer",
                  "Outer (m)",
                  "Silent beyond this radius",
                  K::Float,
                  {"outer"},
                  .1f,
                  "%.1f",
                  .1f,
                  100000},
                 {"offset",
                  "Height (m)",
                  "Offset above each point",
                  K::Float,
                  {"offset"},
                  .1f,
                  "%.2f",
                  -1000,
                  1000},
                 {"density",
                  "Keep fraction",
                  "Stable random subset",
                  K::Float,
                  {"density"},
                  .01f,
                  "%.3f",
                  0,
                  1},
                 {"prototype",
                  "Prototype",
                  "-1 includes all rows",
                  K::Integer,
                  {"prototype"},
                  1,
                  "%d",
                  -1,
                  65535},
                 {"limit",
                  "Max points",
                  "Budget for this output",
                  K::Integer,
                  {"limit"},
                  1,
                  "%d",
                  1,
                  512}}));
    }
    add(NodeKind::Terrain,
        MakeType("placement.terrain",
                 "Domain",
                 {Num("originX", "ox", 0.0),
                  Num("originZ", "oz", 0.0),
                  Num("size", "size", 64.0),
                  Num("resolution", "res", 64.0),
                  Num("height", "height", 8.0),
                  Num("frequency", "freq", 0.02),
                  Int("seed32", "seed", 1),
                  Int("terrainBind", "bind", -1),
                  Pin("domain", "dom", C::Domain, true)},
                 {{"origin",
                   "Origin XZ",
                   "World X/Z origin (m)",
                   K::Vec2,
                   {"originX", "originZ"},
                   0.5f,
                   "%.1f"},
                  {"size", "Size", "Terrain extent (m)", K::Float, {"size"}, 0.5f, "%.1f", 1, 1024},
                  {"resolution",
                   "Resolution",
                   "Samples per axis",
                   K::Integer,
                   {"resolution"},
                   1,
                   "%d",
                   8,
                   256},
                  {"height",
                   "Hill height",
                   "Analytic hill amplitude (m)",
                   K::Float,
                   {"height"},
                   0.1f,
                   "%.1f",
                   0,
                   128},
                  {"frequency",
                   "Hill frequency",
                   "Analytic hill frequency",
                   K::Float,
                   {"frequency"},
                   0.002f,
                   "%.4f",
                   0.0005f,
                   1}}));

    add(NodeKind::PointCloud,
        MakeType("placement.pointcloud",
                 "Domain",
                 {Int("strokeIndex", "stroke", -1), // -1 binds all painted strokes
                  Pin("domain", "dom", C::Domain, true)}));

    add(NodeKind::EcotopeMask,
        MakeType("placement.ecotope",
                 "Field",
                 {Num("channel", "ch", 0.0), Pin("out", "o", C::Field, true)}));

    return all;
}

} // namespace

const dg::NodeType* PlacementType(NodeKind kind) {
    static const std::vector<KindType> kAll = BuildAll();
    static const std::unordered_map<int, const dg::NodeType*> kByKind = []() {
        std::unordered_map<int, const dg::NodeType*> m;
        for (const KindType& kt : kAll)
            m[int(kt.kind)] = kt.type;
        return m;
    }();
    auto it = kByKind.find(int(kind));
    return it != kByKind.end() ? it->second : nullptr;
}

std::optional<NodeKind> KindOfTypeName(const std::string& typeName) {
    // Same registration table as PlacementType (ordering guaranteed).
    static const std::unordered_map<std::string, int> kByName = []() {
        std::unordered_map<std::string, int> m;
        for (const KindType& kt : BuildAll())
            m[kt.type->name] = int(kt.kind);
        return m;
    }();
    auto it = kByName.find(typeName);
    if (it == kByName.end())
        return std::nullopt;
    return NodeKind(it->second);
}

namespace {
bool ValidComponent(const dg::KnobDef& knob, float v) {
    if (!std::isfinite(v) || (knob.min < knob.max && (v < knob.min || v > knob.max)))
        return false;
    return (knob.type != dg::KnobType::IVec2 && knob.type != dg::KnobType::Integer) ||
           (std::trunc(v) == v && double(v) >= std::numeric_limits<int>::lowest() &&
            double(v) <= std::numeric_limits<int>::max());
}

const dg::AttributeDef* Component(const dg::NodeType& type, const dg::KnobDef& knob, size_t i) {
    const auto* key = knob.components[i];
    const auto* a = key ? type.findAttr(key) : nullptr;
    return a && a->type == dg::AttrType::Double && a->is(dg::kAttrStorable) ? a : nullptr;
}
} // namespace

std::optional<KnobValue> ReadKnob(const PNode& node, const std::string& name) {
    const auto* type = PlacementType(node.kind);
    const auto* knob = type ? type->findKnob(name) : nullptr;
    if (!knob || node.terrainSource() >= 0)
        return std::nullopt;
    Float3 v{};
    for (size_t i = 0; i < knob->width(); ++i) {
        const auto* a = Component(*type, *knob, i);
        if (!a)
            return std::nullopt;
        v[i] = a->slot < node.f.size() ? node.f[a->slot] : float(a->defDouble);
    }
    return DecodeKnob(*knob, v);
}

std::optional<KnobValue> DecodeKnob(const dg::KnobDef& knob, const Float3& v) {
    for (size_t i = 0; i < knob.width(); ++i)
        if (!ValidComponent(knob, v[i]))
            return std::nullopt;
    switch (knob.type) {
    case dg::KnobType::Float:
        return v[0];
    case dg::KnobType::Vec2:
        return Float2{v[0], v[1]};
    case dg::KnobType::Vec3:
        return v;
    case dg::KnobType::Integer:
        return int(v[0]);
    case dg::KnobType::IVec2:
        return Int2{int(v[0]), int(v[1])};
    }
    return std::nullopt;
}

bool WriteKnob(PNode& node, const std::string& name, const KnobValue& value) {
    const auto* type = PlacementType(node.kind);
    const auto* knob = type ? type->findKnob(name) : nullptr;
    if (!knob || node.terrainSource() >= 0)
        return false;
    Float3 v{};
    if (auto* scalar = std::get_if<float>(&value); scalar && knob->type == dg::KnobType::Float)
        v[0] = *scalar;
    else if (auto* integer = std::get_if<int>(&value);
             integer && knob->type == dg::KnobType::Integer)
        v[0] = float(*integer);
    else if (auto* pair = std::get_if<Float2>(&value); pair && knob->type == dg::KnobType::Vec2)
        v = {(*pair)[0], (*pair)[1]};
    else if (auto* xyz = std::get_if<Float3>(&value); xyz && knob->type == dg::KnobType::Vec3)
        v = *xyz;
    else if (auto* cells = std::get_if<Int2>(&value); cells && knob->type == dg::KnobType::IVec2)
        v = {float((*cells)[0]), float((*cells)[1])};
    else
        return false;

    std::array<uint32_t, 3> slots{};
    for (size_t i = 0; i < knob->width(); ++i) {
        const auto* a = Component(*type, *knob, i);
        if (!a || !a->is(dg::kAttrWritable) || !ValidComponent(*knob, v[i]))
            return false;
        slots[i] = a->slot;
    }
    // A legacy short record may omit intervening nonzero defaults.
    for (const auto& a : type->attrs) {
        if (a.type != dg::AttrType::Double || !a.is(dg::kAttrStorable))
            continue;
        if (a.slot >= node.f.size())
            node.f.push_back(float(a.defDouble));
    }
    for (size_t i = 0; i < knob->width(); ++i)
        node.f[slots[i]] = v[i];
    return true;
}

bool ValidateLoadedKnobs(PNode& node, std::string* repaired) {
    const auto* type = PlacementType(node.kind);
    if (!type)
        return false;
    for (const auto& knob : type->knobs) {
        for (size_t i = 0; i < knob.width(); ++i) {
            const auto* a = Component(*type, knob, i);
            if (!a)
                return false;
            if (a->slot >= node.f.size() || ValidComponent(knob, node.f[a->slot]))
                continue;
            if (!repaired)
                return false;
            if (!repaired->empty())
                *repaired += ", ";
            *repaired += a->longName;
            node.f[a->slot] = float(a->defDouble);
        }
    }
    return true;
}

// ---- DataBlock access (the MDataHandle side over PNode's storage) ----------

double GetAttr(const PNode& n, const char* name) {
    const dg::NodeType* t = PlacementType(n.kind);
    const dg::AttributeDef* a = t ? t->findAttr(name) : nullptr;
    return (a && a->slot < n.f.size()) ? double(n.f[a->slot]) : 0.0;
}
void SetAttr(PNode& n, const char* name, double v) {
    const dg::NodeType* t = PlacementType(n.kind);
    const dg::AttributeDef* a = t ? t->findAttr(name) : nullptr;
    if (a && a->type == dg::AttrType::Double) {
        if (n.f.size() <= a->slot)
            n.f.resize(a->slot + 1, 0.0f);
        n.f[a->slot] = float(v);
    }
}
int64_t GetAttrI(const PNode& n, const char* name) {
    const dg::NodeType* t = PlacementType(n.kind);
    const dg::AttributeDef* a = t ? t->findAttr(name) : nullptr;
    return (a && a->slot < n.i.size()) ? int64_t(n.i[a->slot]) : 0;
}
void SetAttrI(PNode& n, const char* name, int64_t v) {
    const dg::NodeType* t = PlacementType(n.kind);
    const dg::AttributeDef* a = t ? t->findAttr(name) : nullptr;
    if (a && a->type == dg::AttrType::Int) {
        if (n.i.size() <= a->slot)
            n.i.resize(a->slot + 1, 0);
        n.i[a->slot] = int(v);
    }
}
const std::string& GetAttrS(const PNode& n, const char* name) {
    static const std::string kEmpty;
    const dg::NodeType* t = PlacementType(n.kind);
    const dg::AttributeDef* a = t ? t->findAttr(name) : nullptr;
    return (a && a->slot < n.s.size()) ? n.s[a->slot] : kEmpty;
}
void SetAttrS(PNode& n, const char* name, const std::string& v) {
    const dg::NodeType* t = PlacementType(n.kind);
    const dg::AttributeDef* a = t ? t->findAttr(name) : nullptr;
    if (a && a->type == dg::AttrType::String) {
        if (n.s.size() <= a->slot)
            n.s.resize(a->slot + 1);
        n.s[a->slot] = v;
    }
}

} // namespace editor::placement
