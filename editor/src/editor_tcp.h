// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_asset_updates.h"
#include "editor_console.h"
#include "editor_grid_channel.h"
#include "editor_ground.h"
#include "editor_live_preview_policy.h"
#include "editor_orientation.h"
#include "editor_particle_actions.h"
#include "editor_ray_inspection.h"
#include "editor_workspace.h"
#include <Engine/Renderer/procedural_paths.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace editor::tcp {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
struct Config {
    std::optional<uint16_t> port;
    bool projectWrites = false;
    std::string token; // empty is read-only, never log or persist
    bool parsePort(std::string_view value);
    bool setToken(std::string_view value);
};

struct Status {
    bool tourDirty = false;
    size_t selected = 0;
};

enum class WorkMode { None, Active, Background };
enum class CueEdit { Inspect, Read, Add, Set, Remove };
enum class Verb {
    State,
    Start,
    End,
    Work,
    Changes,
    AnimationAsset,
    Select,
    SelectWorld,
    SelectExport,
    Toggle,
    Range,
    Clear,
    Tool,
    Brush,
    Scatter,
    Nearby,
    Pin,
    Graph,
    Particle,
    Effect,
    Wire,
    Knob,
    Source,
    Prototype,
    Stroke,
    Paint,
    Undo,
    Redo,
    Node,
    NodeFlags,
    AudioSource,
    Ambience,
    Workshop,
    Textures,
    Transform,
    Matrix,
    Reference,
    Prefab,
    Gizmo,
    Frame,
    FrameAll,
    FrameTerrain,
    FrameCamera,
    Bounds,
    SceneBounds,
    Ground,
    Snap,
    Translate,
    Rotate,
    Scale,
    Offset,
    Spin,
    Resize,
    Ray,
    Project,
    Screen,
    Trace,
    Terrain,
    Canopy,
    CanopyStand,
    Footprint,
    Ecotope,
    Region,
    Markers,
    Box,
    Selection,
    Marquee,
    AddMarquee,
    Pixels,
    Asset,
    AssetId,
    WorkspaceMode,
    Theme,
    Layout,
    Console,
    SelectMode,
    LayerPaint,
    Probe,
    Lighting,
    Notes,
    Pages,
    Exchange,
    Resolution,
    Panel,
    Map,
    OpenAsset,
    OpenPrefab,
    Clip,
    Machine,
    Render,
    RayScene,
    LevelPages,
    Thumbnail,
    Memory,
    Gpu,
    Preview,
    Pacing,
    Game,
    Orient,
    View,
    Group,
    Parent,
    Unparent,
    Rename,
    Children
};
enum class PrefabOp { Inspect, Row, Layer, Revert, Apply, Variant };
struct PrefabRequest {
    PrefabOp op{};
    uint32_t index{}, row{}, layer{};
    std::array<char, 65> name{};
};
struct PrefabInfo {
    uint32_t index{}, rows{}, edits{}, layers{}, row{}, node{}, layer{};
    bool local{}, pending{}, truncated{};
    std::array<char, 101> source{}, property{}, value{};
};
enum class ReferenceOp {
    Inspect,
    Load,
    Unload,
    Reload,
    OpenPrefab,
    EditPrefab,
    PrefabBeside,
    Import
};
enum class GizmoSetting { Current, Node, Bounds, Local, World, Move, Rotate, Scale, Cycle };
enum class PreviewSetting {
    Current,
    Passes,
    Focus,
    PickFocus,
    Quality,
    MatCap,
    Overlay,
    Grid,
    Lit,
    Pass,
    MatCapWater,
    MapLayer,
    PlacementLimit,
    Shadows,
    SetShadows
};
enum class Finish { Clay, Silver, Terracotta };
enum class BrushSetting {
    Current,
    Radius,
    Strength,
    Spacing,
    Fit,
    Onion,
    Layer,
    Flow,
    Hardness,
    Target,
    Rows,
    Inputs,
    Weights,
    Targets,
    Pick,
    History,
    Filters,
    Elevation,
    Slope,
    Test,
    Operation,
    Operations,
    Presets,
    Preset,
    Tip,
    Pressure,
    Profile,
    Alpha,
    Focus,
    Orientation,
    Invert,
    Depth,
    ResetTip,
    Gesture
};
enum class ExchangeOp { Query, Export, Review, Copy, ReviewPhotoshop };
enum class ResolutionOp { Query, Assets, Grid, Spacing, Preset, Saved, Copy, Resize, Channel };
enum class GameOp { Status, Play, Replay, Restart, Stop };
enum class LevelOp {
    Status,
    Selection,
    Service,
    Placement,
    SelectNode,
    Position,
    ReviewGroup,
    CommitGroup,
    Commit,
    Sync,
    Undo,
    Redo,
    Open,
    Close,
    Refresh,
    Workspace,
    Compare,
    Page,
    Merge,
    KeepLocal,
    TakeIncoming,
    Preview,
    Dismiss,
    Connect,
    Disconnect,
    Watch,
    Unwatch,
    Reserve,
    Exclusive,
    Renew,
    Release,
    Shelve,
    Shelves,
    NextShelves,
    ShelfAt,
    Shelf,
    ReviewShelf,
    GroupAt,
    ApplyShelf,
    ShareShelf,
    UnshareShelf,
    Submit
};
struct LevelCommand {
    LevelOp op = LevelOp::Status;
    bool light{};
    std::array<char, 256> goal{};
    std::array<char, 49> target{};
    std::array<char, 33> workspace{};
    int64_t x{}, z{}, token{};
    std::array<double, 3> position{};
    int ttl{};
};
enum class PageOp { Status, Plan, Start, Pause, Resume, Refresh, Hour, Export };
enum class PageArea { Pivot, Terrain, Pins, Volumes, Landscape };
struct PagePlan {
    PageArea area = PageArea::Pivot;
    bool solar = true;
    int cascade = 0, radius = 0, iterations = 16, budget = 64;
};
enum class Probe { Status, Arm, Off, Camera, Place, Set };
enum class MapAction { Status, Scene, Channels, Fit, Local, Follow, Pan, Pin, Ruler, Paint, Clear };
enum class Layout { Current, Single, Quad, Focus, Panels, HelpersMain, HelpersAll, Light };
enum class LayerOp { Status, On, Off, Layer, Radius, Strength, Stroke, Undo, Redo, Revert, Save };
enum class ConsoleOp { Status, Level, Next, Clear };
enum class Selection { Status, Mesh, Face, Vertex, Cycle };
enum class NoteOp { Status, Get, Add, Edit, Delete };
struct NoteCommand {
    NoteOp op{};
    uint64_t revision{};
    int index = -1;
    unsigned offset{}, kind{};
    std::array<char, 385> text{};
};

