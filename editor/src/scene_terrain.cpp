// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_ecotope.h"
#include <Engine/Placement/spline_placement_asset.h>
#include <Engine/Rendergraph/terrain_rivers.h>
#include <Engine/Rendergraph/terrain_surfaces.h>

#include <filesystem>
#include <fstream>

namespace editor {
namespace fs = std::filesystem;

bool EditorApp::BindTerrain(const std::string& guid, const tour::Doc* scene) {
    SceneTerrain asset;
    asset.guid = guid;
    if (scene) {
        asset.width = scene->terrainWidth;
        asset.edited.insert(scene->terrainHeights.begin(), scene->terrainHeights.end());
    }
    try {
        std::string path, error;
        auto resolve = [&] {
            std::string verified;
            if (!m_assetDb.IsOpen() || !m_assetDb.PathForGuid(guid, path) ||
                fs::path(path).extension() != ".terrain" ||
                !smvk::cache::ReadAssetMeta(path, verified, error) || verified != guid)
                return false;
            const auto rel = fs::relative(path, m_projectRoot);
            return !rel.empty() && *rel.begin() != "..";
        };
        if (!resolve()) {
            smvk::cache::RescanStats stats;
            if (!m_assetDb.IsOpen() || !m_assetDb.RescanProject(stats, error) || !resolve())
                throw std::runtime_error("missing project terrain " + guid + " " + error);
        }
        asset.name = fs::path(path).stem().string();
        asset.directory = fs::path(path).parent_path();
        std::ifstream in{fs::path(path)};
        std::string word;
        int version;
        if (!(in >> word >> version) || word != "terrain" || version != 1)
            throw std::runtime_error("expected terrain 1");
        std::optional<std::array<float, 5>> camera;
        while (in >> word) {
            if (word == "water" && !asset.water) {
                float level;
                if (!(in >> level) || !std::isfinite(level))
                    throw std::runtime_error("invalid water level");
                asset.water = level;
            } else if (word == "view" && !camera) {
                for (float& v : camera.emplace())
                    if (!(in >> v) || !std::isfinite(v))
                        throw std::runtime_error("invalid terrain view");
            } else
                throw std::runtime_error("unknown or duplicate terrain property " + word);
        }
        tour::TerrainSource source;
        ecotope::LoadTerrainSource(fs::path(path).parent_path(), source.hfield, source.masks);
        if (!tour::terrain_surfaces::Read(asset.directory, source.surfaceMaps))
            throw std::runtime_error("invalid terrain surfaces.bin");
        std::vector<uint8_t> rivers;
        if (!tour::terrain_rivers::Read(asset.directory, source.water, rivers))
            throw std::runtime_error("invalid terrain rivers.bin");
        std::vector<uint8_t> placement;
        if (!tour::SplinePlacementAsset::Read(asset.directory, source.splinePlacement, placement))
            throw std::runtime_error("invalid terrain spline.placement");
        const auto& field = source.hfield;
        const auto& m = field.meta;
        const auto width = field.tilesPerAxis() * m.hRes;
        if (!field.valid() || !m.heightR16 || (scene && asset.width != width))
            throw std::runtime_error("height grid does not match scene");
        asset.width = width;
        const auto v = camera.value_or(std::array<float, 5>{m.originX + .5f * m.worldSize,
                                                            m.originZ + .5f * m.worldSize,
                                                            .4f * m.worldSize,
                                                            0,
                                                            -35});
        if (v[0] < m.originX || v[0] > m.originX + m.worldSize || v[1] < m.originZ ||
            v[1] > m.originZ + m.worldSize || v[2] <= 0 || v[2] > m.worldSize * 2 ||
            std::abs(v[4]) > 90)
            throw std::runtime_error("view outside terrain");
        for (auto [index, height] : asset.edited)
            SceneTerrain::set(source.hfield, index, height);
        SetupDefaultCameras();
        auto& cam = m_editorCams[0];
        cam.target = {v[0], smvk::terrain::SampleHeight(field, v[0], v[1]), v[1]};
        asset.samplePoint = {v[0], v[1]};
        cam.dist = v[2];
        cam.yaw = glm::radians(v[3]);
        cam.pitch = glm::radians(v[4]);
        cam.farClip = std::max(cam.farClip, m.worldSize * 2 + v[2]);
        for (int i = 1; i < 4; ++i) {
            auto& helper = m_editorCams[i];
            helper.target = cam.target;
            helper.farClip = cam.farClip;
            helper.dist = m.worldSize;
            helper.orthoHalfH = v[2] * .55f;
        }
        const float spacing = m.hTileSize / m.hRes;
        m_paintRadius = std::max(8.f, 10 * spacing);
        m_scatterBrushRadius = std::min(256.f, m_paintRadius);
        m_paintStrength = std::max(.5f, spacing);
        source.hasTerrain = true;
        m_world->terrainSource = std::move(source);
        asset.ready = true;
        m_landscape = std::move(asset);
        m_terrainRefreshPending = true;
        Log("Scene terrain: " + m_landscape.name + " (" + std::to_string(width) +
            " samples per axis)");
        return true;
    } catch (const std::exception& e) {
        // Keep unresolved references and all their edits across automatic saves.
        if (scene)
            m_landscape = std::move(asset);
        Log(std::string("Terrain load failed: ") + e.what());
        return false;
    }
}

void EditorApp::AttachTerrainAsset(const std::string& path) {
    if (!m_world || m_cookRunning || !m_assetDb.IsOpen())
        return;
    AdoptProjectAsset(path, "terrain");
    std::string guid;
    if (!m_assetDb.GuidForPath(path, guid)) {
        Log("Terrain must be a project asset.");
        return;
    }
    if (!m_landscape.guid.empty()) {
        if (guid != m_landscape.guid) {
            Log("Scene already has a terrain binding.");
            return;
        }
        if (m_landscape.loaded())
            return;
        tour::Doc restore;
        restore.terrainWidth = m_landscape.width;
        restore.terrainHeights.assign(m_landscape.edited.begin(), m_landscape.edited.end());
        BindTerrain(guid, &restore);
    } else if (BindTerrain(guid))
        AutosaveTour();
}

bool EditorApp::FocusTerrain(int vp, float x, float y, float nearest) {
    if (!m_landscape.loaded() || m_viewports[vp].boundNode >= 0)
        return false;
    auto& cam = m_editorCams[m_viewports[vp].camIdx];
    const auto& view = m_viewports[vp];
    glm::vec3 origin, point;
    const auto dir =
        MouseRay(x, y, {uint32_t(view.rect.w), uint32_t(view.rect.h)}, view.viewProj, origin);
    if (!SceneTerrain::intersect(m_world->terrainSource.hfield, origin, dir, nearest, point))
        return false;
    if (cam.type == EditorCam::Type::Perspective) {
        const auto offset = EditorCamEye(cam) - point;
        cam.dist = std::max(.05f, glm::length(offset));
        cam.pitch = -std::asin(std::clamp(offset.y / cam.dist, -1.f, 1.f));
        cam.yaw = std::atan2(offset.x, offset.z);
    }
    cam.target = point;
    return true;
}

void EditorApp::SculptTerrain(glm::vec3 hit,
                              float strengthScale,
                              float radiusScale,
                              bool eraser,
                              const tour::brush::Tip& tip) {
    auto& field = m_world->terrainSource.hfield;
    const auto& m = field.meta;
    const float pitch = m.hTileSize / m.hRes;
    const float radius = std::max(pitch * .8f, m_paintRadius * radiusScale);
    const float strength = m_paintStrength * strengthScale;
    const int op = eraser && m_paintOp < 2 ? 1 - m_paintOp : m_paintOp;
    const int w = int(m_landscape.width);
    const glm::vec2 c = (glm::vec2(hit.x, hit.z) - glm::vec2(m.originX, m.originZ)) / pitch - .5f;
    const float r = radius / pitch;
    const bool first = m_paintLast.x < -1e8f;
    if (first)
        m_landscape.flatten = hit.y;
    const tour::brush::TipSampler sampler(tip);
    std::vector<std::pair<uint32_t, uint16_t>> stamp;
    auto height = [&](int x, int z) {
        return m.baseY + m.range * smvk::terrain::GlobalH01At(field, x, z);
    };
    for (int z = std::max(0, int(c.y - r)); z <= std::min(w - 1, int(c.y + r)); ++z)
        for (int x = std::max(0, int(c.x - r)); x <= std::min(w - 1, int(c.x + r)); ++x) {
            const glm::vec2 offset = (glm::vec2(x, z) - c) / r;
            const float distance = glm::length(offset);
            if (distance >= 1)
                continue;
            const float weight = (1.f - glm::smoothstep(0.f, 1.f, distance)) *
                                 sampler.weight(offset.x, offset.y, op == 4);
            if (weight == 0)
                continue;
            float h = height(x, z);
            if (op < 2 || op == 4)
                h += (op == 0 || (op == 4 && eraser) ? 1.f : -1.f) * weight * strength;
            else {
                const float target = op == 2 ? m_landscape.flatten
                                             : (height(x + 1, z) + height(x - 1, z) +
                                                height(x, z + 1) + height(x, z - 1)) *
                                                   .25f;
                h = glm::mix(h, target, weight * std::min(1.f, strength));
            }
            stamp.emplace_back(
                z * w + x,
                uint16_t(std::lround(65535.f * std::clamp((h - m.baseY) / m.range, 0.f, 1.f))));
        }
    // Smooth samples the entire old neighborhood before modifying any texels.
    for (auto [index, value] : stamp) {
        const auto old = SceneTerrain::set(field, index, value);
        if (old != value)
            m_landscape.before.try_emplace(index, old);
    }
}

void EditorApp::FinishTerrainStroke() {
    if (m_landscape.before.empty())
        return;
    EditCmd cmd{};
    cmd.verb = EditVerb::TerrainPaint;
    cmd.node = UINT32_MAX;
    auto& f = m_world->terrainSource.hfield;
    for (auto [index, old] : m_landscape.before) {
        const auto value = uint16_t(std::lround(
            65535.f *
            smvk::terrain::GlobalH01At(f, index % m_landscape.width, index / m_landscape.width)));
        if (old == value)
            continue;
        cmd.landscapePatch.push_back({index, old, value, m_landscape.edited.contains(index)});
        m_landscape.edited[index] = value;
    }
    m_landscape.before.clear();
    if (cmd.landscapePatch.empty())
        return;
    m_terrainRefreshPending = true;
    m_placement.preview.dirty = true;
    PushDone(std::move(cmd));
}

void EditorApp::ReplayTerrainStroke(const EditCmd& cmd, bool forward) {
    if (!m_landscape.loaded())
        return;
    for (const auto& item : cmd.landscapePatch) {
        const auto value = forward ? item.after : item.before;
        SceneTerrain::set(m_world->terrainSource.hfield, item.index, value);
        if (forward || item.hadOverride)
            m_landscape.edited[item.index] = value;
        else
            m_landscape.edited.erase(item.index);
    }
    m_terrainRefreshPending = true;
    m_placement.preview.dirty = true;
}
} // namespace editor
