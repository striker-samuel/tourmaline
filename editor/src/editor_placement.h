// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "Engine/Placement/placement_audio.h"
#include <Engine/Placement/brush_tip_io.h>
// PlacementGraph editor: Clarisse-style graph authoring for the engine's
// procedural placement system (CPU oracle + GPU runtime).
//
// This header holds the document model, the graph->IR compiler and the
// editor state. It is UI-independent (no ImGui, no EditorApp): the canvas,
// panels and viewport overlay are EditorApp methods in
// editor_placement_ui.cpp; persistence/preview/mesh extraction live in
// editor_placement.cpp.
//
// Graphs persist as place.* editorSettings in the .tour (never cooked):
//   place.graph.<gid>.name                     = <name>
//   place.graph.<gid>.node.<nid>               = n <type> <attr>=<v>...
//                                              | <strAttr>=<v>...
//                                              (DG named attributes; the
//                                              legacy positional form
//                                              `<kind> <nf> <f...> <ni>
//                                              <i...> | <s...>` parses
//                                              unchanged — slot-compat)
//   place.graph.<gid>.pos.<nid>                = <x> <y>
//   place.graph.<gid>.link.<lid>               = <from> <fromPin> <to> <toPin>
//   place.paint.<gid>.<start>                 = x z radius opacity erase [tip] [point]...
//       point = |x z (retain pen values) or ~x z radius opacity angle
//   place.ui.active                            = <gid>
//   place.ui.open                              = 0|1
// Node id allocation reuses freed ids (keeps files compact).

#include <charconv>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <glm/glm.hpp>

#include <Engine/Placement/placement_domain.h>
#include <Engine/Placement/placement_eval.h>
#include <Engine/Placement/placement_ids.h>
#include <Engine/Placement/placement_ir.h>
#include <Engine/Placement/placement_point.h>
#include <Engine/Placement/placement_prototype.h>
#include <Engine/Placement/placement_terrain.h>

#include "editor_dg.h" // Maya-style DG core (node types / attribute schemas)
#include <Engine/Placement/placement_tile.h>