enum class Lighting {
    Status,
    Point,
    Spot,
    Range,
    Inner,
    Outer,
    Bounce,
    ShadowFaces,
    Face,
    Lens,
    Off,
    Cost,
    Affected,
    Compare,
    Visibility,
    Pin,
    Clear,
    Tile,
    Performance,
    Paths,
    Overlay,
    Ceiling,
    Readback,
    Glyphs
};
enum class Channel { Ecotope, Density, Coverage, Mix };
enum class Pin { Current, Clear, Pick, Map, Id, Value, Rejected };
enum class Stroke { Line, Dab, Erase, Raise, Lower, Flatten, Smooth, Rake };
enum class View {
    Current,
    Lit,
    Unlit,
    MatCap,
    Meshlets,
    Cascades,
    Lods,
    Colors,
    Uv0,
    Uv1,
    Pom,
    Baked,
    FlatUv0,
    FlatUv1
};
enum class History { Focus, Tour, Scatter, Channels };
enum class Tool { Select, Sculpt, Scatter, Channels, Probe, Other };
struct PenContact {
    float x{}, y{}, pressure{1.f};
};
// A complete World Map motion queue fits in one transaction.
inline constexpr size_t maxContacts = 64;
struct Wire {
    uint64_t graph{};
    uint32_t to{}, from{};
    std::array<char, 25> input{}, output{};
    bool edit{};
};
struct Knob {
    uint64_t graph{};
    uint32_t node{};
    std::array<char, 25> name{};
    unsigned count{};
};
enum class SourceKind { Current, Analytic, Scene, Group };
struct Source {
    uint64_t graph{};
    uint32_t node{};
    SourceKind kind{};
    uint32_t group{};
};
enum class PrototypeOp { Get, Add, Remove, Set };
struct PrototypeRequest {
    uint64_t graph{};
    uint32_t node{}, row{};
    PrototypeOp op{};
};
enum class AnimationOp {
    Inspect,
    Reload,
    EditTag,
    SaveTags,
    DiscardTags,
    Play,
    Pause,
    Previous,
    Next,
    PreviousKey,
    NextKey,
    Track,
    Range,
    Fit,
    Seek,
    Attach,
    Detach,
    Follow,
    Joint,
    Select,
    Cue,
    Rate,
    Loop,
    Reset,
    Tick,
    Stop,
    Set,
    Take,
    Bind,
    Unbind,
    AddState,
    AddParam,
    Connect,
    MoveState,
    Transition,
    Priority,
    RefreshTakes,
    Undo,
    Redo
};

