// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// .tour ASCII scene overlay: writer/parser + cook-cluster replay.
// See Engine/Asset/tour.h for the format contract.

#include <Engine/Asset/prefab_reference.h>
#include <Engine/Asset/tour.h>
#include <Engine/Asset/vertex_colors.h>
#include <Engine/Placement/brush_tip_io.h>
#include <Engine/Renderer/gpu_scene_hlod_recipe.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <random>
#include <regex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/matrix_decompose.hpp>

#include <Engine/App/world_page.h>
#include <Engine/Placement/placement_audio_runtime.h>
#include <Engine/Placement/placement_terrain.h>
#include <Engine/Scene/scene.h>
#include <Engine/Utils/ktx_error_texture.h>

#include <ktx.h>

namespace tour {
namespace {

std::string Quote(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\')
            o.push_back('\\');
        o.push_back(c);
    }
    o.push_back('"');
    return o;
}

// Tokenize one line: whitespace split, double-quote grouping with
// backslash escapes, '//' comment starts outside quotes. An explicitly
// quoted empty string ("") yields one empty token (so cook lines with
// empty quoted values, e.g. -lmExcludeKw "" / -cubemapName "", round-trip
// instead of swallowing the next flag).
std::vector<std::string> Tokenize(std::string_view line) {
    std::vector<std::string> toks;
    std::string cur;
    bool inQ = false;
    bool esc = false;
    bool tokActive = false; // any chars or quote pairing for the
                            // current token (preserves "")
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (esc) {
            cur.push_back(c);
            tokActive = true;
            esc = false;
            continue;
        }
        if (c == '\\' && inQ) {
            esc = true;
            continue;
        }
        if (c == '"') {
            inQ = !inQ;
            tokActive = true;
            continue;
        }
        // Metadata and editor settings are opaque, including semicolons
        // inside quotes. Never append the statement terminator on reload.
        if (!inQ && c == ';' && !toks.empty() &&
            (toks.front() == "editorSet" || toks.front() == "fileInfo" ||
             toks.front() == "sourceEdit"))
            break;
        if (!inQ && c == '/' && i + 1 < line.size() && line[i + 1] == '/')
            break;
        if (!inQ && std::isspace((unsigned char)c)) {
            if (tokActive) {
                toks.push_back(cur);
                cur.clear();
                tokActive = false;
            }
            continue;
        }
        cur.push_back(c);
        tokActive = true;
    }
    if (tokActive)
        toks.push_back(cur);
    return toks;
}

bool ParseU32(const std::string& s, uint32_t& out) {
    unsigned long long v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size())
        return false;
    out = uint32_t(v);
    return true;
}

bool ParseDouble(const std::string& s, double& out) {
    try {
        size_t n = 0;
        out = std::stod(s, &n);
        return n == s.size();
    } catch (...) {
        return false;
    }
}

const char* FlagVal(bool b) {
    return b ? "1" : "0";
}

// A name is a single DAG component (not a path). '/' is reserved for
// MDagPath-like lookup, and whitespace-only names cannot identify nodes.
static bool ValidNodeName(const std::string& name) {
    return name.find_first_not_of(" \t\r\n") != std::string::npos &&
           name.find('/') == std::string::npos;
}

static bool CreatesNode(Verb v) {
    return v == Verb::CreateNode || v == Verb::CreateTransform || v == Verb::CreateLight ||
           v == Verb::CreateTerrain || v == Verb::CreateGiVolume || v == Verb::CreateCubemap ||
           v == Verb::CreateCamera || v == Verb::CreateAudioSource || v == Verb::CreateAudioRoom;
}

static bool ValidCommandNodeName(const Command& c) {
    if (CreatesNode(c.verb) || c.verb == Verb::Rename)
        return ValidNodeName(c.text);
    if ((c.verb == Verb::SetLightAttr || c.verb == Verb::SetGiVolumeAttr ||
         c.verb == Verb::SetCubemapAttr || c.verb == Verb::SetCamAttr ||
         c.verb == Verb::SetAudioAttr || c.verb == Verb::SetAudioRoomAttr) &&
        c.text == "name")
        return ValidNodeName(c.name);
    return true;
}

// One command line (Maya setAttr flavor: non-scalar values carry an
// explicit -type — double3/float4/string/bool/enum; plain scalars stay
// bare). `indent` prefixes the line: "" top-level, "\t" for -ref
// properties tabulated under their create.

// LOGICAL TARGET KEYS (the Item-6 resolution layer): emitted after the
// -n token when the command carries them — the recorded uuid (the
// strongest key, file-stable across re-imports that shift numeric ids)
// and/or the recorded node name. Replay resolves uuid-exact -> unique
// name -> DAG path suffix -> the numeric id as the disambiguator (the
// Delete discipline, generalized). withName=false on the ATTR verbs:
// their c.name is the attr payload ("name"/"cookie"/string values),
// never a target key. Absent keys + a valid id keep the legacy line
// shape byte-identical.
static void WriteTargetKeys(std::ostream& f, const Command& c, bool withName) {
    if (!c.uuid.empty())
        f << " -uuid " << c.uuid;
    if (withName && !c.name.empty())
        f << " -name " << Quote(c.name);
}
// The -n token: emitted only when the command carries a numeric target
// (logical-only lines — uuid/name keys, no id — omit it; the parse
// accepts both).
static void WriteNodeToken(std::ostream& f, const Command& c) {
    if (c.node != UINT32_MAX)
        f << " -n " << c.node;
}

// The attach/remove AUDIO-ROOM association addressing: a created-family
// ref (-ref k -owner <family> — which family the index addresses rides
// c.text) or a plain cluster id. Uuid keys ride WriteTargetKeys like
// every attr verb.
static void WriteRoomTarget(std::ostream& f, const Command& c) {
    if ((c.node & kCreateRefFamilyMask) == kCreateAudioRoomRefBase) {
        f << "-ref " << (c.node & ~kCreateAudioRoomRefBase) << " -owner audioRoom";
    } else if ((c.node & kCreateRefFamilyMask) == kCreateGiVolumeRefBase) {
        f << "-ref " << (c.node & ~kCreateGiVolumeRefBase) << " -owner givolume";
    } else if ((c.node & kCreateRefFamilyMask) == kCreateTransformRefBase)
        f << "-ref " << (c.node & ~kCreateTransformRefBase) << " -owner transform";
    else if (c.node != UINT32_MAX)
        f << "-n " << c.node;
    WriteTargetKeys(f, c, false);
}

// THE LOGICAL-TARGET VERB SET (the Item-6 resolution layer): commands
// whose node slot may be addressed by -uuid <hex> / -name "<name>"
// instead of (or alongside) the bare -n <cluster id>. The replay
// resolves the Delete chain — uuid exact -> unique full name -> DAG
// path suffix -> the numeric id as the disambiguator. Split in two:
// the GENERIC node verbs (rename/setAttr/assignMaterial/the flag
// verbs/parent) take BOTH keys; the typed ATTR verbs keep c.name as
// their PAYLOAD (attr "name"/"cookie"/string values) and take uuid
// only. Excluded by design: Delete (own logical path), SetUuid (it
// ASSIGNS the identity — numeric target only), the create verbs (the
// symbolic -p parentRef form is their logical lane) and the -ref
// create-family addressing (creation-order stable within a file).
static bool IsGenericNodeVerb(Verb v) {
    return v == Verb::Rename || v == Verb::SetTranslate || v == Verb::SetRotate ||
           v == Verb::SetScale || v == Verb::AssignMaterial || v == Verb::SetNoLightmap ||
           v == Verb::SetLightmap || v == Verb::SetDitherCloseup ||
           v == Verb::SetCastsVolumetricShadow || v == Verb::SetIgnoreSdfBake ||
           v == Verb::SetStatic || v == Verb::SetVisibility || v == Verb::Parent ||
           v == Verb::SetHlodRecipe || v == Verb::SetVertexColors;
}
static bool IsAttrNodeVerb(Verb v) {
    return v == Verb::AttachTriggerVolume || v == Verb::RemoveTriggerVolume ||
           v == Verb::SetTriggerVolumeAttr || v == Verb::AttachPhysicsBody ||
           v == Verb::RemovePhysicsBody || v == Verb::SetPhysicsBodyAttr ||
           v == Verb::AttachGiVolume || v == Verb::RemoveGiVolume || v == Verb::SetLightAttr ||
           v == Verb::SetGiVolumeAttr || v == Verb::SetCubemapAttr || v == Verb::SetCamAttr ||
           v == Verb::SetAudioAttr || v == Verb::AddAudioSound || v == Verb::RemoveAudioSound ||
           v == Verb::SetAudioRoomAttr || v == Verb::AttachAudioRoom || v == Verb::RemoveAudioRoom;
}
static bool IsLogicalNodeVerb(Verb v) {
    return IsGenericNodeVerb(v) || IsAttrNodeVerb(v);
}

static void WriteCommandLine(std::ostream& f,
                             const Command& c,
                             const char* indent,
                             brush::TipStream& tips) {
    // The GI bake unit hash folds the authored OBB's full float matrix
    // bitwise. Default stream precision (6 significant digits) loses
    // float bits at SaveTour, so the pak's replayed-volume hash differed
    // from the first bake. Emit all GI-volume float operands with enough
    // digits to round-trip binary32 geometry and double scalar attributes.
    // Terrain coordinates and strengths also need round-trip precision.
    // Quantizing a single stamp changes the input of all later smooths.
    const auto previousPrecision = f.precision();
    if (c.verb == Verb::CreateGiVolume || c.verb == Verb::SetGiVolumeAttr ||
        c.verb == Verb::SetCamAttr || c.verb == Verb::TerrainPaint ||
        c.verb == Verb::CreateTerrain || (c.verb == Verb::CreateNode && c.nodeType == "terrain"))
        f << std::setprecision(std::numeric_limits<double>::max_digits10);
    // Keep creation and subsequent gizmo edits at the same precision.
    // Six significant digits can shift a kilometre-scale pivot on reload.
    else if (c.verb == Verb::SetTranslate || c.verb == Verb::SetRotate ||
             c.verb == Verb::SetScale || c.verb == Verb::CreateTransform ||
             (c.verb == Verb::CreateNode && c.nodeType == "transform"))
        f << std::setprecision(std::numeric_limits<float>::max_digits10);
    f << indent;
    switch (c.verb) {
    case Verb::Rename:
        f << "rename";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " " << Quote(c.text);
        break;
    case Verb::SetTranslate:
        f << "setAttr";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -at translate -type \"double3\" -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z;
        break;
    case Verb::SetRotate:
        f << "setAttr";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -at rotate -type \"double3\" -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z;
        break;
    case Verb::SetScale:
        f << "setAttr";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -at scale -type \"double3\" -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z;
        break;
    case Verb::SetVertexColors:
        f << "setVertexColors";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -at " << c.text;
        break;
    case Verb::AssignMaterial:
        f << "assignMaterial";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -m " << c.material;
        break;
    case Verb::SetMatAttr:
        f << "setMatAttr -m " << c.material << " -at " << c.text;
        if (c.text == "baseColor" || c.text == "emissive" || c.text == "layers")
            f << " -type \"float4\" -t " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z << " "
              << c.vec4.w;
        else if (c.text == "alphaMode")
            f << " -t " << (c.number < 0.5 ? "opaque" : c.number < 1.5 ? "mask" : "blend");
        else
            f << " -v " << c.number;
        break;
    case Verb::SetNoLightmap:
        f << "setNoLightmap";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -type \"bool\" -v " << FlagVal(c.flag);
        break;
    case Verb::SetLightmap:
        f << "setLightmap";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -type \"bool\" -v " << FlagVal(c.flag);
        break;
    case Verb::SetDitherCloseup:
        f << "setDitherCloseup";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -type \"bool\" -v " << FlagVal(c.flag);
        break;
    case Verb::SetCastsVolumetricShadow:
        f << "setCastsVolumetricShadow";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -type \"bool\" -v " << FlagVal(c.flag);
        break;
    case Verb::SetIgnoreSdfBake:
        f << "setIgnoreSdfBake";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -type \"bool\" -v " << FlagVal(c.flag);
        break;
    case Verb::SetVisibility:
        f << "setVisibility";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -type \"bool\" -v " << FlagVal(c.flag);
        break;
    case Verb::SetHlodRecipe:
        f << "setHlodRecipe";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -type \"string\" -v " << Quote(c.text);
        break;
    case Verb::SetStatic:
        f << "setStatic";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        f << " -type \"bool\" -v " << FlagVal(c.flag);
        break;
    case Verb::Delete:
        f << "delete";
        if (!c.uuid.empty())
            f << " -uuid " << c.uuid;
        f << " -n " << c.node;
        if (!c.name.empty())
            f << " -name " << Quote(c.name);
        break;
    case Verb::SetUuid:
        f << "uuid -n " << c.node << " -v " << c.uuid;
        break;
    case Verb::CreateNode: {
        // Unified form (new files write ONLY this): createNode
        // -at <type> with the per-type payload below. -p is the
        // parent: bare id (legacy) or quoted name/path/uuid.
        if (c.nodeType == "exportSettings") {
            f << "createNode -at exportSettings -name " << Quote(c.text);
            break;
        }
        f << "createNode -at " << c.nodeType << " -p ";
        if (!c.parentRef.empty())
            f << Quote(c.parentRef);
        else
            f << c.node;
        f << " -name " << Quote(c.text);
        if (c.nodeType == "transform") {
            if (!c.uuid.empty())
                f << " -uuid " << Quote(c.uuid);
            f << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " " << c.vec4.x << " "
              << c.vec4.y << " " << c.vec4.z << " -s " << c.svec.x << " " << c.svec.y << " "
              << c.svec.z;
        } else if (c.nodeType == "pointLight" || c.nodeType == "spotLight") {
            if (!c.uuid.empty())
                f << " -uuid " << Quote(c.uuid);
            f << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " " << c.vec4.y << " "
              << c.vec4.z << " " << c.vec4.w << " " << c.number << " " << (c.flag ? 1 : 0) << " "
              << c.node2;
        } else if (c.nodeType == "terrain") {
            f << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " " << c.vec4.x << " "
              << c.vec4.y << " " << c.vec4.z << " " << c.vec4.w << " " << c.number << " "
              << (c.node2 & 0xFFFFu) << " " << ((c.node2 >> 16) & 0xFFFFu) << " -m " << c.material;
        } else if (c.nodeType == "givolume") {
            // -t packs local position (box center: x y z) +
            // priority spacing insideFade outsideFade
            // (7 values); -s packs local size (full extents).
            f << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " " << c.vec4.x << " "
              << c.vec4.y << " " << c.vec4.z << " " << c.vec4.w << " -s " << c.svec.x << " "
              << c.svec.y << " " << c.svec.z;
        } else if (c.nodeType == "cubemap") {
            // -t packs local position (pinned probe: x y z);
            // -v packs the influence radius (m).
            f << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " -v " << c.number;
        } else if (c.nodeType == "camera") {
            // -t packs local position + rotation-deg (x y z rx
            // ry rz) + lens (projFloat fovY near far orthoHalfH).
            f << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " " << c.svec.x << " "
              << c.svec.y << " " << c.svec.z << " " << c.vec4.x << " " << c.vec4.y << " "
              << c.vec4.z << " " << c.vec4.w << " " << c.number;
        }
        // System types (material/file/image) carry no payload, and
        // exportSettings too (its settings ride setExportAttr lines
        // tabulated under the create): the line above is the whole
        // record.
        break;
    }
    case Verb::SetSchema:
    case Verb::SetEnvVolume:
        f << (c.verb == Verb::SetSchema ? "setSchema" : "setEnvVolume") << " -ref "
          << (c.node & ~kCreateTransformRefBase);
        if (c.verb == Verb::SetSchema) {
            f << " -at " << c.text;
            if (c.flag)
                f << " -v " << Quote(c.name);
        }
        f << " -t" << std::setprecision(std::numeric_limits<float>::max_digits10);
        for (float v : c.schemaFields)
            f << " " << v;
        break;
    case Verb::CreateTransform: {
        // -t packs local position + rotation: x y z rx ry rz
        // (rotation in degrees — editor convention); -s packs
        // local scale sx sy sz. -p is the parent: bare id
        // (legacy) or quoted name/path/uuid.
        f << "createTransform";
        if (!c.uuid.empty())
            f << " -uuid " << Quote(c.uuid);
        if (c.flag)
            f << " -root";
        else if (!c.parentRef.empty())
            f << " -p " << Quote(c.parentRef);
        else
            f << " -p " << c.node;
        f << " -name " << Quote(c.text) << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z
          << " " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z << " -s " << c.svec.x << " "
          << c.svec.y << " " << c.svec.z;
        break;
    }
    case Verb::Parent:
        f << "parent";
        WriteNodeToken(f, c);
        WriteTargetKeys(f, c, true);
        if (!c.parentRef.empty())
            f << " -p " << Quote(c.parentRef);
        else
            f << " -p " << c.node2;
        if (c.parentLocal) {
            f << " -type \"affine\" -t"
              << std::setprecision(std::numeric_limits<double>::max_digits10);
            for (int col = 0; col < 4; ++col)
                for (int row = 0; row < 3; ++row)
                    f << ' ' << (*c.parentLocal)[col][row];
        }
        break;
    case Verb::CreateLight: {
        // -t packs position + every scalar: x y z intensity range
        // innerDeg outerDeg static01 shadow01 (9 values). -p is the
        // parent: bare id (legacy) or quoted name/path/uuid.
        f << "createLight -p ";
        if (!c.parentRef.empty())
            f << Quote(c.parentRef);
        else
            f << c.node;
        if (!c.uuid.empty())
            f << " -uuid " << Quote(c.uuid);
        f << " -name " << Quote(c.text) << " -at " << (c.vec4.x >= 1.5f ? "spot" : "point")
          << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " " << c.vec4.y << " "
          << c.vec4.z << " " << c.vec4.w << " " << c.number << " " << (c.flag ? 1 : 0) << " "
          << c.node2;
        break;
    }
    case Verb::CreateTerrain: {
        // -t packs position + mesh params: x y z size res height
        // freq seed tilesX tilesZ (10 values); -m is the cluster
        // material pool index; the tile split rides node2 packed as
        // tilesX | (tilesZ << 16). -p is the parent: bare id
        // (legacy) or quoted name/path/uuid.
        f << "createTerrain -p ";
        if (!c.parentRef.empty())
            f << Quote(c.parentRef);
        else
            f << c.node;
        f << " -name " << Quote(c.text) << " -at terrain"
          << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " " << c.vec4.x << " "
          << c.vec4.y << " " << c.vec4.z << " " << c.vec4.w << " " << c.number << " "
          << (c.node2 & 0xFFFFu) << " " << ((c.node2 >> 16) & 0xFFFFu) << " -m " << c.material;
        break;
    }
    case Verb::CreateGiVolume: {
        // -t packs local position (box center: x y z) + priority
        // spacing insideFade outsideFade (7 values); -s packs local
        // size (full extents: sx sy sz). -p is the parent: bare id
        // (legacy) or quoted name/path/uuid.
        f << "createGiVolume -p ";
        if (!c.parentRef.empty())
            f << Quote(c.parentRef);
        else
            f << c.node;
        f << " -name " << Quote(c.text) << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z
          << " " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z << " " << c.vec4.w << " -s "
          << c.svec.x << " " << c.svec.y << " " << c.svec.z;
        break;
    }
    case Verb::CreateCubemap: {
        // -t packs local position (pinned probe: x y z); -v packs
        // the influence radius (m). -p is the parent: bare id
        // (legacy) or quoted name/path/uuid.
        f << "createCubemap -p ";
        if (!c.parentRef.empty())
            f << Quote(c.parentRef);
        else
            f << c.node;
        f << " -name " << Quote(c.text) << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z
          << " -v " << c.number;
        break;
    }
    case Verb::CreateCamera: {
        // -t packs local position + rotation-deg (x y z rx ry rz) +
        // lens (projFloat fovY near far orthoHalfH, 11 values); -at
        // echoes "camera" (unified createNode form). -p is the parent:
        // bare id (legacy) or quoted name/path/uuid.
        f << "createCamera -p ";
        if (!c.parentRef.empty())
            f << Quote(c.parentRef);
        else
            f << c.node;
        f << " -name " << Quote(c.text) << " -at camera"
          << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z << " " << c.svec.x << " "
          << c.svec.y << " " << c.svec.z << " " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z
          << " " << c.vec4.w << " " << c.number;
        break;
    }
    case Verb::SetCamAttr: {
        // Same addressing shape as setLightAttr (-ref k of the k-th
        // createCamera, else -n cluster id). Scalars ride -v; name
        // rides -v as a string; projection rides -v as 0/1.
        f << "setCamAttr ";
        if ((c.node & kCreateRefFamilyMask) == kCreateCameraRefBase)
            f << "-ref " << (c.node & ~kCreateCameraRefBase);
        else if (c.node != UINT32_MAX)
            f << "-n " << c.node;
        WriteTargetKeys(f, c, false);
        f << " -at " << c.text;
        if (c.text == "name")
            f << " -type \"string\" -v " << Quote(c.name);
        else if (c.text == "position" || c.text == "rotation")
            f << " -type \"double3\" -t " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z;
        else if (c.text == "projection")
            f << " -v " << (c.number >= 0.5 ? 1 : 0);
        else
            f << " -v " << c.number;
        break;
    }
    case Verb::CreateAudioSource: {
        // -t packs local position (x y z); -at echoes "audioSource"
        // (unified createNode form). -p is the parent: bare id
        // (legacy) or quoted name/path/uuid. The payload rides
        // setAudioAttr / addAudioSound lines (the exportSettings
        // pattern), so nothing else lives here.
        f << "createAudioSource -p ";
        if (!c.parentRef.empty())
            f << Quote(c.parentRef);
        else
            f << c.node;
        f << " -name " << Quote(c.text) << " -at audioSource"
          << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z;
        break;
    }
    case Verb::SetAudioAttr: {
        // Same addressing shape as the other typed attr verbs (-ref k
        // of the k-th createAudioSource, else -n cluster id). Bools
        // ride -type "bool" -v on|off; name rides -v as a string;
        // position rides -t as a triple; scalars ride -v.
        f << "setAudioAttr ";
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase)
            f << "-ref " << (c.node & ~kCreateAudioSourceRefBase);
        else if (c.node != UINT32_MAX)
            f << "-n " << c.node;
        WriteTargetKeys(f, c, false);
        f << " -at " << c.text;
        if (c.text == "name")
            f << " -type \"string\" -v " << Quote(c.name);
        else if (c.text == "position")
            f << " -type \"double3\" -t " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z;
        else if (c.text == "spatial" || c.text == "playOnLoad")
            f << " -type \"bool\" -v " << (c.flag ? "on" : "off");
        else
            f << " -v " << c.number;
        break;
    }
    case Verb::AddAudioSound: {
        // -name is the slot's stable identifier; -source the
        // authoring-time asset reference; -v the slot gain; -loop the
        // slot's loop default (always emitted — the explicit, exact
        // round-trip form).
        f << "addAudioSound ";
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase)
            f << "-ref " << (c.node & ~kCreateAudioSourceRefBase);
        else if (c.node != UINT32_MAX)
            f << "-n " << c.node;
        WriteTargetKeys(f, c, false);
        f << " -name " << Quote(c.text) << " -source " << Quote(c.name) << " -v " << c.number
          << " -loop " << (c.flag ? "on" : "off");
        break;
    }
    case Verb::RemoveAudioSound: {
        f << "removeAudioSound ";
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase)
            f << "-ref " << (c.node & ~kCreateAudioSourceRefBase);
        else if (c.node != UINT32_MAX)
            f << "-n " << c.node;
        WriteTargetKeys(f, c, false);
        f << " -name " << Quote(c.text);
        break;
    }
    case Verb::CreateAudioRoom: {
        // The unified createNode form (the save spelling): -t packs
        // local position, -s the FULL box extents, -at echoes
        // "audioRoom". The payload rides setAudioRoomAttr lines.
        f << "createNode -at audioRoom -p ";
        if (!c.parentRef.empty())
            f << Quote(c.parentRef);
        else
            f << c.node;
        f << " -name " << Quote(c.text) << " -t " << c.vec.x << " " << c.vec.y << " " << c.vec.z
          << " -s " << c.svec.x << " " << c.svec.y << " " << c.svec.z;
        break;
    }
    case Verb::AttachPhysicsBody:
    case Verb::RemovePhysicsBody: {
        f << (c.verb == Verb::AttachPhysicsBody ? "attachPhysicsBody " : "removePhysicsBody ");
        WriteRoomTarget(f, c);
        break;
    }
    case Verb::SetPhysicsBodyAttr: {
        f << "setPhysicsBodyAttr ";
        WriteRoomTarget(f, c);
        f << " -at " << c.text;
        if (c.text == "sensor")
            f << " -type \"bool\" -v " << (c.flag ? "on" : "off");
        else
            f << " -v " << c.number;
        break;
    }
    case Verb::AttachTriggerVolume:
    case Verb::RemoveTriggerVolume: {
        f << (c.verb == Verb::AttachTriggerVolume ? "attachTriggerVolume "
                                                  : "removeTriggerVolume ");
        WriteRoomTarget(f, c);
        break;
    }
    case Verb::SetTriggerVolumeAttr: {
        f << "setTriggerVolumeAttr ";
        WriteRoomTarget(f, c);
        f << " -at " << c.text;
        if (c.text == "tag")
            f << " -type \"string\" -v " << Quote(c.name);
        else
            f << " -type \"bool\" -v " << (c.flag ? "on" : "off");
        break;
    }
    case Verb::AttachGiVolume:
    case Verb::RemoveGiVolume: {
        f << (c.verb == Verb::AttachGiVolume ? "attachGiVolume " : "removeGiVolume ");
        WriteRoomTarget(f, c);
        break;
    }
    case Verb::AttachAudioRoom: {
        f << "attachAudioRoom ";
        WriteRoomTarget(f, c);
        break;
    }
    case Verb::RemoveAudioRoom: {
        f << "removeAudioRoom ";
        WriteRoomTarget(f, c);
        break;
    }
    case Verb::SetAudioRoomAttr: {
        // -ref k of the k-th created node of EITHER family (the owner
        // rides the ref's base bit: audioRoom | givolume), else -n
        // cluster id. Bools ride -type "bool" -v on|off; name rides
        // -v as a string; the shape triples ride -t; scalars ride -v.
        f << "setAudioRoomAttr ";
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioRoomRefBase)
            f << "-ref " << (c.node & ~kCreateAudioRoomRefBase);
        else if ((c.node & kCreateRefFamilyMask) == kCreateGiVolumeRefBase)
            f << "-ref " << (c.node & ~kCreateGiVolumeRefBase) << " -owner givolume";
        else if ((c.node & kCreateRefFamilyMask) == kCreateTransformRefBase)
            f << "-ref " << (c.node & ~kCreateTransformRefBase) << " -owner transform";
        else if (c.node != UINT32_MAX)
            f << "-n " << c.node;
        WriteTargetKeys(f, c, false);
        f << " -at " << c.text;
        if (c.text == "name")
            f << " -type \"string\" -v " << Quote(c.name);
        else if (c.text == "position" || c.text == "rotation" || c.text == "size")
            f << " -type \"double3\" -t " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z;
        else if (c.text == "enabled")
            f << " -type \"bool\" -v " << (c.flag ? "on" : "off");
        else
            f << " -v " << c.number;
        break;
    }
    case Verb::TerrainPaint: {
        // -t packs: worldX worldZ radius flattenTarget (4 values);
        // -v carries strength; -ref names the k-th createTerrain.
        f << "terrainPaint " << (c.flag ? "-continue " : "") << "-ref "
          << (c.node & ~kCreateTerrainRefBase) << " -at " << c.text << " -t " << c.vec4.x << " "
          << c.vec4.y << " " << c.vec4.z << " " << c.vec4.w << " -v " << c.number;
        if (c.terrainTip.patterned() || c.text == "rake")
            f << " -pattern " << Quote(tips.encode(c.terrainTip));
        break;
    }
    case Verb::SetLightAttr: {
        f << "setLightAttr ";
        if ((c.node & kCreateRefFamilyMask) == kCreateLightRefBase)
            f << "-ref " << (c.node & ~kCreateLightRefBase);
        else if (c.node != UINT32_MAX)
            f << "-n " << c.node;
        WriteTargetKeys(f, c, false);
        f << " -at " << c.text;
        if (c.text == "color" || c.text == "position" || c.text == "rotation")
            f << " -type \"double3\" -t " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z;
        else if (c.text == "name" || c.text == "cookie")
            f << " -type \"string\" -v " << Quote(c.name);
        else if (c.text == "static" || c.text == "shadow" || c.text == "ddgiBounce")
            f << " -type \"bool\" -v " << (c.flag ? "on" : "off");
        else if (c.text == "layerMask" || c.text == "receiverMask" || c.text == "shadowFaces")
            f << " -v " << uint32_t(c.number); // exact 32-bit mask (no float precision loss)
        else
            f << " -v " << c.number;
        break;
    }
    case Verb::SetGiVolumeAttr: {
        // Same addressing shape as setLightAttr (-ref k of the k-th
        // createGiVolume, else -n cluster id). Triples (position,
        // rotation-deg, size) ride -t; name rides -v as a string;
        // scalars (priority, spacing, inside, outside) ride -v.
        f << "setGiVolumeAttr ";
        if ((c.node & kCreateRefFamilyMask) == kCreateGiVolumeRefBase)
            f << "-ref " << (c.node & ~kCreateGiVolumeRefBase);
        else if ((c.node & kCreateRefFamilyMask) == kCreateTransformRefBase)
            f << "-ref " << (c.node & ~kCreateTransformRefBase) << " -owner transform";
        else if (c.node != UINT32_MAX)
            f << "-n " << c.node;
        WriteTargetKeys(f, c, false);
        f << " -at " << c.text;
        if (c.text == "position" || c.text == "rotation" || c.text == "size")
            f << " -type \"double3\" -t " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z;
        else if (c.text == "name")
            f << " -type \"string\" -v " << Quote(c.name);
        else if (c.text == "optlayout")
            // The optimizer's seed: -v spacing, -t = the lattice phase
            // (the reader accepts the scalar-only shape too — phase
            // zero — which is all the pre-phase writer emitted).
            f << " -v " << c.number << " -t " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z;
        else
            f << " -v " << c.number;
        break;
    }
    case Verb::SetCubemapAttr: {
        // Same addressing shape as setGiVolumeAttr (-ref k of the k-th
        // createCubemap, else -n cluster id). Position rides -t;
        // name rides -v as a string; radius rides -v.
        f << "setCubemapAttr ";
        if ((c.node & kCreateRefFamilyMask) == kCreateCubemapRefBase)
            f << "-ref " << (c.node & ~kCreateCubemapRefBase);
        else if (c.node != UINT32_MAX)
            f << "-n " << c.node;
        WriteTargetKeys(f, c, false);
        f << " -at " << c.text;
        if (c.text == "position")
            f << " -type \"double3\" -t " << c.vec4.x << " " << c.vec4.y << " " << c.vec4.z;
        else if (c.text == "name")
            f << " -type \"string\" -v " << Quote(c.name);
        else
            f << " -v " << c.number;
        break;
    }
    case Verb::SetExportAttr: {
        // -ref is the profile's file ordinal, independent of spatial nodes.
        // Bools ride -type "bool" -v on|off; strings ride -type
        // "string" -v quoted; scalars ride -v (the field set is
        // ::tour::SceneExportSettings — the WorldSettings-style export config).
        f << "setExportAttr ";
        if ((c.node & kCreateRefFamilyMask) == kCreateExportRefBase)
            f << "-ref " << (c.node & ~kCreateExportRefBase);
        else
            f << "-n " << c.node;
        f << " -at " << c.text;
        if (c.text == "lodRatios" || c.text == "lmExcludeKw")
            f << " -type \"string\" -v " << Quote(c.name);
        else if (c.text == "meshopt" || c.text == "lods" || c.text == "lightmap" ||
                 c.text == "cubemap" || c.text == "cubemapOctree" || c.text == "cubemapNight" ||
                 c.text == "meshlets" || c.text == "giVolumes" || c.text == "giWorld" ||
                 c.text == "maskTransmission" || c.text == "autoKtx" || c.text == "ignoreVfs")
            f << " -type \"bool\" -v " << (c.flag ? "on" : "off");
        else
            f << " -v " << c.number;
        break;
    }
    }
    // The recorded name rides the -name TARGET KEY on the generic node
    // verbs (a real flag since the logical-target layer); the trailing
    // comment stays for every other carrier (the attr-verb payloads,
    // SetUuid's recorded name, the creates).
    if (!c.name.empty() && !IsGenericNodeVerb(c.verb))
        f << " // " << c.name;
    f << ";\n";
    f.precision(previousPrecision);
}

} // namespace

bool OverrideAttrFromString(const std::string& s, OverrideAttr& out) {
    if (s == "visibility" || s == "hidden" || s == "hide") {
        out = OverrideAttr::Visibility;
        return true;
    }
    if (s == "material") {
        out = OverrideAttr::Material;
        return true;
    }
    if (s == "noLightmap" || s == "no_light_map") {
        out = OverrideAttr::NoLightmap;
        return true;
    }
    if (s == "lightmap") {
        out = OverrideAttr::Lightmap;
        return true;
    }
    if (s == "ditherCloseup" || s == "dither" || s == "dither_closeup") {
        out = OverrideAttr::DitherCloseup;
        return true;
    }
    if (s == "static") {
        out = OverrideAttr::Static;
        return true;
    }
    if (s == "volumetricShadow" || s == "castsVolumetricShadow") {
        out = OverrideAttr::VolumetricShadow;
        return true;
    }
    if (s == "ignoreSdfBake" || s == "ignoreSdf") {
        out = OverrideAttr::IgnoreSdfBake;
        return true;
    }
    if (s == "plug") {
        out = OverrideAttr::Plug;
        return true;
    }
    return false;
}