namespace editor::placement {
// Reserved Terrain node binding for a scene's registered tile source.
inline constexpr int kSceneTerrain = INT32_MAX;
// Per-layer weights in PlacementDomainParams, independent of global draw bins.
inline constexpr size_t kPrototypeRows = 8;

// Small tolerant string/number helpers shared by the model and the
// EditorApp integration TUs.
namespace detail {
inline std::string FStr(float v) {
    char buf[32];
    return std::string(buf, std::to_chars(buf, std::end(buf), v).ptr);
}
inline float StrF(const std::string& s, float fb) {
    try {
        return s.empty() ? fb : std::stof(s);
    } catch (...) {
        return fb;
    }
}
inline int StrI(const std::string& s, int fb) {
    try {
        return s.empty() ? fb : std::stoi(s);
    } catch (...) {
        return fb;
    }
}
inline uint64_t StrU64(const std::string& s, uint64_t fb) {
    try {
        return s.empty() ? fb : std::stoull(s);
    } catch (...) {
        return fb;
    }
}
} // namespace detail

// ---- node kinds (stable ids: serialized) ------------------------------
enum class NodeKind : int {
    Grid = 0,         // domain: jittered lattice. f: ox,oy,oz,ex,ez,cx,cz
    Mesh = 1,         // domain: scene mesh surface. i: worldNodeId
    Density = 2,      // const field. f: value
    Noise = 3,        // value-noise field (world XZ). f: freq,ox,oz
    Slope = 4,        // slope mask (surface normal). f: flatDeg,steepDeg
    Altitude = 5,     // altitude band (world Y). f: lo0,lo1,hi0,hi1
    Add = 6,          // a+b
    Mul = 7,          // a*b
    Min = 8,          // min(a,b)
    Max = 9,          // max(a,b)
    Clamp = 10,       // clamp01(x)
    Remap = 11,       // remap x [in0,in1]->[out0,out1]. f: 4
    Smoothstep = 12,  // smoothstep(e0,e1,x). f: e0,e1
    Power = 13,       // pow(x,exp). f: exp
    Invert = 14,      // 1-x
    Accept = 15,      // stochastic accept. in density, out density (scaled).
                      // Layer prefers Accept input (scale applies); a bare
                      // field auto-wraps at scale 1.
    Prototypes = 16,  // prototype table. f: slopeRock,threshold,w0,r0,... s: uri0,...
    Transform = 17,   // scale range. f: minS,maxS
    Spacing = 18,     // min-distance. f: minSpacing (0 = off)
    Layer = 19,       // output sink. in domain,density,protos,xform,spacing.
                      // f: candidates. s: seedU64.
    Terrain = 20,     // domain: heightfield. f: ox,oz,size,res,height,freq
                      // (analytic fallback when unbound). i[0] = seed32,
                      // i[1] = bound terrain GROUP world node (-1 = analytic:
                      // when bound, the LIVE painted heights drive previews)
                      // (appended after Layer: kind ints are serialized)
    EcotopeMask = 21, // field: painted ecotope weight at world XZ (the
                      // paint layer channel). f: channel (0 = the first).
                      // Reads the layer's EcotopeMaskData — a maskless layer
                      // REFUSES GPU evaluation (never a silent zero density).
                      // (appended: kind ints are serialized)
    PointCloud = 22,  // domain: legacy parented point samples from older scenes
                      // i[0] = source stroke index (-1 means all painted strokes)
                      // append-only ID: never renumber serialized node kinds
    Canopy = 23,      // Reconstruct the scene ecotope collection offline.
    Clouds = 24,      // Imported, cooked instance clouds.
    RayWorld = 25,    // Offline sink for the typed instances output.
    AudioEmitter = 26,
    Soundscape = 27,
    Count = 28,
};

const char* NodeKindName(NodeKind k);
bool MatchesNodeSearch(NodeKind kind, std::string_view label, std::string_view query);
const char* NodeKindCategory(NodeKind k); // Domain | Field | Flow | Output
// Execution capability badge (spec: compiler reports what blocks GPU).
// Offline branches never become GPU placement instructions.
uint32_t NodeKindCapabilities(NodeKind k);

// ---- pins --------------------------------------------------------------
enum class PinType { Domain, Field, Protos, Xform, Spacing, Instances };
const char* PinTypeName(PinType t);
struct PinDef {
    const char* name;
    PinType type;
};
std::vector<PinDef> NodeInputs(NodeKind k);
std::vector<PinDef> NodeOutputs(NodeKind k);

// ---- document -----------------------------------------------------------
struct PNode {
    bool operator==(const PNode&) const = default;
    // -1 selects analytic hills. The scene heightfield has a reserved ID.
    int terrainSource() const {
        return kind == NodeKind::Terrain && i.size() > 1 && i[1] >= 0 ? i[1] : -1;
    }
    uint32_t id = 0;
    NodeKind kind = NodeKind::Density;
    float pos[2] = {0, 0};      // canvas position
    std::vector<float> f;       // params (kind-specific layout, see above)
    std::vector<int> i;         // int params (Mesh node id)
    std::vector<std::string> s; // string params (uris, seed)
    // UI references to schema controls. Values live only in the original attributes.
    std::vector<std::string> controls;
    bool exposes(const std::string& knob) const;
};
struct PLink {
    bool operator==(const PLink&) const = default;
    uint32_t id = 0;
    uint32_t from = 0;   // node id
    std::string fromPin; // pin name ("out" for single-output nodes)
    uint32_t to = 0;
    std::string toPin; // input pin name
};

struct GraphDoc {
    bool operator==(const GraphDoc&) const = default;
    std::string name = "Scatter";
    std::map<uint32_t, PNode> nodes; // ordered: deterministic files
    std::map<uint32_t, PLink> links;
    uint32_t nextId = 1;

    PNode* find(uint32_t id);
    const PNode* find(uint32_t id) const;
    // Single link feeding (node,toPin), or null.
    const PLink* inputLink(uint32_t node, const std::string& pin) const;
    // Fresh id (reuses freed ids).
    uint32_t allocId();
    // Structural edits (no undo here: EditorDoc wraps them).
    uint32_t addNode(NodeKind kind, float x, float y);
    bool removeNode(uint32_t id); // also drops attached links
    uint32_t addLink(uint32_t from,
                     const std::string& fromPin,
                     uint32_t to,
                     const std::string& toPin); // 0 = rejected (type clash)
    bool removeLink(uint32_t id);
};

// Compute the upstream set once per drag frame, even on a large graph.
struct WireTargets {
    enum class Hint { Connect, Replace, Same, WrongType, Cycle, Terminal };
    WireTargets(const GraphDoc& graph, uint32_t source, const std::string& output);
    Hint hint(uint32_t target, const PinDef& input) const;
    std::optional<PinType> type;