struct Action {
    Verb verb = Verb::State;
    enum class RayOp {
        Device,
        Status,
        Set,
        Close,
        Rebuild,
        RebuildCrowns,
        Graph,
        Ground,
        RebuildGround,
        Save,
        Load,
        Stats
    } rayOp{};
    RayInspection ray;
    uint64_t scene = 0;
    uint32_t node = UINT32_MAX;
    Tool tool = Tool::Select;
    std::array<float, 6> points{};
    Stroke stroke = Stroke::Line;
    Pin pin = Pin::Current;
    particles::FileOp effect{};
    particles::Command particle;
    Wire wire;
    Knob knob;
    Source source;
    PrototypeRequest prototype;
    enum class GraphOp { Inspect, Move, Bundle, Add, Insert, Preview, Expose, Hide } graphOp{};
    uint64_t moveGraph{}; // Guard a graph edit against a change of active graph.
    std::array<uint32_t, 4> stable{};
    std::array<PenContact, maxContacts> contacts{};
    size_t contactCount{};
    BrushSetting setting = BrushSetting::Current;
    bool filterOff{};
    Channel channel = Channel::Ecotope;
    int firstRow = -1, secondRow = -1;
    orientation::Target cameraTarget = orientation::Target::Scene;
    orientation::Command cameraCommand = orientation::Command::Inspect;
    View view = View::Current;
    std::optional<unsigned> present;
    unsigned maxFps{};
    GroundOptions ground;
    PrefabRequest prefab;
    ReferenceOp reference = ReferenceOp::Inspect;
    GizmoSetting gizmo = GizmoSetting::Current;
    enum class ThumbnailOp {
        Inspect,
        Sphere,
        Cube,
        Plane,
        SaveSphere,
        SaveCube,
        SavePlane,
        Close
    } thumbnail{};
    enum class NodeFlag { Inspect, Enabled, Static, Receive, Emit } nodeFlag{};
    enum class AmbienceOp { Inspect, Point, Bed };
    AmbienceOp ambience = AmbienceOp::Inspect;
    enum class AudioField { Inspect, Volume, MinDistance, MaxDistance, Spatial, PlayOnLoad };
    AudioField audioField = AudioField::Inspect;
    enum class StudioOp {
        Nav,
        NavOpen,
        NavBuild,
        NavPublish,
        NavTerrain,
        NavCenter,
        NavInclude,
        NavBlock,
        NavAgent,
        NavPortal,
        NavBridge,
        Gallery,
        GalleryOpen,
        GalleryPage,
        GalleryPlace,
        GalleryPick,
        GalleryFrame,
        GalleryFrameAll,
        GalleryClose,
        Layered,
        Palette,
        PaletteOpen,
        PaletteAdd,
        PaletteEdit,
        PalettePick,
        PaletteBind,
        PaletteSet,
        PaletteInherit,
        PaletteSave
    } studio{};
    unsigned channelBit = 0;
    bool flagValue = false;
    PreviewSetting preview = PreviewSetting::Current;
    size_t viewSwitch = 0;
    Finish finish = Finish::Clay;
    History history = History::Focus;
    int64_t cursor = 0;
    bool uploadsOnly{};
    uint64_t gpuFrame = 0; // zero requests a new retired-frame snapshot
    std::optional<Workspace> workspace;
    std::optional<size_t> theme;
    Probe probe = Probe::Status;
    ConsoleOp consoleOp{};
    LayerOp layerOp{};
    console::Level consoleLevel{};
    bool consoleDefault{};
    Selection selection{};
    Lighting lighting{};
    NoteCommand note;
    uint32_t tileX{}, tileY{};
    GameOp game = GameOp::Status;
    uint64_t gameInstance = 0;
    std::array<uint8_t, 32> recording{};
    size_t recordingBytes = 0;
    PageOp pages = PageOp::Status;
    LevelCommand level;
    PagePlan plan{};
    Layout layout = Layout::Current;
    MapAction map = MapAction::Status;
    ExchangeOp exchange = ExchangeOp::Query;
    bool exchangeMetres{}, exchangeMasks{}, exchangeFlip{};
    ResolutionOp resolution = ResolutionOp::Query;
    uint32_t gridWidth{}, gridMask{}, gridFilter{};
    float gridSpacing{};
    std::optional<bool> panelOpen, separateWindow;
    AnimationOp animation = AnimationOp::Inspect;
    uint32_t priority{};
    std::array<char, 33> motionGuid{};
    std::array<char, 65> destination{}, parameter{};
    std::array<char, 3> comparison{};
    double animationValue = 0, rangeEnd = 0;
    bool loop = true;
    std::array<char, 65> term{};
    unsigned tipIndex{};
    std::array<char, 128> presetName{};