bool ApplyExportAttr(::tour::SceneExportSettings& es, const Command& c, std::string* warnOut) {
    // The ONE attr -> field mapping (the replay's SetExportAttr case, the
    // editor live path, and ExportSettingsFromDoc's doc walk all run
    // this — identical results by construction). Value rides flag
    // (bools), name (strings) or number (scalars); unknown attrs
    // warn-and-skip through warnOut (never fatal).
    const std::string& a = c.text;
    if (a == "meshopt")
        es.meshopt = c.flag;
    else if (a == "lods")
        es.lods = c.flag;
    else if (a == "lodRatios")
        es.lodRatios = c.name;
    else if (a == "lodError")
        es.lodError = std::max(float(c.number), 0.0f);
    else if (a == "lightmap")
        es.lightmap = c.flag;
    else if (a == "lmMetersPerTexel")
        es.lmMetersPerTexel = std::max(float(c.number), 1e-4f);
    else if (a == "lmLobes")
        es.lmLobes = std::clamp(uint32_t(std::max(c.number, 0.0)), 1u, 32u);
    else if (a == "lmAtlasWidth")
        es.lmAtlasWidth = std::max(uint32_t(std::max(c.number, 0.0)), 16u);
    else if (a == "lmRays")
        es.lmRays = std::max(uint32_t(std::max(c.number, 0.0)), 1u);
    else if (a == "lmProxyRes")
        es.lmProxyRes = std::clamp(int(c.number), 0, 256);
    else if (a == "lmExcludeSmall")
        es.lmExcludeSmall = std::max(float(c.number), 0.0f);
    else if (a == "lmExcludeKw")
        es.lmExcludeKw = c.name;
    else if (a == "cubemap")
        es.cubemap = c.flag;
    else if (a == "cubemapSize")
        es.cubemapSize = std::max(uint32_t(std::max(c.number, 0.0)), 4u);
    else if (a == "cubemapRays")
        es.cubemapRays = std::max(uint32_t(std::max(c.number, 0.0)), 1u);
    else if (a == "cubemapNight")
        es.cubemapNight = c.flag;
    else if (a == "cubemapOctreeBudget")
        es.cubemapOctreeBudget = uint32_t(std::clamp(c.number, 1.0, 1000000.0));
    else if (a == "cubemapOctree")
        es.cubemapOctree = c.flag;
    else if (a == "cubemapOctreeMax")
        es.cubemapOctreeMax = std::max(float(c.number), 0.25f);
    else if (a == "cubemapOctreeMin")
        es.cubemapOctreeMin = std::clamp(float(c.number), 0.125f, es.cubemapOctreeMax);
    else if (a == "cubemapOctreeDepth")
        es.cubemapOctreeDepth = std::min(uint32_t(std::max(c.number, 0.0)), 8u);
    else if (a == "cubemapExtraRadius")
        es.cubemapExtraRadius = std::max(float(c.number), 0.5f);
    else if (a == "meshlets")
        es.meshlets = c.flag;
    else if (a == "meshletMaxVerts")
        es.meshletMaxVerts = std::clamp(uint32_t(std::max(c.number, 0.0)), 3u, 255u);
    else if (a == "meshletMaxTris")
        es.meshletMaxTris = std::clamp(uint32_t(std::max(c.number, 0.0)), 1u, 512u);
    else if (a == "meshletConeWeight")
        es.meshletConeWeight = std::clamp(float(c.number), 0.0f, 1.0f);
    else if (a == "giVolumes")
        es.giVolumes = c.flag;
    else if (a == "giWorld")
        ; // RETIRED (the .sggi world-field bake died with the octree —
          // stage 3 of the octree retirement): acknowledge + ignore, so
          // old tours' exportSettings nodes keep loading without a warn
          // per attr.
    else if (a == "maskTransmission")
        es.maskTransmission = c.flag;
    else if (a == "autoKtx")
        es.autoKtx = c.flag;
    else if (a == "ignoreVfs")
        es.ignoreVfs = c.flag;
    else {
        if (warnOut)
            *warnOut = "unknown exportSettings attr '" + a + "' (skipped)";
        return false;
    }
    return true;
}

bool ExportSettingsFromDoc(const Doc& doc, ::tour::SceneExportSettings& out, std::string* warnOut) {
    // Pre-replay read of the scene's exportSettings node (Cook.exe/
    // Pak.exe merge the tour defaults BEFORE the definition build
    // consumes the meshopt/LOD/meshlet configs — the replayed scene
    // does not exist yet at their merge points). The singleton rule:
    // the FIRST createNode -at exportSettings wins; only its -ref-
    // addressed attr lines apply (-n forms address replay-minted ids,
    // which do not exist here — the replay reports them if they were
    // ever valid). The replay consumes the SAME lines through the SAME
    // ApplyExportAttr mapping, so the results agree by construction.
    uint32_t createCount = 0;
    const Command* create = nullptr;
    bool have = false;
    for (const Command& c : doc.commands) {
        if (c.verb == Verb::CreateNode && c.nodeType == "exportSettings") {
            if (!have) {
                have = true;
                create = &c; // FIRST wins (the singleton rule)
            }
            ++createCount;
        } else if (c.verb == Verb::SetExportAttr) {
            if ((c.node & kCreateRefFamilyMask) == kCreateExportRefBase &&
                (c.node & ~kCreateExportRefBase) == 0) {
                std::string w;
                if (!ApplyExportAttr(out, c, &w) && warnOut) {
                    if (!warnOut->empty())
                        *warnOut += "\n";
                    *warnOut += w;
                }
            } // Later profiles are inactive in this cook.
        }
    }
    if (have && createCount > 1 && warnOut) {
        if (!warnOut->empty())
            *warnOut += "\n";
        *warnOut += std::to_string(createCount) +
                    " exportSettings nodes - the FIRST wins (remove the "
                    "duplicates)";
    }
    return have;
}

const char* OverrideAttrName(OverrideAttr a) {
    switch (a) {
    case OverrideAttr::Visibility:
        return "visibility";
    case OverrideAttr::Material:
        return "material";
    case OverrideAttr::NoLightmap:
        return "noLightmap";
    case OverrideAttr::Lightmap:
        return "lightmap";
    case OverrideAttr::DitherCloseup:
        return "ditherCloseup";
    case OverrideAttr::Static:
        return "static";
    case OverrideAttr::VolumetricShadow:
        return "volumetricShadow";
    case OverrideAttr::IgnoreSdfBake:
        return "ignoreSdfBake";
    case OverrideAttr::Plug:
        return "plug";
    }
    return "?";
}

bool OverridePatternMatches(const std::string& pattern, const std::string& nodeName) {
    if (pattern.empty())
        return false;
    try {
        std::regex rx(pattern, std::regex::ECMAScript | std::regex::optimize);
        return std::regex_search(nodeName, rx);
    } catch (...) {
        return false;
    }
}

std::string DescribeOverride(const OverrideRule& r) {
    char buf[512];
    if (r.attr == OverrideAttr::Plug)
        std::snprintf(buf,
                      sizeof(buf),
                      "override /%s/ .%s -> %s%s",
                      r.pattern.c_str(),
                      r.plug.c_str(),
                      r.value.kind == tour::plugs::Kind::Boolean  ? (r.value.boolean ? "on" : "off")
                      : r.value.kind == tour::plugs::Kind::String ? r.value.text.c_str()
                                                                  : "number",
                      r.enabled ? "" : " [off]");
    else if (r.attr == OverrideAttr::Material)
        std::snprintf(buf,
                      sizeof(buf),
                      "override /%s/ .%s -> mat.%u%s",
                      r.pattern.c_str(),
                      OverrideAttrName(r.attr),
                      r.material,
                      r.enabled ? "" : " [off]");
    else
        std::snprintf(buf,
                      sizeof(buf),
                      "override /%s/ .%s = %d%s",
                      r.pattern.c_str(),
                      OverrideAttrName(r.attr),
                      r.flag ? 1 : 0,
                      r.enabled ? "" : " [off]");
    return buf;
}

std::string Fingerprint(const std::string& path) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec)
        return {};
    const auto mt = std::filesystem::last_write_time(path, ec);
    if (ec)
        return {};
    char buf[64];
    std::snprintf(buf,
                  sizeof(buf),
                  "%llx:%llx",
                  (unsigned long long)sz,
                  (unsigned long long)mt.time_since_epoch().count());
    return buf;
}

std::string SerializeShapePlacements(const Doc& doc) {
    std::ostringstream out;
    out << std::setprecision(9);
    for (const ShapePlacement& placement : doc.shapePlacements) {
        out << "shapeInstance -name " << Quote(placement.name) << " -source "
            << Quote(placement.source) << " -t " << placement.position.x << ' '
            << placement.position.y << ' ' << placement.position.z << " -color "
            << placement.color.x << ' ' << placement.color.y << ' ' << placement.color.z
            << " -enabled " << (placement.enabled ? "on" : "off") << ";\n";
    }
    return out.str();
}

static constexpr size_t kHeightRunLimit = 128;

static void WriteSources(std::ostream& f, const Doc& doc) {
    // A six-digit default can move a placed building by centimetres on save.
    const auto priorPrecision = f.precision(std::numeric_limits<float>::max_digits10);
    for (const ReferenceCmd& r : doc.references) {
        const bool sourceVerb = r.asset && !r.root;
        f << (sourceVerb ? "source" : "reference");
        if (r.root)
            f << " -root"; // the scene's own source: no placeholder/ns
        if (r.instance)
            f << " -instance";
        f << " -n " << r.parent;
        if (!PrefabById(r))
            f << (sourceVerb ? " -p " : " -source ") << Quote(r.source);
        if (!r.guid.empty())
            f << " -guid " << r.guid;
        if (!r.name.empty())
            f << " -name " << Quote(r.name);
        if (sourceVerb && r.resident)
            f << " -resident";
        if (r.local)
            f << " -local " << (r.localRoot ? 1 : 0);
        if (!r.root && (!r.asset || r.local) && !r.nameSpace.empty())
            f << " -namespace " << Quote(r.nameSpace);
        if (r.hasTranslate || r.hasRotate) {
            f << " -t " << r.translate.x << " " << r.translate.y << " " << r.translate.z;
            if (r.hasRotate)
                f << " " << r.rotate.x << " " << r.rotate.y << " " << r.rotate.z;
        }
        if (r.hasScale)
            f << " -s " << r.scale.x << " " << r.scale.y << " " << r.scale.z;
        if (!r.enabled)
            f << " -enabled off";
        f << ";\n";
        if (!r.localEdits.empty()) {
            std::istringstream lines(r.localEdits);
            for (std::string line; std::getline(lines, line);)
                f << "sourceEdit " << Quote(line) << ";\n";
        }
    }
    f.precision(priorPrecision);
}

static void WriteLocalCommands(std::ostream& f, const Doc& doc) {
    // Tabulated create properties (Maya createNode + setAttr flavor):
    // -ref-addressed setLightAttr (-ref k of the k-th light-family
    // create), TerrainPaint (-ref k of the k-th terrain-family create),
    // setGiVolumeAttr (-ref k of the k-th GI-volume-family create) and
    // setExportAttr (-ref k of the k-th exportSettings create) ride
    // directly under their create, tab-indented.
    // Families span both spellings (legacy createLight/createTerrain/
    // createGiVolume AND unified createNode pointLight/spotLight/
    // terrain/givolume) in one file-order index each, so -ref indices
    // resolve identically.
    auto createFamily = [](const Command& c) -> int {
        if (c.verb == Verb::CreateLight)
            return 0;
        if (c.verb == Verb::CreateTerrain)
            return 1;
        if (c.verb == Verb::CreateGiVolume)
            return 2;
        if (c.verb == Verb::CreateCubemap)
            return 3;
        if (c.verb == Verb::CreateCamera)
            return 4;
        if (c.verb == Verb::CreateAudioSource)
            return 6;
        if (c.verb == Verb::CreateAudioRoom)
            return 7;
        if (c.verb == Verb::CreateNode) {
            if (c.nodeType == "pointLight" || c.nodeType == "spotLight")
                return 0;
            if (c.nodeType == "terrain")
                return 1;
            if (c.nodeType == "givolume")
                return 2;
            if (c.nodeType == "cubemap")
                return 3;
            if (c.nodeType == "camera")
                return 4;
            if (c.nodeType == "exportSettings")
                return 5;
            if (c.nodeType == "audioSource")
                return 6;
            if (c.nodeType == "audioRoom")
                return 7;
        }
        return -1;
    };
    brush::TipStream tips;
    std::vector<char> cmdConsumed(doc.commands.size(), 0);
    for (size_t i = 0; i < doc.commands.size(); ++i) {
        if (cmdConsumed[i])
            continue;
        const Command& c = doc.commands[i];
        WriteCommandLine(f, c, "", tips);
        const int family = createFamily(c);
        if (family < 0)
            continue;
        // k = this create's file-order index within its family.
        size_t k = 0;
        for (size_t m = 0; m < i; ++m)
            if (createFamily(doc.commands[m]) == family)
                ++k;
        for (size_t j = 0; j < doc.commands.size(); ++j) {
            if (cmdConsumed[j])
                continue;
            const Command& d = doc.commands[j];
            const bool child =
                (family == 0 && d.verb == Verb::SetLightAttr &&
                 (d.node & kCreateLightRefBase) != 0 && (d.node & ~kCreateLightRefBase) == k) ||
                (family == 1 && d.verb == Verb::TerrainPaint &&
                 (d.node & kCreateTerrainRefBase) != 0 && (d.node & ~kCreateTerrainRefBase) == k) ||
                (family == 2 &&
                 (d.verb == Verb::SetGiVolumeAttr ||
                  ((d.verb == Verb::SetAudioRoomAttr || d.verb == Verb::AttachAudioRoom ||
                    d.verb == Verb::RemoveAudioRoom) &&
                   d.text != "audioRoom")) &&
                 (d.node & kCreateGiVolumeRefBase) != 0 &&
                 (d.node & ~kCreateGiVolumeRefBase) == k) ||
                (family == 3 && d.verb == Verb::SetCubemapAttr &&
                 (d.node & kCreateCubemapRefBase) != 0 && (d.node & ~kCreateCubemapRefBase) == k) ||
                (family == 4 && d.verb == Verb::SetCamAttr &&
                 (d.node & kCreateCameraRefBase) != 0 && (d.node & ~kCreateCameraRefBase) == k) ||
                (family == 5 && d.verb == Verb::SetExportAttr &&
                 (d.node & kCreateExportRefBase) != 0 && (d.node & ~kCreateExportRefBase) == k) ||
                (family == 6 &&
                 (d.verb == Verb::SetAudioAttr || d.verb == Verb::AddAudioSound ||
                  d.verb == Verb::RemoveAudioSound) &&
                 (d.node & kCreateAudioSourceRefBase) != 0 &&
                 (d.node & ~kCreateAudioSourceRefBase) == k) ||
                (family == 7 &&
                 (d.verb == Verb::SetAudioRoomAttr || d.verb == Verb::AttachAudioRoom ||
                  d.verb == Verb::RemoveAudioRoom) &&
                 (d.node & kCreateAudioRoomRefBase) != 0 &&
                 (d.node & ~kCreateAudioRoomRefBase) == k && d.text != "givolume");
            if (child) {
                WriteCommandLine(f, d, "\t", tips);
                cmdConsumed[j] = 1;
            }
        }
    }
    // Wide Clarisse-style overrides (ordered; later wins at replay).
    for (const OverrideRule& r : doc.overrides) {
        f << "override -pattern " << Quote(r.pattern) << " -at " << OverrideAttrName(r.attr);
        if (r.attr == OverrideAttr::Material)
            f << " -m " << r.material;
        else if (r.attr == OverrideAttr::Plug) {
            f << " -name " << Quote(r.plug);
            switch (r.value.kind) {
            case tour::plugs::Kind::Boolean:
                f << " -type bool -v " << FlagVal(r.value.boolean);
                break;
            case tour::plugs::Kind::Number:
                f << " -type double -t " << r.value.number;
                break;
            case tour::plugs::Kind::String:
                f << " -type string -t " << Quote(r.value.text);
                break;
            }
        } else
            f << " -v " << FlagVal(r.flag);
        f << " -enabled " << (r.enabled ? "on" : "off") << ";\n";
    }
}

std::string LocalSourceEdits(const Doc& doc) {
    std::ostringstream stream;
    WriteSources(stream, doc);
    WriteLocalCommands(stream, doc);
    return stream.str();
}

bool SaveTour(const std::string& path,
              const Doc& doc,
              std::string& err,
              HeightEncoding encoding,
              const std::string& publishedName) {
    if (doc.placedSounds.size() > MaxPlacedSounds ||
        !std::all_of(doc.placedSounds.begin(), doc.placedSounds.end(), ValidPlacedSound)) {
        err = "Invalid placement audio graph or sound";
        return false;
    }
    // Validate before truncating the destination; invalid authored names
    // are an error, never a request to generate a fallback identity.
    for (const Command& c : doc.commands) {
        if (!ValidCommandNodeName(c)) {
            err = "tour: create/rename requires a non-empty node name (no '/')";
            return false;
        }
    }
    for (const ReferenceCmd& r : doc.references) {
        if (PrefabById(r) && !ValidPrefabId(r.guid)) {
            err = "tour: invalid prefab repository GUID";
            return false;
        }
        if (!r.root && !ValidNodeName(r.name)) {
            err = "tour: non-root reference/source requires -name";
            return false;
        }
        if ((r.local && (!r.asset || r.instance || r.root || r.source.empty())) ||
            (!r.local && (r.localRoot || !r.localEdits.empty()))) {
            err = "tour: invalid local source";
            return false;
        }
        if (!r.nameSpace.empty() &&
            (r.root || (r.asset && !r.local) || !ValidNodeName(r.nameSpace) ||
             r.nameSpace.find(':') != std::string::npos)) {
            err = "tour: invalid reference namespace";
            return false;
        }
    }
    for (const FileNode& n : doc.fileNodes) {
        if (!ValidNodeName(n.name)) {
            err = "tour: fileNode requires -name";
            return false;
        }
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        err = "cannot write: " + path;
        return false;
    }
    // Maya-style header: scene name + last-modified stamp (the old
    // source-asset/cluster-space comment lines are gone).
    {
        std::string name = publishedName.empty() ? path : publishedName;
        const size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos)
            name = name.substr(slash + 1);
        std::replace_if(
            name.begin(), name.end(), [](char c) { return c == '\r' || c == '\n'; }, ' ');
        std::time_t now = std::time(nullptr);
        char stamp[64] = {};
        if (std::tm* lt = std::localtime(&now))
            std::strftime(stamp, sizeof(stamp), "%a, %b %d, %Y %I:%M:%S %p", lt);
        f << "//Name: " << name << "\n";
        f << "//Last modified: " << stamp << "\n";
    }
    // Keep bake references at the head for readers that inspect only the
    // prefix. The settings loop at the tail skips these keys.
    for (const auto& [k, v] : doc.editorSettings)
        if (k == "bake.gicook.guid" || k == "bake.cubemap.guid")
            f << "editorSet -k " << Quote(k) << " -v " << Quote(v) << ";\n";
    // `source` is DEPRECATED (geometry may come entirely from
    // references): written only when the session actually has one.
    if (!doc.source.empty() || !doc.fingerprint.empty())
        f << "source -p " << Quote(doc.source) << " -fingerprint " << Quote(doc.fingerprint)
          << ";\n";
    // References FIRST (Maya file-block order), then the fileInfo
    // constants block, then the command list.
    // VERB SPLIT: `reference` references another .tour SCENE; sourced
    // MESH ASSETS (.geometry/.mesh blobs placed under a node) serialize
    // as the per-node `source` verb (`source -n <p> -p "<blob>"`) —
    // meshes never ride `reference`. ROOT entries always keep
    // `reference -root` (the scene's own source is the sourcing
    // semantic itself; every existing model tour records it that way).
    WriteSources(f, doc);
    // fileInfo constants (Maya fileInfo block): fixed format metadata,
    // then anything the doc carries.
    {
        bool hasApp = false, hasProduct = false, hasVersion = false;
        for (const auto& [k, v] : doc.fileInfo) {
            if (k == "application")
                hasApp = true;
            if (k == "product")
                hasProduct = true;
            if (k == "version")
                hasVersion = true;
        }
        if (!hasApp)
            f << "fileInfo -k " << Quote("application") << " -v " << Quote("tourmaline-tour")
              << ";\n";
        if (!hasProduct)
            f << "fileInfo -k " << Quote("product") << " -v " << Quote("Tourmaline") << ";\n";
        if (!hasVersion)
            f << "fileInfo -k " << Quote("version") << " -v " << Quote(std::to_string(kTourVersion))
              << ";\n";
        for (const auto& [k, v] : doc.fileInfo)
            f << "fileInfo -k " << Quote(k) << " -v " << Quote(v) << ";\n";
    }
    // Procedural source placements belong to the scene; they are not
    // transient editor settings and must survive .tour save/reload.
    f << SerializeShapePlacements(doc);
    if (!doc.placedSounds.empty()) {
        std::ostringstream audio;
        audio.imbue(std::locale::classic());
        audio << std::setprecision(9);
        for (const auto& s : doc.placedSounds)
            audio << "placedSound " << s.graph << (s.bed ? " bed " : " point ") << Quote(s.sound)
                  << ' ' << s.position.x << ' ' << s.position.y << ' ' << s.position.z << ' '
                  << s.gain << ' ' << s.inner << ' ' << s.outer
                  << (s.program.empty() ? "" : " " + s.program) << ";\n";
        f << audio.str();
    }
    // File nodes (Maya file/image declarations): cooked records — the
    // cooker consumes them for KTX conversion. One line per node.
    for (const FileNode& fn : doc.fileNodes) {
        if (fn.path.empty())
            continue; // half-written record: skip (mirrors image load)
        const char* cs = (fn.colorspace != 0) ? "linear" : "srgb";
        const char* wrap = "repeat";
        if (fn.wrap == 1)
            wrap = "clamp";
        else if (fn.wrap == 2)
            wrap = "mirrored";
        const char* filter = (fn.filter != 0) ? "nearest" : "linear";
        f << "fileNode -name " << Quote(fn.name) << " -path " << Quote(fn.path) << " -colorspace "
          << cs << " -wrap " << wrap << " -filter " << filter << ";\n";
    }
    // Material-asset imports (ordered; see MaterialAssetCmd): replayed
    // BEFORE the command list so later assignMaterial pool indices match
    // the authoring session. The default seed carries no path.
    for (const MaterialAssetCmd& ma : doc.materialAssets) {
        if (ma.editorDefault) {
            f << "materialAsset -default";
            if (!ma.name.empty())
                f << " -name " << Quote(ma.name);
            f << ";\n";
            continue;
        }
        if (ma.path.empty())
            continue; // half-written record: skip (mirrors fileNode)
        f << "materialAsset -path " << Quote(ma.path);
        if (!ma.name.empty())
            f << " -name " << Quote(ma.name);
        f << ";\n";
    }
    // Texture-asset imports (ordered; see TextureAssetCmd): replayed
    // BEFORE the material-asset records so .texture pool entries resolve
    // exactly like the authoring session.
    for (const TextureAssetCmd& ta : doc.textureAssets) {
        if (ta.path.empty())
            continue; // half-written record: skip (mirrors fileNode)
        f << "textureAsset -path " << Quote(ta.path);
        if (!ta.name.empty())
            f << " -name " << Quote(ta.name);
        f << ";\n";
    }
    // Fixture cookie recipes: one record per light, occluders listed by
    // stable node UUID. Baking regenerates the output asset; the recipe
    // survives SaveTour/LoadTour independent of transient editor selection.
    for (const LightCookieBake& bake : doc.lightCookieBakes) {
        f << "lightCookieBake -light " << Quote(bake.lightUuid) << " -output " << Quote(bake.output)
          << " -resolution " << bake.resolution << " -samples " << bake.samples << " -radius "
          << bake.emitterRadius << " -distance " << bake.captureDistance << " -softness "
          << bake.softnessPixels;
        for (const auto& uuid : bake.occluderUuids)
            f << " -occluder " << Quote(uuid);
        f << ";\n";
    }
    if (!doc.terrainGuid.empty()) {
        f << "terrainAsset -guid " << doc.terrainGuid << " -width " << doc.terrainWidth << " ;\n";
        // A sculpt session can leave thousands of sparse overrides in each
        // recovery save. Group contiguous overrides in scratch files only.
        // Each run stores its count and exactly four hex digits per sample,
        // most significant first. Isolated samples keep the decimal form.
        if (!doc.terrainHeights.empty()) {
            constexpr std::string_view prefix = "terrainHeight -n ";
            constexpr std::string_view suffix = " ;\n";
            constexpr size_t maxRow = prefix.size() + 10 + 10 + 4 * kHeightRunLimit + suffix.size();
            std::string batch(64 * 1024, '\0');
            auto* next = batch.data();
            const auto end = next + batch.size();
            auto append = [&](std::string_view word) {
                next = std::copy(word.begin(), word.end(), next);
            };
            const auto& samples = doc.terrainHeights;
            for (size_t i = 0; i < samples.size();) {
                const auto [index, height] = samples[i];
                size_t count = 1;
                if (encoding == HeightEncoding::Runs) {
                    const auto limit = std::min(kHeightRunLimit, samples.size() - i);
                    while (count < limit && samples[i + count].first == uint64_t(index) + count)
                        ++count;
                }
                if (size_t(end - next) < maxRow) {
                    f.write(batch.data(), next - batch.data());
                    next = batch.data();
                }
                append(prefix);
                next = std::to_chars(next, end, index).ptr;
                if (count == 1) {
                    append(" -v ");
                    next = std::to_chars(next, end, height).ptr;
                } else {
                    append(" -run ");
                    next = std::to_chars(next, end, count).ptr;
                    *next++ = ' ';
                    constexpr char hex[] = "0123456789abcdef";
                    for (size_t j = 0; j < count; ++j) {
                        auto v = samples[i + j].second;
                        *next++ = hex[v >> 12];
                        *next++ = hex[(v >> 8) & 15];
                        *next++ = hex[(v >> 4) & 15];
                        *next++ = hex[v & 15];
                    }
                }
                append(suffix);
                i += count;
            }
            f.write(batch.data(), next - batch.data());
        }
    }

    // GI-asset bindings (ordered; see GiAssetCmd): the scene's baked-GI
    // identification, doc-level state like the pool imports above. The
    // bake owner upserts these at bake time; the -ref indices are the
    // GI-volume family refs (the k-th createGiVolume in file order — the
    // same grammar setGiVolumeAttr -ref uses). The -hash carries the
    // bake-input hash at bake time (the pak gate's freshness check).
    for (const GiAssetCmd& ga : doc.giAssets) {
        if (ga.source.empty())
            continue; // half-written record: skip (mirrors fileNode)
        const char* kindText = ga.kind == GiAssetCmd::Kind::GiVolume   ? "givolume"
                               : ga.kind == GiAssetCmd::Kind::Captures ? "captures"
                                                                       : "world";
        f << "giAsset -kind " << kindText;
        if (ga.kind == GiAssetCmd::Kind::GiVolume) {
            const uint32_t family = ga.ref & kCreateRefFamilyMask;
            f << " -ref " << (ga.ref & ~family);
            if (family == kCreateTransformRefBase)
                f << " -owner transform";
        }
        f << " -source " << Quote(ga.source);
        if (!ga.guid.empty())
            f << " -guid " << ga.guid;
        if (!ga.bakedHash.empty())
            f << " -hash " << ga.bakedHash;
        f << ";\n";
    }
    WriteLocalCommands(f, doc);
    // Directed, typed plug connections are serialized independently of
    // override regex rules. Evaluation is deferred until nodes exist.
    for (const auto& c : doc.connections)
        f << "connectAttr -m " << c.source.node << " -name " << Quote(c.source.plug) << " -n "
          << c.destination.node << " -at " << Quote(c.destination.plug) << ";\n";
    // Editor-only settings (editorSet): persisted for the editor, never
    // applied at cook (ApplyTourToCluster ignores doc.editorSettings). The
    // bake-ref guids were already written at the head.
    for (const auto& [k, v] : doc.editorSettings) {
        if (k == "bake.gicook.guid" || k == "bake.cubemap.guid")
            continue;
        f << "editorSet -k " << Quote(k) << " -v " << Quote(v) << ";\n";
    }
    // (The cook block is GONE: the export settings are the scene's
    // exportSettings NODE — createNode -at exportSettings + setExportAttr
    // commands above carry them.)
    // A buffered write can fail at close (for example on a full disk).
    // Only report success when the caller can publish a complete file.
    f.close();
    if (!f.good()) {
        err = "write failed: " + path;
        return false;
    }
    return true;
}

// -n <id> / -m <id> / -p <id> / -at <name> / -t <nums...> / -v <num|word>
// -pattern <regex> / -enabled <on|off> (override rules only)
// -source <path> / -name <word> (reference lines only)
// -ref <k> (setLightAttr on the k-th createLight, terrainPaint on the
// k-th createTerrain, setGiVolumeAttr on the k-th createGiVolume in the doc)
// -uuid <hex> (delete addressing / uuid lines)
// -type <datatype> (setAttr value flavor, informational)
// -s <nums...> (createTransform scale triple)
struct Flags {
    bool hasN = false, hasM = false, hasP = false, hasAt = false;
    uint32_t n = 0, m = 0, p = 0;
    std::string pStr; // -p symbolic form (name/path/uuid)
    bool hasPStr = false;
    std::string at;
    std::vector<std::string> t;    // -t values
    std::vector<std::string> svec; // -s values (createTransform scale)
    bool hasS = false;
    std::string v; // -v value (raw)
    bool hasV = false;
    bool hasRef = false;
    uint32_t ref = 0; // createLight creation-order index
    std::string pattern;
    bool hasPattern = false;
    bool continueStroke = false;
    bool enabled = true;
    bool hasEnabled = false;
    std::string source;
    bool hasSource = false;
    std::string name;
    bool hasName = false;
    std::string nameSpace;
    bool hasNamespace = false;
    bool root = false; // -root (reference lines only: the scene's
                       // own source, inlined without placeholder/ns)
    bool hasRoot = false;
    bool instance = false; // -instance (reference lines: shared-prototype placement)
    bool hasInstance = false;
    std::string uuid; // -uuid <hex> (delete addressing / uuid lines)
    bool hasUuid = false;
    std::string guid; // -guid <hex> (reference asset identity:
                      // the source file's .meta GUID, stable across
                      // moves/renames; -source stays as fallback)
    bool hasGuid = false;
    std::string type; // -type <datatype> (setAttr value flavor)
    bool hasType = false;
    std::string kind; // -kind <world|givolume|captures> (giAsset records)
    bool hasKind = false;
    std::string hash; // -hash <hex> (giAsset bake-input hashes)
    bool hasHash = false;
    bool loop = false; // -loop on|off (addAudioSound slot default)
    bool hasLoop = false;
    std::string owner; // -owner <family> (attachAudioRoom targeting:
                       // which created family a -ref indexes)
    bool hasOwner = false;
};

static bool ParseFlagWord(const std::string& w, bool& out) {
    if (w == "1" || w == "on" || w == "true" || w == "yes") {
        out = true;
        return true;
    }
    if (w == "0" || w == "off" || w == "false" || w == "no") {
        out = false;
        return true;
    }
    return false;
}

static bool ParseFlags(const std::vector<std::string>& toks,
                       size_t from,
                       Flags& f,
                       std::string& err,
                       int lineNo) {
    for (size_t i = from; i < toks.size();) {
        const std::string& k = toks[i];
        if ((k == "-n" || k == "-m") && i + 1 < toks.size()) {
            std::string idTok = toks[i + 1];
            if (!idTok.empty() && idTok.back() == ';')
                idTok.pop_back();
            uint32_t v = 0;
            if (!ParseU32(idTok, v)) {
                err = "line " + std::to_string(lineNo) + ": bad id '" + toks[i + 1] + "'";
                return false;
            }
            if (k == "-n") {
                f.hasN = true;
                f.n = v;
            } else {
                f.hasM = true;
                f.m = v;
            }
            i += 2;
        } else if (k == "-p" && i + 1 < toks.size()) {
            // Parent: bare number (legacy id) or quoted name/path/uuid
            // (symbolic form — string/dag addressing + uuid coverage
            // for unnamed nodes).
            std::string idTok = toks[i + 1];
            if (!idTok.empty() && idTok.back() == ';')
                idTok.pop_back();
            uint32_t v = 0;
            if (ParseU32(idTok, v)) {
                f.hasP = true;
                f.p = v;
            } else {
                f.hasPStr = true;
                f.pStr = idTok;
            }
            i += 2;
        } else if (k == "-at" && i + 1 < toks.size()) {
            f.hasAt = true;
            f.at = toks[i + 1];
            // A line-ending ';' GLUES to the previous token when no
            // space separates them (the tokenizer only emits ';' as its
            // own token after a space) - strip it or the attr/plug name
            // carries the terminator into every lookup (the connectAttr
            // roundtrip bug: -at "physics.mass"; parsed as
            // "physics.mass;" and the plug registry Find failed).
            if (!f.at.empty() && f.at.back() == ';')
                f.at.pop_back();
            i += 2;
        } else if (k == "-root") {
            f.hasRoot = true;
            f.root = true;
            ++i;
        } else if (k == "-continue" && toks.front() == "terrainPaint" && !f.continueStroke) {
            f.continueStroke = true;
            ++i;
        } else if (k == "-instance") {
            f.hasInstance = true;
            f.instance = true;
            ++i;
        } else if (k == "-t") {
            ++i;
            auto isFlag = [](const std::string& w) {
                return w == "-n" || w == "-m" || w == "-p" || w == "-at" || w == "-t" ||
                       w == "-v" || w == "-s" || w == "-pattern" || w == "-enabled" ||
                       w == "-fingerprint" || w == "-ref" || w == "-uuid" || w == "-source" ||
                       w == "-name" || w == "-type" || w == "-root" || w == "-kind" ||
                       w == "-hash" || w == "-loop" || w == "-namespace" || w == "-instance" ||
                       w == "-continue";
            };
            while (i < toks.size() && !isFlag(toks[i])) {
                std::string v = toks[i];
                bool term = false;
                if (!v.empty() && v.back() == ';') {
                    v.pop_back();
                    term = true;
                }
                f.t.push_back(v);
                ++i;
                if (term)
                    break;
            }
        } else if (k == "-s") {
            ++i;
            auto isFlag = [](const std::string& w) {
                return w == "-n" || w == "-m" || w == "-p" || w == "-at" || w == "-t" ||
                       w == "-v" || w == "-s" || w == "-pattern" || w == "-enabled" ||
                       w == "-fingerprint" || w == "-ref" || w == "-uuid" || w == "-source" ||
                       w == "-name" || w == "-type" || w == "-root" || w == "-kind" ||
                       w == "-hash" || w == "-loop" || w == "-namespace" || w == "-instance" ||
                       w == "-continue";
            };
            while (i < toks.size() && !isFlag(toks[i])) {
                std::string v = toks[i];
                bool term = false;
                if (!v.empty() && v.back() == ';') {
                    v.pop_back();
                    term = true;
                }
                f.svec.push_back(v);
                ++i;
                if (term)
                    break;
            }
            f.hasS = !f.svec.empty();
        } else if (k == "-v" && i + 1 < toks.size()) {
            f.hasV = true;
            f.v = toks[i + 1];
            if (!f.v.empty() && f.v.back() == ';')
                f.v.pop_back();
            i += 2;
        } else if (k == "-ref" && i + 1 < toks.size()) {
            std::string idTok = toks[i + 1];
            if (!idTok.empty() && idTok.back() == ';')
                idTok.pop_back();
            uint32_t v = 0;
            if (!ParseU32(idTok, v)) {
                err = "line " + std::to_string(lineNo) + ": bad ref '" + toks[i + 1] + "'";
                return false;
            }
            f.hasRef = true;
            f.ref = v;
            i += 2;
        } else if (k == "-pattern" && i + 1 < toks.size()) {
            f.hasPattern = true;
            f.pattern = toks[i + 1];
            if (!f.pattern.empty() && f.pattern.back() == ';')
                f.pattern.pop_back();
            i += 2;
        } else if (k == "-enabled" && i + 1 < toks.size()) {
            std::string w = toks[i + 1];
            if (!w.empty() && w.back() == ';')
                w.pop_back();
            bool b = true;
            if (ParseFlagWord(w, b)) {
                f.hasEnabled = true;
                f.enabled = b;
            }
            i += 2;
        } else if (k == "-source" && i + 1 < toks.size()) {
            f.hasSource = true;
            f.source = toks[i + 1];
            if (!f.source.empty() && f.source.back() == ';')
                f.source.pop_back();
            i += 2;
        } else if (k == "-name" && i + 1 < toks.size()) {
            f.hasName = true;
            f.name = toks[i + 1];
            if (!f.name.empty() && f.name.back() == ';')
                f.name.pop_back();
            i += 2;
        } else if (k == "-namespace") {
            if (i + 1 >= toks.size() || toks[i + 1] == ";" ||
                (!toks[i + 1].empty() && toks[i + 1][0] == '-')) {
                err = "line " + std::to_string(lineNo) + ": reference -namespace requires a value";
                return false;
            }
            f.hasNamespace = true;
            f.nameSpace = toks[i + 1];
            if (!f.nameSpace.empty() && f.nameSpace.back() == ';')
                f.nameSpace.pop_back();
            i += 2;
        } else if (k == "-uuid" && i + 1 < toks.size()) {
            std::string w = toks[i + 1];
            if (!w.empty() && w.back() == ';')
                w.pop_back();
            f.hasUuid = true;
            f.uuid = w;
            i += 2;
        } else if (k == "-guid" && i + 1 < toks.size()) {
            std::string w = toks[i + 1];
            if (!w.empty() && w.back() == ';')
                w.pop_back();
            f.hasGuid = true;
            f.guid = w;
            i += 2;
        } else if (k == "-kind" && i + 1 < toks.size()) {
            std::string w = toks[i + 1];
            if (!w.empty() && w.back() == ';')
                w.pop_back();
            f.hasKind = true;
            f.kind = w;
            i += 2;
        } else if (k == "-hash" && i + 1 < toks.size()) {
            std::string w = toks[i + 1];
            if (!w.empty() && w.back() == ';')
                w.pop_back();
            f.hasHash = true;
            f.hash = w;
            i += 2;
        } else if (k == "-loop" && i + 1 < toks.size()) {
            std::string w = toks[i + 1];
            if (!w.empty() && w.back() == ';')
                w.pop_back();
            bool b = false;
            if (ParseFlagWord(w, b)) {
                f.hasLoop = true;
                f.loop = b;
            }
            i += 2;
        } else if (k == "-owner" && i + 1 < toks.size()) {
            std::string w = toks[i + 1];
            if (!w.empty() && w.back() == ';')
                w.pop_back();
            f.hasOwner = true;
            f.owner = w;
            i += 2;
        } else if (k == "-type" && i + 1 < toks.size()) {
            // Value datatype (Maya -type flavor: double3/float4/
            // string/bool/enum) — informational for now: the values
            // parse exactly as before.
            std::string w = toks[i + 1];
            if (!w.empty() && w.back() == ';')
                w.pop_back();
            f.hasType = true;
            f.type = w;
            i += 2;
        } else if (k == "-fingerprint" && i + 1 < toks.size()) {
            i += 2; // handled by the source parser below
        } else {
            // positional (rename target name, source path, cook values...).
            // A bare ";" (space before the terminator) carries nothing.
            std::string pos = k;
            if (!pos.empty() && pos.back() == ';')
                pos.pop_back();
            if (!pos.empty())
                f.t.push_back(pos);
            ++i;
        }
    }
    return true;
}