  private:
    const GraphDoc& graph;
    uint32_t source;
    std::string output;
    std::unordered_set<uint32_t> upstream;
};

// ---- Maya-style DG wiring (editor_dg.h) --------------------------------
// Each kind registers a node TYPE (attribute schema: pins + named
// params, storage-slot-compatible with the positional f/i/s vectors —
// the DataBlock). PlacementType is the single source of truth behind
// NodeKindName/Category, NodeInputs/NodeOutputs and DefaultParams.
const dg::NodeType* PlacementType(NodeKind kind);
std::optional<NodeKind> KindOfTypeName(const std::string& typeName);
// Typed value access THROUGH the schema (the MDataHandle side over the
// PNode storage) — name-based, slot-resolved, size-safe.
double GetAttr(const PNode& n, const char* name);
void SetAttr(PNode& n, const char* name, double v);
int64_t GetAttrI(const PNode& n, const char* name);
void SetAttrI(PNode& n, const char* name, int64_t v);
const std::string& GetAttrS(const PNode& n, const char* name);
void SetAttrS(PNode& n, const char* name, const std::string& v);
// Typed authoring values. Compound edits validate all components before
// touching storage. Missing slots read their declared defaults.
using Float2 = std::array<float, 2>;
using Float3 = std::array<float, 3>;
using Int2 = std::array<int, 2>;
using KnobValue = std::variant<float, Float2, Float3, Int2, int>;
std::optional<KnobValue> DecodeKnob(const dg::KnobDef& knob, const Float3& components);
std::optional<KnobValue> ReadKnob(const PNode& node, const std::string& name);
bool WriteKnob(PNode& node, const std::string& name, const KnobValue& value);

template <typename T> std::optional<T> ReadKnobAs(const PNode& node, const std::string& name) {
    auto value = ReadKnob(node, name);
    if (value)
        if (const auto* typed = std::get_if<T>(&*value))
            return *typed;
    return std::nullopt;
}

// Default scaffold: Grid -> Density -> Accept -> Layer plus Prototypes,
// Transform, Spacing pre-wired. A new graph compiles and previews
// immediately.
void BuildDefaultGraph(GraphDoc& doc);
void BuildCanopyGraph(GraphDoc& doc);

// ---- serialization (one value per tour editorSetting; see header doc) --
std::string SerializeNode(const PNode& n);
bool ValidateLoadedKnobs(PNode& node, std::string* repaired);
// Strict by default. Scene import can collect repaired component names
// to retain the node and its links while reporting damaged parameters.
bool ParseNode(const std::string& val, PNode& out, std::string* repaired = nullptr);
std::string SerializeLink(const PLink& l);
bool ParseLink(const std::string& val, PLink& out);
std::string SerializeGraph(const GraphDoc& doc); // multi-line graph serialization
bool ParseGraph(const std::string& text, GraphDoc& out);

// ---- compiler ------------------------------------------------------------
// Terrain authoring rides the engine type directly (single implementation
// shared by preview, viewport mesh and cooker — they agree by
// construction). See Engine/Placement/placement_terrain.h.
enum class RayShape { Off, Bounds, Isosurface };
struct RayOutput {
    uint32_t node{};
    NodeKind source{};
    RayShape shape{};
    bool crown{};
    int prototype = -1;
    float density = 1;
    int tileLimit{};
    float trim{};
    std::string bundle;
    bool matches(uint32_t row) const {
        return prototype < 0 || uint32_t(prototype) == row;
    }
    bool overlaps(const RayOutput& other) const {
        return source == other.source &&
               (prototype < 0 || other.prototype < 0 || prototype == other.prototype);
    }
};
bool ValidRayBundle(std::string_view stem);
using AudioOutput = tour::PlacementAudioOutput;
struct CompileResult {
    std::vector<AudioOutput> audioOutputs;
    bool ok = false;
    bool hasLayer = false;
    std::vector<RayOutput> rayOutputs;
    bool usesPaintMask = false; // reachable from the output, not merely present on the canvas
    std::string error;          // first error (UI shows it)
    std::string warning;        // non-fatal (defaults applied, preview caps)
    tour::PlacementProgram program;
    std::vector<int> instrToNode; // program.instrs[i] came from editor node id
    tour::TileGenConfig config;
    tour::PrototypeTable prototypes;
    tour::GridDomain grid;             // valid when domainKind == Grid
    uint32_t meshNode = UINT32_MAX;    // valid when domainKind == MeshSurface
    tour::TerrainParams terrain;       // valid when Heightfield
    int pointStroke = -1;              // PointCloud: -1 = all painted strokes
    uint32_t terrainBind = UINT32_MAX; // Heightfield: LIVE terrain group
                                       // world node (painted heights)
    tour::DomainKind domainKind = tour::DomainKind::Grid;
    uint64_t seed = 0;
    bool gpuOk = true;
    std::string gpuBlocker;
};
CompileResult CompileGraph(const GraphDoc& doc, uint64_t graphId);

struct RayPlan {
    std::map<uint64_t, std::vector<RayOutput>> graphs;
    bool measured = false;
    std::string error;
};
RayPlan CompileRayPlan(const std::map<uint64_t, GraphDoc>& graphs);

// ---- live preview (rebuilt on dirty) --------------------------------------
struct PreviewPoint {
    glm::vec3 p{0.0f};
    uint32_t proto = 0;
    uint32_t candidate = 0; // candidateIndex (recomputes the StableID)
    tour::StableID id;
    tour::TileID tile{};         // scene-terrain preview domain used by the graph trace
    float rejectedDensity = 0.f; // scaled, quantized value at the acceptance test
};
// A draw-list stride reshuffles the dots whenever sorting inserts a
// placement. Rank by a uniformly mixed word of the placement ID instead.
// These are expected marker counts, never limits on the placement graph.
struct MarkerSample {
    static constexpr uint32_t Accepted = 4000, Rejected = 1000;
    uint64_t count;
    uint32_t target = Accepted;