    // The transport supplies the session identity, never the wire.
    WorkMode mode = WorkMode::None;
    uint64_t session{}, project{};
    CueEdit edit{};
    uint64_t version{};
    uint32_t take{};
    bool sound{};
    std::array<char, 256> tag{};
    std::array<char, 16> traceVerb{}; // Validated command name only, no arguments.

    int sculptOperation(int current) const {
        return stroke >= Stroke::Raise ? int(stroke) - int(Stroke::Raise) : current;
    }
};

using Triple = std::array<float, 3>;
struct PresetInfo {
    uint32_t next{}, total{};
    std::array<char, 128> name{};
};
struct TipInfo {
    const char* operation; // static tool operation labels only
    unsigned profile, alpha;
    bool strength, radius, follow, invert, texture;
    float focus, angle, depth, imbed{};
    unsigned gesture{};
};
struct BrushInfo {
    float radius, effective, strength, spacing, pitch, quantum;
    bool fit, limited;
    bool onion = true;
    bool scatter = false;
};
struct ChannelInfo {
    Channel layer;
    float radius, flow, hardness, spacing, pitch, maxRadius;
    std::optional<float> target;
    const char* mode;
    int firstRow = -1, secondRow = -1;
    float blend = 0;
    bool picked = false;
};
struct ChannelFilters {
    bool height{}, slope{};
    float low{}, high{}, degrees{}, base{}, top{};
};
struct ChannelOperation {
    Channel channel{};
    std::array<char, 65> key{}, label{};
    uint32_t total{}, next{};
    bool active{}, truncated{};
};
struct ChannelTest {
    float x, z, height, degrees;
    bool heightBlocked, slopeBlocked;
};
struct ChannelHistory {
    size_t undo, redo, undoBytes, redoBytes, restoreBytes, maxGestures, budget;
};
struct ChannelInputs {
    Triple weights, foundation;
    float densityTarget, coverageTarget;
    std::array<uint8_t, 4> index{}, weight{};
};
struct ScatterInfo {
    int x, z;
    float weight;
    uint32_t accepted, candidates;
    bool outsidePreview;
};
struct NearbyInfo {
    uint32_t count{}, index{}, prototype{}, candidate{};
    bool limited{};
    Triple position{};
    std::array<uint32_t, 4> stable{};
};
struct GraphInfo {
    uint64_t graph{};
    uint32_t node{}, next{};
    std::string type, inputs, outputs;
    float x{}, y{};
    bool changed{};
    int preview = -1;
};
struct PrototypeInfo {
    PrototypeRequest request;
    uint32_t rows{};
    float weight{}, radius{};
    bool changed{};
};
struct SourceInfo {
    Source source;
    bool available{}, changed{};
};
struct KnobInfo {
    Knob knob;
    std::string names;
    std::string type;
    std::array<float, 3> values{};
    float step{}, min{}, max{};
    bool changed{};
};
struct WireInfo {
    Wire wire;
    bool changed{};
};
struct PinInfo {
    std::optional<std::array<uint32_t, 4>> stable;
    int index = -1;
    uint32_t prototype{}, candidate{};
    Triple position{};
    bool rejected{};
    float density{}, threshold{};
};
struct PinValue {
    std::array<uint32_t, 4> stable{};
    uint32_t slot{}, total{};
    int node = -1;
    float value{};
};
struct StudioInfo {
    std::string fields;
};
struct NodeFlagsInfo {
    uint32_t node{}, receive{}, emit{};
    bool enabled{}, markedStatic{}, visible{}, effectiveStatic{}, light{};
    bool localEnabled{}, localStatic{};
};
struct AudioSourceInfo {
    uint32_t node{};
    float volume{}, minDistance{}, maxDistance{};
    bool spatial{}, playOnLoad{};
    size_t slots{};
};
struct NodeInfo {
    std::array<char, 32> type{};
    uint32_t node{}, parent = UINT32_MAX, reference = UINT32_MAX;
    bool mesh{}, visible{}, selected{}, truncated{};
    std::array<char, 33> guid{};
    std::array<char, 101> name{};
};
struct TextureInfo {
    enum class Mode { Off, Streaming, Coarse, Paused };
    struct Map {
        enum class State { None, Unmapped, Untracked, Tracked };
        State state{};
        uint32_t resident{}, desired{}, levels{};
    };
    uint64_t frame{};
    uint32_t node{}, material = UINT32_MAX;
    Mode mode{};
    std::array<Map, 6> maps{};
};
struct TransformInfo {
    uint32_t node;
    Triple translation, rotation, scale;
};
struct MatrixInfo {
    uint32_t node;
    Triple x, y, z, origin;
};
struct GroundInfo {
    uint32_t node;
    GroundOptions options;
    Triple point;
    float height, span;
    Triple normal;
};
struct ReferenceInfo {
    uint32_t count{}, index = UINT32_MAX, anchor = UINT32_MAX;
    bool root{}, loaded{}, visible{}, pending{}, truncated{}, local{};
    std::array<char, 101> name{};
};
struct GizmoInfo {
    uint32_t primary = UINT32_MAX;
    size_t selected{};
    const char* mode = "move";
    bool local{}, localAxes{}, bounds{}, active{};
    Triple center{};
};
struct BoundsInfo {
    uint32_t node = UINT32_MAX;
    bool all{};
    Triple min, max;
};
struct FrameInfo {
    Triple target;
    float distance, halfHeight, farClip;
    bool ortho;
};
enum class Surface { Miss, Terrain, Mesh, Bounds };
struct Hit {
    Surface surface = Surface::Miss;
    uint32_t node = UINT32_MAX;
};
struct RayInfo {
    Hit hit;
    Triple point{};
    float distance = 0;
};
struct ProjectionInfo {
    View view;
    uint64_t frame;
    enum class Clip { Inside, Outside, Behind, TooClose, TooFar } clip;
    float u{}, v{}, depth{};
};
struct ScreenInfo {
    uint64_t frame{};
    View view{};
    uint32_t node = UINT32_MAX;
    const char* clip = "outside";
    bool mesh{};
    std::optional<std::array<float, 4>> rect;
};
struct ChannelFootprint {
    float radius{};
    uint32_t changed{}, tiles{}, ecotope{}, density{}, coverage{}, holes{}, filled{};
    std::array<uint8_t, 4> mask{}, index{}, weight{};
};
struct FootprintInfo {
    float radius{};
    uint32_t raised{}, lowered{};
    float peakUp{}, peakDown{};
    std::array<float, 4> bounds{}; // min XZ, max XZ of changed sample centers
};
struct CanopyInfo {
    int32_t tileX{}, tileZ{};
    uint32_t cell{}, channel{}, standIndex{}, stand{}, species{}, speciesCount{};
    std::array<uint32_t, 4> stable{};
    float x{}, z{}, density{}, threshold{}, draw{}, scale{};
    bool accepted{}, standOnly{};
};
struct TerrainInfo {
    float height, spacing;
    Triple normal;
    std::array<uint8_t, 4> mask, packed, index, weight;
    uint32_t rows;
    bool document;
};
struct EcotopeInfo {
    uint32_t index, rows;
    uint8_t heath, wetland;
    std::array<char, 101> name{};
    bool truncated;
};
struct MarkerInfo {
    View view;
    uint32_t accepted{}, shown{};
    bool limited{};
    uint64_t order = 14695981039346656037ull;
};
struct RegionInfo {
    View view;
    std::array<Hit, 9> samples{};
};
// Projected candidates, selection and child lists use bounded ID pages.
// A child cursor follows the last sibling returned, independent of filters.
// Only selection page 0 carries a summary of the entire selection.
struct NodePage {
    std::optional<uint32_t> parent;
    std::optional<View> view;
    std::optional<uint64_t> order;
    uint32_t total{}, next{};
    std::array<uint32_t, 12> nodes{};
    size_t count{};
};
struct ViewInfo {
    View view;
    int width, height;
    bool bloom, ssr, dof, blur, autoExposure;
    int ao, aa;
    uint32_t tonemap;
    float exposureEv;
    const char* terrain = "none"; // static layer labels only
};
struct LevelInfo {
    LevelOp detail = LevelOp::Status;
    bool open{}, connected{}, working{}, watching{}, dirty{};
    size_t workspaces{}, pages{}, pending{}, conflicts{}, notices{}, leases{};
    int64_t head{}, snapshot{}, x{}, z{}, fence{}, notice{};
    std::array<char, 33> workspace{}, attempt{}, node{};
    std::array<double, 3> position{};
    int64_t review{};
    size_t linked{}, shelfCount{}, shelfSize{};
    int64_t generation{};
    size_t beforeCount{}, afterCount{};
    std::array<char, 33> shelfOwner{}, shelfAttempt{}, recipient{};
    bool local{}, mergeable{};
    const char* outcome = "idle";
};
struct MemoryInfo {
    bool editorProfile{}, streaming{};
    uint64_t geometry{}, textures{}, workingSet{};
    uint64_t capacity{}, budget{}, usage{};
    uint64_t resident{}, full{};
    uint64_t frameRings{}, compactRings{}, largeRings{}, retiringRings{};
    uint64_t bulkInitial{}, bulkLimit{};
    bool uploadsOnly{};
};
struct GpuInfo {
    uint64_t frame{}, readAt{};
    View view{};
    const char* profile = "helper";
    float scale = 1.f;
    float ms{};
    uint32_t passes{};
};
struct GpuPassInfo {
    uint64_t frame{};
    uint32_t index{};
    float ms{};
    bool truncated{};
    std::array<char, 97> name{};
};
struct RayInspectionInfo {
    RayInspection requested;
    bool open{}, active{}, failed{}, fallback{};
    bool unsaved{}, pending{}, statsOnly{};
    bool groundOnly{}, groundFailed{}, groundStale{};
    uint64_t groundGeneration{};
    uint32_t groundTriangles{};
    int cell{}, openings{}, radius{}, x{}, z{};
    uint64_t generation{};
    uint32_t stamps{}, tiles{}, split{}, lower{}, upper{}, holes{}, triangles{};
};
struct RaySceneInfo {
    uint64_t frame, worldRevision, textureRevision, bindingRevision;
    bool supported, micromaps, ready;
};
struct RenderInfo {
    View view;
    uint64_t frame;
    uint32_t width, height;
    const char* terrain = "none";
    const char* profile = "helper";
    float scale = 1.f;
    bool shadows{}, detail{}, placement{}, motion{}, bloom{}, blur{}, dof{}, ssr{}, fog{},
        particles{};
};
struct GameInfo {
    const char* entry = "none";
    bool active{}, pending{};
    uint64_t instance{}, nodes{}, bytes{};
    std::array<char, 80> message{};
};
struct PacingInfo {
    unsigned requested{}, active{}, limit{};
    bool benchmark{}, pending{};
};
struct ThumbnailInfo {
    std::array<char, 33> guid{};
    bool open{}, ready{};
    const char* shape = "sphere";
    const char* save = "none";
};
struct PreviewInfo {
    float scale;
    bool detail, overlay;
    Finish finish;
    float angle, relief;
    bool gridVisible{};
    float gridCell{};
    uint32_t gridExtent{};
    LitPreview lit{};
    bool water = true;
    const char* mapLayer = "ecotope";
    bool passes = false;
    bool focus = false, focusPending = false, focusMiss = false;
    float focusMetres = 0, blurPixels = 0;
    bool shadows = false;
    int shadowMode = 0;
    float pageMetres = 40.f;
};
struct PixelInfo {
    View view;
    uint64_t frame;
    uint32_t width, height;
    Triple minimum, mean, maximum;
    const char* terrain = "none";
    uint32_t x = 0, y = 0;
    const char* profile = "helper";
    float scale = 1.f;
    uint64_t rgbHash = 0;
};
struct AnimationInfo {
    std::array<char, 65> state{};
    std::array<char, 33> guid{};
    uint32_t clip = UINT32_MAX;
    size_t cues{}, tracks{}, states{}, parameters{}, transitions{};
    bool playing{}, loop{}, dirty{}, pose{}, follow{};
    double seconds{}, rate{}, begin{}, end{};
    int track = -1;
    size_t morphs{};
};
struct TransitionInfo {
    size_t index{};
    std::array<char, 192> label{};
    bool truncated{};
};
struct TakeInfo {
    std::array<char, 128> name{};
    size_t index{}, count{}, tracks{}, cues{};
    double duration{}, fps{};
    bool playable{}, truncated{};
};
struct CueInfo {
    std::array<char, 256> tag{};
    bool sound{}, truncated{};
    double time{};
};
struct ExchangeInfo {
    const char* job = "idle";
    std::string folderId, asset, sceneAsset;
    uint64_t tiles{}, height{}, masks{};
};
struct ResolutionInfo {
    std::optional<ecotope::GridChannel> channel;
    unsigned channelCount{};
    unsigned source{}, width{}, cooked{};
    float world{}, sourcePitch{}, pitch{}, targetMetres{};
    unsigned maskWidth{};
    const char* filter = "adaptive";
    std::array<unsigned, 6> divisors{}; // world, height, ecotope, density, coverage, nav
    bool dirty{};
    const char* job = "idle";
    std::string terrain, sceneAsset;
};
struct PageInfo {
    uint32_t count{}, added{}, slots{}, keys{}, pending{}, registered{}, published{}, key{};
    std::array<uint32_t, 3> weather{};
    uint64_t bytes{};
    bool running{}, ready{};
    float hour{};
    const char* issue{};
    std::string folder;
};
struct ProbeInfo {
    bool armed{};
    uint32_t count{}, selected = UINT32_MAX;
    float lift{}, radius{}, influence{};
    Triple position{};
};
struct NotesInfo {
    uint64_t revision{};
    unsigned total{};
    bool dirty{}, conflict{};
    int index = -1;
    unsigned kind{}, offset{};
    Triple position{};
    std::string text;
};
struct LightingInfo {
    uint32_t shadowFaces = 0;
    Lighting op{};
    uint32_t node = UINT32_MAX, sorted = UINT32_MAX;
    uint64_t frame{}, baseline{}, pairs{};
    uint32_t width{}, height{}, tiles{}, affected{}, overlap{}, p95{}, peak{};
    uint32_t added{}, removed{}, retained{};
    uint32_t approximate{}, accurate{}, final{};
    bool member{}, detailed{}, dual{}, valid{}, readback{}, ddgiBounce{};
    uint32_t face{};
    float range{}, inner{}, outer{}, fov{};
    Triple eye{}, forward{};
    size_t samples{};
    double gpuMedian{}, gpuP95{};
    bool passTiming{};
    tour::ProceduralPaths paths;
    const char* type = "none";
    const char* view = "off";
};
struct LayerInfo {
    uint32_t layer{}, changed{}, undo{}, redo{};
    float radius{}, strength{};
    bool on{}, dirty{};
};
struct ConsoleInfo {
    console::Level level{};
    uint64_t first{}, last{}, id{};
    uint32_t shown{}, retained{};
    bool query{};
    std::string text;
};
struct SelectionInfo {
    Selection selection;
};
struct LayoutInfo {
    bool quad, panels;
    int active;
    bool helpersMain;
    bool light{};
};
struct MapInfo {
    bool visible, channels, terrain, follow, pending;
    const char* tool;
    float x, z, scale;
    float opacity = 1.f;
};
struct PanelInfo {
    const char* key;
    bool open, visible, pending, separate;
};
struct ThemeInfo {
    size_t index{}, loaded{}, total{};
};
struct WorkspaceInfo {
    Workspace mode;
    bool world, prefab, graphDirty;
    std::array<char, 33> selected{};
};
struct AssetInfo {
    int64_t next = 0;
    std::array<char, 33> guid{};
    std::array<char, 25> kind{};
    std::array<char, 101> name{};
    bool truncated = false;
};