// createNode -at type table (Maya node types): DAG kinds take scene
// presence (hierarchy node: transform + parentable), system kinds are
// editor-managed data with no DAG node.
static const CreateNodeType kCreateNodeTypes[] = {
    {"transform", CreateNodeKind::Dag},
    {"pointLight", CreateNodeKind::Dag},
    {"spotLight", CreateNodeKind::Dag},
    {"terrain", CreateNodeKind::Dag},
    {"givolume", CreateNodeKind::Dag},
    {"cubemap", CreateNodeKind::Dag},
    {"camera", CreateNodeKind::Dag},
    {"audioSource", CreateNodeKind::Dag},
    {"audioRoom", CreateNodeKind::Dag},
    {"exportSettings", CreateNodeKind::System},
    {"material", CreateNodeKind::System},
    {"file", CreateNodeKind::System},
    {"image", CreateNodeKind::System},
};

const CreateNodeType* CreateNodeTypes(size_t& countOut) {
    countOut = sizeof(kCreateNodeTypes) / sizeof(kCreateNodeTypes[0]);
    return kCreateNodeTypes;
}

const CreateNodeType* FindCreateNodeType(const std::string& at) {
    for (const CreateNodeType& t : kCreateNodeTypes)
        if (at == t.name)
            return &t;
    // Legacy light aliases from the createLight -at vocabulary.
    if (at == "point")
        return &kCreateNodeTypes[1];
    if (at == "spot")
        return &kCreateNodeTypes[2];
    return nullptr;
}

bool LoadTour(const std::string& path,
              Doc& doc,
              std::string& err,
              std::vector<std::string>* warnings) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        err = "cannot open: " + path;
        return false;
    }
    // Read once into the parser's backing storage. In particular, a short
    // read of a recovery file must not look like a valid shorter document.
    const std::streamoff length = f.tellg();
    std::string text;
    if (length < 0 || uintmax_t(length) > text.max_size() ||
        length > std::numeric_limits<std::streamsize>::max()) {
        err = "invalid scene length: " + path;
        return false;
    }
    text.resize(size_t(length));
    if (!f.seekg(0).read(text.data(), std::streamsize(length)) ||
        f.peek() != std::char_traits<char>::eof() || f.bad()) {
        err = "cannot read complete scene: " + path;
        return false;
    }
    return LoadTourFromString(text, doc, err, warnings);
}