    bool includes(const tour::StableID& id) const {
        return count <= target || uint64_t(id.w[0]) * count < (uint64_t(target) << 32);
    }
};

// Share the viewport's floating-point projection and reversed-Z clip
// planes with region queries. The caller clips XY to its own rectangle.
inline std::optional<glm::vec2> ProjectMarker(const glm::mat4& vp, glm::vec3 p) {
    const glm::vec4 c = vp * glm::vec4(p, 1.f);
    if (!(c.w > 1e-6f && c.z >= 0.f && c.z <= c.w))
        return {};
    return glm::vec2(c) / c.w * .5f + .5f;
}

// Sparse, deterministic world-space brush stamps for per-graph scatter masks.
struct PaintStamp {
    float x = 0.0f, z = 0.0f;
    float radius = 8.0f, opacity = 0.5f;
    bool erase = false;
    tour::brush::Tip tip;
    bool operator==(const PaintStamp&) const = default;
};
// Group consecutive stamps with the same tip shape and erase mode. A run
// never crosses a graph. The TipStream follows file order across rows.
void SavePaintRuns(std::vector<std::pair<std::string, std::string>>& rows,
                   uint64_t graph,
                   const std::vector<PaintStamp>& stamps,
                   tour::brush::TipStream& tips);
bool LoadPaintRun(std::string_view value,
                  std::vector<PaintStamp>& stamps,
                  tour::brush::TipStream& tips);

struct ScatterMask {
    tour::EcotopeMaskData mask;
    // Returns the number of stamps rasterized. A nonempty bin selects
    // stamps in paint order, otherwise use the complete list.
    size_t update(const std::vector<PaintStamp>& stamps,
                  glm::vec2 origin,
                  glm::vec2 extent,
                  std::span<const size_t> bin = {});