struct WorkInfo {
    WorkMode mode{};
    uint64_t session{}, project{}, cursor{};
};
using ChangeInfo = AssetChange;
struct AnimationAssetInfo {
    uint64_t version{}, cursor{};
    size_t cues{}, takes{};
    double duration{}, fps{};
};
struct Result {
    const char* error = nullptr; // static protocol codes only
    uint64_t scene = 0;
    uint32_t primary = UINT32_MAX;
    Tool tool = Tool::Other;
    size_t selected = 0, undo = 0, redo = 0;
    size_t heights = 0, stamps = 0, masks = 0;
    bool tourDirty = false;
    const char* inspector = "none"; // static page identifiers only
    std::variant<std::monostate,
                 BrushInfo,
                 PresetInfo,
                 TipInfo,
                 ChannelInfo,
                 ChannelInputs,
                 ChannelFilters,
                 ChannelTest,
                 ChannelOperation,
                 ChannelHistory,
                 ScatterInfo,
                 NearbyInfo,
                 GraphInfo,
                 particles::FileInfo,
                 particles::Info,
                 WireInfo,
                 KnobInfo,
                 SourceInfo,
                 PrototypeInfo,
                 PinInfo,
                 PinValue,
                 NodeInfo,
                 NodeFlagsInfo,
                 AudioSourceInfo,
                 StudioInfo,
                 TextureInfo,
                 TransformInfo,
                 MatrixInfo,
                 ReferenceInfo,
                 PrefabInfo,
                 GizmoInfo,
                 GroundInfo,
                 FrameInfo,
                 orientation::Lens,
                 BoundsInfo,
                 RayInfo,
                 ProjectionInfo,
                 ScreenInfo,
                 FootprintInfo,
                 ChannelFootprint,
                 TerrainInfo,
                 CanopyInfo,
                 EcotopeInfo,
                 RegionInfo,
                 MarkerInfo,
                 NodePage,
                 ViewInfo,
                 RaySceneInfo,
                 RayInspectionInfo,
                 LevelInfo,
                 MemoryInfo,
                 GpuInfo,
                 GpuPassInfo,
                 RenderInfo,
                 ThumbnailInfo,
                 PreviewInfo,
                 PacingInfo,
                 GameInfo,
                 PixelInfo,
                 AnimationInfo,
                 TransitionInfo,
                 TakeInfo,
                 CueInfo,
                 WorkspaceInfo,
                 ThemeInfo,
                 ProbeInfo,
                 ConsoleInfo,
                 LayerInfo,
                 SelectionInfo,
                 LightingInfo,
                 NotesInfo,
                 PageInfo,
                 LayoutInfo,
                 ExchangeInfo,
                 ResolutionInfo,
                 PanelInfo,
                 MapInfo,
                 WorkInfo,
                 ChangeInfo,
                 AnimationAssetInfo,
                 AssetInfo>
        data{};
    std::optional<size_t> changed{}, raised{};
};

// One socket worker and bounded live and clip slots. Only the editor thread calls this
// interface. The worker has no route to an EditorApp or its documents.
class Endpoint {
  public:
    Endpoint();
    ~Endpoint();
    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;
    bool start(const Config& config, std::string& error);
    uint16_t port() const;
    void stop();
    bool failed() const;
    std::optional<Action> take(bool interrupt = false);
    uint64_t owner() const;
    bool clipCurrent() const;
    void publish(Status status,
                 std::optional<Result> result = {},
                 std::optional<Result> clipResult = {});

  private:
    struct Server;
    std::unique_ptr<Server> server;
};
} // namespace editor::tcp