bool LoadTourFromString(const std::string& text,
                        Doc& doc,
                        std::string& err,
                        std::vector<std::string>* warnings) {
    doc = Doc{};
    auto warn = [&](const std::string& w) {
        if (warnings)
            warnings->push_back(w);
    };
    auto terrainNumber = [](std::string_view token, uint32_t& result) {
        const auto end = token.data() + token.size();
        const auto parsed = std::from_chars(token.data(), end, result);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    };
    auto appendHeight = [&](std::string_view sample, std::string_view height) {
        uint32_t index, value;
        if (!terrainNumber(sample, index) || index >= doc.terrainWidth * doc.terrainWidth ||
            (!doc.terrainHeights.empty() && index <= doc.terrainHeights.back().first) ||
            !terrainNumber(height, value) || value > 65535)
            return false;
        doc.terrainHeights.emplace_back(index, uint16_t(value));
        return true;
    };
    auto appendRun =
        [&](std::string_view sample, std::string_view length, std::string_view digits) {
            uint32_t first, count;
            const auto limit = doc.terrainWidth * doc.terrainWidth;
            if (!terrainNumber(sample, first) || first >= limit ||
                (!doc.terrainHeights.empty() && first <= doc.terrainHeights.back().first) ||
                !terrainNumber(length, count) || count < 2 || count > kHeightRunLimit ||
                count > limit - first || digits.size() != count * 4)
                return false;
            uint16_t values[kHeightRunLimit];
            for (uint32_t i = 0; i < count; ++i) {
                const char* p = digits.data() + 4 * i;
                const auto parsed = std::from_chars(p, p + 4, values[i], 16);
                if (parsed.ec != std::errc{} || parsed.ptr != p + 4)
                    return false;
            }
            for (uint32_t i = 0; i < count; ++i)
                doc.terrainHeights.emplace_back(first + i, values[i]);
            return true;
        };
    brush::TipStream tips;
    std::string_view remaining(text);
    int lineNo = 0;
    while (!remaining.empty()) {
        ++lineNo;
        const auto end = remaining.find('\n');
        auto line = remaining.substr(0, end);
        remaining.remove_prefix(end == std::string_view::npos ? remaining.size() : end + 1);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        // A recovery file can contain hundreds of thousands of height samples.
        // Consume the writer's exact form without allocating a token vector.
        // Other spellings and errors keep the normal grammar and diagnostics.
        constexpr std::string_view prefix = "terrainHeight -n ";
        constexpr std::string_view separator = " -v ";
        if (line.starts_with(prefix) && line.size() >= prefix.size() + separator.size() + 4 &&
            line.ends_with(" ;")) {
            const auto body = line.substr(prefix.size(), line.size() - prefix.size() - 2);
            const auto split = body.find(' ');
            if (split != std::string_view::npos) {
                const auto first = body.substr(0, split);
                auto args = body.substr(split);
                if (args.starts_with(separator) &&
                    appendHeight(first, args.substr(separator.size())))
                    continue;
                constexpr std::string_view run = " -run ";
                if (args.starts_with(run)) {
                    args.remove_prefix(run.size());
                    const auto pos = args.find(' ');
                    if (pos != std::string_view::npos &&
                        appendRun(first, args.substr(0, pos), args.substr(pos + 1)))
                        continue;
                }
            }
        }
        auto toks = Tokenize(line);
        if (toks.empty())
            continue;
        // strip trailing ';' token
        if (toks.front() != "editorSet" && toks.front() != "fileInfo" && toks.back() == ";")
            toks.pop_back();
        if (toks.empty())
            continue;
        const std::string& verb = toks[0];
        if (verb == "sourceEdit") {
            if (toks.size() != 2 || doc.references.empty() || !doc.references.back().local) {
                err = "line " + std::to_string(lineNo) + ": sourceEdit requires a local source";
                return false;
            }
            doc.references.back().localEdits += toks[1] + "\n";
            continue;
        }
        if (verb == "source") {
            // TWO forms:
            //   TOUR-LEVEL: `source -p "<path>" [-fingerprint ...]` (no
            //   -n) — the doc's own source scene. (-p is a PATH here,
            //   not a parent id, so parse manually, not via ParseFlags.)
            //   PER-NODE ASSET: `source -n <parent> -p "<blob>" [-guid
            //   <g>] -name "<n>" [-resident] [-t x y z] [-enabled off]` — a sourced
            //   MESH ASSET (.geometry/.mesh) placed under the parent:
            //   the asset-bind semantic. Meshes never ride `reference`
            //   (that verb references another .tour scene).
            bool hasN = false;
            for (size_t i = 1; i + 1 < toks.size(); ++i)
                if (toks[i] == "-n") {
                    hasN = true;
                    break;
                }
            if (hasN) {
                ReferenceCmd r{};
                r.asset = true;
                for (size_t i = 1; i < toks.size(); ++i) {
                    std::string tok = toks[i];
                    if (!tok.empty() && tok.back() == ';')
                        tok.pop_back();
                    auto next = [&](std::string& out) {
                        if (i + 1 >= toks.size())
                            return false;
                        out = toks[i + 1];
                        if (!out.empty() && out.back() == ';')
                            out.pop_back();
                        ++i;
                        return true;
                    };
                    if (tok == "-n") {
                        std::string v;
                        if (next(v))
                            r.parent = uint32_t(std::strtoul(v.c_str(), nullptr, 10));
                    } else if (tok == "-p") {
                        std::string v;
                        if (!next(v))
                            continue;
                        r.source = v;
                    } else if (tok == "-guid") {
                        std::string v;
                        if (!next(v))
                            continue;
                        r.guid = v;
                    } else if (tok == "-name") {
                        std::string v;
                        if (!next(v))
                            continue;
                        r.name = v;
                    } else if (tok == "-enabled") {
                        std::string v;
                        if (!next(v))
                            continue;
                        ParseFlagWord(v, r.enabled);
                    } else if (tok == "-instance") {
                        // Hierarchical scene instance (shared-prototype
                        // placement). The `reference` verb is the canonical
                        // spelling; `source -instance` appears only when a
                        // SaveTour round-trips an asset (`.geometry`) source
                        // that carried -instance — parse it back so the flag
                        // survives the cook's re-save.
                        r.instance = true;
                    } else if (tok == "-local") {
                        std::string v;
                        if (!next(v) || (v != "0" && v != "1")) {
                            err = "line " + std::to_string(lineNo) + ": invalid local root";
                            return false;
                        }
                        r.local = true;
                        r.localRoot = v == "1";
                    } else if (tok == "-namespace") {
                        if (!next(r.nameSpace) || !ValidNodeName(r.nameSpace) ||
                            r.nameSpace.find(':') != std::string::npos) {
                            err = "line " + std::to_string(lineNo) + ": bad source namespace";
                            return false;
                        }
                    } else if (tok == "-resident") {
                        r.resident = true;
                    } else if (tok == "-s") {
                        for (int axis = 0; axis < 3; ++axis) {
                            std::string v;
                            double scale;
                            if (!next(v) || !ParseDouble(v, scale) || !std::isfinite(scale) ||
                                std::abs(scale) > std::numeric_limits<float>::max()) {
                                err = "line " + std::to_string(lineNo) + ": bad source scale";
                                return false;
                            }
                            r.scale[axis] = float(scale);
                        }
                        r.hasScale = true;
                    } else if (tok == "-t") {
                        auto component = [&](float& value) {
                            std::string token;
                            double number;
                            if (!next(token) || !ParseDouble(token, number) ||
                                !std::isfinite(number) ||
                                std::abs(number) > std::numeric_limits<float>::max())
                                return false;
                            value = float(number);
                            return true;
                        };
                        if (!component(r.translate.x) || !component(r.translate.y) ||
                            !component(r.translate.z)) {
                            err = "line " + std::to_string(lineNo) + ": bad source translation";
                            return false;
                        }
                        r.hasTranslate = true;
                        // Optional rotation: the 6-value -t form (x y z rx
                        // ry rz) the `reference` verb accepts. Consume three
                        // more numeric tokens when present; a following flag
                        // (-s/-enabled/...) is never a rotation value.
                        if (i + 1 < toks.size()) {
                            // The tokeniser leaves the trailing ';' attached to the
                            // final token (e.g. "-resident;"), so strip it before
                            // deciding whether the next token is a flag or a numeric
                            // rotation component.
                            std::string first = toks[i + 1];
                            if (!first.empty() && first.back() == ';')
                                first.pop_back();
                            const bool flag = first == "-local" || first == "-namespace" ||
                                              first == "-s" || first == "-enabled" ||
                                              first == "-resident" || first == "-instance" ||
                                              first == "-guid" || first == "-name" ||
                                              first == "-p" || first == "-n" || first == "-t";
                            if (!flag && !first.empty()) {
                                if (!component(r.rotate.x) || !component(r.rotate.y) ||
                                    !component(r.rotate.z)) {
                                    err =
                                        "line " + std::to_string(lineNo) + ": bad source rotation";
                                    return false;
                                }
                                r.hasRotate = true;
                            }
                        }
                    }
                }
                if ((r.local && (r.instance || r.source.empty())) ||
                    (!r.local && !r.nameSpace.empty())) {
                    err = "line " + std::to_string(lineNo) + ": invalid local source";
                    return false;
                }
                if (!r.source.empty()) {
                    if (!ValidNodeName(r.name)) {
                        err = "line " + std::to_string(lineNo) +
                              ": sourced asset requires non-empty -name";
                        return false;
                    }
                    doc.references.push_back(std::move(r));
                    continue;
                }
                // -n without -p: malformed — fall through to the
                // tour-level handler (it ignores -n) so the line warns
                // downstream instead of hard-failing here.
            }
            // source -p "<path>" [-fingerprint "<hex>"];
            for (size_t i = 1; i < toks.size(); ++i) {
                std::string tok = toks[i];
                if (!tok.empty() && tok.back() == ';')
                    tok.pop_back();
                if (tok == "-p" && i + 1 < toks.size()) {
                    doc.source = toks[i + 1];
                    if (!doc.source.empty() && doc.source.back() == ';')
                        doc.source.pop_back();
                    ++i;
                } else if (tok == "-fingerprint" && i + 1 < toks.size()) {
                    doc.fingerprint = toks[i + 1];
                    if (!doc.fingerprint.empty() && doc.fingerprint.back() == ';')
                        doc.fingerprint.pop_back();
                    ++i;
                }
            }
            continue;
        }
        if (verb == "editorSet") {
            // editorSet -k "<key>" -v "<value>"; editor-only (never cooked).
            std::string key, val;
            for (size_t i = 1; i < toks.size(); ++i) {
                if (toks[i] == "-k" && i + 1 < toks.size()) {
                    key = toks[i + 1];
                    ++i;
                } else if (toks[i] == "-v" && i + 1 < toks.size()) {
                    val = toks[i + 1];
                    ++i;
                }
            }
            if (!key.empty())
                doc.editorSettings.emplace_back(key, val);
            continue;
        }
        if (verb == "placedSound") {
            if (!toks.back().empty() && toks.back().back() == ';')
                toks.back().pop_back();
            PlacedSound sound;
            auto number = [&](size_t index, auto& value) {
                const auto& t = toks[index];
                const auto end = t.data() + t.size();
                const auto parsed = std::from_chars(t.data(), end, value);
                return parsed.ec == std::errc{} && parsed.ptr == end;
            };
            if ((toks.size() == 10 || toks.size() == 11) &&
                (toks[2] == "point" || toks[2] == "bed") &&
                doc.placedSounds.size() < MaxPlacedSounds && number(1, sound.graph) &&
                number(4, sound.position.x) && number(5, sound.position.y) &&
                number(6, sound.position.z) && number(7, sound.gain) && number(8, sound.inner) &&
                number(9, sound.outer)) {
                sound.sound = toks[3];
                sound.bed = toks[2] == "bed";
                if (toks.size() == 11) {
                    std::string packed;
                    if (!PackPlacementAudio(toks[10], packed)) {
                        err = "Invalid placement program at line " + std::to_string(lineNo);
                        return false;
                    }
                    sound.program = toks[10];
                }
                if (ValidPlacedSound(sound)) {
                    doc.placedSounds.push_back(std::move(sound));
                    continue;
                }
            }
            err = "line " + std::to_string(lineNo) + ": invalid placedSound";
            return false;
        }
        if (verb == "shapeInstance") {
            // The .tour tokeniser preserves semicolons attached to the
            // final token. The scene writer emits "-enabled on;".
            if (!toks.empty() && !toks.back().empty() && toks.back().back() == ';')
                toks.back().pop_back();
            ShapePlacement placed;
            bool hasName = false, hasSource = false;
            bool hasPosition = false, hasColor = false;
            bool hasEnabled = false;
            for (size_t i = 1; i < toks.size();) {
                const std::string field = toks[i++];
                auto take = [&](std::string& out) {
                    if (i >= toks.size())
                        return false;
                    out = toks[i++];
                    return true;
                };
                if (field == "-name") {
                    if (hasName || !take(placed.name)) {
                        err = "line " + std::to_string(lineNo) + ": invalid shape name";
                        return false;
                    }
                    hasName = true;
                } else if (field == "-source") {
                    if (hasSource || !take(placed.source)) {
                        err = "line " + std::to_string(lineNo) + ": invalid shape source";
                        return false;
                    }
                    hasSource = true;
                } else if (field == "-t" || field == "-color") {
                    if ((field == "-t" && hasPosition) || (field == "-color" && hasColor) ||
                        i + 3 > toks.size()) {
                        err = "line " + std::to_string(lineNo) + ": invalid shape triple";
                        return false;
                    }
                    double xyz[3] = {};
                    for (double& v : xyz)
                        if (!ParseDouble(toks[i++], v) || !std::isfinite(v)) {
                            err = "line " + std::to_string(lineNo) + ": invalid shape coordinate";
                            return false;
                        }
                    const glm::vec3 value{float(xyz[0]), float(xyz[1]), float(xyz[2])};
                    if (field == "-t") {
                        placed.position = value;
                        hasPosition = true;
                    } else {
                        placed.color = value;
                        hasColor = true;
                    }
                } else if (field == "-enabled") {
                    std::string value;
                    if (hasEnabled || !take(value) || !ParseFlagWord(value, placed.enabled)) {
                        err = "line " + std::to_string(lineNo) + ": invalid shape enabled flag";
                        return false;
                    }
                    hasEnabled = true;
                } else {
                    err = "line " + std::to_string(lineNo) + ": unknown shapeInstance field '" +
                          field + "'";
                    return false;
                }
            }
            const bool safePath =
                !placed.source.empty() && placed.source.find("..") == std::string::npos &&
                placed.source[0] != '/' && placed.source.find('\\') == std::string::npos &&
                placed.source.size() >= 6 &&
                placed.source.substr(placed.source.size() - 6) == ".shape";
            if (!hasName || !hasSource || !ValidNodeName(placed.name) || !safePath ||
                doc.shapePlacements.size() >= 4096 || !std::isfinite(placed.position.x) ||
                !std::isfinite(placed.position.y) || !std::isfinite(placed.position.z) ||
                !std::isfinite(placed.color.x) || !std::isfinite(placed.color.y) ||
                !std::isfinite(placed.color.z)) {
                err = "line " + std::to_string(lineNo) +
                      ": invalid shapeInstance name, source or limits";
                return false;
            }
            for (const auto& prev : doc.shapePlacements)
                if (prev.name == placed.name) {
                    err = "line " + std::to_string(lineNo) + ": duplicate shapeInstance name";
                    return false;
                }
            doc.shapePlacements.push_back(std::move(placed));
            continue;
        }
        if (verb == "fileInfo") {
            // fileInfo -k "<key>" -v "<value>"; format constants block.
            std::string key, val;
            for (size_t i = 1; i < toks.size(); ++i) {
                if (toks[i] == "-k" && i + 1 < toks.size()) {
                    key = toks[i + 1];
                    ++i;
                } else if (toks[i] == "-v" && i + 1 < toks.size()) {
                    val = toks[i + 1];
                    ++i;
                }
            }
            if (!key.empty())
                doc.fileInfo.emplace_back(key, val);
            continue;
        }
        if (verb == "fileNode") {
            // fileNode -name "<name>" -path "<path>"
            //   -colorspace srgb|linear -wrap repeat|clamp|mirrored
            //   -filter linear|nearest; cooked file/image declaration.
            // Words and 0/1 numerics both accepted (forward tolerant).
            FileNode fn;
            auto lower = [](std::string s) {
                for (char& c : s)
                    c = char(std::tolower(uint8_t(c)));
                return s;
            };
            for (size_t i = 1; i < toks.size(); ++i) {
                auto get = [&](const char* key, std::string& out) {
                    if (toks[i] == key && i + 1 < toks.size()) {
                        out = toks[i + 1];
                        if (!out.empty() && out.back() == ';')
                            out.pop_back();
                        ++i;
                        return true;
                    }
                    return false;
                };
                std::string v;
                if (get("-name", v))
                    fn.name = v;
                else if (get("-path", v))
                    fn.path = v;
                else if (get("-colorspace", v)) {
                    v = lower(v);
                    fn.colorspace = (v == "linear" || v == "lin" || v == "1") ? 1 : 0;
                } else if (get("-wrap", v)) {
                    v = lower(v);
                    fn.wrap =
                        (v == "clamp" || v == "clamp-edge" || v == "clamp_edge" || v == "1") ? 1
                        : (v == "mirrored" || v == "mirror" || v == "mirrored-repeat" || v == "2")
                            ? 2
                            : 0;
                } else if (get("-filter", v)) {
                    v = lower(v);
                    fn.filter = (v == "nearest" || v == "1") ? 1 : 0;
                }
            }
            if (!ValidNodeName(fn.name)) {
                err = "line " + std::to_string(lineNo) + ": fileNode requires non-empty -name";
                return false;
            }
            if (!fn.path.empty())
                doc.fileNodes.push_back(std::move(fn));
            else
                warn("tour:" + std::to_string(lineNo) + ": fileNode without -path (skipped)");
            continue;
        }
        if (verb == "materialAsset") {
            // materialAsset -path "<p>" -name "<n>" [-default];
            // Ordered editor-side pool imports (see MaterialAssetCmd): replayed
            // BEFORE the command list so assignMaterial pool indices match.
            MaterialAssetCmd ma;
            for (size_t i = 1; i < toks.size(); ++i) {
                auto get = [&](const char* key, std::string& out) {
                    if (toks[i] == key && i + 1 < toks.size()) {
                        out = toks[i + 1];
                        if (!out.empty() && out.back() == ';')
                            out.pop_back();
                        ++i;
                        return true;
                    }
                    return false;
                };
                std::string v;
                if (get("-path", v))
                    ma.path = v;
                else if (get("-name", v))
                    ma.name = v;
                else {
                    // Valueless flag: the trailing ';' may be attached when the
                    // line ends without a space ("... -default;").
                    std::string t = toks[i];
                    if (!t.empty() && t.back() == ';')
                        t.pop_back();
                    if (t == "-default")
                        ma.editorDefault = true;
                }
            }
            if (ma.editorDefault || !ma.path.empty())
                doc.materialAssets.push_back(std::move(ma));
            else
                warn("tour:" + std::to_string(lineNo) +
                     ": materialAsset without -path/-default (skipped)");
            continue;
        }
        if (verb == "textureAsset") {
            // textureAsset -path "<p>" -name "<n>";
            // Ordered editor-side TEXTURE pool imports (see TextureAssetCmd):
            // replayed BEFORE the material-asset records so .texture entries
            // resolve (materials + light cookies reference them).
            TextureAssetCmd ta;
            for (size_t i = 1; i < toks.size(); ++i) {
                auto get = [&](const char* key, std::string& out) {
                    if (toks[i] == key && i + 1 < toks.size()) {
                        out = toks[i + 1];
                        if (!out.empty() && out.back() == ';')
                            out.pop_back();
                        ++i;
                        return true;
                    }
                    return false;
                };
                std::string v;
                if (get("-path", v))
                    ta.path = v;
                else if (get("-name", v))
                    ta.name = v;
            }
            if (!ta.path.empty())
                doc.textureAssets.push_back(std::move(ta));
            else
                warn("tour:" + std::to_string(lineNo) + ": textureAsset without -path (skipped)");
            continue;
        }
        if (verb == "lightCookieBake") {
            LightCookieBake bake{};
            bool hasLight = false, hasOutput = false;
            for (size_t i = 1; i < toks.size(); ++i) {
                const std::string field = toks[i];
                if (i + 1 >= toks.size()) {
                    err = "line " + std::to_string(lineNo) + ": lightCookieBake missing value";
                    return false;
                }
                std::string value = toks[++i];
                if (!value.empty() && value.back() == ';')
                    value.pop_back();
                if (field == "-light") {
                    bake.lightUuid = value;
                    hasLight = true;
                } else if (field == "-output") {
                    bake.output = value;
                    hasOutput = true;
                } else if (field == "-occluder") {
                    bake.occluderUuids.push_back(value);
                } else if (field == "-resolution" || field == "-samples") {
                    char* end = nullptr;
                    const auto number = std::strtoul(value.c_str(), &end, 10);
                    if (end == value.c_str() || *end != '\0' || number > 4096) {
                        err =
                            "line " + std::to_string(lineNo) + ": invalid lightCookieBake integer";
                        return false;
                    }
                    if (field == "-resolution")
                        bake.resolution = uint32_t(number);
                    else
                        bake.samples = uint32_t(number);
                } else if (field == "-radius" || field == "-distance" || field == "-softness") {
                    char* end = nullptr;
                    const float number = std::strtof(value.c_str(), &end);
                    if (end == value.c_str() || *end != '\0' || !std::isfinite(number)) {
                        err = "line " + std::to_string(lineNo) + ": invalid lightCookieBake float";
                        return false;
                    }
                    if (field == "-radius")
                        bake.emitterRadius = number;
                    else if (field == "-softness")
                        bake.softnessPixels = number;
                    else
                        bake.captureDistance = number;
                } else {
                    err = "line " + std::to_string(lineNo) + ": unknown lightCookieBake field '" +
                          field + "'";
                    return false;
                }
            }
            if (!hasLight || !hasOutput || bake.lightUuid.empty() || bake.output.empty() ||
                bake.output.find("..") != std::string::npos || bake.output[0] == '/' ||
                bake.output.find('\\') != std::string::npos || bake.resolution < 16 ||
                bake.resolution > 4096 || (bake.resolution & (bake.resolution - 1)) ||
                bake.samples < 1 || bake.samples > 4096 || bake.emitterRadius < 0.0f ||
                bake.softnessPixels < 0 || bake.softnessPixels > 32 ||
                bake.captureDistance <= 0.0f || bake.occluderUuids.empty() ||
                bake.occluderUuids.size() > 4096 || doc.lightCookieBakes.size() >= 4096) {
                err = "line " + std::to_string(lineNo) + ": invalid lightCookieBake recipe";
                return false;
            }
            for (const auto& existing : doc.lightCookieBakes)
                if (existing.lightUuid == bake.lightUuid) {
                    err = "line " + std::to_string(lineNo) + ": duplicate lightCookieBake light";
                    return false;
                }
            doc.lightCookieBakes.push_back(std::move(bake));
            continue;
        }
        if (verb == "terrainAsset" || verb == "terrainHeight") {
            if (!toks.back().empty() && toks.back().back() == ';')
                toks.back().pop_back();
            uint32_t value = 0;
            if (verb == "terrainAsset" && doc.terrainGuid.empty() && toks.size() == 5 &&
                toks[1] == "-guid" && toks[2].size() == 32 &&
                toks[2].find_first_not_of("0123456789abcdefABCDEF") == std::string::npos &&
                toks[3] == "-width" && terrainNumber(toks[4], value) && value && value <= 65535) {
                doc.terrainGuid = toks[2];
                doc.terrainWidth = value;
                continue;
            }
            if (verb == "terrainHeight" && toks.size() == 5 && toks[1] == "-n" && toks[3] == "-v" &&
                appendHeight(toks[2], toks[4]))
                continue;
            if (verb == "terrainHeight" && toks.size() == 6 && toks[1] == "-n" &&
                toks[3] == "-run" && appendRun(toks[2], toks[4], toks[5]))
                continue;
            err = "line " + std::to_string(lineNo) + ": invalid or duplicate " + verb;
            return false;
        }
        if (verb == "giAsset") {
            // giAsset -kind world|givolume|captures [-ref <k>] -source "<vfs>"
            //   [-guid "<g>"] [-hash "<hex>"];
            // The scene's HARD baked-GI identification (see GiAssetCmd): the
            // world-field octree, one record per authored convex volume
            // (addressed by the GI-volume family ref, the SAME -ref grammar
            // setGiVolumeAttr uses), and the capture set (the record-bound
            // cubemanifest + its ktx2s + the .reach bookkeeping). Doc-level
            // like textureAsset (replayed onto the scene by
            // ApplyTourToCluster's post pass, not a command).
            Flags fl{};
            if (!ParseFlags(toks, 1, fl, err, lineNo))
                return false;
            GiAssetCmd ga;
            if (fl.kind == "givolume")
                ga.kind = GiAssetCmd::Kind::GiVolume;
            else if (fl.kind == "world")
                ga.kind = GiAssetCmd::Kind::World;
            else if (fl.kind == "captures")
                ga.kind = GiAssetCmd::Kind::Captures;
            else {
                warn("tour:" + std::to_string(lineNo) +
                     ": giAsset -kind must be world|givolume|captures (skipped)");
                continue;
            }
            if (ga.kind == GiAssetCmd::Kind::GiVolume)
                ga.ref = fl.hasRef
                             ? ((fl.hasOwner && fl.owner == "transform" ? kCreateTransformRefBase
                                                                        : kCreateGiVolumeRefBase) |
                                fl.ref)
                             : 0;
            if (!fl.hasSource || fl.source.empty()) {
                warn("tour:" + std::to_string(lineNo) + ": giAsset without -source (skipped)");
                continue;
            }
            ga.source = fl.source;
            ga.guid = fl.hasGuid ? fl.guid : "";
            ga.bakedHash = fl.hasHash ? fl.hash : "";
            doc.giAssets.push_back(std::move(ga));
            continue;
        }
        if (verb == "cook") {
            // REMOVED verb: the cook block is gone — the export settings
            // are the scene's exportSettings NODE now (createNode -at
            // exportSettings + setExportAttr; payload in
            // ::tour::TransformHierarchy::exportForNode). Old tours: warn + skip (the settings
            // default until re-authored on the node; the sanctioned
            // no-conversions break).
            warn("tour:" + std::to_string(lineNo) +
                 ": cook block removed - export settings are the "
                 "exportSettings scene node now (skipped)");
            continue;
        }
        Command c{};
        Flags fl{};
        if (!ParseFlags(toks, 1, fl, err, lineNo))
            return false;
        // No unnamed nodes in the .tour language. A missing or empty
        // -name is invalid on ALL create types (including exportSettings).
        const bool creates =
            verb == "createNode" || verb == "createTransform" || verb == "createLight" ||
            verb == "createTerrain" || verb == "createGiVolume" || verb == "createCubemap" ||
            verb == "createCamera" || verb == "createAudioSource" || verb == "createAudioRoom";
        if (creates && (!fl.hasName || !ValidNodeName(fl.name))) {
            err = "line " + std::to_string(lineNo) + ": " + verb +
                  " requires non-empty -name (no '/')";
            return false;
        }
        // createNode lowers DAG types to their legacy per-type verb
        // (single payload path per shape downstream); system types
        // (material/file/image) stay CreateNode for the editor.
        std::string effVerb = verb;
        if (effVerb == "createNode") {
            if (!fl.hasAt) {
                err = "line " + std::to_string(lineNo) + ": createNode wants -at <type>";
                return false;
            }
            const CreateNodeType* t = FindCreateNodeType(fl.at);
            if (!t) {
                err =
                    "line " + std::to_string(lineNo) + ": unknown createNode type '" + fl.at + "'";
                return false;
            }
            if (t->kind == CreateNodeKind::System) {
                if (!fl.hasName) {
                    err = "line " + std::to_string(lineNo) + ": createNode system type wants -name";
                    return false;
                }
                c.verb = Verb::CreateNode;
                c.nodeType = fl.at;
                c.node = fl.hasP ? fl.p : 0;
                if (fl.hasPStr)
                    c.parentRef = fl.pStr;
                c.text = fl.name;
                doc.commands.push_back(std::move(c));
                continue;
            }
            const std::string tn = t->name;
            if (tn == "transform")
                effVerb = "createTransform";
            else if (tn == "terrain")
                effVerb = "createTerrain";
            else if (tn == "givolume")
                effVerb = "createGiVolume";
            else if (tn == "cubemap")
                effVerb = "createCubemap";
            else if (tn == "camera")
                effVerb = "createCamera";
            else if (tn == "audioSource")
                effVerb = "createAudioSource";
            else if (tn == "audioRoom")
                effVerb = "createAudioRoom";
            else
                effVerb = "createLight"; // pointLight | spotLight
            // Legacy light -at vocabulary for the shared branch below.
            if (fl.at == "pointLight")
                fl.at = "point";
            if (fl.at == "spotLight")
                fl.at = "spot";
        }
        if (effVerb == "rename" && (fl.hasN || fl.hasUuid || fl.hasName)) {
            // A rename without a positional name - either dropped
            // entirely or an explicit empty quoted string - is a LOUD
            // parse error, never the unknown-verb warn-skip: the load
            // used to silently succeed on `rename -n 0 "";` because the
            // empty token failed the !fl.t.empty() gate and the line
            // fell through to the skip path (tour_tests: rename cannot
            // erase node name).
            if (fl.t.empty()) {
                err = "line " + std::to_string(lineNo) + ": rename requires a non-empty node name";
                return false;
            }
            c.verb = Verb::Rename;
            c.node = fl.n;
            c.text = fl.t[0];
        } else if (effVerb == "setAttr" && (fl.hasN || fl.hasUuid || fl.hasName) && fl.hasAt &&
                   fl.t.size() >= 3) {
            double x = 0, y = 0, z = 0;
            if (!ParseDouble(fl.t[0], x) || !ParseDouble(fl.t[1], y) || !ParseDouble(fl.t[2], z)) {
                err = "line " + std::to_string(lineNo) + ": bad triple";
                return false;
            }
            c.node = fl.n;
            c.vec = glm::vec3(float(x), float(y), float(z));
            if (fl.at == "translate")
                c.verb = Verb::SetTranslate;
            else if (fl.at == "rotate")
                c.verb = Verb::SetRotate;
            else if (fl.at == "scale")
                c.verb = Verb::SetScale;
            else {
                warn("tour:" + std::to_string(lineNo) + ": unknown setAttr '" + fl.at +
                     "' (skipped)");
                continue;
            }
        } else if (effVerb == "setVertexColors") {
            if (!(fl.hasN || fl.hasUuid || fl.hasName) || !fl.hasAt ||
                !vertex_colors::valid(fl.at)) {
                err = "line " + std::to_string(lineNo) + ": invalid vertex colours";
                return false;
            }
            c.verb = Verb::SetVertexColors;
            c.node = fl.n;
            c.text = fl.at;
        } else if (effVerb == "assignMaterial" && (fl.hasN || fl.hasUuid || fl.hasName) &&
                   fl.hasM) {
            c.verb = Verb::AssignMaterial;
            c.node = fl.n;
            c.material = fl.m;
        } else if (effVerb == "setMatAttr" && fl.hasM && fl.hasAt) {
            c.verb = Verb::SetMatAttr;
            c.material = fl.m;
            c.text = fl.at;
            if (fl.at == "baseColor" || fl.at == "emissive" || fl.at == "layers") {
                if (fl.t.size() < 4) {
                    err = "line " + std::to_string(lineNo) + ": want 4 values";
                    return false;
                }
                double v[4] = {};
                for (int k = 0; k < 4; ++k)
                    if (!ParseDouble(fl.t[k], v[k])) {
                        err = "line " + std::to_string(lineNo) + ": bad value";
                        return false;
                    }
                c.vec4 = glm::vec4(float(v[0]), float(v[1]), float(v[2]), float(v[3]));
            } else if (fl.at == "alphaMode") {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                c.number = (w == "mask") ? 1.0 : (w == "blend") ? 2.0 : 0.0;
            } else {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
            }
        } else if (effVerb == "setNoLightmap" && (fl.hasN || fl.hasUuid || fl.hasName) && fl.hasV) {
            c.verb = Verb::SetNoLightmap;
            c.node = fl.n;
            c.flag = (fl.v == "1" || fl.v == "on" || fl.v == "true");
        } else if (effVerb == "setLightmap" && (fl.hasN || fl.hasUuid || fl.hasName) && fl.hasV) {
            c.verb = Verb::SetLightmap;
            c.node = fl.n;
            c.flag = (fl.v == "1" || fl.v == "on" || fl.v == "true");
        } else if (effVerb == "setDitherCloseup" && (fl.hasN || fl.hasUuid || fl.hasName) &&
                   fl.hasV) {
            c.verb = Verb::SetDitherCloseup;
            c.node = fl.n;
            c.flag = (fl.v == "1" || fl.v == "on" || fl.v == "true");
        } else if (effVerb == "setCastsVolumetricShadow" && (fl.hasN || fl.hasUuid || fl.hasName) &&
                   fl.hasV) {
            c.verb = Verb::SetCastsVolumetricShadow;
            c.node = fl.n;
            c.flag = (fl.v == "1" || fl.v == "on" || fl.v == "true");
        } else if (effVerb == "setIgnoreSdfBake" && (fl.hasN || fl.hasUuid || fl.hasName) &&
                   fl.hasV) {
            c.verb = Verb::SetIgnoreSdfBake;
            c.node = fl.n;
            c.flag = (fl.v == "1" || fl.v == "on" || fl.v == "true");
        } else if (effVerb == "setHlodRecipe") {
            ::tour::gpu_scene::hlod_recipe::Recipe recipe;
            if (!(fl.hasN || fl.hasUuid || fl.hasName) || !fl.hasV ||
                !::tour::gpu_scene::hlod_recipe::Decode(fl.v, recipe)) {
                err = "line " + std::to_string(lineNo) + ": invalid HLOD recipe";
                return false;
            }
            c.verb = Verb::SetHlodRecipe;
            c.node = fl.n;
            c.text = ::tour::gpu_scene::hlod_recipe::Encode(recipe);
        } else if (effVerb == "setStatic" && (fl.hasN || fl.hasUuid || fl.hasName) && fl.hasV) {
            c.verb = Verb::SetStatic;
            c.node = fl.n;
            c.flag = (fl.v == "1" || fl.v == "on" || fl.v == "true");
        } else if (effVerb == "setVisibility" && (fl.hasN || fl.hasUuid || fl.hasName) && fl.hasV) {
            bool b = false;
            if (!ParseFlagWord(fl.v, b)) {
                err = "line " + std::to_string(lineNo) + ": bad flag '" + fl.v + "'";
                return false;
            }
            c.verb = Verb::SetVisibility;
            c.node = fl.n;
            c.flag = b;
        }
        // setHidden is the legacy alias for setVisibility (hidden flag).
        else if (effVerb == "setHidden" && (fl.hasN || fl.hasUuid || fl.hasName) && fl.hasV) {
            bool b = false;
            if (!ParseFlagWord(fl.v, b)) {
                err = "line " + std::to_string(lineNo) + ": bad flag '" + fl.v + "'";
                return false;
            }
            c.verb = Verb::SetVisibility;
            c.node = fl.n;
            c.flag = b;
        } else if (effVerb == "connectAttr" && fl.hasM && fl.hasName && fl.hasN && fl.hasAt) {
            tour::plugs::Connection conn{};
            conn.source.node = fl.m;
            conn.source.plug = fl.name;
            conn.destination.node = fl.n;
            conn.destination.plug = fl.at;
            const auto* src = tour::plugs::Find(conn.source.plug);
            const auto* dst = tour::plugs::Find(conn.destination.plug);
            if (!src || !dst || src->kind != dst->kind) {
                warn("tour:" + std::to_string(lineNo) + ": incompatible plug connection (skipped)");
                continue;
            }
            doc.connections.push_back(std::move(conn));
            continue;
        } else if (effVerb == "override" && fl.hasPattern && fl.hasAt) {
            OverrideRule r{};
            if (!OverrideAttrFromString(fl.at, r.attr)) {
                warn("tour:" + std::to_string(lineNo) + ": unknown override attr '" + fl.at +
                     "' (skipped)");
                continue;
            }
            r.pattern = fl.pattern;
            r.enabled = fl.hasEnabled ? fl.enabled : true;
            if (r.attr == OverrideAttr::Plug) {
                if (!fl.hasName) {
                    err = "line " + std::to_string(lineNo) + ": override plug needs -name";
                    return false;
                }
                r.plug = fl.name;
                const auto* descriptor = tour::plugs::Find(r.plug);
                if (!descriptor) {
                    warn("tour:" + std::to_string(lineNo) + ": unsupported plug '" + r.plug +
                         "' (skipped)");
                    continue;
                }
                using tour::plugs::Kind;
                if (descriptor->kind == Kind::Boolean) {
                    bool b = false;
                    if (!fl.hasV || !ParseFlagWord(fl.v, b)) {
                        err = "line " + std::to_string(lineNo) + ": bad boolean plug value";
                        return false;
                    }
                    r.value = tour::plugs::Value::Bool(b);
                } else if (descriptor->kind == Kind::String) {
                    if (fl.t.size() != 1) {
                        err = "line " + std::to_string(lineNo) + ": string plug needs one -t";
                        return false;
                    }
                    r.value = tour::plugs::Value::String(fl.t[0]);
                } else {
                    if (fl.t.size() != 1) {
                        err = "line " + std::to_string(lineNo) + ": numeric plug needs one -t";
                        return false;
                    }
                    try {
                        size_t used = 0;
                        const double n = std::stod(fl.t[0], &used);
                        if (used != fl.t[0].size() || !std::isfinite(n))
                            throw std::invalid_argument("non-finite");
                        r.value = tour::plugs::Value::Number(n);
                    } catch (...) {
                        err = "line " + std::to_string(lineNo) + ": bad numeric plug value";
                        return false;
                    }
                }
            } else if (r.attr == OverrideAttr::Material) {
                if (!fl.hasM) {
                    err = "line " + std::to_string(lineNo) + ": override material needs -m";
                    return false;
                }
                r.material = fl.m;
            } else {
                if (!fl.hasV) {
                    err = "line " + std::to_string(lineNo) + ": override needs -v";
                    return false;
                }
                bool b = false;
                if (!ParseFlagWord(fl.v, b)) {
                    err = "line " + std::to_string(lineNo) + ": bad flag '" + fl.v + "'";
                    return false;
                }
                r.flag = b;
            }
            // Validate the regex now (warn-and-skip on bad patterns).
            try {
                std::regex rx(r.pattern, std::regex::ECMAScript);
                (void)rx;
            } catch (const std::exception& e) {
                warn("tour:" + std::to_string(lineNo) + ": bad override regex '" + r.pattern +
                     "' (" + e.what() + ", skipped)");
                continue;
            }
            doc.overrides.push_back(std::move(r));
            continue;
        } else if (effVerb == "reference" && (fl.hasSource || fl.hasGuid)) {
            // Clarisse-style scene reference: placeholder under -n with a
            // linked source; the source_import loader inlines the subtree
            // (recursively, via each source's own tour) at scene build.
            // -root marks the scene's OWN source (reference #0): inlined
            // under the scene root, no placeholder, no namespace.
            // VERB SPLIT: `reference` is for .tour SCENE sources; a
            // legacy line naming a mesh blob (.geometry/.mesh) parses
            // back as a sourced ASSET (asset=true) so it keeps binding —
            // a re-save migrates it to the `source` verb.
            ReferenceCmd r{};
            r.source = fl.source;
            {
                const std::string& s = r.source;
                const size_t dotGeo = s.rfind(".geometry");
                const size_t dotMesh = s.rfind(".mesh");
                r.asset = (dotGeo != std::string::npos && s.size() - dotGeo == 9) ||
                          (dotMesh != std::string::npos && s.size() - dotMesh == 5);
            }
            r.guid = fl.hasGuid ? fl.guid : "";
            if ((!fl.hasSource || PrefabById(r)) && !ValidPrefabId(r.guid)) {
                err = "tour:" + std::to_string(lineNo) + ": invalid prefab repository GUID";
                return false;
            }
            r.parent = fl.hasN ? fl.n : 0;
            r.root = fl.hasRoot;
            r.instance = fl.hasInstance;
            if (fl.hasName)
                r.name = fl.name;
            if (fl.hasNamespace) {
                if (r.root || r.asset || !ValidNodeName(fl.nameSpace) ||
                    fl.nameSpace.find(':') != std::string::npos) {
                    err = "line " + std::to_string(lineNo) + ": invalid reference namespace";
                    return false;
                }
                r.nameSpace = fl.nameSpace;
            }
            if (!r.root && !ValidNodeName(r.name)) {
                err = "line " + std::to_string(lineNo) + ": reference requires non-empty -name";
                return false;
            }
            if (!fl.t.empty() && fl.t.size() != 3 && fl.t.size() != 6) {
                err = "tour:" + std::to_string(lineNo) + ": reference -t requires 3 or 6 numbers";
                return false;
            }
            if (fl.hasS && fl.svec.size() != 3) {
                err = "tour:" + std::to_string(lineNo) + ": reference -s requires 3 numbers";
                return false;
            }
            if (fl.t.size() >= 3) {
                double x = 0, y = 0, z = 0;
                if (!ParseDouble(fl.t[0], x) || !ParseDouble(fl.t[1], y) ||
                    !ParseDouble(fl.t[2], z)) {
                    err = "tour:" + std::to_string(lineNo) + ": bad translate";
                    return false;
                }
                r.translate = glm::vec3(float(x), float(y), float(z));
                r.hasTranslate = true;
                if (fl.t.size() == 6) {
                    double rx = 0, ry = 0, rz = 0;
                    if (!ParseDouble(fl.t[3], rx) || !ParseDouble(fl.t[4], ry) ||
                        !ParseDouble(fl.t[5], rz)) {
                        err = "tour:" + std::to_string(lineNo) + ": bad reference rotation";
                        return false;
                    }
                    r.rotate = glm::vec3(float(rx), float(ry), float(rz));
                    r.hasRotate = true;
                }
            }
            if (fl.hasS) {
                double sx = 0, sy = 0, sz = 0;
                if (!ParseDouble(fl.svec[0], sx) || !ParseDouble(fl.svec[1], sy) ||
                    !ParseDouble(fl.svec[2], sz)) {
                    err = "tour:" + std::to_string(lineNo) + ": bad reference scale";
                    return false;
                }
                r.scale = glm::vec3(float(sx), float(sy), float(sz));
                r.hasScale = true;
            }
            r.enabled = fl.hasEnabled ? fl.enabled : true;
            doc.references.push_back(std::move(r));
            continue;
        } else if (effVerb == "parent" && (fl.hasN || fl.hasUuid || fl.hasName) &&
                   (fl.hasP || fl.hasPStr)) {
            c.verb = Verb::Parent;
            c.node = fl.n;
            c.node2 = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            if (fl.hasType || !fl.t.empty()) {
                if (fl.type != "affine" || fl.t.size() != 12) {
                    err = "line " + std::to_string(lineNo) + ": expected 12 affine parent values";
                    return false;
                }
                glm::dmat4 local(1.0);
                for (int i = 0; i < 12; ++i) {
                    double value;
                    if (!ParseDouble(fl.t[i], value) || !std::isfinite(value) ||
                        std::abs(value) > std::numeric_limits<float>::max()) {
                        err = "line " + std::to_string(lineNo) + ": bad affine parent value";
                        return false;
                    }
                    local[i / 3][i % 3] = value;
                }
                c.parentLocal = std::make_shared<const glm::dmat4>(local);
            }
        } else if (effVerb == "delete" && (fl.hasN || fl.hasName || fl.hasUuid)) {
            // Maya delete: drop the node's live-scene links. Ids stay
            // stable; resources are not reclaimed. Addressing is
            // uuid-primary (-uuid), name-secondary (-name), id fallback
            // (-n, UINT32_MAX when the line carries no id).
            c.verb = Verb::Delete;
            c.node = fl.hasN ? fl.n : UINT32_MAX;
            if (fl.hasName)
                c.name = fl.name;
            if (fl.hasUuid)
                c.uuid = fl.uuid;
        } else if (effVerb == "uuid" && fl.hasN && fl.hasV) {
            c.verb = Verb::SetUuid;
            c.node = fl.n;
            c.uuid = fl.v;
        } else if (effVerb == "createTransform" && (fl.hasRoot != (fl.hasP || fl.hasPStr)) &&
                   fl.hasName && fl.t.size() >= 6 && fl.hasS && fl.svec.size() >= 3) {
            // -t packs: x y z rx ry rz (rotation in degrees); -s
            // packs: sx sy sz.
            double v[6] = {};
            for (int k = 0; k < 6; ++k)
                if (!ParseDouble(fl.t[size_t(k)], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createTransform value";
                    return false;
                }
            double s[3] = {1.0, 1.0, 1.0};
            for (int k = 0; k < 3; ++k)
                if (!ParseDouble(fl.svec[size_t(k)], s[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createTransform scale";
                    return false;
                }
            c.verb = Verb::CreateTransform;
            if (fl.hasUuid)
                c.uuid = fl.uuid;
            c.flag = fl.hasRoot;
            c.node = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            c.text = fl.name;
            c.vec = glm::vec3(float(v[0]), float(v[1]), float(v[2]));
            c.vec4 = glm::vec4(float(v[3]), float(v[4]), float(v[5]), 0.0f);
            c.svec = glm::vec3(float(s[0]), float(s[1]), float(s[2]));
        } else if (effVerb == "createLight" && (fl.hasP || fl.hasPStr) && fl.hasName && fl.hasAt &&
                   fl.t.size() >= 9) {
            // -t packs: x y z intensity range innerDeg outerDeg
            // static01 shadow01.
            if (fl.at != "point" && fl.at != "spot") {
                err = "line " + std::to_string(lineNo) + ": createLight wants -at point|spot";
                return false;
            }
            double v[9] = {};
            for (int k = 0; k < 9; ++k)
                if (!ParseDouble(fl.t[size_t(k)], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createLight value";
                    return false;
                }
            c.verb = Verb::CreateLight;
            if (fl.hasUuid)
                c.uuid = fl.uuid;
            c.node = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            c.text = fl.name;
            c.vec = glm::vec3(float(v[0]), float(v[1]), float(v[2]));
            c.vec4 =
                glm::vec4(fl.at == "spot" ? 2.0f : 1.0f, float(v[3]), float(v[4]), float(v[5]));
            c.number = v[6];
            c.flag = v[7] != 0.0;
            c.node2 = v[8] != 0.0 ? 1u : 0u;
        } else if (effVerb == "createCamera" && (fl.hasP || fl.hasPStr) && fl.hasName &&
                   (fl.t.size() == 3 || fl.t.size() == 6 || fl.t.size() == 11)) {
            // -t packs: x y z [rx ry rz] [projFloat fovY near far
            // orthoHalfH] (rotation in degrees, editor TRS convention;
            // projFloat 0 = perspective, 1 = orthographic). -at is
            // accepted and must read "camera" when present (unified
            // createNode form).
            if (fl.hasAt && fl.at != "camera") {
                err = "line " + std::to_string(lineNo) + ": createCamera wants -at camera";
                return false;
            }
            double v[11] = {};
            for (size_t k = 0; k < fl.t.size(); ++k)
                if (!ParseDouble(fl.t[k], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createCamera value";
                    return false;
                }
            if (fl.t.size() == 11 &&
                ((v[6] != 0.0 && v[6] != 1.0) || v[7] <= 0.0 || v[7] >= 180.0 || v[8] <= 0.0 ||
                 v[9] <= v[8] || v[10] <= 0.0)) {
                err = "line " + std::to_string(lineNo) + ": bad createCamera lens";
                return false;
            }
            c.verb = Verb::CreateCamera;
            c.node = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            c.text = fl.name;
            c.vec = glm::vec3(float(v[0]), float(v[1]), float(v[2]));
            if (fl.t.size() >= 6)
                c.svec = glm::vec3(float(v[3]), float(v[4]), float(v[5]));
            else
                c.svec = glm::vec3(0.0f);
            if (fl.t.size() == 11)
                c.vec4 = glm::vec4(float(v[6]), float(v[7]), float(v[8]), float(v[9]));
            else
                c.vec4 = glm::vec4(0.0f, 50.0f, 0.1f, 1000.0f);
            c.number = (fl.t.size() == 11) ? v[10] : 10.0;
        } else if (effVerb == "createTerrain" && (fl.hasP || fl.hasPStr) && fl.hasName &&
                   fl.hasAt && fl.hasM && fl.t.size() >= 10) {
            // -t packs: x y z size res height freq seed tilesX tilesZ.
            if (fl.at != "terrain") {
                err = "line " + std::to_string(lineNo) + ": createTerrain wants -at terrain";
                return false;
            }
            double v[10] = {};
            for (int k = 0; k < 10; ++k)
                if (!ParseDouble(fl.t[size_t(k)], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createTerrain value";
                    return false;
                }
            if (v[3] <= 0.0 || v[4] < 2.0 || v[4] > 512.0 || v[5] < 0.0 || v[6] <= 0.0 ||
                v[7] < 0.0 || v[8] < 1.0 || v[8] > 16.0 || v[9] < 1.0 || v[9] > 16.0) {
                err = "line " + std::to_string(lineNo) + ": createTerrain params out of range";
                return false;
            }
            c.verb = Verb::CreateTerrain;
            c.node = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            c.text = fl.name;
            c.vec = glm::vec3(float(v[0]), float(v[1]), float(v[2]));
            c.vec4 = glm::vec4(float(v[3]), float(v[4]), float(v[5]), float(v[6]));
            c.number = v[7];
            c.material = fl.m;
            c.node2 = (uint32_t(v[8]) & 0xFFFFu) | ((uint32_t(v[9]) & 0xFFFFu) << 16);
        } else if (effVerb == "createGiVolume" && (fl.hasP || fl.hasPStr) && fl.hasName &&
                   fl.t.size() >= 7 && fl.hasS && fl.svec.size() >= 3) {
            // -t packs: x y z priority spacing insideFade outsideFade;
            // -s packs: sx sy sz (full extents). -at is accepted and
            // must read "givolume" when present (unified-form echo).
            if (fl.hasAt && fl.at != "givolume") {
                err = "line " + std::to_string(lineNo) + ": createGiVolume wants -at givolume";
                return false;
            }
            double v[10] = {};
            for (int k = 0; k < 7; ++k)
                if (!ParseDouble(fl.t[size_t(k)], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createGiVolume value";
                    return false;
                }
            double s[3] = {1.0, 1.0, 1.0};
            for (int k = 0; k < 3; ++k)
                if (!ParseDouble(fl.svec[size_t(k)], s[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createGiVolume size";
                    return false;
                }
            if (s[0] <= 0.0 || s[1] <= 0.0 || s[2] <= 0.0 || v[4] <= 0.0 || v[5] < 0.0 ||
                v[6] < 0.0 || v[3] < 0.0) {
                err = "line " + std::to_string(lineNo) + ": createGiVolume params out of range";
                return false;
            }
            c.verb = Verb::CreateGiVolume;
            c.node = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            c.text = fl.name;
            c.vec = glm::vec3(float(v[0]), float(v[1]), float(v[2]));
            c.svec = glm::vec3(float(s[0]), float(s[1]), float(s[2]));
            c.vec4 = glm::vec4(float(v[3]), float(v[4]), float(v[5]), float(v[6]));
        } else if (effVerb == "createCubemap" && (fl.hasP || fl.hasPStr) && fl.hasName &&
                   fl.t.size() >= 3 && fl.hasV) {
            // -t packs: x y z (pinned probe position); -v packs the
            // influence radius (m). -at is accepted and must read
            // "cubemap" when present (unified-form echo).
            if (fl.hasAt && fl.at != "cubemap") {
                err = "line " + std::to_string(lineNo) + ": createCubemap wants -at cubemap";
                return false;
            }
            double v[3] = {};
            for (int k = 0; k < 3; ++k)
                if (!ParseDouble(fl.t[size_t(k)], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createCubemap position";
                    return false;
                }
            double radius = 0.0;
            if (!ParseDouble(fl.v, radius)) {
                err = "line " + std::to_string(lineNo) + ": bad createCubemap radius";
                return false;
            }
            if (radius <= 0.0) {
                err = "line " + std::to_string(lineNo) + ": createCubemap radius must be > 0";
                return false;
            }
            c.verb = Verb::CreateCubemap;
            c.node = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            c.text = fl.name;
            c.vec = glm::vec3(float(v[0]), float(v[1]), float(v[2]));
            c.number = radius;
        } else if (effVerb == "terrainPaint" && fl.hasRef && fl.hasAt && fl.t.size() >= 4 &&
                   fl.hasV) {
            // -t packs: worldX worldZ radius flattenTarget; -v = strength.
            static const char* kOps[] = {"raise", "lower", "flatten", "smooth", "rake"};
            bool known = false;
            for (const char* a : kOps)
                if (fl.at == a) {
                    known = true;
                    break;
                }
            if (!known) {
                err = "line " + std::to_string(lineNo) +
                      ": terrainPaint wants -at raise|lower|flatten|smooth|rake";
                return false;
            }
            double v[4] = {};
            for (int k = 0; k < 4; ++k)
                if (!ParseDouble(fl.t[size_t(k)], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad terrainPaint value";
                    return false;
                }
            double strength = 0.0;
            if (!ParseDouble(fl.v, strength)) {
                err = "line " + std::to_string(lineNo) + ": bad terrainPaint strength";
                return false;
            }
            if (fl.hasPattern && !tips.decode(fl.pattern, c.terrainTip)) {
                err = "line " + std::to_string(lineNo) + ": invalid terrain brush pattern";
                return false;
            }
            c.verb = Verb::TerrainPaint;
            c.node = kCreateTerrainRefBase | fl.ref;
            if (fl.continueStroke && (doc.commands.empty() || doc.commands.back().verb != c.verb ||
                                      doc.commands.back().node != c.node)) {
                err = "line " + std::to_string(lineNo) +
                      ": terrain continuation needs a preceding stamp on the same group";
                return false;
            }
            c.flag = fl.continueStroke;
            c.text = fl.at;
            c.vec4 = glm::vec4(float(v[0]), float(v[1]), float(v[2]), float(v[3]));
            c.number = strength;
        } else if (effVerb == "setLightAttr" && (fl.hasN || fl.hasRef || fl.hasUuid) && fl.hasAt) {
            static const char* kAttrs[] = {"color",
                                           "intensity",
                                           "range",
                                           "inner",
                                           "outer",
                                           "static",
                                           "shadow",
                                           "ddgiBounce",
                                           "shadowFaces",
                                           "name",
                                           "position",
                                           "rotation",
                                           "cookie",
                                           "function",
                                           "functionSpeed",
                                           "functionScale",
                                           "layerMask",
                                           "receiverMask"};
            bool known = false;
            for (const char* a : kAttrs)
                if (fl.at == a) {
                    known = true;
                    break;
                }
            if (!known) {
                err = "line " + std::to_string(lineNo) + ": bad light attr '" + fl.at + "'";
                return false;
            }
            c.verb = Verb::SetLightAttr;
            c.node = fl.hasRef ? (kCreateLightRefBase | fl.ref) : fl.n;
            c.text = fl.at;
            if (fl.at == "color" || fl.at == "position" || fl.at == "rotation") {
                if (fl.t.size() < 3) {
                    err = "line " + std::to_string(lineNo) + ": light triple wants 3 values";
                    return false;
                }
                double r = 0, g = 0, b = 0;
                if (!ParseDouble(fl.t[0], r) || !ParseDouble(fl.t[1], g) ||
                    !ParseDouble(fl.t[2], b)) {
                    err = "line " + std::to_string(lineNo) + ": bad light triple";
                    return false;
                }
                c.vec4 = glm::vec4(float(r), float(g), float(b), 1.0f);
            } else if (fl.at == "name" || fl.at == "cookie") {
                // String attrs: -v (quoted) or a bare -t token (the name form).
                c.name = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
            } else if (fl.at == "static" || fl.at == "shadow" || fl.at == "ddgiBounce") {
                bool on = false;
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseFlagWord(w, on)) {
                    err = "line " + std::to_string(lineNo) + ": bad flag '" + w + "'";
                    return false;
                }
                c.flag = on;
            } else {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
            }
            if (fl.at == "shadowFaces" &&
                !(c.number >= 0 && c.number <= 63 && c.number == int(c.number))) {
                err = "line " + std::to_string(lineNo) + ": shadowFaces expects an integer 0..63";
                return false;
            }
        } else if (effVerb == "setGiVolumeAttr" && (fl.hasN || fl.hasRef || fl.hasUuid) &&
                   fl.hasAt) {
            // Must mirror Read/WriteNodeGiVolumeAttr + the replay switch
            // below EXACTLY (the editor can write any attr it can edit —
            // a missing name here means the editor saves tours it cannot
            // re-open; the spacinglow/spacinghigh/optlayout gap was exactly
            // that bug).
            static const char* kAttrs[] = {"priority",
                                           "spacing",
                                           "spacinglow",
                                           "spacinghigh",
                                           "optlayout",
                                           "inside",
                                           "outside",
                                           "position",
                                           "rotation",
                                           "size",
                                           "name"};
            bool known = false;
            for (const char* a : kAttrs)
                if (fl.at == a) {
                    known = true;
                    break;
                }
            if (!known) {
                err = "line " + std::to_string(lineNo) + ": bad GI-volume attr '" + fl.at + "'";
                return false;
            }
            c.verb = Verb::SetGiVolumeAttr;
            c.node = fl.hasRef
                         ? ((fl.hasOwner && fl.owner == "transform" ? kCreateTransformRefBase
                                                                    : kCreateGiVolumeRefBase) |
                            fl.ref)
                         : fl.n;
            c.text = fl.at;
            if (fl.at == "position" || fl.at == "rotation" || fl.at == "size") {
                if (fl.t.size() < 3) {
                    err = "line " + std::to_string(lineNo) + ": GI-volume triple wants 3 values";
                    return false;
                }
                double x = 0, y = 0, z = 0;
                if (!ParseDouble(fl.t[0], x) || !ParseDouble(fl.t[1], y) ||
                    !ParseDouble(fl.t[2], z)) {
                    err = "line " + std::to_string(lineNo) + ": bad GI-volume triple";
                    return false;
                }
                c.vec4 = glm::vec4(float(x), float(y), float(z), 1.0f);
            } else if (fl.at == "name") {
                c.name = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
            } else if (fl.at == "optlayout") {
                // The optimizer's SEED, one verb: -v = spacing, the -t
                // triple = the lattice phase (fractions of the spacing).
                // The scalar-only form (-v spacing, no -t) is the older
                // writer's shape and still parses — the phase defaults to
                // ZERO (no offset; the Command default vec4{1} must not
                // leak in as a phase).
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
                if (fl.t.size() >= 3) {
                    double x = 0, y = 0, z = 0;
                    if (!ParseDouble(fl.t[0], x) || !ParseDouble(fl.t[1], y) ||
                        !ParseDouble(fl.t[2], z)) {
                        err = "line " + std::to_string(lineNo) + ": bad optlayout phase";
                        return false;
                    }
                    c.vec4 = glm::vec4(float(x), float(y), float(z), 0.0f);
                } else {
                    c.vec4 = glm::vec4(0.0f);
                }
            } else {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
            }
        } else if (effVerb == "setCubemapAttr" && (fl.hasN || fl.hasRef || fl.hasUuid) &&
                   fl.hasAt) {
            static const char* kAttrs[] = {"position", "radius", "name"};
            bool known = false;
            for (const char* a : kAttrs)
                if (fl.at == a) {
                    known = true;
                    break;
                }
            if (!known) {
                err = "line " + std::to_string(lineNo) + ": bad cubemap attr '" + fl.at + "'";
                return false;
            }
            c.verb = Verb::SetCubemapAttr;
            c.node = fl.hasRef ? (kCreateCubemapRefBase | fl.ref) : fl.n;
            c.text = fl.at;
            if (fl.at == "position") {
                if (fl.t.size() < 3) {
                    err = "line " + std::to_string(lineNo) + ": cubemap triple wants 3 values";
                    return false;
                }
                double x = 0, y = 0, z = 0;
                if (!ParseDouble(fl.t[0], x) || !ParseDouble(fl.t[1], y) ||
                    !ParseDouble(fl.t[2], z)) {
                    err = "line " + std::to_string(lineNo) + ": bad cubemap triple";
                    return false;
                }
                c.vec4 = glm::vec4(float(x), float(y), float(z), 1.0f);
            } else if (fl.at == "name") {
                c.name = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
            } else {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
            }
        } else if (effVerb == "setCamAttr" && (fl.hasN || fl.hasRef || fl.hasUuid) && fl.hasAt) {
            static const char* kAttrs[] = {"projection",
                                           "fovY",
                                           "orthoHalfH",
                                           "near",
                                           "far",
                                           "name",
                                           "position",
                                           "rotation",
                                           "physical"};
            const auto* lensProp = FindLensProperty(fl.at);
            bool known = lensProp != nullptr;
            for (const char* a : kAttrs)
                if (fl.at == a) {
                    known = true;
                    break;
                }
            if (!known) {
                err = "line " + std::to_string(lineNo) + ": bad camera attr '" + fl.at + "'";
                return false;
            }
            c.verb = Verb::SetCamAttr;
            c.node = fl.hasRef ? (kCreateCameraRefBase | fl.ref) : fl.n;
            c.text = fl.at;
            if (fl.at == "name") {
                c.name = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
            } else if (fl.at == "position" || fl.at == "rotation") {
                if (fl.t.size() < 3) {
                    err = "line " + std::to_string(lineNo) + ": camera triple wants 3 values";
                    return false;
                }
                double x = 0, y = 0, z = 0;
                if (!ParseDouble(fl.t[0], x) || !ParseDouble(fl.t[1], y) ||
                    !ParseDouble(fl.t[2], z)) {
                    err = "line " + std::to_string(lineNo) + ": bad camera triple";
                    return false;
                }
                c.vec4 = glm::vec4(float(x), float(y), float(z), 1.0f);
            } else if (fl.at == "projection") {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                std::string low;
                for (char ch : w)
                    low.push_back(char(std::tolower(uint8_t(ch))));
                if (low == "orthographic" || low == "ortho" || low == "1")
                    c.number = 1.0;
                else if (low == "perspective" || low == "persp" || low == "0")
                    c.number = 0.0;
                else {
                    err = "line " + std::to_string(lineNo) + ": bad camera projection '" + w + "'";
                    return false;
                }
            } else {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
            }
            if ((fl.at == "physical" && c.number != 0 && c.number != 1) ||
                (lensProp &&
                 !(float(c.number) >= lensProp->low && float(c.number) <= lensProp->high))) {
                err = "line " + std::to_string(lineNo) + ": invalid camera " + fl.at;
                return false;
            }
        } else if (effVerb == "createAudioSource" && (fl.hasP || fl.hasPStr) && fl.hasName &&
                   (fl.t.size() == 0 || fl.t.size() == 3)) {
            // -t packs local position (x y z) — optional (defaults to the
            // parent's origin). -at must read "audioSource" when present
            // (unified createNode form echo). The payload rides
            // setAudioAttr / addAudioSound lines (the exportSettings
            // pattern — nothing audio lives on the create line).
            if (fl.hasAt && fl.at != "audioSource") {
                err =
                    "line " + std::to_string(lineNo) + ": createAudioSource wants -at audioSource";
                return false;
            }
            double v[3] = {};
            for (size_t k = 0; k < fl.t.size(); ++k)
                if (!ParseDouble(fl.t[k], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createAudioSource value";
                    return false;
                }
            c.verb = Verb::CreateAudioSource;
            c.node = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            c.text = fl.name;
            c.vec = glm::vec3(float(v[0]), float(v[1]), float(v[2]));
        } else if (effVerb == "setAudioAttr" && (fl.hasN || fl.hasRef || fl.hasUuid) && fl.hasAt) {
            static const char* kAttrs[] = {"volume",
                                           "spatial",
                                           "playOnLoad",
                                           "minDistance",
                                           "maxDistance",
                                           "name",
                                           "position"};
            bool known = false;
            for (const char* a : kAttrs)
                if (fl.at == a) {
                    known = true;
                    break;
                }
            if (!known) {
                err = "line " + std::to_string(lineNo) + ": bad audio attr '" + fl.at + "'";
                return false;
            }
            c.verb = Verb::SetAudioAttr;
            c.node = fl.hasRef ? (kCreateAudioSourceRefBase | fl.ref) : fl.n;
            c.text = fl.at;
            if (fl.at == "name") {
                c.name = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
            } else if (fl.at == "position") {
                if (fl.t.size() < 3) {
                    err = "line " + std::to_string(lineNo) + ": audio triple wants 3 values";
                    return false;
                }
                double x = 0, y = 0, z = 0;
                if (!ParseDouble(fl.t[0], x) || !ParseDouble(fl.t[1], y) ||
                    !ParseDouble(fl.t[2], z)) {
                    err = "line " + std::to_string(lineNo) + ": bad audio triple";
                    return false;
                }
                c.vec4 = glm::vec4(float(x), float(y), float(z), 1.0f);
            } else if (fl.at == "spatial" || fl.at == "playOnLoad") {
                bool on = false;
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseFlagWord(w, on)) {
                    err = "line " + std::to_string(lineNo) + ": bad flag '" + w + "'";
                    return false;
                }
                c.flag = on;
            } else {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
                // Range gates (the emitter contract): volume >= 0,
                // minDistance >= 0, maxDistance > 0.
                if ((fl.at == "volume" || fl.at == "minDistance") && c.number < 0.0) {
                    err = "line " + std::to_string(lineNo) + ": " + fl.at + " wants >= 0";
                    return false;
                }
                if (fl.at == "maxDistance" && c.number <= 0.0) {
                    err = "line " + std::to_string(lineNo) + ": maxDistance wants > 0";
                    return false;
                }
            }
        } else if (effVerb == "addAudioSound") {
            // One SOUND SLOT: -name is the slot's stable identifier,
            // -source the authoring-time asset reference; -v the slot
            // gain (default 1), -loop the slot's loop default. Upsert by
            // slot name at replay. Shape errors are LOUD (a mistyped
            // sound line must fail the load, never warn-skip: the emitter
            // would silently lose its clip).
            if (!(fl.hasN || fl.hasRef || fl.hasUuid) || !fl.hasName || !fl.hasSource) {
                err = "line " + std::to_string(lineNo) +
                      ": addAudioSound wants (-n <id> | -ref <k> | -uuid <hex>)"
                      " -name <slot> -source <asset>";
                return false;
            }
            c.verb = Verb::AddAudioSound;
            c.node = fl.hasRef ? (kCreateAudioSourceRefBase | fl.ref) : fl.n;
            c.text = fl.name;
            c.name = fl.source;
            c.number = 1.0;
            if (fl.hasV) {
                if (!ParseDouble(fl.v, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad gain '" + fl.v + "'";
                    return false;
                }
                if (c.number < 0.0 || c.number > 16.0) {
                    err = "line " + std::to_string(lineNo) + ": gain wants 0..16";
                    return false;
                }
            }
            c.flag = fl.hasLoop && fl.loop;
        } else if (effVerb == "removeAudioSound") {
            if (!(fl.hasN || fl.hasRef || fl.hasUuid) || !fl.hasName) {
                err = "line " + std::to_string(lineNo) +
                      ": removeAudioSound wants (-n <id> | -ref <k>"
                      " | -uuid <hex>) -name <slot>";
                return false;
            }
            c.verb = Verb::RemoveAudioSound;
            c.node = fl.hasRef ? (kCreateAudioSourceRefBase | fl.ref) : fl.n;
            c.text = fl.name;
        } else if (effVerb == "createAudioRoom" && (fl.hasP || fl.hasPStr) && fl.hasName &&
                   (fl.t.size() == 0 || fl.t.size() == 3) &&
                   (fl.svec.size() == 0 || fl.svec.size() == 3)) {
            // A room-only creation: -t = optional local position, -s =
            // optional FULL box extents (the givolume placement
            // convention). -at must read "audioRoom" when present (the
            // unified createNode form echo). The payload rides
            // setAudioRoomAttr lines (the exportSettings pattern).
            if (fl.hasAt && fl.at != "audioRoom") {
                err = "line " + std::to_string(lineNo) + ": createAudioRoom wants -at audioRoom";
                return false;
            }
            double v[3] = {};
            for (size_t k = 0; k < fl.t.size(); ++k)
                if (!ParseDouble(fl.t[k], v[k])) {
                    err = "line " + std::to_string(lineNo) + ": bad createAudioRoom value";
                    return false;
                }
            double s[3] = {8, 4, 8};
            for (size_t k = 0; k < fl.svec.size(); ++k)
                if (!ParseDouble(fl.svec[k], s[k]) || !(s[k] > 0.0)) {
                    err = "line " + std::to_string(lineNo) +
                          ": createAudioRoom -s wants positive extents";
                    return false;
                }
            c.verb = Verb::CreateAudioRoom;
            c.node = fl.hasP ? fl.p : 0;
            if (fl.hasPStr)
                c.parentRef = fl.pStr;
            c.text = fl.name;
            c.vec = glm::vec3(float(v[0]), float(v[1]), float(v[2]));
            c.svec = glm::vec3(float(s[0]), float(s[1]), float(s[2]));
        } else if (effVerb == "setSchema" || effVerb == "setEnvVolume") {
            const bool schema = effVerb == "setSchema";
            uint32_t id = 0;
            if (!fl.hasRef || fl.ref >= kCreateTransformRefBase || fl.hasN || fl.hasUuid ||
                fl.t.empty() ||
                (schema &&
                 (!fl.hasAt || !ParseU32(fl.at, id) || !id || std::to_string(id) != fl.at)) ||
                (!schema && (fl.hasAt || fl.hasV || (fl.t.size() != 3 && fl.t.size() != 14)))) {
                err = "line " + std::to_string(lineNo) + ": invalid " + effVerb + " attachment";
                return false;
            }
            c.verb = schema ? Verb::SetSchema : Verb::SetEnvVolume;
            c.node = kCreateTransformRefBase | fl.ref;
            c.text = fl.at;
            c.name = fl.v;
            c.flag = fl.hasV;
            for (const auto& token : fl.t) {
                double v = 0;
                if (!ParseDouble(token, v) || !std::isfinite(v) ||
                    std::abs(v) > std::numeric_limits<float>::max()) {
                    err = "line " + std::to_string(lineNo) + ": invalid component value";
                    return false;
                }
                c.schemaFields.push_back(float(v));
            }
            const auto& fields = c.schemaFields;
            if (!schema &&
                (fields[0] <= 0 || fields[1] <= 0 || fields[2] < 0 || fields[2] > 2 ||
                 (fields.size() == 14 &&
                  (fields[6] < 0 || fields[6] > 1e6f || fields[10] < 0 || fields[10] > 1 ||
                   fields[11] < 0 || fields[11] > 4 || std::abs(fields[12]) > 1e6f ||
                   fields[13] < 0 || fields[13] > 1e6f)))) {
                err = "line " + std::to_string(lineNo) + ": invalid environment volume";
                return false;
            }
        } else if (effVerb == "attachPhysicsBody" || effVerb == "removePhysicsBody" ||
                   effVerb == "setPhysicsBodyAttr") {
            if (!(fl.hasN || fl.hasRef || fl.hasUuid) ||
                (fl.hasRef && (!fl.hasOwner || (fl.owner != "transform" && fl.owner != "givolume" &&
                                                fl.owner != "audioRoom")))) {
                err = "line " + std::to_string(lineNo) + ": invalid physics target";
                return false;
            }
            c.verb = effVerb == "attachPhysicsBody"   ? Verb::AttachPhysicsBody
                     : effVerb == "removePhysicsBody" ? Verb::RemovePhysicsBody
                                                      : Verb::SetPhysicsBodyAttr;
            c.node = fl.hasRef ? ((fl.owner == "transform"   ? kCreateTransformRefBase
                                   : fl.owner == "audioRoom" ? kCreateAudioRoomRefBase
                                                             : kCreateGiVolumeRefBase) |
                                  fl.ref)
                               : fl.n;
            if (c.verb == Verb::SetPhysicsBodyAttr) {
                static constexpr const char* attrs[] = {"motion",
                                                        "shape",
                                                        "mass",
                                                        "friction",
                                                        "restitution",
                                                        "halfX",
                                                        "halfY",
                                                        "halfZ",
                                                        "radius",
                                                        "height",
                                                        "sensor"};
                if (!fl.hasAt || !fl.hasV ||
                    std::find_if(std::begin(attrs), std::end(attrs), [&](const char* a) {
                        return fl.at == a;
                    }) == std::end(attrs)) {
                    err = "line " + std::to_string(lineNo) + ": invalid physics property";
                    return false;
                }
                c.text = fl.at;
                if (fl.at == "sensor") {
                    if (!ParseFlagWord(fl.v, c.flag)) {
                        err = "line " + std::to_string(lineNo) + ": invalid sensor flag";
                        return false;
                    }
                } else {
                    if (!ParseDouble(fl.v, c.number) || !std::isfinite(c.number) ||
                        (fl.at == "motion" &&
                         (c.number < 0 || c.number > 2 || std::floor(c.number) != c.number)) ||
                        (fl.at == "shape" &&
                         (c.number < 0 || c.number > 2 || std::floor(c.number) != c.number)) ||
                        ((fl.at == "mass" || fl.at == "halfX" || fl.at == "halfY" ||
                          fl.at == "halfZ" || fl.at == "radius" || fl.at == "height") &&
                         c.number <= 0) ||
                        ((fl.at == "friction" || fl.at == "restitution") &&
                         (c.number < 0 || c.number > 1))) {
                        err = "line " + std::to_string(lineNo) + ": invalid physics value";
                        return false;
                    }
                }
            }
        } else if (effVerb == "attachTriggerVolume" || effVerb == "removeTriggerVolume") {
            if (!(fl.hasN || fl.hasRef || fl.hasUuid) || fl.hasRef != fl.hasOwner) {
                err = "line " + std::to_string(lineNo) +
                      ": trigger component needs -n, -uuid or -ref -owner";
                return false;
            }
            c.verb = effVerb == "attachTriggerVolume" ? Verb::AttachTriggerVolume
                                                      : Verb::RemoveTriggerVolume;
            if (fl.hasRef) {
                uint32_t base = 0;
                if (fl.owner == "transform")
                    base = kCreateTransformRefBase;
                else if (fl.owner == "givolume")
                    base = kCreateGiVolumeRefBase;
                else if (fl.owner == "audioRoom")
                    base = kCreateAudioRoomRefBase;
                else {
                    err = "line " + std::to_string(lineNo) + ": bad trigger owner";
                    return false;
                }
                c.node = base | fl.ref;
                c.text = fl.owner;
            } else {
                c.node = fl.n;
            }
        } else if (effVerb == "setTriggerVolumeAttr" && fl.hasAt &&
                   (fl.hasN || fl.hasRef || fl.hasUuid)) {
            if (fl.at != "enabled" && fl.at != "once" && fl.at != "tag") {
                err = "line " + std::to_string(lineNo) + ": bad trigger attr";
                return false;
            }
            c.verb = Verb::SetTriggerVolumeAttr;
            c.text = fl.at;
            c.node = fl.hasRef ? ((fl.owner == "transform"   ? kCreateTransformRefBase
                                   : fl.owner == "audioRoom" ? kCreateAudioRoomRefBase
                                                             : kCreateGiVolumeRefBase) |
                                  fl.ref)
                               : fl.n;
            if (!fl.hasV) {
                err = "line " + std::to_string(lineNo) + ": trigger attr needs -v";
                return false;
            }
            if (fl.at == "tag") {
                if (fl.v.size() > 256) {
                    err = "line " + std::to_string(lineNo) + ": trigger tag too long";
                    return false;
                }
                c.name = fl.v;
            } else if (!ParseFlagWord(fl.v, c.flag)) {
                err = "line " + std::to_string(lineNo) + ": bad trigger bool";
                return false;
            }
        } else if (effVerb == "attachGiVolume" || effVerb == "removeGiVolume") {
            if (!(fl.hasN || fl.hasRef || fl.hasUuid) || fl.hasRef != fl.hasOwner) {
                err = "line " + std::to_string(lineNo) +
                      ": GI component needs -n, -uuid, or -ref with -owner";
                return false;
            }
            c.verb = effVerb == "attachGiVolume" ? Verb::AttachGiVolume : Verb::RemoveGiVolume;
            if (fl.hasRef) {
                uint32_t base = 0;
                if (fl.owner == "transform")
                    base = kCreateTransformRefBase;
                else if (fl.owner == "givolume")
                    base = kCreateGiVolumeRefBase;
                else if (fl.owner == "audioRoom")
                    base = kCreateAudioRoomRefBase;
                else {
                    err = "line " + std::to_string(lineNo) + ": unknown GI owner";
                    return false;
                }
                c.node = base | fl.ref;
                c.text = fl.owner;
            } else {
                c.node = fl.n;
            }
        } else if (effVerb == "attachAudioRoom" || effVerb == "removeAudioRoom") {
            // The ASSOCIATION verbs: attach drops a DEFAULT AudioRoomRow on
            // an EXISTING node (the GI-inspector "Enable" path — a room on
            // a created givolume rides -ref k -owner givolume); remove
            // drops the row (the node + any GI row stay). -owner is
            // REQUIRED with -ref (which family the index addresses) and
            // FORBIDDEN without it.
            if (!(fl.hasN || fl.hasRef || fl.hasUuid)) {
                err = "line " + std::to_string(lineNo) + ": " + effVerb +
                      " wants (-n <id> | -ref <k> -owner <family>"
                      " | -uuid <hex>)";
                return false;
            }
            if (fl.hasOwner != fl.hasRef) {
                err = "line " + std::to_string(lineNo) + ": " + effVerb +
                      " -owner rides -ref (and needs it)";
                return false;
            }
            c.verb = effVerb == "attachAudioRoom" ? Verb::AttachAudioRoom : Verb::RemoveAudioRoom;
            if (fl.hasRef) {
                uint32_t base = 0;
                if (fl.owner == "audioRoom")
                    base = kCreateAudioRoomRefBase;
                else if (fl.owner == "givolume")
                    base = kCreateGiVolumeRefBase;
                else if (fl.owner == "transform")
                    base = kCreateTransformRefBase;
                else {
                    err = "line " + std::to_string(lineNo) + ": unknown -owner family '" +
                          fl.owner + "' (givolume | audioRoom)";
                    return false;
                }
                c.node = base | fl.ref;
                c.text = fl.owner;
            } else {
                c.node = fl.n;
                c.text.clear();
            }
        } else if (effVerb == "setAudioRoomAttr" && (fl.hasN || fl.hasRef || fl.hasUuid) &&
                   fl.hasAt) {
            if (fl.hasOwner && !fl.hasRef) {
                err = "line " + std::to_string(lineNo) + ": setAudioRoomAttr -owner rides -ref";
                return false;
            }
            static const char* kAttrs[] = {"enabled",
                                           "priority",
                                           "insideFade",
                                           "outsideFade",
                                           "wet",
                                           "rt60",
                                           "damping",
                                           "transitionSeconds",
                                           "name",
                                           "position",
                                           "rotation",
                                           "size"};
            bool known = false;
            for (const char* a : kAttrs)
                if (fl.at == a) {
                    known = true;
                    break;
                }
            if (!known) {
                err = "line " + std::to_string(lineNo) + ": bad audio room attr '" + fl.at + "'";
                return false;
            }
            c.verb = Verb::SetAudioRoomAttr;
            if (fl.hasRef) {
                // -ref k may index EITHER created family: -owner names
                // which (audioRoom | givolume — a room hung on a created
                // GI volume, the proposal's attach-then-tune flow). The
                // apply resolves by the ref BASE (the family rides the
                // bit, no extra slot needed).
                uint32_t base = 0;
                if (!fl.hasOwner || fl.owner == "audioRoom")
                    base = kCreateAudioRoomRefBase;
                else if (fl.owner == "givolume")
                    base = kCreateGiVolumeRefBase;
                else if (fl.owner == "transform")
                    base = kCreateTransformRefBase;
                else {
                    err = "line " + std::to_string(lineNo) + ": unknown -owner family '" +
                          fl.owner + "' (givolume | audioRoom)";
                    return false;
                }
                c.node = base | fl.ref;
            } else {
                c.node = fl.n;
            }
            c.text = fl.at;
            if (fl.at == "name") {
                c.name = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
            } else if (fl.at == "position" || fl.at == "rotation" || fl.at == "size") {
                if (fl.t.size() < 3) {
                    err = "line " + std::to_string(lineNo) + ": audio room triple wants 3 values";
                    return false;
                }
                double x = 0, y = 0, z = 0;
                if (!ParseDouble(fl.t[0], x) || !ParseDouble(fl.t[1], y) ||
                    !ParseDouble(fl.t[2], z)) {
                    err = "line " + std::to_string(lineNo) + ": bad audio room triple";
                    return false;
                }
                if (fl.at == "size" && !(x > 0.0 && y > 0.0 && z > 0.0)) {
                    err = "line " + std::to_string(lineNo) + ": size wants positive extents";
                    return false;
                }
                c.vec4 = glm::vec4(float(x), float(y), float(z), 1.0f);
            } else if (fl.at == "enabled") {
                bool on = false;
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseFlagWord(w, on)) {
                    err = "line " + std::to_string(lineNo) + ": bad flag '" + w + "'";
                    return false;
                }
                c.flag = on;
            } else {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
                // The bounded room contract (the parser is the first gate;
                // the serializer's read-side sanitize is the last).
                if (fl.at == "wet" || fl.at == "damping") {
                    if (c.number < 0.0 || c.number > 1.0) {
                        err = "line " + std::to_string(lineNo) + ": " + fl.at + " wants 0..1";
                        return false;
                    }
                } else if (fl.at == "rt60") {
                    if (c.number < 0.15 || c.number > 8.0) {
                        err = "line " + std::to_string(lineNo) + ": rt60 wants 0.15..8 seconds";
                        return false;
                    }
                } else if ((fl.at == "insideFade" || fl.at == "outsideFade" ||
                            fl.at == "priority") &&
                           c.number < 0.0) {
                    err = "line " + std::to_string(lineNo) + ": " + fl.at + " wants >= 0";
                    return false;
                } else if (fl.at == "transitionSeconds" && c.number <= 0.0) {
                    err = "line " + std::to_string(lineNo) + ": transitionSeconds wants > 0";
                    return false;
                }
            }
        } else if (effVerb == "setExportAttr" && (fl.hasN || fl.hasRef) && fl.hasAt) {
            if (fl.hasN || !fl.hasRef || (fl.ref & kCreateRefFamilyMask)) {
                err = "line " + std::to_string(lineNo) + ": setExportAttr requires a profile -ref";
                return false;
            }
            // One attribute per field of the k-th profile. Bools ride
            // -type "bool" -v on|off; strings ride -type "string" -v
            // quoted; scalars ride -v.
            static const char* kAttrs[] = {"meshopt",
                                           "lods",
                                           "lodRatios",
                                           "lodError",
                                           "lightmap",
                                           "lmMetersPerTexel",
                                           "lmLobes",
                                           "lmAtlasWidth",
                                           "lmRays",
                                           "lmProxyRes",
                                           "lmExcludeSmall",
                                           "lmExcludeKw",
                                           "cubemap",
                                           "cubemapSize",
                                           "cubemapRays",
                                           "cubemapOctree",
                                           "cubemapNight",
                                           "cubemapOctreeMax",
                                           "cubemapOctreeMin",
                                           "cubemapOctreeDepth",
                                           "cubemapOctreeBudget",
                                           "cubemapExtraRadius",
                                           "meshlets",
                                           "meshletMaxVerts",
                                           "meshletMaxTris",
                                           "meshletConeWeight",
                                           "giVolumes",
                                           "giWorld",
                                           "maskTransmission",
                                           "autoKtx",
                                           "ignoreVfs"};
            // ("giWorld" stays an ACCEPTED token — the setExportAttr parse
            // HARD-FAILS unknown attrs and every pre-retirement tour carries
            // the line — but ApplyExportSettings above now acknowledges +
            // ignores it: the flag has no executor anymore.)
            static const char* kBoolAttrs[] = {"meshopt",
                                               "lods",
                                               "lightmap",
                                               "cubemap",
                                               "cubemapOctree",
                                               "cubemapNight",
                                               "meshlets",
                                               "giVolumes",
                                               "giWorld",
                                               "maskTransmission",
                                               "autoKtx",
                                               "ignoreVfs"};
            static const char* kStrAttrs[] = {"lodRatios", "lmExcludeKw"};
            auto inSet = [](const char* const* set, size_t n, const std::string& s) {
                for (size_t i = 0; i < n; ++i)
                    if (s == set[i])
                        return true;
                return false;
            };
            if (!inSet(kAttrs, sizeof(kAttrs) / sizeof(kAttrs[0]), fl.at)) {
                err =
                    "line " + std::to_string(lineNo) + ": bad exportSettings attr '" + fl.at + "'";
                return false;
            }
            c.verb = Verb::SetExportAttr;
            c.node = kCreateExportRefBase | fl.ref;
            c.text = fl.at;
            if (inSet(kBoolAttrs, sizeof(kBoolAttrs) / sizeof(kBoolAttrs[0]), fl.at)) {
                bool on = false;
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseFlagWord(w, on)) {
                    err = "line " + std::to_string(lineNo) + ": bad flag '" + w + "'";
                    return false;
                }
                c.flag = on;
            } else if (inSet(kStrAttrs, sizeof(kStrAttrs) / sizeof(kStrAttrs[0]), fl.at)) {
                c.name = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
            } else {
                const std::string& w = fl.hasV ? fl.v : (fl.t.empty() ? "" : fl.t[0]);
                if (!ParseDouble(w, c.number)) {
                    err = "line " + std::to_string(lineNo) + ": bad value '" + w + "'";
                    return false;
                }
            }
        } else {
            warn("tour:" + std::to_string(lineNo) + ": unknown verb '" + verb + "' (skipped)");
            continue;
        }
        // LOGICAL TARGET KEYS (the Item-6 resolution layer): stamp the
        // parsed -uuid/-name onto the verbs that resolve through them
        // (IsGenericNodeVerb takes both keys; the attr verbs take uuid
        // only — their c.name is the attr payload, set above). A line
        // with neither -n nor a create-family -ref carries NO numeric
        // target: node reads the no-id sentinel so the replay's logical
        // chain owns it (and the writer omits the -n token).
        if (IsGenericNodeVerb(c.verb)) {
            if (fl.hasUuid)
                c.uuid = fl.uuid;
            if (fl.hasName)
                c.name = fl.name;
        } else if (IsAttrNodeVerb(c.verb)) {
            if (fl.hasUuid)
                c.uuid = fl.uuid;
        }
        if (IsLogicalNodeVerb(c.verb) && !fl.hasN && !fl.hasRef &&
            (c.node & kCreateRefFamilyMask) == 0)
            c.node = UINT32_MAX;
        if (!ValidCommandNodeName(c)) {
            err = "line " + std::to_string(lineNo) + ": node names must be non-empty (no '/')";
            return false;
        }
        doc.commands.push_back(std::move(c));
    }
    return true;
}

void TourReparent(::tour::TransformHierarchy& scene, uint32_t node, uint32_t newParent) {
    if (!IsLiveSlot(scene, node) || !IsLiveSlot(scene, newParent) || node == newParent || node == 0)
        return;
    // Cycle guard.
    for (int n = int(newParent); n >= 0 && n < int(scene.hierarchy.size());) {
        if (uint32_t(n) == node)
            return;
        n = scene.hierarchy[size_t(n)].parent;
    }
    const int oldParent = scene.hierarchy[node].parent;
    if (oldParent == int(newParent))
        return;
    // Depth guard (changedAtThisFrame has ::tour::MAX_NODE_LEVEL levels).
    const int newLevel = scene.hierarchy[newParent].level + 1;
    {
        int maxDepth = 0;
        std::vector<std::pair<uint32_t, int>> stack{{node, 0}};
        while (!stack.empty()) {
            auto [n, d] = stack.back();
            stack.pop_back();
            maxDepth = std::max(maxDepth, d);
            for (int c = scene.hierarchy[n].firstChild; c != -1; c = scene.hierarchy[c].nextSibling)
                stack.emplace_back(uint32_t(c), d + 1);
        }
        if (newLevel + maxDepth >= ::tour::MAX_NODE_LEVEL)
            return;
    }
    UnlinkNodeFromParent(scene, int(node));
    AppendChildLink(scene, int(node), int(newParent));
    // Maya DAG sibling-name rule after a move. This only renames on
    // collision; descendants retain local names and inherit the new path.
    const std::string oldName = ::tour::getNodeName(scene, int(node));
    const std::string uniqueName = UniqueSiblingNodeName(scene, int(node), oldName);
    if (uniqueName != oldName)
        ::tour::setNodeName(scene, int(node), uniqueName, /*dedupe=*/false);
    // Levels.
    {
        std::vector<uint32_t> stack{node};
        scene.hierarchy[node].level = newLevel;
        while (!stack.empty()) {
            const uint32_t n = stack.back();
            stack.pop_back();
            for (int c = scene.hierarchy[n].firstChild; c != -1;
                 c = scene.hierarchy[c].nextSibling) {
                scene.hierarchy[size_t(c)].level = scene.hierarchy[n].level + 1;
                stack.push_back(uint32_t(c));
            }
        }
    }
}

static Material* CookMaterial(WorldPage& cluster, uint32_t poolIdx) {
    // Serialized overrides can name a missing slot or carry the invalid
    // sentinel. Let the caller apply its missing-material policy.
    if (poolIdx >= cluster.materials.capacity())
        return nullptr;
    const WorldPageMaterialHandle h = cluster.materials.getHandle(poolIdx);
    if (!h.valid())
        return nullptr;
    return cluster.materials.get(h);
}

// The missing-material ERROR binding: bright pink, find-or-create by
// URI. A tour line whose material index resolves to nothing (a stale
// -m against a re-derived family, a shifted pool) must NEVER silently
// cook a plausible default — the mesh renders unmistakable pink in
// every output (pak, bake, viewport) so the stale reference is found
// at authoring/inspection time, never in shipped content. And because
// the mint lives in the SHARED replay and is find-or-create, every
// tool (Cook / GiBaker / PakCooker bootstraps) produces the IDENTICAL
// pool entry — the bake-input material fold stays consistent and the
// pak gate never sees tool-dependent hashes.
static WorldPageMaterialHandle EnsureErrorMaterial(WorldPage& cluster) {
    if (auto hit = cluster.FindMaterialByUri("error://material"))
        return *hit;
    // The pink payload: the engine's error-texture convention (the
    // streamer's retarget swap + the cook's Basis refusal embed), a
    // plain 2D sRGB RGBA8 pink KTX2 stashed offline like any cook
    // texture so the serializer embeds it and the runtime streams it.
    smvk::TextureHandle tex{};
    if (auto hit = cluster.FindTextureByUri("error://material")) {
        tex = *hit;
    } else {
        ktxTexture2* pink = smvk::CreatePinkKtx2(64, 64, 0);
        if (pink) {
            std::vector<uint8_t> blob;
            if (smvk::WritePinkKtx2Blob(*pink, blob) && !blob.empty()) {
                tex = smvk::TextureHandle::Mint(cluster.AllocOfflineTextureId());
                cluster.SetTextureSource("error://material", std::move(blob));
                cluster.RegisterTextureUri("error://material", tex);
            }
            ktxTexture2_Destroy(pink);
        }
    }
    tour::MaterialCreateInfo info{};
    // Bright pink even if the texture lane ever fails: the FACTOR is
    // the flag, the texture is the consistency.
    info.baseColorFactor = glm::vec4(1.0f, 0.0f, 1.0f, 1.0f);
    info.metallicFactor = 0.0f;
    info.roughnessFactor = 1.0f;
    info.baseColorTexture = tex;
    info.diffuse = tex; // legacy alias
    const WorldPageMaterialHandle h = cluster.CreateMaterial(info);
    if (!h.empty())
        cluster.RegisterMaterialUri("error://material", h);
    return h;
}

static void ApplyMatAttr(Material& mat, const Command& c) {
    const std::string& at = c.text;
    if (at == "baseColor")
        mat.values.diffuse = c.vec4;
    else if (at == "emissive") {
        // w carries the per-material flag bits (mesh.h) - preserve them.
        mat.values.emissiveFactor =
            glm::vec4(c.vec4.x, c.vec4.y, c.vec4.z, mat.values.emissiveFactor.w);
        if (c.vec4.w >= 0.0f)
            mat.values.params2.z = c.vec4.w; // emissiveStrength rides w
    } else if (at == "metallic")
        mat.values.params.y = float(c.number);
    else if (at == "roughness")
        mat.values.params.z = float(c.number);
    else if (at == "alphaCutoff")
        mat.values.params.x = float(c.number);
    else if (at == "emissiveStrength")
        mat.values.params2.z = float(c.number);
    else if (at == "normalScale")
        mat.values.params2.y = float(c.number);
    else if (at == "occlusionStrength")
        mat.values.params2.x = float(c.number);
    else if (at == "doubleSided")
        mat.doubleSided = (c.number != 0.0);
    else if (at == "castsShadows")
        mat.castsShadows = (c.number != 0.0);
    else if (at == "windowInterior" || at == "contactShadows" || at == "clothSheen" ||
             at == "skinDualLobe") {
        const uint32_t bit = at == "windowInterior"   ? kMaterialFlagWindowInterior
                             : at == "contactShadows" ? kMaterialFlagReceiveContactShadows
                             : at == "clothSheen"     ? kMaterialFlagClothSheen
                                                      : kMaterialFlagSkinDualLobe;
        const uint32_t flags = MaterialFlagsFromWord(mat.values.emissiveFactor.w);
        mat.values.emissiveFactor.w =
            MaterialFlagsToWord(c.number != 0.0 ? (flags | bit) : (flags & ~bit));
    } else if (at == "farVertexLit")
        mat.shaderLod.allowFarVertexLit = (c.number != 0.0);
    else if (at == "farSpecular")
        mat.shaderLod.farQuality.specular = (c.number != 0.0);
    else if (at == "farNormalMap")
        mat.shaderLod.farQuality.normalMap = (c.number != 0.0);
    else if (at == "layers") {
        // WorldPage-local pool ids (the cook domain, pre-merge): x/y/z =
        // layers 1..3 (-1 none), w = active layer count (0 = legacy).
        mat.values.layerMaterials =
            glm::ivec4(int(c.vec4.x), int(c.vec4.y), int(c.vec4.z), int(c.vec4.w));
    }
    // Texture slots (RHI pool indices at runtime, cook-table ids when
    // cooking — the same integer domain MaterialValues stores). -1 clears.
    else if (at == "baseColorTex")
        mat.values.textures.x = int(c.number);
    else if (at == "metallicRoughTex")
        mat.values.textures.y = int(c.number);
    else if (at == "normalTex")
        mat.values.textures.z = int(c.number);
    else if (at == "occlusionTex")
        mat.values.textures.w = int(c.number);
    else if (at == "emissiveTex")
        mat.values.textures2.x = int(c.number);
    else if (at == "alphaMode") {
        mat.alphaMode = (c.number < 0.5)   ? AlphaMode::Opaque
                        : (c.number < 1.5) ? AlphaMode::Mask
                                           : AlphaMode::Blend;
        if (mat.shadingModel != ShadingModel::Unlit)
            mat.shadingModel =
                mat.alphaMode == AlphaMode::Mask ? ShadingModel::Masked : ShadingModel::DefaultLit;
        mat.values.params.w = static_cast<float>(mat.shadingModel);
        mat.values.params2.w = float(int(mat.alphaMode));
    }
    mat.rebuildPipeline();
}

namespace {
// Authored-environment blocks (tour -> cluster scene): parses the env
// blocks the editor persists (env.default.* + env.n.* node groups +
// env.current — same keys/grouping as the editor loader, see
// editor_env.cpp SaveEnvToDoc/LoadEnvFromDoc) and resolves the ACTIVE
// block (the doc's env.current node, else the default block). Node ids
// are cluster-space (validated against the replayed scene by the caller;
// dangling blocks warn + drop, never fatal).
struct TourEnvBlocks {
    tour::SceneEnv def{};
    std::vector<std::pair<uint32_t, tour::SceneEnv>> nodeEnvs; // cluster-space, file order
    uint32_t currentCluster = UINT32_MAX;
    bool haveCurrent = false;
    bool hasBlocks = false;
    // Analytic env-zone master switch (env.zonesEnabled, scene-level).
    // Absent = the Scene default ON (zones auto-activate with env nodes).
    bool zonesEnabled = true;
    bool hasZonesEnabled = false;
    // Env-volume settings (envvol.n.<i>.<field> keys, grouped by the
    // node field like env.n entries): same node space as nodeEnvs. Parsed raw; replay validates
    // node range like env blocks (dangling entries warn + drop). sawPriority tracks an explicit
    // priority key so replay can default to the look block.
    struct TourEnvVol {
        uint32_t node = UINT32_MAX;
        ::tour::EnvVolume vol{};
        bool sawPriority = false;
    };
    std::vector<TourEnvVol> nodeVols;
    bool hasVols = false;
    // Scene-level render settings (render.* keys — the postfx look,
    // never per-node). haveRender gates the loader's apply.
    ::tour::SceneRenderSettings render{};
    bool haveRender = false;
};
float TourEnvFloat(const std::string& s, float fallback) {
    try {
        return s.empty() ? fallback : std::stof(s);
    } catch (...) {
        return fallback;
    }
}
glm::vec3 TourEnvVec3(const std::string& s, const glm::vec3& fallback) {
    std::istringstream in(s);
    glm::vec3 v = fallback;
    in >> v.x >> v.y >> v.z;
    return v;
}
void TourEnvApplyField(tour::SceneEnv& e, const std::string& f, const std::string& v) {
    if (f == "skyColor")
        e.skyColor = TourEnvVec3(v, e.skyColor);
    else if (f == "sunColor")
        e.sunColor = TourEnvVec3(v, e.sunColor);
    else if (f == "fogColor")
        e.fogColor = TourEnvVec3(v, e.fogColor);
    else if (f == "skyIntensity")
        e.skyIntensity = TourEnvFloat(v, e.skyIntensity);
    else if (f == "sunAzimuth")
        e.sunAzimuth = TourEnvFloat(v, e.sunAzimuth);
    else if (f == "sunElevation")
        e.sunElevation = TourEnvFloat(v, e.sunElevation);
    else if (f == "sunIntensity")
        e.sunIntensity = TourEnvFloat(v, e.sunIntensity);
    else if (f == "exposure")
        e.exposure = TourEnvFloat(v, e.exposure);
    // Fog quality tiers (see tour::SceneEnv): 0 = off, 1 = analytic (the
    // cheap fallback), 2 = volumetric (the raymarched pass, with the
    // analytic fallback at runtime).
    else if (f == "fogQuality")
        e.fogQuality = int(TourEnvFloat(v, float(e.fogQuality)));
    else if (f == "fogDensity")
        e.fogDensity = TourEnvFloat(v, e.fogDensity);
    // Volumetric fog (the App's raymarched pass seeds from the env —
    // the same settings its panel exposes; "volumetrics" is the master:
    // 0 = off, else the scattering intensity).
    else if (f == "volumetrics")
        e.volumetrics = TourEnvFloat(v, e.volumetrics);
    else if (f == "volSteps")
        e.volumetricSteps = uint32_t(TourEnvFloat(v, float(e.volumetricSteps)));
    else if (f == "volMaxDistance")
        e.volumetricMaxDistance = TourEnvFloat(v, e.volumetricMaxDistance);
    else if (f == "volDensity")
        e.volumetricDensity = TourEnvFloat(v, e.volumetricDensity);
    else if (f == "volAnisotropy")
        e.volumetricAnisotropy = TourEnvFloat(v, e.volumetricAnisotropy);
    else if (f == "volSun")
        e.volumetricSun = TourEnvFloat(v, e.volumetricSun);
    else if (f == "volGi")
        e.volumetricGi = TourEnvFloat(v, e.volumetricGi);
    else if (f == "volUseGi")
        e.volumetricUseGi = TourEnvFloat(v, e.volumetricUseGi ? 1.0f : 0.0f) != 0.0f;
    else if (f == "volUseSun")
        e.volumetricUseSun = TourEnvFloat(v, e.volumetricUseSun ? 1.0f : 0.0f) != 0.0f;
    else if (f == "volJitter")
        e.volumetricJitter = TourEnvFloat(v, e.volumetricJitter);
    else if (f == "volHeightFalloff")
        e.volumetricHeightFalloff = TourEnvFloat(v, e.volumetricHeightFalloff);
    else if (f == "volHeightBase")
        e.volumetricHeightBase = TourEnvFloat(v, e.volumetricHeightBase);
    // Postfx look: SPLIT OUT — the env block owns sky/sun/fog/
    // volumetrics ONLY; the look rides the scene-level render.* keys
    // (TourRenderApplyField below). Old tours carrying the postfx keys
    // on env blocks IGNORE them (the sanctioned break — the look
    // re-authors in the Render settings panel).
    else if (f == "zonePriority")
        e.zonePriority = TourEnvFloat(v, e.zonePriority);
    else if (f == "skyboxUri")
        e.skyboxUri = v;
}
// Env-volume field (envvol.<node>.<field> keys — the Unreal-style shape
// knobs; see ::tour::EnvVolume). Missing keys keep volume defaults.
void TourEnvVolApplyField(::tour::EnvVolume& vol, const std::string& f, const std::string& v) {
    if (f == "mask") {
        const int m = int(TourEnvFloat(v, float(vol.infMask)));
        vol.infMask = uint32_t(m < 0 ? 0 : (m > 63 ? 63 : m));
    } else if (f == "priority")
        vol.priority = TourEnvFloat(v, vol.priority);
    else if (f == "weight")
        vol.blendWeight = TourEnvFloat(v, vol.blendWeight);
    else if (f == "radius")
        vol.blendRadius = TourEnvFloat(v, vol.blendRadius);
    else if (f == "enabled")
        vol.enabled = TourEnvFloat(v, vol.enabled ? 1.0f : 0.0f) != 0.0f;
}
// Render-settings block (render.* keys — scene-level, never per-node):
// the postfx look. Missing keys keep struct defaults.
void TourRenderApplyField(::tour::SceneRenderSettings& r,
                          const std::string& f,
                          const std::string& v) {
    if (f == "bloomEnabled")
        r.bloomEnabled = TourEnvFloat(v, r.bloomEnabled ? 1.0f : 0.0f) != 0.0f;
    else if (f == "bloomIntensity")
        r.bloomIntensity = TourEnvFloat(v, r.bloomIntensity);
    else if (f == "bloomThreshold")
        r.bloomThreshold = TourEnvFloat(v, r.bloomThreshold);
    else if (f == "tonemapMode")
        r.tonemapMode = uint32_t(TourEnvFloat(v, float(r.tonemapMode)));
    else if (f == "autoExposure")
        r.autoExposure = TourEnvFloat(v, r.autoExposure ? 1.0f : 0.0f) != 0.0f;
    else if (f == "manualExposure")
        r.manualExposure = TourEnvFloat(v, r.manualExposure);
    else if (f == "exposureEvBias")
        r.exposureEvBias = TourEnvFloat(v, r.exposureEvBias);
    else if (f == "exposureSpeedToDark")
        r.exposureSpeedToDark = TourEnvFloat(v, r.exposureSpeedToDark);
    else if (f == "exposureSpeedToBright")
        r.exposureSpeedToBright = TourEnvFloat(v, r.exposureSpeedToBright);
    else if (f == "exposureMin")
        r.exposureMin = TourEnvFloat(v, r.exposureMin);
    else if (f == "exposureMax")
        r.exposureMax = TourEnvFloat(v, r.exposureMax);
    else if (f == "aoMode")
        r.aoMode = int(TourEnvFloat(v, float(r.aoMode)));
    else if (f == "aoRadius")
        r.aoRadius = TourEnvFloat(v, r.aoRadius);
    else if (f == "aoBias")
        r.aoBias = TourEnvFloat(v, r.aoBias);
    else if (f == "aoIntensity")
        r.aoIntensity = TourEnvFloat(v, r.aoIntensity);
    else if (f == "aoMaxDistance")
        r.aoMaxDistance = TourEnvFloat(v, r.aoMaxDistance);
    else if (f == "aoSsaoSamples")
        r.aoSsaoSamples = int(TourEnvFloat(v, float(r.aoSsaoSamples)));
    else if (f == "aoBlurSharpness")
        r.aoBlurSharpness = TourEnvFloat(v, r.aoBlurSharpness);
    else if (f == "aoSaoSamples")
        r.aoSaoSamples = int(TourEnvFloat(v, float(r.aoSaoSamples)));
    else if (f == "aoSaoSpiralTurns")
        r.aoSaoSpiralTurns = int(TourEnvFloat(v, float(r.aoSaoSpiralTurns)));
    else if (f == "ssrEnabled")
        r.ssrEnabled = TourEnvFloat(v, r.ssrEnabled ? 1.0f : 0.0f) != 0.0f;
    else if (f == "ssrIntensity")
        r.ssrIntensity = TourEnvFloat(v, r.ssrIntensity);
    else if (f == "motionBlurEnabled")
        r.motionBlurEnabled = TourEnvFloat(v, r.motionBlurEnabled ? 1.0f : 0.0f) != 0.0f;
    else if (f == "dofEnabled")
        r.dofEnabled = TourEnvFloat(v, r.dofEnabled ? 1.0f : 0.0f) != 0.0f;
    else if (f == "aaMode")
        r.aaMode = int(TourEnvFloat(v, float(r.aaMode)));
    else if (f == "cubemapEnabled")
        r.cubemapEnabled = TourEnvFloat(v, r.cubemapEnabled ? 1.0f : 0.0f) != 0.0f;
    else if (f == "cubemapIntensity")
        r.cubemapIntensity = TourEnvFloat(v, r.cubemapIntensity);
}
// (The GI/shadow renderer knobs — the ambient source, the per-source
// opt-ins, probe pre-mix, EVSM — never ride render.* keys: they are
// QUALITY settings, host-owned session state (WorldRenderer.h's
// RenderQualityConfig), not scene content. Unknown render.* fields
// fall through here ignored, never fatal.)
TourEnvBlocks ParseTourEnvBlocks(const Doc& doc) {
    TourEnvBlocks eb{};
    bool inNode = false;
    uint32_t nodeCluster = UINT32_MAX;
    tour::SceneEnv cur{};
    bool inVol = false;
    uint32_t volCluster = UINT32_MAX;
    ::tour::EnvVolume volCur{};
    bool volSawPriority = false;
    for (const auto& [key, val] : doc.editorSettings) {
        const size_t dot = key.find_last_of('.');
        const std::string field = (dot == std::string::npos) ? key : key.substr(dot + 1);
        if (key.rfind("env.default.", 0) == 0) {
            if (inNode) {
                eb.nodeEnvs.emplace_back(nodeCluster, cur);
                inNode = false;
            }
            eb.hasBlocks = true;
            TourEnvApplyField(eb.def, field, val);
        } else if (key.rfind("env.n.", 0) == 0) {
            if (field == "node") {
                if (inNode)
                    eb.nodeEnvs.emplace_back(nodeCluster, cur);
                inNode = true;
                nodeCluster = uint32_t(TourEnvFloat(val, -1.0f));
                cur = tour::SceneEnv{};
            } else if (inNode) {
                eb.hasBlocks = true;
                TourEnvApplyField(cur, field, val);
            }
        } else if (key == "env.current") {
            eb.currentCluster = uint32_t(TourEnvFloat(val, -1.0f));
            eb.haveCurrent = true;
        } else if (key == "env.zonesEnabled") {
            eb.zonesEnabled = TourEnvFloat(val, 1.0f) != 0.0f;
            eb.hasZonesEnabled = true;
        }
        // Env-volume settings (envvol.n.<i>.<field>, see ::tour::EnvVolume):
        // grouped by the node field like env.n entries above.
        else if (key.rfind("envvol.n.", 0) == 0) {
            if (field == "node") {
                if (inVol)
                    eb.nodeVols.push_back({volCluster, volCur, volSawPriority});
                inVol = true;
                volCluster = uint32_t(TourEnvFloat(val, -1.0f));
                volCur = ::tour::EnvVolume{};
                volSawPriority = false;
            } else if (inVol) {
                eb.hasVols = true;
                if (field == "priority")
                    volSawPriority = true;
                TourEnvVolApplyField(volCur, field, val);
            }
        } else if (key.rfind("render.", 0) == 0) {
            // Scene-level render settings (the postfx look): render.*
            // keys, never per-node.
            eb.haveRender = true;
            TourRenderApplyField(eb.render, field, val);
        }
    }
    if (inNode)
        eb.nodeEnvs.emplace_back(nodeCluster, cur);
    if (inVol)
        eb.nodeVols.push_back({volCluster, volCur, volSawPriority});
    return eb;
}
} // namespace

bool ApplyTransformComponent(TransformHierarchy& scene, uint32_t node, const Command& c) {
    if (node >= scene.hierarchy.size())
        return false;
    if (c.verb == Verb::SetEnvVolume) {
        if (c.schemaFields.size() != 3 && c.schemaFields.size() != 14)
            return false;
        const auto& fields = c.schemaFields;
        auto look = scene.defaultEnvironment;
        EnvVolume volume{};
        look.zonePriority = volume.priority = fields[0];
        volume.blendRadius = fields[1];
        look.volumetricDensity = fields[2];
        if (fields.size() == 14) {
            look.skyColor = {fields[3], fields[4], fields[5]};
            look.skyIntensity = fields[6];
            look.fogColor = {fields[7], fields[8], fields[9]};
            look.fogDensity = fields[10];
            look.volumetrics = fields[11];
            look.volumetricHeightBase = fields[12];
            look.volumetricHeightFalloff = fields[13];
        }
        return SetEnv(scene, node, look) && SetEnvVolume(scene, node, volume);
    }
    uint32_t id = 0;
    if (c.verb != Verb::SetSchema || c.schemaFields.empty() || !ParseU32(c.text, id) || !id)
        return false;
    // NodeSchema layout for contiguous f32 fields and an optional final str.
    const size_t bytes = c.schemaFields.size() * sizeof(float);
    std::vector<uint8_t> block(bytes);
    std::memcpy(block.data(), c.schemaFields.data(), bytes);
    if (c.flag) {
        const uint32_t size = uint32_t(c.name.size());
        block.resize(bytes + sizeof(size));
        std::memcpy(block.data() + bytes, &size, sizeof(size));
        block.insert(block.end(), c.name.begin(), c.name.end());
        while (block.size() % 4)
            block.push_back(0);
    }
    return SetSchemaAssoc(scene, node, id, std::move(block));
}

bool ApplyTourToCluster(WorldPage& cluster,
                        const Doc& doc,
                        std::vector<std::string>* warnings,
                        std::string* err,
                        bool strict,
                        std::vector<uint32_t>* createdGiVolumesOut,
                        std::vector<uint32_t>* createdTransformsOut) {
    auto warn = [&](const std::string& w) {
        if (warnings)
            warnings->push_back(w);
    };
    // Per-command failure: strict (default) aborts with *err (already
    // set by the failing path); reference replay (strict=false) reports
    // the command and moves on so one bad command cannot drop the rest
    // of a referenced scene's edits.
    auto failCmd = [&](const Command& c) -> bool {
        if (strict)
            return false; // *err stays as the abort reason
        warn((err && !err->empty() ? *err : std::string("tour: command failed")) +
             " (skipped: " + Describe(c) + ")");
        if (err)
            err->clear();
        return true;
    };
    ::tour::TransformHierarchy& scene = cluster.m_hierarchy;
    // LOGICAL TARGET RESOLUTION (the Item-6 layer): a command carrying
    // uuid/name keys resolves through the Delete chain — uuid exact ->
    // unique full name -> DAG path suffix -> the numeric id as the
    // disambiguator — so node verbs survive re-imports that shift
    // cluster ids. The keys are read ONLY on the logical-target verbs
    // (SetUuid's c.uuid is its PAYLOAD; Delete owns its own resolution
    // below; the create-family -ref forms own theirs). Keyless
    // commands keep the numeric path bit-identical, verify-warn
    // included. In-out: the resolved id replaces the numeric target.
    auto checkNode = [&](uint32_t& n, const Command& c) {
        if (IsLogicalNodeVerb(c.verb) &&
            (!c.uuid.empty() || (IsGenericNodeVerb(c.verb) && !c.name.empty()))) {
            uint32_t resolved = 0;
            if (!ResolveCommandTarget(scene, c, n, resolved)) {
                if (err)
                    *err = "tour: logical target unresolved (uuid '" + c.uuid + "', name '" +
                           c.name + "')";
                return false;
            }
            // The identity WAS the resolution — no verify warn (the
            // name key matched by construction, or the uuid outranked
            // a stale one).
            n = resolved;
            return true;
        }
        if (n >= scene.hierarchy.size()) {
            if (err)
                *err = "tour: node id out of range: " + std::to_string(n);
            return false;
        }
        if (!c.name.empty() && ::tour::getNodeName(scene, int(n)) != c.name)
            warn("tour: node " + std::to_string(n) + " name is '" +
                 ::tour::getNodeName(scene, int(n)) + "', tour recorded '" + c.name + "'");
        return true;
    };
    // Creation-order ids for SetLightAttr refs (kCreateLightRefBase | k):
    // created light nodes have no cluster id until replayed.
    std::vector<uint32_t> createdLights;
    // Same scheme for created convex volumes (kCreateGiVolumeRefBase | k),
    // resolved by SetGiVolumeAttr below.
    std::vector<uint32_t> createdGiVolumes;
    std::vector<uint32_t> createdTransforms;
    std::vector<std::pair<uint32_t, const Command*>> environmentRefs;
    // Same scheme for created cubemap captures (kCreateCubemapRefBase |
    // k), resolved by SetCubemapAttr below.
    std::vector<uint32_t> createdCubemaps;
    // Same scheme for created cameras (kCreateCameraRefBase | k),
    // resolved by SetCamAttr below.
    std::vector<uint32_t> createdCameras;
    // Same scheme for created audio sources (kCreateAudioSourceRefBase |
    // k), resolved by SetAudioAttr / AddAudioSound / RemoveAudioSound
    // below.
    std::vector<uint32_t> createdAudioSources;
    // Same scheme for created audio rooms (kCreateAudioRoomRefBase | k),
    // resolved by SetAudioRoomAttr below — and for the attach/remove
    // association verbs targeting created rooms OR created givolumes
    // (the -owner family).
    std::vector<uint32_t> createdAudioRooms;
    // Map document-local export profile ordinals into the scene table.
    std::vector<uint32_t> createdExports;
    // Same scheme for created terrain (kCreateTerrainRefBase | k),
    // resolved for the generic verbs below (Rename/SetTranslate/...
    // /Parent) so post-creation edits replay onto the rebuilt node.
    std::vector<uint32_t> createdTerrains;
    // Live terrain group state during replay: heights bake through every
    // terrainPaint stamp; tile meshes upload from the FINAL grid in the
    // post-loop pass below.
    struct TourTerrainGroup {
        tour::TerrainGroupData data;
        uint32_t groupNode = 0;
        uint32_t material = 0;
        std::vector<uint32_t> tileNodes; // [tz * tilesX + tx]
    };
    std::vector<TourTerrainGroup> terrainGroups;
    auto resolveNode = [&](uint32_t n, const Command& c, uint32_t& out) {
        // TERRAIN REF: the EXCLUSIVE family form (kCreateTerrainRefBase
        // and NO other create-family base bit — see kCreateRefFamilyMask).
        // The old single-bit test made sentinel/garbage nodes like
        // UINT32_MAX masquerade as terrain refs (the 10/6 broken-save
        // case: creates parented at the scene root emitted -p 4294967295,
        // and the replay misreported "terrain ref out of range" instead
        // of the honest node error).
        if ((n & kCreateRefFamilyMask) == kCreateTerrainRefBase) {
            const uint32_t k = n & ~kCreateTerrainRefBase;
            if (k >= createdTerrains.size()) {
                if (err)
                    *err = "tour: terrain ref out of range: " + std::to_string(k);
                return false;
            }
            out = createdTerrains[k];
            return true;
        }
        if (!checkNode(n, c))
            return false;
        out = n;
        return true;
    };
    // Symbolic -p form (name/path/uuid) shared by Parent and the
    // creates: resolves against the CURRENT scene so parents survive
    // numeric id shifts; the bare numeric form is the legacy fast path.
    // (parentId = the verb's parent slot: node2 for Parent, node for
    // the creates.)
    auto resolveParent =
        [&](const Command& c, const char* what, uint32_t parentId, uint32_t& parent) -> bool {
        if (!c.parentRef.empty()) {
            if (ResolveParentTarget(scene, c.parentRef, parent))
                return true;
            if (err)
                *err = std::string("tour: ") + what + " parent '" + c.parentRef + "' unresolved";
            return false;
        }
        // LEGACY SENTINEL: -p 4294967295 — the pre-10/6 editor emitted
        // uint32_t(-1) for creates parented at the SCENE ROOT (world node 0:
        // WorldToCluster(0) = -1, the synthetic root sits below the cluster
        // base). Normalized to the CLUSTER ROOT (-p 0): the id space has no
        // world-0, and the cluster root is the closest valid parent — the
        // replay lands the create one level under the merged root, same as
        // every cluster-root-parented create. The emission-side fix (10/6)
        // stopped writing it; this keeps every existing tour replayable.
        if (parentId == UINT32_MAX)
            parentId = 0;
        uint32_t target = 0;
        // The child's logical keys must never resolve its numeric -p slot.
        const Command numericParent{};
        if (!resolveNode(parentId, c.verb == Verb::Parent ? numericParent : c, target))
            return false;
        parent = target;
        return true;
    };
    // An absolute parent-local matrix supersedes earlier TRS edits, but later
    // component edits still apply in the transform pass.
    std::unordered_map<uint32_t, const Command*> rebased;
    for (const Command& c : doc.commands) {
        if (!ValidCommandNodeName(c)) {
            if (err)
                *err = "tour: unnamed create/rename is invalid";
            if (!failCmd(c))
                return false;
            continue;
        }
        switch (c.verb) {
        case Verb::Rename: {
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::setNodeName(scene, int(target), c.text);
            break;
        }
        case Verb::SetTranslate:
        case Verb::SetRotate:
        case Verb::SetScale: {
            // Transforms compose through the editor's TRS convention; the
            // tour carries the full triple per node, so rebuild from the
            // CURRENT local matrix with only this channel replaced. To stay
            // order-independent, stash per-node triples here.
            break; // handled in the second pass below
        }
        case Verb::SetVertexColors: {
            uint32_t target = 0;
            const auto* row = resolveNode(c.node, c, target) ? FindMesh(scene, target) : nullptr;
            if (!row ||
                !cluster.SetVertexColors(cluster.staticMeshes.getHandle(row->mesh), c.text)) {
                if (err)
                    *err = "tour: missing mesh or vertex topology changed";
                if (!failCmd(c))
                    return false;
            }
            break;
        }
        case Verb::AssignMaterial: {
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            // UINT32_MAX represents the absence of a material component.
            // Keep the existing assignMaterial verb/undo and .tour format;
            // never try to resolve this sentinel as a pool index.
            if (c.material == UINT32_MAX) {
                RemoveMaterial(scene, target);
                break;
            }
            if (!CookMaterial(cluster, c.material)) {
                if (err)
                    *err = "tour: material out of range: " + std::to_string(c.material);
                if (!failCmd(c))
                    return false;
                break;
            }
            SetMaterial(scene, target, c.material);
            break;
        }
        case Verb::SetMatAttr: {
            Material* mat = CookMaterial(cluster, c.material);
            if (!mat) {
                if (err)
                    *err = "tour: material out of range: " + std::to_string(c.material);
                if (!failCmd(c))
                    return false;
                break;
            }
            ApplyMatAttr(*mat, c);
            break;
        }
        case Verb::SetNoLightmap: {
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (scene.noLightmap.size() != scene.hierarchy.size())
                scene.noLightmap.assign(scene.hierarchy.size(), 0);
            scene.noLightmap[target] = c.flag ? 1 : 0;
            break;
        }
        case Verb::SetLightmap: {
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (scene.lightmap.size() != scene.hierarchy.size())
                scene.lightmap.assign(scene.hierarchy.size(), 0);
            scene.lightmap[target] = c.flag ? 1 : 0;
            if (c.flag)
                ClearNoLightmap(scene, int(target));
            break;
        }
        case Verb::SetDitherCloseup: {
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (scene.ditherCloseup.size() != scene.hierarchy.size())
                scene.ditherCloseup.assign(scene.hierarchy.size(), 0);
            scene.ditherCloseup[target] = c.flag ? 1 : 0;
            break;
        }
        case Verb::SetCastsVolumetricShadow: {
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (scene.castsVolumetricShadow.size() != scene.hierarchy.size())
                scene.castsVolumetricShadow.assign(scene.hierarchy.size(), 0);
            scene.castsVolumetricShadow[target] = c.flag ? 1 : 0;
            break;
        }
        case Verb::SetIgnoreSdfBake: {
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (scene.ignoreSdfBake.size() != scene.hierarchy.size())
                scene.ignoreSdfBake.assign(scene.hierarchy.size(), 0);
            scene.ignoreSdfBake[target] = c.flag ? 1 : 0;
            break;
        }
        case Verb::SetHlodRecipe: {
            uint32_t target = 0;
            ::tour::gpu_scene::hlod_recipe::Recipe recipe;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (!::tour::gpu_scene::hlod_recipe::Decode(c.text, recipe)) {
                if (err)
                    *err = "tour: invalid HLOD recipe";
                if (!failCmd(c))
                    return false;
                break;
            }
            // Staging metadata only: generation-qualified and non-destructive.
            auto& roots = cluster.authoredHlodRoots;
            roots.erase(std::remove_if(roots.begin(),
                                       roots.end(),
                                       [&](const auto& row) { return row.node == target; }),
                        roots.end());
            roots.push_back({target, ::tour::NodeGenerationOf(scene, target), recipe});
            break;
        }
        case Verb::SetStatic: {
            // Static-subtree ROOT mark (::tour::TransformHierarchy::staticRoot): the subtree's
            // transforms freeze after the initial build (skip per-frame
            // updates + BVH rebuilds, mega-mesh collapse eligibility).
            // ::tour::MarkSubtreeStatic/Clear rebuild the staticNode cache.
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (c.flag)
                ::tour::MarkSubtreeStatic(scene, int(target));
            else
                ::tour::ClearSubtreeStatic(scene, int(target));
            break;
        }
        case Verb::SetVisibility: {
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (scene.hidden.size() != scene.hierarchy.size())
                scene.hidden.assign(scene.hierarchy.size(), 0);
            scene.hidden[target] = c.flag ? 1 : 0;
            break;
        }
        case Verb::Parent: {
            uint32_t target = 0, newParent = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (!resolveParent(c, "parent", c.node2, newParent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            TourReparent(scene, target, newParent);
            if (c.parentLocal) {
                if (scene.hierarchy[target].parent != int(newParent) ||
                    !SetLocalTransform(scene, MakeNodeHandle(scene, target), *c.parentLocal)) {
                    if (err)
                        *err = "tour: cannot apply affine parent";
                    if (!failCmd(c))
                        return false;
                    break;
                }
                rebased[target] = &c;
            }
            break;
        }
        case Verb::Delete: {
            // Maya delete at cook replay: drop the node's live links
            // (mesh/material/light/givolume) so nothing draws, bakes
            // or packs it. Addressed by uuid (primary), name, then
            // id — the file-stable identity chain (numeric ids may
            // shift as reference sets change; names/uuids do not).
            uint32_t target = UINT32_MAX;
            const bool hasId = c.node != UINT32_MAX;
            if (!ResolveDeleteTarget(scene, c.uuid, c.name, hasId ? c.node : UINT32_MAX, target)) {
                if (err)
                    *err = "tour: delete target unresolved";
                if (!failCmd(c))
                    return false;
                break;
            }
            RemoveMesh(scene, target);
            RemoveMaterial(scene, target);
            RemoveLight(scene, target);
            RemoveGiVolume(scene, target);
            RemoveCubemap(scene, target);
            break;
        }
        case Verb::SetUuid: {
            // Record the file-stable identity for later deletes
            // (Maya setUuid parity: rejected when another live node
            // already holds it).
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (!SetNodeUuid(scene, target, c.uuid)) {
                if (err)
                    *err = "tour: uuid already held by another live node";
                if (!failCmd(c))
                    return false;
                break;
            }
            break;
        }
        case Verb::CreateTransform: {
            // Plain transform node (no mesh/light/pool entry): the
            // editor's reference-displacement placeholders ride this.
            uint32_t parent = 0;
            if (!c.flag && !resolveParent(c, "createTransform", c.node, parent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            // Independent roots stay in world space even if an imported prototype
            // is hidden, scaled or moved after the cook.
            const int level = c.flag ? 0 : scene.hierarchy[parent].level + 1;
            const int newId = addNode(scene, c.flag ? -1 : int(parent), level);
            if (newId < 0) {
                if (err)
                    *err = "tour: createTransform failed under parent " + std::to_string(parent);
                if (!failCmd(c))
                    return false;
                break;
            }
            // TRS rebuild (editor convention: Rz*Ry*Rx, degrees).
            glm::mat4 m(1.0f);
            m = glm::translate(m, c.vec);
            m = glm::rotate(m, glm::radians(c.vec4.z), glm::vec3(0, 0, 1));
            m = glm::rotate(m, glm::radians(c.vec4.y), glm::vec3(0, 1, 0));
            m = glm::rotate(m, glm::radians(c.vec4.x), glm::vec3(1, 0, 0));
            m = glm::scale(m, c.svec);
            scene.localTransform[size_t(newId)] = m;
            ::tour::setNodeName(scene, int(uint32_t(newId)), c.text);
            if (!c.uuid.empty() && !SetNodeUuid(scene, uint32_t(newId), c.uuid)) {
                if (err)
                    *err = "tour: transform uuid already held by another live node";
                if (!failCmd(c))
                    return false;
            }
            createdTransforms.push_back(uint32_t(newId));
            break;
        }
        case Verb::CreateLight: {
            // Editor-authored punctual light: append a node under the
            // recorded parent + a lights-pool definition. Angles ride in
            // degrees (editor convention); the runtime converts.
            uint32_t parent = 0;
            if (!resolveParent(c, "createLight", c.node, parent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            const int level = scene.hierarchy[parent].level + 1;
            const int newId = addNode(scene, int(parent), level);
            if (newId < 0) {
                if (err)
                    *err = "tour: createLight failed under parent " + std::to_string(parent);
                if (!failCmd(c))
                    return false;
                break;
            }
            scene.localTransform[size_t(newId)] = glm::translate(glm::mat4(1.0f), c.vec);
            if (!c.uuid.empty() && !SetNodeUuid(scene, uint32_t(newId), c.uuid)) {
                if (err)
                    *err = "tour: duplicate light UUID";
                return false;
            }
            ::tour::SceneLight def{};
            def.type =
                c.vec4.x >= 1.5f ? ::tour::SceneLight::Type::Spot : ::tour::SceneLight::Type::Point;
            def.intensity = std::max(c.vec4.y, 0.0f);
            def.range = std::max(c.vec4.z, 0.0f);
            def.innerConeAngle = glm::radians(std::clamp(c.vec4.w, 0.0f, 89.0f));
            def.outerConeAngle = glm::radians(std::clamp(float(c.number), 0.0f, 89.0f));
            if (c.flag)
                def.flags |= ::tour::SceneLight::kSceneLightFlag_Static;
            if (c.node2 != 0)
                def.flags |= ::tour::SceneLight::kSceneLightFlag_CastShadow;
            def.name = c.text;
            const uint32_t poolIdx = cluster.lights.create(std::move(def)).index();
            ::tour::setNodeName(scene, newId, c.text);
            if (::tour::SceneLight* liveDef = cluster.lights.get(cluster.lights.getHandle(poolIdx)))
                liveDef->name = ::tour::getNodeName(scene, newId);
            SetLight(scene, uint32_t(newId), poolIdx);
            createdLights.push_back(uint32_t(newId));
            break;
        }
        case Verb::CreateGiVolume: {
            // Authored convex GI volume: append a node under the recorded
            // parent (TRS = translate + scale-as-size, axis-aligned) + a
            // node-local ::tour::SceneGiVolume definition. The shape resolves from
            // the node's transform at use; rotation is ignored by
            // design (gi_baker box-spec shape).
            uint32_t parent = 0;
            if (!resolveParent(c, "createGiVolume", c.node, parent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            const int level = scene.hierarchy[parent].level + 1;
            const int newId = addNode(scene, int(parent), level);
            if (newId < 0) {
                if (err)
                    *err = "tour: createGiVolume failed under parent " + std::to_string(parent);
                if (!failCmd(c))
                    return false;
                break;
            }
            glm::mat4 m(1.0f);
            m = glm::translate(m, c.vec);
            m = glm::scale(m,
                           glm::vec3(std::max(c.svec.x, 1e-3f),
                                     std::max(c.svec.y, 1e-3f),
                                     std::max(c.svec.z, 1e-3f)));
            scene.localTransform[size_t(newId)] = m;
            ::tour::SceneGiVolume def{};
            def.priority = uint32_t(std::max(c.vec4.x, 0.0f));
            def.spacing = std::max(c.vec4.y, 1e-3f);
            def.insideFade = std::max(c.vec4.z, 0.0f);
            def.outsideFade = std::max(c.vec4.w, 0.0f);
            SetGiVolume(scene, uint32_t(newId), def);
            ::tour::setNodeName(scene, int(uint32_t(newId)), c.text);
            createdGiVolumes.push_back(uint32_t(newId));
            break;
        }
        case Verb::CreateCubemap: {
            // Authored cubemap capture: append a node under the recorded
            // parent (translate = pinned probe position) + a node-local
            // ::tour::SceneCubemap definition (influence radius). The cook's
            // --cubemap stage harvests these as 'pin' rows.
            uint32_t parent = 0;
            if (!resolveParent(c, "createCubemap", c.node, parent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            const int level = scene.hierarchy[parent].level + 1;
            const int newId = addNode(scene, int(parent), level);
            if (newId < 0) {
                if (err)
                    *err = "tour: createCubemap failed under parent " + std::to_string(parent);
                if (!failCmd(c))
                    return false;
                break;
            }
            scene.localTransform[size_t(newId)] = glm::translate(glm::mat4(1.0f), c.vec);
            ::tour::SceneCubemap def{};
            def.radius = std::max(float(c.number), 1e-2f);
            SetCubemap(scene, uint32_t(newId), def);
            ::tour::setNodeName(scene, int(uint32_t(newId)), c.text);
            createdCubemaps.push_back(uint32_t(newId));
            break;
        }
        case Verb::CreateCamera: {
            // Authored camera node: append a node under the recorded parent
            // (TRS = translate + rotation-deg, editor convention) + a
            // cameras-pool lens definition. The pose resolves from the
            // node's transform at use (viewport look-through, framing);
            // forward = node -Z in world.
            uint32_t parent = 0;
            if (!resolveParent(c, "createCamera", c.node, parent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            const int level = scene.hierarchy[parent].level + 1;
            const int newId = addNode(scene, int(parent), level);
            if (newId < 0) {
                if (err)
                    *err = "tour: createCamera failed under parent " + std::to_string(parent);
                if (!failCmd(c))
                    return false;
                break;
            }
            glm::mat4 m(1.0f);
            m = glm::translate(m, c.vec);
            m = glm::rotate(m, glm::radians(c.svec.z), glm::vec3(0, 0, 1));
            m = glm::rotate(m, glm::radians(c.svec.y), glm::vec3(0, 1, 0));
            m = glm::rotate(m, glm::radians(c.svec.x), glm::vec3(1, 0, 0));
            scene.localTransform[size_t(newId)] = m;
            ::tour::SceneCamera def{};
            def.projection = (c.vec4.x >= 0.5f) ? ::tour::SceneCamera::Projection::Orthographic
                                                : ::tour::SceneCamera::Projection::Perspective;
            def.fovYDeg = std::clamp(c.vec4.y, 1.0f, 179.0f);
            def.nearClip = std::max(c.vec4.z, 1e-4f);
            def.farClip = std::max(c.vec4.w, def.nearClip * 1.1f + 1e-3f);
            def.orthoHalfH = std::clamp(float(c.number), 1e-2f, 1e5f);
            def.name = c.text;
            const uint32_t poolIdx = cluster.cameras.create(std::move(def)).index();
            ::tour::setNodeName(scene, newId, c.text);
            if (::tour::SceneCamera* liveDef =
                    cluster.cameras.get(cluster.cameras.getHandle(poolIdx)))
                liveDef->name = ::tour::getNodeName(scene, newId);
            SetCamera(scene, uint32_t(newId), poolIdx);
            createdCameras.push_back(uint32_t(newId));
            break;
        }
        case Verb::CreateAudioSource: {
            // Authored audio-source node (the emitter association): append
            // a node under the recorded parent (TRS = translate) + the
            // DEFAULT ::tour::SceneAudioSource payload — the properties + sound
            // slots ride setAudioAttr / addAudioSound lines. The emitter
            // POSE resolves from the node's global transform at use (the
            // audio manager reads it per frame), so moving the parent
            // moves the emitter.
            uint32_t parent = 0;
            if (!resolveParent(c, "createAudioSource", c.node, parent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            const int level = scene.hierarchy[parent].level + 1;
            const int newId = addNode(scene, int(parent), level);
            if (newId < 0) {
                if (err)
                    *err = "tour: createAudioSource failed under parent " + std::to_string(parent);
                if (!failCmd(c))
                    return false;
                break;
            }
            scene.localTransform[size_t(newId)] = glm::translate(glm::mat4(1.0f), c.vec);
            SetAudioSource(scene, uint32_t(newId), ::tour::SceneAudioSource{});
            ::tour::setNodeName(scene, int(uint32_t(newId)), c.text);
            createdAudioSources.push_back(uint32_t(newId));
            break;
        }
        case Verb::SetAudioAttr: {
            // The audio-source payload's property lines (one attr per
            // line — ::tour::SceneAudioSource). Addressing: -ref k of the k-th
            // createAudioSource, or -n cluster id.
            uint32_t target = 0;
            if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase) {
                const uint32_t k = c.node & ~kCreateAudioSourceRefBase;
                if (k >= createdAudioSources.size()) {
                    if (err)
                        *err = "tour: setAudioAttr ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdAudioSources[k];
            } else if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::AudioSourceRow* row = FindAudioSource(scene, target);
            if (!row) {
                if (err)
                    *err = "tour: setAudioAttr on non-audio node " + std::to_string(target);
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::SceneAudioSource& def = row->source;
            if (c.text == "name") {
                // The NODE's name (the payload carries none): rename +
                // re-index like the camera path.
                ::tour::setNodeName(scene, int(target), c.name);
            } else if (c.text == "position") {
                // Rebuild the node's local TRS with the translate replaced
                // (editor TRS convention; mirrors the camera/cubemap path).
                glm::vec3 skew, t, s;
                glm::vec4 persp;
                glm::quat q;
                glm::decompose(scene.localTransform[target], s, q, t, skew, persp);
                glm::vec3 e = glm::degrees(glm::eulerAngles(q));
                t = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                glm::mat4 m(1.0f);
                m = glm::translate(m, t);
                m = glm::rotate(m, glm::radians(e.z), glm::vec3(0, 0, 1));
                m = glm::rotate(m, glm::radians(e.y), glm::vec3(0, 1, 0));
                m = glm::rotate(m, glm::radians(e.x), glm::vec3(1, 0, 0));
                m = glm::scale(m, s);
                scene.localTransform[target] = m;
            } else if (c.text == "volume") {
                def.volume = std::max(float(c.number), 0.0f);
            } else if (c.text == "spatial") {
                def.spatial = c.flag;
            } else if (c.text == "playOnLoad") {
                def.playOnLoad = c.flag;
            } else if (c.text == "minDistance") {
                def.minDistance = std::max(float(c.number), 0.0f);
            } else if (c.text == "maxDistance") {
                def.maxDistance = std::max(float(c.number), 1e-3f);
            } else {
                warn("tour: unknown audio attr '" + c.text + "' (skipped)");
            }
            break;
        }
        case Verb::AddAudioSound: {
            // One sound SLOT upsert (by the slot's stable name — the
            // editor's undo/history + future references survive
            // reordering). The slot is an ASSET REFERENCE, never a playing
            // voice.
            uint32_t target = 0;
            if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase) {
                const uint32_t k = c.node & ~kCreateAudioSourceRefBase;
                if (k >= createdAudioSources.size()) {
                    if (err)
                        *err = "tour: addAudioSound ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdAudioSources[k];
            } else if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::AudioSourceRow* row = FindAudioSource(scene, target);
            if (!row) {
                if (err)
                    *err = "tour: addAudioSound on non-audio node " + std::to_string(target);
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::AudioSoundRef slot;
            slot.name = c.text;
            slot.assetPath = c.name;
            slot.gain = float(std::clamp(c.number, 0.0, 16.0));
            slot.loop = c.flag;
            bool replaced = false;
            for (::tour::AudioSoundRef& s : row->source.sounds)
                if (s.name == slot.name) {
                    s = slot;
                    replaced = true;
                    break;
                }
            if (!replaced)
                row->source.sounds.push_back(std::move(slot));
            break;
        }
        case Verb::RemoveAudioSound: {
            uint32_t target = 0;
            if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase) {
                const uint32_t k = c.node & ~kCreateAudioSourceRefBase;
                if (k >= createdAudioSources.size()) {
                    if (err)
                        *err = "tour: removeAudioSound ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdAudioSources[k];
            } else if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::AudioSourceRow* row = FindAudioSource(scene, target);
            if (!row) {
                if (err)
                    *err = "tour: removeAudioSound on non-audio node " + std::to_string(target);
                if (!failCmd(c))
                    return false;
                break;
            }
            auto& slots = row->source.sounds;
            auto it = slots.begin();
            while (it != slots.end())
                if (it->name == c.text)
                    it = slots.erase(it);
                else
                    ++it;
            break;
        }
        case Verb::CreateAudioRoom: {
            // A room-only authored node (the environmental-reverb volume):
            // append a node under the recorded parent (TRS = translate +
            // FULL-extent scale, the givolume placement convention) + the
            // DEFAULT SceneAudioRoom payload — the properties ride
            // setAudioRoomAttr lines. The room SHAPE is the node's
            // transform (spatial_volume.h decodes the OBB at the
            // listener).
            uint32_t parent = 0;
            if (!resolveParent(c, "createAudioRoom", c.node, parent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            const int level = scene.hierarchy[parent].level + 1;
            const int newId = addNode(scene, int(parent), level);
            if (newId < 0) {
                if (err)
                    *err = "tour: createAudioRoom failed under parent " + std::to_string(parent);
                if (!failCmd(c))
                    return false;
                break;
            }
            glm::mat4 m(1.0f);
            m = glm::translate(m, c.vec);
            m = glm::scale(m, glm::max(c.svec, glm::vec3(1e-3f)));
            scene.localTransform[size_t(newId)] = m;
            tour::SetAudioRoom(scene, uint32_t(newId), tour::SceneAudioRoom{});
            ::tour::setNodeName(scene, int(uint32_t(newId)), c.text);
            createdAudioRooms.push_back(uint32_t(newId));
            break;
        }
        case Verb::SetSchema:
        case Verb::SetEnvVolume: {
            const uint32_t k = c.node & ~kCreateTransformRefBase;
            if (k >= createdTransforms.size() ||
                (c.verb == Verb::SetEnvVolume && c.schemaFields.size() != 3 &&
                 c.schemaFields.size() != 14)) {
                if (err)
                    *err = "tour: invalid transform component at ref " + std::to_string(k);
                if (!failCmd(c))
                    return false;
                break;
            }
            const auto target = createdTransforms[k];
            if (c.verb == Verb::SetEnvVolume) {
                environmentRefs.emplace_back(target, &c);
                break;
            }
            if (!ApplyTransformComponent(scene, target, c)) {
                if (err)
                    *err = "tour: cannot attach schema " + c.text;
                if (!failCmd(c))
                    return false;
            }
            break;
        }
        case Verb::AttachPhysicsBody:
        case Verb::RemovePhysicsBody:
        case Verb::SetPhysicsBodyAttr:
        case Verb::AttachTriggerVolume:
        case Verb::RemoveTriggerVolume:
        case Verb::SetTriggerVolumeAttr:
        case Verb::AttachGiVolume:
        case Verb::RemoveGiVolume: {
            uint32_t target = 0;
            const uint32_t family = c.node & kCreateRefFamilyMask;
            if (family == kCreateTransformRefBase || family == kCreateGiVolumeRefBase ||
                family == kCreateAudioRoomRefBase) {
                const auto& nodes = family == kCreateTransformRefBase  ? createdTransforms
                                    : family == kCreateGiVolumeRefBase ? createdGiVolumes
                                                                       : createdAudioRooms;
                const uint32_t k = c.node & ~family;
                if (k >= nodes.size()) {
                    if (err)
                        *err = "tour: GI component ref out of range";
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = nodes[k];
            } else if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (c.verb == Verb::AttachPhysicsBody)
                tour::SetPhysicsBody(scene, target, tour::ScenePhysicsBody{});
            else if (c.verb == Verb::RemovePhysicsBody)
                tour::RemovePhysicsBody(scene, target);
            else if (c.verb == Verb::SetPhysicsBodyAttr) {
                auto* row = tour::FindPhysicsBody(scene, target);
                if (!row) {
                    if (err)
                        *err = "tour: physics attr on node without physics body";
                    if (!failCmd(c))
                        return false;
                    break;
                }
                auto& b = row->body;
                if (c.text == "motion")
                    b.motion = uint32_t(c.number);
                else if (c.text == "shape")
                    b.shape = uint32_t(c.number);
                else if (c.text == "mass")
                    b.mass = float(c.number);
                else if (c.text == "friction")
                    b.friction = float(c.number);
                else if (c.text == "restitution")
                    b.restitution = float(c.number);
                else if (c.text == "halfX")
                    b.halfExtents.x = float(c.number);
                else if (c.text == "halfY")
                    b.halfExtents.y = float(c.number);
                else if (c.text == "halfZ")
                    b.halfExtents.z = float(c.number);
                else if (c.text == "radius")
                    b.radius = float(c.number);
                else if (c.text == "height")
                    b.height = float(c.number);
                else if (c.text == "sensor")
                    b.sensor = c.flag;
            } else if (c.verb == Verb::AttachGiVolume)
                SetGiVolume(scene, target, ::tour::SceneGiVolume{});
            else if (c.verb == Verb::RemoveGiVolume)
                RemoveGiVolume(scene, target);
            else if (c.verb == Verb::AttachTriggerVolume)
                tour::SetTriggerVolume(scene, target, tour::SceneTriggerVolume{});
            else if (c.verb == Verb::RemoveTriggerVolume)
                tour::RemoveTriggerVolume(scene, target);
            else if (auto* row = tour::FindTriggerVolume(scene, target)) {
                if (c.text == "enabled")
                    row->trigger.enabled = c.flag;
                else if (c.text == "once")
                    row->trigger.once = c.flag;
                else if (c.text == "tag")
                    row->trigger.tag = c.name;
            } else {
                if (err)
                    *err = "tour: trigger attr on node without trigger";
                if (!failCmd(c))
                    return false;
            }
            break;
        }
        case Verb::AttachAudioRoom:
        case Verb::RemoveAudioRoom: {
            // The ASSOCIATION verbs: attach drops/replaces a default
            // AudioRoomRow on an EXISTING node (a room on a created
            // givolume rides -ref k -owner givolume); remove drops the row
            // (the node + any GI row stay). Idempotent both ways.
            uint32_t target = 0;
            if ((c.node & kCreateRefFamilyMask) == kCreateAudioRoomRefBase) {
                const uint32_t k = c.node & ~kCreateAudioRoomRefBase;
                if (k >= createdAudioRooms.size()) {
                    if (err)
                        *err = "tour: " +
                               std::string(c.verb == Verb::AttachAudioRoom ? "attachAudioRoom"
                                                                           : "removeAudioRoom") +
                               " ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdAudioRooms[k];
            } else if ((c.node & kCreateRefFamilyMask) == kCreateGiVolumeRefBase) {
                const uint32_t k = c.node & ~kCreateGiVolumeRefBase;
                if (k >= createdGiVolumes.size()) {
                    if (err)
                        *err = "tour: " +
                               std::string(c.verb == Verb::AttachAudioRoom ? "attachAudioRoom"
                                                                           : "removeAudioRoom") +
                               " ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdGiVolumes[k];
            } else if ((c.node & kCreateRefFamilyMask) == kCreateTransformRefBase) {
                const uint32_t k = c.node & ~kCreateTransformRefBase;
                if (k >= createdTransforms.size()) {
                    if (err)
                        *err = "tour: audio room transform ref out of range";
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdTransforms[k];
            } else if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (c.verb == Verb::AttachAudioRoom) {
                if (!tour::SetAudioRoom(scene, target, tour::SceneAudioRoom{})) {
                    if (err)
                        *err = "tour: attachAudioRoom on invalid node " + std::to_string(target);
                    if (!failCmd(c))
                        return false;
                }
            } else {
                tour::RemoveAudioRoom(scene,
                                      target); // absent == fine (idempotent)
            }
            break;
        }
        case Verb::SetAudioRoomAttr: {
            // The room payload's property lines (one attr per line —
            // SceneAudioRoom). Addressing: -ref k of the k-th created node
            // of EITHER family (a room hung on a created givolume rides
            // the givolume base — the proposal's attach-then-tune flow),
            // or -n cluster id. The SHAPE channels (position/rotation/
            // size) rebuild the node's local TRS (the givolume lane —
            // size is FULL extents).
            uint32_t target = 0;
            if ((c.node & kCreateRefFamilyMask) == kCreateAudioRoomRefBase) {
                const uint32_t k = c.node & ~kCreateAudioRoomRefBase;
                if (k >= createdAudioRooms.size()) {
                    if (err)
                        *err = "tour: setAudioRoomAttr ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdAudioRooms[k];
            } else if ((c.node & kCreateRefFamilyMask) == kCreateGiVolumeRefBase) {
                const uint32_t k = c.node & ~kCreateGiVolumeRefBase;
                if (k >= createdGiVolumes.size()) {
                    if (err)
                        *err = "tour: setAudioRoomAttr ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdGiVolumes[k];
            } else if ((c.node & kCreateRefFamilyMask) == kCreateTransformRefBase) {
                const uint32_t k = c.node & ~kCreateTransformRefBase;
                if (k >= createdTransforms.size()) {
                    if (err)
                        *err = "tour: room attr transform ref out of range";
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdTransforms[k];
            } else if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            tour::AudioRoomRow* row = tour::FindAudioRoom(scene, target);
            if (!row) {
                if (err)
                    *err =
                        "tour: setAudioRoomAttr on non-audio-room node " + std::to_string(target);
                if (!failCmd(c))
                    return false;
                break;
            }
            tour::SceneAudioRoom& def = row->room;
            if (c.text == "name") {
                ::tour::setNodeName(scene, int(target), c.name);
            } else if (c.text == "position" || c.text == "rotation" || c.text == "size") {
                glm::vec3 skew, t, s;
                glm::vec4 persp;
                glm::quat q;
                glm::decompose(scene.localTransform[target], s, q, t, skew, persp);
                glm::vec3 e = glm::degrees(glm::eulerAngles(q));
                if (c.text == "position")
                    t = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                else if (c.text == "rotation")
                    e = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                else
                    s = glm::max(glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z), glm::vec3(1e-3f));
                glm::mat4 m(1.0f);
                m = glm::translate(m, t);
                m = glm::rotate(m, glm::radians(e.z), glm::vec3(0, 0, 1));
                m = glm::rotate(m, glm::radians(e.y), glm::vec3(0, 1, 0));
                m = glm::rotate(m, glm::radians(e.x), glm::vec3(1, 0, 0));
                m = glm::scale(m, s);
                scene.localTransform[target] = m;
            } else if (c.text == "enabled") {
                def.enabled = c.flag;
            } else if (c.text == "priority") {
                def.priority = uint32_t(std::max(c.number, 0.0));
            } else if (c.text == "insideFade") {
                def.insideFade = std::max(float(c.number), 0.0f);
            } else if (c.text == "outsideFade") {
                def.outsideFade = std::max(float(c.number), 0.0f);
            } else if (c.text == "wet") {
                def.wet = std::clamp(float(c.number), 0.0f, 1.0f);
            } else if (c.text == "rt60") {
                def.rt60 = std::clamp(float(c.number), 0.15f, 8.0f);
            } else if (c.text == "damping") {
                def.damping = std::clamp(float(c.number), 0.0f, 1.0f);
            } else if (c.text == "transitionSeconds") {
                def.transitionSeconds = std::max(float(c.number), 1e-3f);
            } else {
                warn("tour: unknown audio room attr '" + c.text + "' (skipped)");
            }
            break;
        }
        case Verb::CreateTerrain: {
            // Editor-authored procedural terrain: a GROUP node under the
            // recorded parent + tilesX*tilesZ tile children. Tile meshes
            // upload in the post-loop pass so later terrainPaint stamps
            // bake into them (heights are final by then). The group node
            // id joins createdTerrains for -ref addressing.
            uint32_t parent = 0;
            if (!resolveParent(c, "createTerrain", c.node, parent)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            uint32_t material = c.material;
            if (!CookMaterial(cluster, material)) {
                // Missing material: the ERROR binding (bright pink) —
                // never a plausible silent default. The terrain screams
                // in every cooked output; find the stale -m at authoring
                // time, not in a shipped pak.
                warn("tour: createTerrain material out of range: " + std::to_string(c.material) +
                     " — binding the bright-pink ERROR material");
                const WorldPageMaterialHandle eh = EnsureErrorMaterial(cluster);
                if (eh.empty()) {
                    if (err)
                        *err = "tour: createTerrain error material"
                               " mint failed";
                    if (!failCmd(c))
                        return false;
                    break;
                }
                material = eh.index();
            }
            tour::TerrainGroupData tg;
            tg.params.origin = glm::vec2(c.vec.x, c.vec.z);
            tg.params.size = std::max(c.vec4.x, 1.0f);
            tg.params.res = std::clamp(uint32_t(std::max(c.vec4.y, 2.0f)), 2u, 512u);
            tg.params.height = std::max(c.vec4.z, 0.0f);
            tg.params.freq = std::max(c.vec4.w, 1e-4f);
            tg.params.seed = c.number < 0.0 ? 0ULL : uint64_t(c.number);
            // (tilesX/tilesZ clamp happens post-move below — it needs res,
            // and the editor's ExecCreateTerrain clamps identically.)
            tg.heights = tour::BuildTerrainHeights(tg.params);
            // Group node (no mesh; the transform carries the origin).
            const int level = scene.hierarchy[parent].level + 1;
            const int newId = addNode(scene, int(parent), level);
            if (newId < 0) {
                if (err)
                    *err = "tour: createTerrain failed under parent " + std::to_string(parent);
                if (!failCmd(c))
                    return false;
                break;
            }
            scene.localTransform[size_t(newId)] = glm::translate(glm::mat4(1.0f), c.vec);
            ::tour::setNodeName(scene, int(uint32_t(newId)), c.text);
            createdTerrains.push_back(uint32_t(newId));
            // Tile child nodes (positioned by their grid offset).
            TourTerrainGroup& state = terrainGroups.emplace_back();
            state.data = std::move(tg);
            state.groupNode = uint32_t(newId);
            state.material = material;
            // Tile split clamp: every tile needs >= one sample interval
            // per axis (BuildTerrainTileUpload rejects finer splits).
            // The editor's ExecCreateTerrain clamps identically, so the
            // replayed scene matches the live one by construction.
            const uint32_t maxTiles = std::min(tour::kTerrainMaxTiles, state.data.params.res - 1u);
            state.data.tilesX = std::clamp(uint32_t(std::max(c.node2 & 0xFFFFu, 1u)), 1u, maxTiles);
            state.data.tilesZ =
                std::clamp(uint32_t(std::max((c.node2 >> 16) & 0xFFFFu, 1u)), 1u, maxTiles);
            state.tileNodes.resize(size_t(state.data.tilesX) * state.data.tilesZ);
            const int tileLevel = level + 1;
            for (uint32_t tz = 0; tz < state.data.tilesZ; ++tz)
                for (uint32_t tx = 0; tx < state.data.tilesX; ++tx) {
                    const int tileId = addNode(scene, newId, tileLevel);
                    if (tileId < 0) {
                        if (err)
                            *err = "tour: createTerrain tile node failed";
                        if (!failCmd(c))
                            return false;
                        break;
                    }
                    // The tile's ACTUAL first sample (the seam-correct
                    // offset — see TerrainTileOrigin's contract).
                    const glm::vec2 tileOrigin = tour::TerrainTileOrigin(state.data, tx, tz);
                    scene.localTransform[size_t(tileId)] = glm::translate(
                        glm::mat4(1.0f), glm::vec3(tileOrigin.x, 0.0f, tileOrigin.y));
                    ::tour::setNodeName(scene,
                                        int(uint32_t(tileId)),
                                        c.text + "_" + std::to_string(tx) + "_" +
                                            std::to_string(tz));
                    state.tileNodes[size_t(tz) * state.data.tilesX + tx] = uint32_t(tileId);
                }
            break;
        }
        case Verb::TerrainPaint: {
            // One brush stamp onto a created terrain group's global grid.
            // Meshes upload once in the post-loop pass.
            const uint32_t k = c.node & ~kCreateTerrainRefBase;
            if ((c.node & kCreateTerrainRefBase) == 0 || k >= terrainGroups.size()) {
                if (err)
                    *err = "tour: terrainPaint ref out of range";
                if (!failCmd(c))
                    return false;
                break;
            }
            TourTerrainGroup& state = terrainGroups[k];
            tour::TerrainBrushOp op;
            if (c.text == "raise")
                op = tour::TerrainBrushOp::Raise;
            else if (c.text == "lower")
                op = tour::TerrainBrushOp::Lower;
            else if (c.text == "flatten")
                op = tour::TerrainBrushOp::Flatten;
            else if (c.text == "smooth")
                op = tour::TerrainBrushOp::Smooth;
            else if (c.text == "rake")
                op = tour::TerrainBrushOp::Rake;
            else {
                if (err)
                    *err = "tour: terrainPaint wants -at raise|lower|flatten|smooth|rake";
                return false;
            }
            // -t packs: worldX worldZ radius strength target.
            tour::TerrainBrushStamp(state.data,
                                    op,
                                    float(c.vec4.x),
                                    float(c.vec4.y),
                                    float(c.vec4.z),
                                    float(c.number),
                                    float(c.vec4.w),
                                    c.terrainTip);
            break;
        }
        case Verb::SetLightAttr: {
            uint32_t target = c.node;
            if ((target & kCreateRefFamilyMask) == kCreateLightRefBase) {
                const uint32_t k = target & ~kCreateLightRefBase;
                if (k >= createdLights.size()) {
                    if (err)
                        *err = "tour: setLightAttr ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdLights[k];
            } else if (!checkNode(target, c)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (c.text == "receiverMask") {
                EnsureNodeMetadata(scene);
                scene.metadata[target].lightLayerMask = uint32_t(c.number);
                break;
            }
            const ::tour::LightRow* lit = FindLight(scene, target);
            if (!lit) {
                if (err)
                    *err = "tour: setLightAttr on non-light node " + std::to_string(target);
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::SceneLight* def = cluster.lights.get(cluster.lights.getHandle(lit->light));
            if (!def) {
                if (err)
                    *err = "tour: setLightAttr bad light pool index";
                if (!failCmd(c))
                    return false;
                break;
            }
            if (c.text == "color") {
                def->color = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
            } else if (c.text == "intensity") {
                def->intensity = std::max(float(c.number), 0.0f);
            } else if (c.text == "range") {
                def->range = std::max(float(c.number), 0.0f);
            } else if (c.text == "inner") {
                def->innerConeAngle = glm::radians(std::clamp(float(c.number), 0.0f, 89.0f));
            } else if (c.text == "outer") {
                def->outerConeAngle = glm::radians(std::clamp(float(c.number), 0.0f, 89.0f));
            } else if (c.text == "static") {
                if (c.flag)
                    def->flags |= ::tour::SceneLight::kSceneLightFlag_Static;
                else
                    def->flags &= ~::tour::SceneLight::kSceneLightFlag_Static;
            } else if (c.text == "ddgiBounce") {
                if (c.flag)
                    def->flags |= ::tour::SceneLight::kSceneLightFlag_DdgiBounce;
                else
                    def->flags &= ~::tour::SceneLight::kSceneLightFlag_DdgiBounce;
            } else if (c.text == "shadow") {
                if (c.flag)
                    def->flags |= ::tour::SceneLight::kSceneLightFlag_CastShadow;
                else
                    def->flags &= ~::tour::SceneLight::kSceneLightFlag_CastShadow;
            } else if (c.text == "name") {
                def->name = c.name;
                ::tour::setNodeName(scene, int(target), c.name);
            } else if (c.text == "cookie") {
                // Spot gobo ref (a .texture path or image URI; the light
                // build resolves it to the bindless index). Empty clears it.
                def->cookieUri = c.name;
            } else if (c.text == "function") {
                // Procedural light function (0 none, 1 flicker, 2 pulse,
                // 3 bands — see kForwardPlusFunction_*).
                def->functionType = uint32_t(std::clamp(int(c.number), 0, 3));
            } else if (c.text == "functionSpeed") {
                def->functionSpeed = std::max(float(c.number), 0.01f);
            } else if (c.text == "functionScale") {
                def->functionScale = std::clamp(float(c.number), 0.0f, 1.0f);
            } else if (c.text == "shadowFaces") {
                if (def->type != tour::SceneLight::Type::Point ||
                    !(c.number >= 0 && c.number <= 63 && c.number == int(c.number))) {
                    if (err)
                        *err = "tour: shadowFaces requires a point light and an integer 0..63";
                    if (!failCmd(c))
                        return false;
                    break;
                }
                def->SetShadowFaces(uint32_t(c.number));
            } else if (c.text == "layerMask") {
                def->layerMask = uint32_t(c.number);
            } else if (c.text == "position" || c.text == "rotation") {
                // Rebuild the node's local TRS with one channel replaced
                // (editor TRS convention: Rz*Ry*Rx, degrees).
                glm::vec3 skew, t, s;
                glm::vec4 persp;
                glm::quat q;
                glm::decompose(scene.localTransform[target], s, q, t, skew, persp);
                glm::vec3 e = glm::degrees(glm::eulerAngles(q));
                if (c.text == "position")
                    t = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                else
                    e = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                glm::mat4 m(1.0f);
                m = glm::translate(m, t);
                m = glm::rotate(m, glm::radians(e.z), glm::vec3(0, 0, 1));
                m = glm::rotate(m, glm::radians(e.y), glm::vec3(0, 1, 0));
                m = glm::rotate(m, glm::radians(e.x), glm::vec3(1, 0, 0));
                m = glm::scale(m, s);
                scene.localTransform[target] = m;
            } else {
                warn("tour: unknown light attr '" + c.text + "' (skipped)");
            }
            break;
        }
        case Verb::SetGiVolumeAttr: {
            uint32_t target = c.node;
            if ((target & kCreateRefFamilyMask) == kCreateGiVolumeRefBase) {
                const uint32_t k = target & ~kCreateGiVolumeRefBase;
                if (k >= createdGiVolumes.size()) {
                    if (err)
                        *err = "tour: setGiVolumeAttr ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdGiVolumes[k];
            } else if ((target & kCreateRefFamilyMask) == kCreateTransformRefBase) {
                const uint32_t k = target & ~kCreateTransformRefBase;
                if (k >= createdTransforms.size()) {
                    if (err)
                        *err = "tour: GI attr transform ref out of range";
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdTransforms[k];
            } else if (!checkNode(target, c)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::GiVolumeRow* cvit = FindGiVolume(scene, target);
            if (!cvit) {
                if (err)
                    *err = "tour: setGiVolumeAttr on non-GI-volume node " + std::to_string(target);
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::SceneGiVolume& def = cvit->volume;
            if (c.text == "priority") {
                def.priority = uint32_t(std::max(c.number, 0.0));
            } else if (c.text == "spacing") {
                def.spacing = std::max(float(c.number), 1e-3f);
            } else if (c.text == "spacinglow") {
                def.spacingLow = std::max(float(c.number), 0.0f);
            } else if (c.text == "spacinghigh") {
                def.spacingHigh = std::max(float(c.number), 0.0f);
            } else if (c.text == "optlayout") {
                // The optimizer's SEED, one verb: number = spacing,
                // vec4.xyz = the lattice phase (fractions of the spacing);
                // spacing 0 = cleared (search/legacy takes over).
                def.optSpacing = std::max(float(c.number), 0.0f);
                def.optPhase[0] = c.vec4.x;
                def.optPhase[1] = c.vec4.y;
                def.optPhase[2] = c.vec4.z;
            } else if (c.text == "inside") {
                def.insideFade = std::max(float(c.number), 0.0f);
            } else if (c.text == "outside") {
                def.outsideFade = std::max(float(c.number), 0.0f);
            } else if (c.text == "name") {
                ::tour::setNodeName(scene, int(target), c.name);
            } else if (c.text == "position" || c.text == "rotation" || c.text == "size") {
                // Rebuild the node's local TRS with one channel
                // replaced (editor TRS convention: Rz*Ry*Rx, degrees;
                // size = full extents on the scale channel).
                glm::vec3 skew, t, s;
                glm::vec4 persp;
                glm::quat q;
                glm::decompose(scene.localTransform[target], s, q, t, skew, persp);
                glm::vec3 e = glm::degrees(glm::eulerAngles(q));
                if (c.text == "position")
                    t = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                else if (c.text == "rotation")
                    e = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                else
                    s = glm::vec3(std::max(c.vec4.x, 1e-3f),
                                  std::max(c.vec4.y, 1e-3f),
                                  std::max(c.vec4.z, 1e-3f));
                glm::mat4 m(1.0f);
                m = glm::translate(m, t);
                m = glm::rotate(m, glm::radians(e.z), glm::vec3(0, 0, 1));
                m = glm::rotate(m, glm::radians(e.y), glm::vec3(0, 1, 0));
                m = glm::rotate(m, glm::radians(e.x), glm::vec3(1, 0, 0));
                m = glm::scale(m, s);
                scene.localTransform[target] = m;
            } else {
                warn("tour: unknown GI-volume attr '" + c.text + "' (skipped)");
            }
            break;
        }
        case Verb::SetCubemapAttr: {
            uint32_t target = c.node;
            if ((target & kCreateRefFamilyMask) == kCreateCubemapRefBase) {
                const uint32_t k = target & ~kCreateCubemapRefBase;
                if (k >= createdCubemaps.size()) {
                    if (err)
                        *err = "tour: setCubemapAttr ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdCubemaps[k];
            } else if (!checkNode(target, c)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            CubemapRow* cmit = FindCubemap(scene, target);
            if (!cmit) {
                if (err)
                    *err = "tour: setCubemapAttr on non-cubemap node " + std::to_string(target);
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::SceneCubemap& def = cmit->cubemap;
            if (c.text == "radius") {
                def.radius = std::max(float(c.number), 1e-2f);
            } else if (c.text == "name") {
                ::tour::setNodeName(scene, int(target), c.name);
            } else if (c.text == "position") {
                // Rebuild the node's local TRS with the translate channel
                // replaced (editor TRS convention).
                glm::vec3 skew, t, s;
                glm::vec4 persp;
                glm::quat q;
                glm::decompose(scene.localTransform[target], s, q, t, skew, persp);
                glm::vec3 e = glm::degrees(glm::eulerAngles(q));
                t = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                glm::mat4 m(1.0f);
                m = glm::translate(m, t);
                m = glm::rotate(m, glm::radians(e.z), glm::vec3(0, 0, 1));
                m = glm::rotate(m, glm::radians(e.y), glm::vec3(0, 1, 0));
                m = glm::rotate(m, glm::radians(e.x), glm::vec3(1, 0, 0));
                m = glm::scale(m, s);
                scene.localTransform[target] = m;
            } else {
                warn("tour: unknown cubemap attr '" + c.text + "' (skipped)");
            }
            break;
        }
        case Verb::SetCamAttr: {
            uint32_t target = 0;
            if ((c.node & kCreateRefFamilyMask) == kCreateCameraRefBase) {
                const uint32_t k = c.node & ~kCreateCameraRefBase;
                if (k >= createdCameras.size()) {
                    if (err)
                        *err = "tour: setCamAttr ref out of range: " + std::to_string(k);
                    if (!failCmd(c))
                        return false;
                    break;
                }
                target = createdCameras[k];
            } else if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            const ::tour::CameraRow* lit = FindCamera(scene, target);
            if (!lit) {
                if (err)
                    *err = "tour: setCamAttr on non-camera node " + std::to_string(target);
                if (!failCmd(c))
                    return false;
                break;
            }
            ::tour::SceneCamera* def = cluster.cameras.get(cluster.cameras.getHandle(lit->camera));
            if (!def) {
                if (err)
                    *err = "tour: setCamAttr bad camera pool index";
                if (!failCmd(c))
                    return false;
                break;
            }
            if (c.text == "name") {
                def->name = c.name;
                ::tour::setNodeName(scene, int(target), c.name);
            } else if (c.text == "position" || c.text == "rotation") {
                // Rebuild the node's local TRS with one channel replaced
                // (editor TRS convention; mirrors the cubemap/GI-volume path).
                glm::vec3 skew, t, s;
                glm::vec4 persp;
                glm::quat q;
                glm::decompose(scene.localTransform[target], s, q, t, skew, persp);
                glm::vec3 e = glm::degrees(glm::eulerAngles(q));
                if (c.text == "position")
                    t = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                else
                    e = glm::vec3(c.vec4.x, c.vec4.y, c.vec4.z);
                glm::mat4 m(1.0f);
                m = glm::translate(m, t);
                m = glm::rotate(m, glm::radians(e.z), glm::vec3(0, 0, 1));
                m = glm::rotate(m, glm::radians(e.y), glm::vec3(0, 1, 0));
                m = glm::rotate(m, glm::radians(e.x), glm::vec3(1, 0, 0));
                m = glm::scale(m, s);
                scene.localTransform[target] = m;
            } else if (c.text == "projection") {
                def->projection = (c.number >= 0.5) ? ::tour::SceneCamera::Projection::Orthographic
                                                    : ::tour::SceneCamera::Projection::Perspective;
            } else if (c.text == "fovY") {
                def->fovYDeg = std::clamp(float(c.number), 1.0f, 179.0f);
            } else if (c.text == "physical") {
                def->lens.enabled = c.number >= .5;
            } else if (const auto* p = FindLensProperty(c.text)) {
                def->lens.*p->member = std::clamp(float(c.number), p->low, p->high);
            } else if (c.text == "orthoHalfH") {
                def->orthoHalfH = std::clamp(float(c.number), 1e-2f, 1e5f);
            } else if (c.text == "near") {
                def->nearClip = std::max(float(c.number), 1e-4f);
                def->farClip = std::max(def->farClip, def->nearClip * 1.1f + 1e-3f);
            } else if (c.text == "far") {
                def->farClip = std::max(float(c.number), def->nearClip * 1.1f + 1e-3f);
            } else {
                warn("tour: unknown camera attr '" + c.text + "' (skipped)");
            }
            break;
        }
        case Verb::SetExportAttr: {
            // The ordinal is local to this document, never a transform slot.
            const uint32_t k = c.node & ~kCreateExportRefBase;
            if ((c.node & kCreateRefFamilyMask) != kCreateExportRefBase ||
                k >= createdExports.size()) {
                if (err)
                    *err = "tour: setExportAttr requires a valid export profile -ref";
                if (!failCmd(c))
                    return false;
                break;
            }
            auto& es = scene.tables.exports[createdExports[k]].settings;
            if (!ApplyExportAttr(es, c, nullptr)) {
                warn("tour: unknown exportSettings attr '" + c.text + "' (skipped)");
            }
            break;
        }
        case Verb::CreateNode: {
            if (c.nodeType == "exportSettings") {
                createdExports.push_back(uint32_t(scene.tables.exports.size()));
                scene.tables.exports.push_back({c.text, {}});
                if (createdExports.size() > 1)
                    warn("tour: multiple export profiles, the first is active");
                break;
            }
            warn("tour: system node type '" + c.nodeType + "' skipped at cook ('" + c.text +
                 "' — editor-managed)");
            break;
        }
        }
    }
    // Terrain tile upload pass: every group's heights are final now (all
    // terrainPaint stamps applied); meshes must come from the baked grid.
    // Replay created only the tile nodes. A localized stroke must also
    // leave the untouched tiles visible, so upload every tile once.
    for (TourTerrainGroup& state : terrainGroups) {
        const uint32_t tX = state.data.tilesX;
        const uint32_t tZ = state.data.tilesZ;
        for (uint32_t tz = 0; tz < tZ; ++tz)
            for (uint32_t tx = 0; tx < tX; ++tx) {
                tour::MeshData upload;
                if (!tour::BuildTerrainTileUpload(state.data, tx, tz, upload)) {
                    if (strict) {
                        if (err)
                            *err = "tour: terrain tile mesh build failed";
                        return false;
                    }
                    warn("tour: terrain tile mesh build failed (tile " + std::to_string(tx) + "_" +
                         std::to_string(tz) + ")");
                    continue;
                }
                const WorldPageStaticMeshHandle mh = cluster.UploadMesh(upload);
                if (!mh.valid()) {
                    if (strict) {
                        if (err)
                            *err = "tour: terrain tile upload failed";
                        return false;
                    }
                    warn("tour: terrain tile upload failed (tile " + std::to_string(tx) + "_" +
                         std::to_string(tz) + ")");
                    continue;
                }
                const uint32_t tileNode = state.tileNodes[size_t(tz) * tX + tx];
                cluster.RegisterMeshUri("terrain/" + std::to_string(state.groupNode) + "_" +
                                            std::to_string(tx) + "_" + std::to_string(tz),
                                        mh);
                SetMesh(scene, tileNode, mh.index());
                SetMaterial(scene, tileNode, state.material);
            }
    }
    // GI-asset binding pass (the LAST scene-content pass — the bindings
    // address created GI-volume nodes, so the command walk above must be
    // done). Each doc.giAssets record (the bake owner's stamped HARD
    // identification of the scene's baked GI — see GiAssetCmd) resolves
    // onto the replayed scene: kind World -> ::tour::TransformHierarchy::giWorldSource/ Guid;
    // kind GiVolume -> the addressed definition's ::tour::SceneGiVolume::bakeSource/Guid.
    // Dangling family refs warn + drop (strict=false reference replay
    // semantics — a broken record must not take the scene down); a
    // duplicate World record takes the FIRST (the bake owner upserts, so
    // a hand-duplicated line is author error, not state).
    for (const GiAssetCmd& ga : doc.giAssets) {
        if (ga.source.empty())
            continue; // half-written record: skip (mirrors the writer)
        if (ga.kind == GiAssetCmd::Kind::World) {
            if (!scene.giWorldSource.empty()) {
                warn("tour: duplicate giAsset world record '" + ga.source + "' (first kept: '" +
                     scene.giWorldSource + "')");
                continue;
            }
            scene.giWorldSource = ga.source;
            scene.giWorldGuid = ga.guid;
            scene.giWorldInputHash = ga.bakedHash;
            continue;
        }
        if (ga.kind == GiAssetCmd::Kind::Captures) {
            if (!scene.giCapturesSource.empty()) {
                warn("tour: duplicate giAsset captures record '" + ga.source + "' (first kept: '" +
                     scene.giCapturesSource + "')");
                continue;
            }
            scene.giCapturesSource = ga.source;
            scene.giCapturesGuid = ga.guid;
            scene.giCapturesHash = ga.bakedHash;
            continue;
        }
        const uint32_t family = ga.ref & kCreateRefFamilyMask;
        const uint32_t k = ga.ref & ~family;
        const std::vector<uint32_t>* owners = family == kCreateTransformRefBase ? &createdTransforms
                                              : family == kCreateGiVolumeRefBase ? &createdGiVolumes
                                                                                 : nullptr;
        if (!owners || k >= owners->size()) {
            warn("tour: giAsset GI ref out of range: " + std::to_string(k) + " (dropped — '" +
                 ga.source + "')");
            continue;
        }
        ::tour::GiVolumeRow* it = FindGiVolume(scene, (*owners)[k]);
        if (!it) {
            warn("tour: giAsset GI-volume target is not a GI volume (dropped — '" + ga.source +
                 "')");
            continue;
        }
        it->volume.bakeSource = ga.source;
        it->volume.bakeGuid = ga.guid;
        it->volume.bakeInputHash = ga.bakedHash;
    }
    if (createdGiVolumesOut)
        *createdGiVolumesOut = createdGiVolumes;
    if (createdTransformsOut)
        *createdTransformsOut = createdTransforms;
    // Transform pass: collect per-node TRS triples (tour order = last wins
    // per channel), then rebuild each touched node's local matrix.
    {
        struct Triple {
            bool hasT = false, hasR = false, hasS = false;
            glm::vec3 t{0}, r{0}, s{1};
        };
        std::unordered_map<uint32_t, Triple> triples;
        for (const Command& c : doc.commands) {
            if (c.verb != Verb::SetTranslate && c.verb != Verb::SetRotate &&
                c.verb != Verb::SetScale)
                continue;
            uint32_t target = 0;
            if (!resolveNode(c.node, c, target)) {
                if (!failCmd(c))
                    return false;
                break;
            }
            if (auto it = rebased.find(target); it != rebased.end() && &c < it->second)
                continue;
            Triple& t = triples[target];
            if (c.verb == Verb::SetTranslate) {
                t.hasT = true;
                t.t = c.vec;
            } else if (c.verb == Verb::SetRotate) {
                t.hasR = true;
                t.r = c.vec;
            } else {
                t.hasS = true;
                t.s = c.vec;
            }
            if (!c.name.empty() && ::tour::getNodeName(scene, int(target)) != c.name)
                warn("tour: node " + std::to_string(target) + " name mismatch");
        }
        for (auto& [node, t] : triples) {
            if (t.hasT && !t.hasR && !t.hasS) {
                // A position-only edit also works for a singular or sheared
                // imported basis. Decomposition cannot reproduce it.
                scene.localTransform[node][3] = glm::vec4(t.t, 1.f);
                ::tour::markAsChanged(scene, int(node));
                continue;
            }
            // Decompose current local, replace touched channels, rebuild.
            glm::vec3 skew;
            glm::vec4 persp;
            glm::vec3 curT, curS;
            glm::quat curQ;
            glm::decompose(scene.localTransform[node], curS, curQ, curT, skew, persp);
            if (t.hasT)
                curT = t.t;
            if (t.hasS)
                curS = t.s;
            glm::mat4 m(1.0f);
            m = glm::translate(m, curT);
            if (t.hasR) {
                m = glm::rotate(m, glm::radians(t.r.z), glm::vec3(0, 0, 1));
                m = glm::rotate(m, glm::radians(t.r.y), glm::vec3(0, 1, 0));
                m = glm::rotate(m, glm::radians(t.r.x), glm::vec3(1, 0, 0));
            } else {
                m *= glm::mat4_cast(curQ);
            }
            m = glm::scale(m, curS);
            scene.localTransform[node] = m;
            ::tour::markAsChanged(scene, int(node));
        }
    }
    // Append after replay so baked sounds cannot shift authored command targets.
    // These are world positions, independent of the source model's root transform.
    for (const auto& s : doc.placedSounds) {
        if (doc.placedSounds.size() > MaxPlacedSounds || !ValidPlacedSound(s)) {
            if (err)
                *err = "Invalid placement audio";
            return false;
        }
        const int node = addNode(scene, -1, 0);
        scene.localTransform[size_t(node)] = glm::translate(glm::mat4(1), s.position);
        ::tour::setNodeName(
            scene, node, std::string(s.bed ? "Soundscape" : "Emitter") + std::to_string(node));
        SceneAudioSource def;
        if (!s.program.empty()) {
            auto layer = std::make_shared<AudioPlacement>();
            if (!PackPlacementAudio(s.program, layer->program)) {
                if (err)
                    *err = "Malformed placement audio program";
                return false;
            }
            def.placement = std::move(layer);
        }
        def.proximity = true;
        def.spatial = !s.bed;
        def.playOnLoad = true;
        def.volume = s.gain;
        def.minDistance = s.inner;
        def.maxDistance = s.outer;
        def.sounds.push_back({"Loop", s.sound, 0, 1.f, true});
        SetAudioSource(scene, uint32_t(node), def);
    }
    ::tour::MarkAllRootsChanged(scene);
    ::tour::recalculateGlobalTransforms(scene);
    // Wide override pass (Clarisse-style): regex rules in order, later
    // wins. Per-node local commands are MORE specific and win over any
    // wide rule touching the same node+attr (local wins).
    if (!doc.overrides.empty()) {
        std::unordered_set<uint32_t> localVis, localMat, localNoLM, localLM, localDither;
        std::unordered_set<uint32_t> localStatic, localVolumetric, localIgnoreSdf;
        for (const Command& c : doc.commands) {
            switch (c.verb) {
            case Verb::SetVisibility:
                localVis.insert(c.node);
                break;
            case Verb::AssignMaterial:
                localMat.insert(c.node);
                break;
            case Verb::SetNoLightmap:
                localNoLM.insert(c.node);
                break;
            case Verb::SetLightmap:
                localLM.insert(c.node);
                break;
            case Verb::SetDitherCloseup:
                localDither.insert(c.node);
                break;
            case Verb::SetStatic:
                localStatic.insert(c.node);
                break;
            case Verb::SetCastsVolumetricShadow:
                localVolumetric.insert(c.node);
                break;
            case Verb::SetIgnoreSdfBake:
                localIgnoreSdf.insert(c.node);
                break;
            default:
                break;
            }
        }
        for (const OverrideRule& r : doc.overrides) {
            if (!r.enabled || r.pattern.empty())
                continue;
            std::regex rx;
            try {
                rx.assign(r.pattern, std::regex::ECMAScript | std::regex::optimize);
            } catch (...) {
                warn(std::string("tour: bad override regex '") + r.pattern + "' (skipped)");
                continue;
            }
            if (r.attr == OverrideAttr::Material && !CookMaterial(cluster, r.material)) {
                warn("tour: override material out of range: " + std::to_string(r.material));
                continue;
            }
            for (uint32_t n = 0; n < uint32_t(scene.hierarchy.size()); ++n) {
                const std::string nm = ::tour::getNodeName(scene, int(n));
                if (nm.empty())
                    continue;
                bool hit = false;
                try {
                    hit = std::regex_search(nm, rx);
                } catch (...) {
                    continue;
                }
                if (!hit)
                    continue;
                switch (r.attr) {
                case OverrideAttr::Plug: {
                    // Generic typed plugs share the same read/write adapter in
                    // editor and cook, rather than reimplementing each field.
                    bool local = false;
                    for (const Command& c : doc.commands) {
                        if (c.node != n)
                            continue;
                        if (r.plug == "node.visibility" && c.verb == Verb::SetVisibility)
                            local = true;
                        if (r.plug == "node.static" && c.verb == Verb::SetStatic)
                            local = true;
                        if (r.plug == "node.material" && c.verb == Verb::AssignMaterial)
                            local = true;
                        if (r.plug == "node.lightmap" && c.verb == Verb::SetLightmap)
                            local = true;
                        if (r.plug == "node.noLightmap" && c.verb == Verb::SetNoLightmap)
                            local = true;
                        if (r.plug == "node.ditherCloseup" && c.verb == Verb::SetDitherCloseup)
                            local = true;
                        if (r.plug == "node.volumetricShadow" &&
                            c.verb == Verb::SetCastsVolumetricShadow)
                            local = true;
                    }
                    if (!local && tour::plugs::Write(scene, n, r.plug, r.value)) {
                        // Scene tables now carry the evaluated rule value.
                    } else if (!local) {
                        warn("tour: plug override skipped on incompatible node: " + r.plug);
                    }
                    break;
                }
                case OverrideAttr::Visibility:
                    if (localVis.contains(n))
                        continue; // local wins
                    if (scene.hidden.size() != scene.hierarchy.size())
                        scene.hidden.assign(scene.hierarchy.size(), 0);
                    scene.hidden[n] = r.flag ? 1 : 0;
                    break;
                case OverrideAttr::Material:
                    if (localMat.contains(n))
                        continue;
                    SetMaterial(scene, n, r.material);
                    break;
                case OverrideAttr::NoLightmap:
                    if (localNoLM.contains(n))
                        continue;
                    if (scene.noLightmap.size() != scene.hierarchy.size())
                        scene.noLightmap.assign(scene.hierarchy.size(), 0);
                    scene.noLightmap[n] = r.flag ? 1 : 0;
                    break;
                case OverrideAttr::Lightmap:
                    if (localLM.contains(n))
                        continue;
                    if (scene.lightmap.size() != scene.hierarchy.size())
                        scene.lightmap.assign(scene.hierarchy.size(), 0);
                    scene.lightmap[n] = r.flag ? 1 : 0;
                    break;
                case OverrideAttr::DitherCloseup:
                    if (localDither.contains(n))
                        continue;
                    if (scene.ditherCloseup.size() != scene.hierarchy.size())
                        scene.ditherCloseup.assign(scene.hierarchy.size(), 0);
                    scene.ditherCloseup[n] = r.flag ? 1 : 0;
                    break;
                case OverrideAttr::Static:
                    if (localStatic.contains(n))
                        continue;
                    if (r.flag)
                        ::tour::MarkSubtreeStatic(scene, int(n));
                    else
                        ::tour::ClearSubtreeStatic(scene, int(n));
                    break;
                case OverrideAttr::VolumetricShadow:
                    if (localVolumetric.contains(n))
                        continue;
                    if (r.flag)
                        ::tour::MarkCastsVolumetricShadow(scene, int(n));
                    else
                        ::tour::ClearCastsVolumetricShadow(scene, int(n));
                    break;
                case OverrideAttr::IgnoreSdfBake:
                    if (localIgnoreSdf.contains(n))
                        continue;
                    if (r.flag)
                        ::tour::MarkIgnoreSdfBake(scene, int(n));
                    else
                        ::tour::ClearIgnoreSdfBake(scene, int(n));
                    break;
                }
            }
        }
    }
    // Apply typed plug connections after ordinary commands and wide rules.
    // Topological evaluation respects source-to-destination dependencies.
    // Invalid/cyclic or dangling links cannot mutate past a failed read.
    {
        tour::plugs::Graph graph;
        for (const auto& link : doc.connections)
            if (!graph.Connect(link))
                warn("tour: rejected incompatible/cyclic connectAttr");
        if (!graph.Evaluate(scene))
            warn("tour: one or more connectAttr targets are unavailable");
    }
    // Authored environment (tour env blocks -> cluster scene): resolve the
    // ACTIVE block (the doc's env.current node, else the default block)
    // into the cluster scene + carry the default + node table (world
    // assembly keeps the first authored one; the pak v9 section persists
    // it for the App). Runs after command replay so node add/delete
    // settles first; node ids are cluster-space (dangling blocks warn +
    // drop, never fatal — same discipline as the command replay above).
    // NOTE: the only editorSettings keys the cook reads — everything else
    // in that section stays cook-ignored by contract (camera.default
    // below is the second exception).
    {
        TourEnvBlocks eb = ParseTourEnvBlocks(doc);
        // The env.zonesEnabled tour key is RETIRED with the always-on
        // rework (the default env packs as the infinite base zone): the
        // parse stays for format compatibility, the value is forced true.
        (void)eb.hasZonesEnabled;
        (void)eb.zonesEnabled;
        scene.envZonesEnabled = true;
        if (eb.hasBlocks) {
            // Bulk-load into the env table (rows directly — the
            // ParseSceneBlob discipline; the derived index rebuilds at
            // the replay's end).
            std::vector<::tour::EnvRow> rows;
            for (const auto& [n, e] : eb.nodeEnvs) {
                if (n < scene.hierarchy.size())
                    rows.push_back(::tour::EnvRow{n, e});
                else
                    warn("tour: env node block #" + std::to_string(n) + " out of range (dropped)");
            }
            tour::SceneEnv active = eb.def;
            uint32_t activeNode = UINT32_MAX;
            if (eb.haveCurrent) {
                auto it = std::find_if(rows.begin(), rows.end(), [&](const ::tour::EnvRow& r) {
                    return r.node == eb.currentCluster;
                });
                if (it != rows.end()) {
                    active = it->environment;
                    activeNode = eb.currentCluster;
                } else
                    warn("tour: env.current node #" + std::to_string(eb.currentCluster) +
                         " missing (default renders)");
            }
            scene.environment = active;
            scene.envAuthored = true;
            scene.activeEnvironment = activeNode;
            scene.defaultEnvironment = eb.def;
            // SetEnv (not a bulk push): the envvol pass below resolves
            // each volume's default priority through FindEnv — the
            // derived index must be live by then.
            for (::tour::EnvRow& row : rows)
                SetEnv(scene, row.node, std::move(row.environment));
        }
        // Resolve after the default look, just like explicit node environments.
        for (const auto& [node, command] : environmentRefs) {
            if (!ApplyTransformComponent(scene, node, *command)) {
                if (err)
                    *err = "tour: cannot attach environment volume";
                return false;
            }
        }
        // Env-volume settings (envvol.n entries): independent of the
        // look blocks above (a volumes-only doc must not fake-author
        // the look). Priority defaults to the node's look block unless
        // the tour set one explicitly.
        if (eb.hasVols) {
            for (const auto& entry : eb.nodeVols) {
                const uint32_t n = entry.node;
                if (n >= scene.hierarchy.size()) {
                    warn("tour: envvol node block #" + std::to_string(n) +
                         " out of range (dropped)");
                    continue;
                }
                ::tour::EnvVolume vol = entry.vol;
                if (!entry.sawPriority) {
                    if (const ::tour::EnvRow* lit = FindEnv(scene, n))
                        vol.priority = lit->environment.zonePriority;
                }
                vol.blendWeight = std::clamp(vol.blendWeight, 0.0f, 1.0f);
                if (!(vol.blendRadius >= 0.0f))
                    vol.blendRadius = 0.0f;
                SetEnvVolume(scene, n, vol);
            }
        }
        // Render settings (render.* keys — the scene-level postfx look,
        // see ::tour::SceneRenderSettings). No blocks: one global record.
        if (eb.haveRender) {
            scene.renderSettings = eb.render;
            scene.defaultRenderSettings = eb.render;
            scene.hasRenderSettings = true;
        }
    }
    // DEFAULT CAMERA (tour camera.default -> cluster scene): the typed
    // scene-object reference field (see tour.h's editorSettings note).
    // Resolves AFTER command replay (a "ref k" points into the replayed
    // createdCameras set) + env blocks, into the pak's
    // ::tour::TransformHierarchy::defaultCameraNode for the runtime App's spawn framing.
    // Dangling refs warn + drop (never fatal — the same discipline as the
    // env blocks); a target that lost its camera link warns + drops too.
    {
        for (const auto& [key, val] : doc.editorSettings) {
            if (key != "camera.default" || val.empty())
                continue;
            const bool isRef = val.rfind("ref ", 0) == 0;
            uint32_t target = UINT32_MAX;
            if (isRef) {
                uint32_t k = 0;
                if (!ParseU32(val.substr(4), k) || k >= createdCameras.size()) {
                    warn("tour: camera.default ref out of range: '" + val +
                         "' (dropped — generic framing stands)");
                    continue;
                }
                target = createdCameras[k];
            } else {
                // "node <clusterId>" (a bare number reads as one too —
                // lenient, the env.n.node convention).
                const std::string num = val.rfind("node ", 0) == 0 ? val.substr(5) : val;
                uint32_t n = 0;
                if (!ParseU32(num, n) || n >= scene.hierarchy.size()) {
                    warn("tour: camera.default node out of range: '" + val +
                         "' (dropped — generic framing stands)");
                    continue;
                }
                target = n;
            }
            if (!FindCamera(scene, target)) {
                warn("tour: camera.default target #" + std::to_string(target) +
                     " carries no camera (dropped)");
                continue;
            }
            scene.defaultCameraNode = target;
        }
    }
    return true;
}

bool StampGiAssets(Doc& doc,
                   const ::tour::TransformHierarchy& scene,
                   const std::vector<uint32_t>& createdGiVolumes,
                   std::string* err,
                   std::vector<std::string>* superseded,
                   const std::vector<uint32_t>* createdTransforms) {
    // Invert the family list once (node -> the k-th createGiVolume, the
    // index the giAsset GI-volume records address).
    std::unordered_map<uint32_t, uint32_t> familyOf;
    for (size_t k = 0; k < createdGiVolumes.size(); ++k)
        familyOf[createdGiVolumes[k]] = uint32_t(k);
    // Generic Spatial Volumes have their own creation-order space; a
    // GI component on them shares the transform node, not a special GI
    // create. Persist its artifact through -owner transform.
    if (createdTransforms)
        for (size_t k = 0; k < createdTransforms->size(); ++k)
            familyOf[(*createdTransforms)[k]] = kCreateTransformRefBase | uint32_t(k);
    // The supersede list (record-exact): the OLD records' paths the new
    // set drops. Bake artifacts carry RANDOM minted names — a fresh bake
    // never collides with (or overwrites) an old file — so the ONLY way
    // an old artifact lingers is nobody deleting it, and this set
    // difference is the exact list.
    std::vector<GiAssetCmd> oldRecords = std::move(doc.giAssets);
    doc.giAssets.clear();
    // World first (the record order the writer emits).
    if (!scene.giWorldSource.empty())
        doc.giAssets.push_back(GiAssetCmd{GiAssetCmd::Kind::World,
                                          0,
                                          scene.giWorldSource,
                                          scene.giWorldGuid,
                                          scene.giWorldInputHash});
    // Then one GiVolume record per BOUND authored volume, in authored
    // family order (createdGiVolumes order = the tour's create order —
    // stable, human-readable diffs). Volumes authored but unbaked
    // (empty bakeSource — never baked, or their bake failed) carry no
    // record: the pak cooker embeds nothing for them and the runtime
    // says "no convex-volume binding" honestly.
    for (uint32_t k = 0; k < createdGiVolumes.size(); ++k) {
        const uint32_t node = createdGiVolumes[k];
        const ::tour::GiVolumeRow* it = FindGiVolume(scene, node);
        if (!it || it->volume.bakeSource.empty())
            continue;
        doc.giAssets.push_back(GiAssetCmd{GiAssetCmd::Kind::GiVolume,
                                          kCreateGiVolumeRefBase | k,
                                          it->volume.bakeSource,
                                          it->volume.bakeGuid,
                                          it->volume.bakeInputHash});
    }
    if (createdTransforms)
        for (uint32_t k = 0; k < createdTransforms->size(); ++k) {
            const auto* it = FindGiVolume(scene, (*createdTransforms)[k]);
            if (!it || it->volume.bakeSource.empty())
                continue;
            doc.giAssets.push_back(GiAssetCmd{GiAssetCmd::Kind::GiVolume,
                                              kCreateTransformRefBase | k,
                                              it->volume.bakeSource,
                                              it->volume.bakeGuid,
                                              it->volume.bakeInputHash});
        }
    // The capture set last (one record; the per-capture hashes ride the
    // manifest rows — this is the set-level fold the gate fast-paths).
    if (!scene.giCapturesSource.empty())
        doc.giAssets.push_back(GiAssetCmd{GiAssetCmd::Kind::Captures,
                                          0,
                                          scene.giCapturesSource,
                                          scene.giCapturesGuid,
                                          scene.giCapturesHash});
    // Hand-injected volumes (a binding on a node with no tour create —
    // impossible from the bake owners, possible from hand-edited
    // scenes): warn + skip (the record cannot address them).
    for (const ::tour::GiVolumeRow& row : scene.tables.giVolumes) {
        if (!row.volume.bakeSource.empty() && !familyOf.count(row.node)) {
            std::cerr << "tour: StampGiAssets: GI-volume node " << row.node << " ('"
                      << row.volume.bakeSource
                      << "') carries no createGiVolume family ref (skipped)\n";
        }
    }
    // The supersede set-difference: every old path the new records no
    // longer reference (a kept binding — e.g. the world field on a
    // GI-volume-only rebake — keeps its file alive by construction).
    if (superseded) {
        superseded->clear();
        for (const GiAssetCmd& old : oldRecords) {
            if (old.source.empty())
                continue;
            bool kept = false;
            for (const GiAssetCmd& fresh : doc.giAssets)
                if (fresh.source == old.source) {
                    kept = true;
                    break;
                }
            if (!kept)
                superseded->push_back(old.source);
        }
    }
    return true;
}

std::string Describe(const Command& c) {
    char buf[256];
    // Created-terrain refs render readably (raw ids would print the
    // 0x40000000 base bit).
    char tgt[32], tgt2[32];
    auto target = [&](uint32_t n, char* out) {
        if ((n & kCreateTerrainRefBase) != 0)
            std::snprintf(out, 32, "terrain%u", n & ~kCreateTerrainRefBase);
        else
            std::snprintf(out, 32, "#%u", n);
    };
    switch (c.verb) {
    case Verb::Rename:
        target(c.node, tgt);
        std::snprintf(buf, sizeof(buf), "rename %s -> '%s'", tgt, c.text.c_str());
        break;
    case Verb::SetTranslate:
        target(c.node, tgt);
        std::snprintf(
            buf, sizeof(buf), "translate %s (%.2f %.2f %.2f)", tgt, c.vec.x, c.vec.y, c.vec.z);
        break;
    case Verb::SetRotate:
        target(c.node, tgt);
        std::snprintf(
            buf, sizeof(buf), "rotate %s (%.1f %.1f %.1f)", tgt, c.vec.x, c.vec.y, c.vec.z);
        break;
    case Verb::SetScale:
        target(c.node, tgt);
        std::snprintf(
            buf, sizeof(buf), "scale %s (%.2f %.2f %.2f)", tgt, c.vec.x, c.vec.y, c.vec.z);
        break;
    case Verb::SetVertexColors:
        target(c.node, tgt);
        std::snprintf(buf, sizeof(buf), "vertex colours %s", tgt);
        break;
    case Verb::AssignMaterial:
        target(c.node, tgt);
        std::snprintf(buf, sizeof(buf), "material %s -> mat.%u", tgt, c.material);
        break;
    case Verb::SetMatAttr:
        std::snprintf(buf, sizeof(buf), "mat.%u.%s", c.material, c.text.c_str());
        break;
    case Verb::SetNoLightmap:
        target(c.node, tgt);
        std::snprintf(buf, sizeof(buf), "noLightmap %s = %d", tgt, c.flag ? 1 : 0);
        break;
    case Verb::SetLightmap:
        target(c.node, tgt);
        std::snprintf(buf, sizeof(buf), "lightmap %s = %d", tgt, c.flag ? 1 : 0);
        break;
    case Verb::SetDitherCloseup:
        target(c.node, tgt);
        std::snprintf(buf, sizeof(buf), "ditherCloseup %s = %d", tgt, c.flag ? 1 : 0);
        break;
    case Verb::SetCastsVolumetricShadow:
        target(c.node, tgt);
        std::snprintf(buf, sizeof(buf), "castsVolumetricShadow %s = %d", tgt, c.flag ? 1 : 0);
        break;
    case Verb::SetVisibility:
        target(c.node, tgt);
        std::snprintf(buf, sizeof(buf), "visibility %s = %s", tgt, c.flag ? "hidden" : "visible");
        break;
    case Verb::Parent:
        target(c.node, tgt);
        target(c.node2, tgt2);
        std::snprintf(buf, sizeof(buf), "parent %s under %s", tgt, tgt2);
        break;
    case Verb::CreateLight:
        std::snprintf(buf,
                      sizeof(buf),
                      "createLight '%s' (%s) under #%u",
                      c.text.c_str(),
                      c.vec4.x >= 1.5f ? "spot" : "point",
                      c.node);
        break;
    case Verb::CreateTerrain:
        std::snprintf(buf,
                      sizeof(buf),
                      "createTerrain '%s' (%.0fm %.0f %.1fm @%.3f, %ux%u tiles) under #%u",
                      c.text.c_str(),
                      c.vec4.x,
                      c.vec4.y,
                      c.vec4.z,
                      c.vec4.w,
                      c.node2 & 0xFFFFu,
                      (c.node2 >> 16) & 0xFFFFu,
                      c.node);
        break;
    case Verb::CreateGiVolume:
        std::snprintf(buf,
                      sizeof(buf),
                      "createGiVolume '%s' (%.1fm box, p%u s%.2f) under #%u",
                      c.text.c_str(),
                      c.svec.x,
                      uint32_t(c.vec4.x),
                      c.vec4.y,
                      c.node);
        break;
    case Verb::CreateCubemap:
        std::snprintf(buf,
                      sizeof(buf),
                      "createCubemap '%s' (r=%.1fm) under #%u",
                      c.text.c_str(),
                      float(c.number),
                      c.node);
        break;
    case Verb::CreateCamera:
        std::snprintf(buf,
                      sizeof(buf),
                      "createCamera '%s' (%s fov=%.0f) under #%u",
                      c.text.c_str(),
                      c.vec4.x >= 0.5f ? "ortho" : "persp",
                      c.vec4.y,
                      c.node);
        break;
    case Verb::SetCamAttr: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateCameraRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateCameraRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "cam.%s.%s", tgt, c.text.c_str());
        break;
    }
    case Verb::CreateAudioSource:
        std::snprintf(buf, sizeof(buf), "createAudioSource '%s' under #%u", c.text.c_str(), c.node);
        break;
    case Verb::SetAudioAttr: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateAudioSourceRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "audio.%s.%s", tgt, c.text.c_str());
        break;
    }
    case Verb::AddAudioSound: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateAudioSourceRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "addAudioSound %s '%s'", tgt, c.text.c_str());
        break;
    }
    case Verb::RemoveAudioSound: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioSourceRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateAudioSourceRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "removeAudioSound %s '%s'", tgt, c.text.c_str());
        break;
    }
    case Verb::CreateAudioRoom:
        std::snprintf(buf, sizeof(buf), "createAudioRoom '%s' under #%u", c.text.c_str(), c.node);
        break;
    case Verb::SetAudioRoomAttr: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioRoomRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateAudioRoomRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "audioroom.%s.%s", tgt, c.text.c_str());
        break;
    }
    case Verb::AttachAudioRoom:
    case Verb::RemoveAudioRoom: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateAudioRoomRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateAudioRoomRefBase);
        else if ((c.node & kCreateRefFamilyMask) == kCreateGiVolumeRefBase)
            std::snprintf(tgt, sizeof(tgt), "giCreate%u", c.node & ~kCreateGiVolumeRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf,
                      sizeof(buf),
                      "%sRoom %s",
                      c.verb == Verb::AttachAudioRoom ? "attach" : "remove",
                      tgt);
        break;
    }
    case Verb::SetCubemapAttr: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateCubemapRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateCubemapRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "cube.%s.%s", tgt, c.text.c_str());
        break;
    }
    case Verb::SetExportAttr: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateExportRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateExportRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "export.%s.%s", tgt, c.text.c_str());
        break;
    }
    case Verb::SetGiVolumeAttr: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateGiVolumeRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateGiVolumeRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "givolume.%s.%s", tgt, c.text.c_str());
        break;
    }
    case Verb::TerrainPaint:
        std::snprintf(buf,
                      sizeof(buf),
                      "terrainPaint.%s (r=%.1f s=%.2f)",
                      c.text.c_str(),
                      c.vec4.z,
                      c.number);
        break;
    case Verb::SetLightAttr: {
        char tgt[32];
        if ((c.node & kCreateRefFamilyMask) == kCreateLightRefBase)
            std::snprintf(tgt, sizeof(tgt), "create%u", c.node & ~kCreateLightRefBase);
        else
            std::snprintf(tgt, sizeof(tgt), "#%u", c.node);
        std::snprintf(buf, sizeof(buf), "light.%s.%s", tgt, c.text.c_str());
        break;
    }
    case Verb::Delete: {
        if (!c.uuid.empty())
            std::snprintf(buf,
                          sizeof(buf),
                          "delete '%s' [uuid %.8s..]",
                          c.name.empty() ? "?" : c.name.c_str(),
                          c.uuid.c_str());
        else {
            target(c.node, tgt);
            std::snprintf(buf, sizeof(buf), "delete %s", tgt);
        }
        break;
    }
    case Verb::SetUuid: {
        std::snprintf(buf, sizeof(buf), "uuid #%u <- %.8s..", c.node, c.uuid.c_str());
        break;
    }
    case Verb::CreateNode:
        std::snprintf(buf, sizeof(buf), "createNode %s '%s'", c.nodeType.c_str(), c.text.c_str());
        break;
    }
    return buf;
}

std::string GenerateUuid() {
    std::random_device rd;
    std::mt19937_64 rng(rd());
    const auto hex64 = [](uint64_t v, char* dst) {
        static const char* k = "0123456789abcdef";
        for (int i = 15; i >= 0; --i) {
            dst[i] = k[v & 0xF];
            v >>= 4;
        }
    };
    char buf[33] = {};
    hex64(rng(), buf);
    hex64(rng(), buf + 16);
    return std::string(buf, 32);
}

bool SetNodeUuid(::tour::TransformHierarchy& scene, uint32_t node, const std::string& uuid) {
    if (node >= scene.hierarchy.size() || uuid.empty())
        return false;
    // Maya setUuid parity: reject a uuid already held by ANOTHER live
    // node. Re-setting the holder's own uuid is a no-op true.
    for (uint32_t n = 0; n < scene.metadata.size(); ++n) {
        const std::string& u = scene.metadata[n].uuid;
        if (!u.empty() && u == uuid) {
            if (n == node)
                return true;
            return false;
        }
    }
    SetNodeUuidRaw(scene, node, uuid);
    return true;
}

static std::vector<std::string> SplitDagPath(const std::string& path) {
    std::vector<std::string> comps;
    size_t start = 0;
    for (;;) {
        const size_t slash = path.find('/', start);
        std::string piece =
            path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (!piece.empty())
            comps.push_back(piece);
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return comps;
}

std::string DagFullPath(const ::tour::TransformHierarchy& scene, uint32_t node) {
    if (node >= scene.hierarchy.size())
        return {};
    // Root-to-node components (the unnamed root contributes nothing).
    std::vector<std::string> comps;
    for (int cur = int(node); cur >= 0 && size_t(cur) < scene.hierarchy.size();
         cur = scene.hierarchy[size_t(cur)].parent) {
        const std::string nm = ::tour::getNodeName(scene, cur);
        if (!nm.empty() || comps.empty() || cur == 0)
            comps.push_back(nm);
    }
    std::string path;
    for (auto it = comps.rbegin(); it != comps.rend(); ++it) {
        if (!path.empty())
            path += '/';
        path += *it;
    }
    return path;
}

// Keep comparisons within the name pool. Copying a long instance name for
// every candidate dominates group saves on heavily instanced scenes.
static std::string_view DagName(const TransformHierarchy& scene, uint32_t node) {
    if (scene.namesStripped)
        return {};
    const auto index = GetNodeNameIndex(scene, node);
    return index < scene.nodeNames.size() ? std::string_view(scene.nodeNames[index])
                                          : std::string_view{};
}

static bool NodeMatchesSuffix(const ::tour::TransformHierarchy& scene,
                              uint32_t node,
                              const std::vector<std::string>& comps) {
    if (comps.empty())
        return false;
    if (DagName(scene, node) != comps.back())
        return false;
    int cur = int(node);
    for (int k = int(comps.size()) - 2; k >= 0; --k) {
        const int p = (cur >= 0 && size_t(cur) < scene.hierarchy.size())
                          ? scene.hierarchy[size_t(cur)].parent
                          : -1;
        if (p < 0 || DagName(scene, uint32_t(p)) != comps[size_t(k)])
            return false;
        cur = p;
    }
    return true;
}

std::string DagShortestUniquePath(const ::tour::TransformHierarchy& scene, uint32_t node) {
    // Maya partialPathName: shortest suffix that still names the node
    // uniquely; the bare name when it already does; empty when even the
    // full path is ambiguous.
    if (node >= scene.hierarchy.size())
        return {};
    const std::string leaf = ::tour::getNodeName(scene, int(node));
    if (leaf.empty())
        return {};
    size_t unique = 0;
    for (uint32_t n = 0; n < scene.hierarchy.size(); ++n)
        if (::tour::IsLiveSlot(scene, n) && DagName(scene, n) == leaf && ++unique > 1)
            break;
    if (unique == 1)
        return leaf;
    const std::vector<std::string> comps = SplitDagPath(DagFullPath(scene, node));
    for (size_t len = 2; len <= comps.size(); ++len) {
        std::vector<std::string> suffix(comps.end() - len, comps.end());
        size_t count = 0;
        for (uint32_t n = 0; n < scene.hierarchy.size(); ++n)
            if (::tour::IsLiveSlot(scene, n) && NodeMatchesSuffix(scene, n, suffix) && ++count > 1)
                break;
        if (count == 1) {
            std::string out;
            for (const std::string& c : suffix) {
                if (!out.empty())
                    out += '/';
                out += c;
            }
            return out;
        }
    }
    return {};
}

static bool MatchDagPathSuffix(const ::tour::TransformHierarchy& scene,
                               const std::string& path,
                               uint32_t& out) {
    const std::vector<std::string> comps = SplitDagPath(path);
    if (comps.empty())
        return false;
    bool found = false;
    for (uint32_t n = 0; n < scene.hierarchy.size(); ++n) {
        if (!::tour::IsLiveSlot(scene, n) || !NodeMatchesSuffix(scene, n, comps))
            continue;
        if (found)
            return false; // ambiguous suffix, never choose first
        out = n;
        found = true;
    }
    return found;
}

bool ResolveDagPath(const ::tour::TransformHierarchy& scene,
                    const std::string& path,
                    uint32_t& out) {
    if (path.empty() || path.find('/') == std::string::npos)
        return false;
    return MatchDagPathSuffix(scene, path, out);
}

bool ResolveParentTarget(const ::tour::TransformHierarchy& scene,
                         const std::string& ref,
                         uint32_t& out) {
    if (ref.empty())
        return false;
    // 32-hex reads as a uuid first (writer prefers it for unnamed
    // nodes); a short digit string can only be a legacy id (handled by
    // the caller, never here).
    if (ref.size() == 32) {
        bool hex = true;
        for (char ch : ref)
            hex = hex && ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                          (ch >= 'A' && ch <= 'F'));
        if (hex) {
            std::string lower = ref;
            for (char& ch : lower)
                ch = char(std::tolower((unsigned char)ch));
            for (uint32_t n = 0; n < scene.metadata.size(); ++n) {
                const std::string& u = scene.metadata[n].uuid;
                if (u == lower && n < scene.hierarchy.size()) {
                    out = n;
                    return true;
                }
            }
        }
    }
    // Name, then DAG path (both directions share the delete resolver's
    // layers; UINT32_MAX id means "no numeric fallback").
    return ResolveDeleteTarget(scene, {}, ref, UINT32_MAX, out);
}

bool ResolveCommandTarget(const ::tour::TransformHierarchy& scene,
                          const Command& c,
                          uint32_t idFallback,
                          uint32_t& out) {
    if (IsLogicalNodeVerb(c.verb) || c.verb == Verb::Delete) {
        if (!c.uuid.empty() && idFallback < scene.metadata.size() &&
            idFallback < scene.hierarchy.size() && scene.metadata[idFallback].uuid == c.uuid) {
            out = idFallback;
            return true;
        }
        if (IsAttrNodeVerb(c.verb))
            return ResolveDeleteTarget(scene, c.uuid, {}, idFallback, out);
        return ResolveDeleteTarget(scene, c.uuid, c.name, idFallback, out);
    }
    if (idFallback >= scene.hierarchy.size())
        return false;
    out = idFallback;
    return true;
}

bool ResolveDeleteTarget(const ::tour::TransformHierarchy& scene,
                         const std::string& uuid,
                         const std::string& name,
                         uint32_t idFallback,
                         uint32_t& out) {
    // 1. UUID: exact match (file-stable identity across re-imports).
    if (!uuid.empty()) {
        for (uint32_t n = 0; n < scene.metadata.size(); ++n) {
            const std::string& u = scene.metadata[n].uuid;
            if (u == uuid && n < scene.hierarchy.size()) {
                out = n;
                return true;
            }
        }
    }
    // 2. NAME: unique full-name match; else a DAG path suffix.
    if (!name.empty()) {
        // A matching bare name at the recorded slot wins whether the name
        // is unique or the slot disambiguates it. Paths still need a search.
        if (name.find('/') == std::string::npos && IsLiveSlot(scene, idFallback) &&
            DagName(scene, idFallback) == name) {
            out = idFallback;
            return true;
        }
        uint32_t hit = UINT32_MAX;
        for (uint32_t n = 0; n < scene.hierarchy.size(); ++n) {
            if (!IsLiveSlot(scene, n) || DagName(scene, n) != name)
                continue;
            if (hit != UINT32_MAX) {
                hit = UINT32_MAX;
                break;
            }
            hit = n;
        }
        if (hit != UINT32_MAX) {
            out = hit;
            return true;
        }
        // MDagPath layer: full path or ancestor suffix ("grp/mesh",
        // matched from any depth).
        if (ResolveDagPath(scene, name, out))
            return true;
        // 3. id as disambiguator: valid and still naming this node.
        if (IsLiveSlot(scene, idFallback) && DagName(scene, idFallback) == name) {
            out = idFallback;
            return true;
        }
        return false;
    }
    // A UUID is a hard identity key. If it is stale and no name/path
    // resolved above, do not use an unverified numeric id: a re-import
    // may have assigned that id to a different node.
    if (!uuid.empty())
        return false;
    // 4. Legacy keyless form: the recorded id.
    if (idFallback != UINT32_MAX && idFallback < scene.hierarchy.size()) {
        out = idFallback;
        return true;
    }
    return false;
}

} // namespace tour