  private:
    std::vector<PaintStamp> applied;
    // Two recent prefixes keep short undos fast across a block boundary.
    // Allocate only for dense masks, at most 512 KiB per resident tile.
    struct Checkpoint {
        size_t count = 0;
        std::vector<float> weights;
    };
    Checkpoint checkpoints[2];
};
// Source terrain edits are sparse. A growing rectangle would change every
// random sample and dilute the existing density whenever a distant dab lands.
struct SceneScatterPreview {
    using Key = std::pair<int, int>;
    static constexpr float CellSize = 128.f;
    static constexpr size_t MaxCells = 16;
    static Key key(glm::vec2 p) {
        return {int(std::floor(p.x / CellSize)), int(std::floor(p.y / CellSize))};
    }
    struct Cell {
        tour::HeightfieldData field;
        ScatterMask paint;
        std::vector<tour::RenderInstance> points;
        std::vector<tour::StableID> ids;
        std::vector<PreviewPoint> rejected;
        uint32_t accepted = 0; // after cross-cell spacing
        tour::HeightfieldDomain domain() const {
            return {&field, paint.mask.origin, paint.mask.origin + paint.mask.spacing * 255.f};
        }
    };
    struct Sample {
        Key tile{};
        float weight{};
        uint32_t accepted{}, candidates{};
        bool outsidePreview = false;
        bool unmasked = false;
        void label(char* out, size_t capacity) const;
    };
    Sample sample(glm::vec2 p) const;
    uint32_t candidatesPerCell() const {
        return previousCount;
    }
    const tour::EcotopeMaskData& overview(glm::vec2 lo, glm::vec2 hi);
    std::map<Key, Cell> cells;
    // Keep the brush endpoint visible after release even when a 2D
    // stroke ends far from the viewport. This is transient view state.
    struct Anchor {
        uint64_t graph;
        Key cameraTile;
        glm::vec2 endpoint;
    };
    std::optional<Anchor> anchor;
    Key focus{};
    bool limited = false;
    size_t rebuilt = 0;
    bool update(const smvk::terrain::TerrainHField& world,
                const std::vector<PaintStamp>& stamps,
                glm::vec2 center,
                const GraphDoc& graph,
                tour::PlacementSystem::LayerBinding layer,
                bool showRejected,
                std::vector<PreviewPoint>& accepted,
                std::vector<PreviewPoint>& rejected,
                std::vector<tour::RenderInstance>* offline = nullptr,
                bool inputsOnly = false);

  private:
    // Keep references by index, never pointers into the growing live stroke.
    ScatterMask mapPaint;
    std::vector<PaintStamp> indexed;
    std::map<Key, std::vector<size_t>> bins;
    glm::vec2 indexedOrigin{};
    float indexedSize{};
    std::optional<GraphDoc> previousGraph;
    uint64_t previousSeed{};
    uint32_t previousCount{};
    bool previousRejected{};
};

struct MapMarkerSample {
    float fraction;
    bool includes(const tour::StableID& id) const {
        return fraction == 1.f || tour::Random01(id, tour::RandomChannel::Rotation) < fraction;
    }
};

struct PreviewCache {
    bool dirty = true;
    bool ok = false;
    std::string error;
    std::string stats;
    CompileResult compiled;
    tour::PlacementSystem system;
    uint64_t layerKey = 0;
    tour::GridDomain grid; // bound domain (for trace re-eval)
    tour::PlacementMeshData mesh;
    tour::PlacementPointCloudData pointCloud; // resolved world points
    tour::HeightfieldData terrainField;       // generated analytic terrain
    SceneScatterPreview scatter;
    bool useScatterCells = false;
    ScatterMask paint;                  // persistent while preview layer is registered
    tour::HeightfieldDomain terrainDom; // points at terrainField
    tour::DomainKind domainKind = tour::DomainKind::Grid;
    std::vector<PreviewPoint> accepted; // sorted (system order)
    std::vector<PreviewPoint> rejected; // capped sample
    // Inspector state. No changes to the authored layer or its history.
    int viewNode = -1;
    int cachedViewNode = -1;
    std::vector<float> acceptedField, rejectedField;
    std::vector<float> valuesAt(const PreviewPoint& point);
    bool prepareFieldView();
    uint32_t candidateTotal = 0;
    uint32_t meshTris = 0; // mesh domain extraction info
    double genMs = 0.0;
    // Only the ID survives a re-sort, undo or temporary preview eviction.
    // The slot is a cache for drawing, never part of the authored graph.
    uint64_t traceGraph = 0;
    std::optional<tour::StableID> traceId;
    int picked = -1;
    void clearTrace();
    void beginRefresh(uint64_t graph);
    void restoreTrace();
    bool pin(int index);
    bool pinRejected(int index);
    int rejectedIndex() const;
    int indexOf(const tour::StableID& id) const;
    const PreviewPoint* traced() const;
    std::vector<float> traceValues();
    MapMarkerSample mapSample(float pixelsPerMetre) const;
    int mapMarker(glm::vec2 xz, float pixelsPerMetre, glm::vec2 lo, glm::vec2 hi) const;
    int viewportMarker(const glm::mat4& vp, glm::vec2 size, glm::vec2 pixel) const;
};

// ---- editor session state --------------------------------------------------
enum class PrototypeAction { Add, Remove, Set };
enum class KnobEdit { Invalid, Unchanged, Changed };
enum class WireEdit { InvalidPin, InvalidGraph, Unchanged, Changed };
struct EditorDoc {
    bool attachAudio(bool bed, const std::string& sound);
    bool setAudioClip(uint32_t node, const std::string& sound);
    std::map<uint64_t, GraphDoc> graphs;                     // ordered: deterministic files
    std::map<uint64_t, std::vector<PaintStamp>> paintStamps; // per-graph authored density

    uint64_t active = 0;
    uint64_t nextGraph = 1;
    bool showGraph = false;
    bool showOverlay = true;
    bool showRejected = true;
    std::pair<uint64_t, uint32_t> firstRayOutput() const;
    bool openRayGraph(); // true if a graph was created
    KnobEdit editRayBundle(uint32_t node, std::string_view stem);
    // Session-local authoring provenance. Undo never changes the published geometry.
    void rememberRayInputs();
    void forgetRayInputs();
    bool rayInputsChanged() const;
    bool rayInputsKnown() const {
        return rayInputs.has_value();
    }
    uint32_t previewCap = 4096; // candidate cap for UI responsiveness
    // canvas interaction (per active graph; reset on switch)
    int selected = -1;       // selected node id (-1 = none)
    int selectedLink = -1;   // selected link id
    int linkFrom = -1;       // link-drag source node (or -1)
    std::string linkFromPin; // link-drag source pin
    float pan[2] = {0, 0};
    // Third-party placement settings have no graph representation. Retain
    // them unchanged on ordinary scene edits and never copy between worlds.
    std::vector<std::pair<std::string, std::string>> extraSettings;
    char addNodeSearch[96]{}; // transient palette filter
    // History stays typed. Only persistence needs text. Neighboring
    // snapshots share unchanged blocks of stamps and immutable brush alphas.
    struct Snapshot {
        using Block = std::vector<PaintStamp>;
        std::map<uint64_t, GraphDoc> graphs;
        std::map<uint64_t, std::vector<std::shared_ptr<const Block>>> paint;
        uint64_t active, nextGraph;
        bool operator==(const Snapshot&) const = default;
    };
    std::vector<Snapshot> undoStack;
    int undoPos = -1;
    void pushUndo();
    // Only the first effective change of a drag snapshots the document.
    KnobEdit editPrototype(uint32_t node,
                           PrototypeAction action,
                           size_t row = 0,
                           Float2 params = {},
                           bool firstDelta = true);
    KnobEdit bindTerrain(uint32_t node, int source);
    bool exposeKnob(uint32_t node, const std::string& name, bool enabled);
    KnobEdit editKnob(uint32_t node,
                      const std::string& name,
                      const KnobValue& value,
                      bool firstDelta = true);
    // A canvas-only edit. Capture history once at the first drag delta.
    bool moveNode(uint32_t node, glm::vec2 at, bool firstDelta);
    // Atomically connect or replace an input. An empty source disconnects it.
    WireEdit wire(uint32_t to,
                  const std::string& input,
                  uint32_t from = 0,
                  const std::string& output = {});
    // A slope insertion includes a multiply, preserving the existing density field.
    bool insertField(uint32_t wireId, NodeKind kind);
    uint32_t placeNode(NodeKind kind, glm::vec2 at);
    bool setFieldView(int node);
    // Pending stamps participate in live preview. Only release commits
    // history, so cancelling a drag preserves both undo and redo branches.
    bool appendPaint(PaintStamp stamp);
    bool finishPaint(bool cancel, std::optional<glm::vec2> camera = {});
    glm::vec2 scatterCenter(glm::vec2 camera);
    bool undo();
    bool redo();
    GraphDoc* current();
    const GraphDoc* current() const;
    uint64_t addGraph(const std::string& name);
    PreviewCache preview;
    // Inspect only the active scene brush, without generating or moving any cells.
    std::optional<SceneScatterPreview::Sample> scatterAt(glm::vec2 point) const;
    bool painting() const {
        return stroke.has_value();
    }

  private:
    struct RayInputs {
        std::map<uint64_t, GraphDoc> graphs;
        std::map<uint64_t, std::vector<PaintStamp>> paint;
        mutable std::optional<bool> paintChanged;
    };
    std::optional<RayInputs> rayInputs;
    struct Stroke {
        uint64_t graph;
        size_t first;
    };
    std::optional<Stroke> stroke;
    Snapshot capture() const;
    void restore(const Snapshot& snapshot);
};

} // namespace editor::placement
