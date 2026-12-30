// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_workshop.h"
#include "editor_camera_gestures.h"
#include "editor_gizmo_transform.h"
#include "editor_layered_asset.h"
#include <Engine/Placement/terrain_bed.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Utils/staged_output.h>
#include <glm/gtc/matrix_transform.hpp>
#include <source_import/asset_export.h>
#include <unordered_map>
#include <unordered_set>

namespace editor {
namespace fs = std::filesystem;
namespace {
bool writeFile(const fs::path& path, const std::string& data, std::string& err) {
    return tour::io::StagedOutput(path).WriteAndPublish(data.data(), data.size(), err);
}
std::string bytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
bool spatial(const smvk::cache::AssetRecord& a) {
    const auto ext = fs::path(a.path).extension();
    return ext == ".geometry" || ext == ".tour" || ext == ".mesh";
}
void inputName(const char* label, std::string& name) {
    char buf[96]{};
    std::snprintf(buf, sizeof buf, "%s", name.c_str());
    if (ImGui::InputText(label, buf, sizeof buf))
        name = buf;
}
template <class T> void choose(const char* title, std::vector<T>& list, int& index, int cap) {
    ImGui::PushID(title);
    ImGui::SetNextItemWidth(-106);
    if (ImGui::BeginCombo("##type", list[index].name.c_str())) {
        for (int i = 0; i < int(list.size()); ++i) {
            ImGui::PushID(i);
            if (ImGui::Selectable(list[i].name.c_str(), i == index))
                index = i;
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(int(list.size()) >= cap);
    if (ImGui::Button(title)) {
        auto copy = list[index];
        index = int(list.size());
        copy.name += " " + std::to_string(index + 1);
        list.push_back(std::move(copy));
    }
    ImGui::EndDisabled();
    inputName("Name", list[index].name);
    ImGui::SameLine();
    ImGui::BeginDisabled(list.size() < 2);
    if (ImGui::Button("Remove")) {
        list.erase(list.begin() + index);
        index = std::min(index, int(list.size()) - 1);
    }
    ImGui::EndDisabled();
    ImGui::PopID();
}
} // namespace
EditorApp::Workshop& EditorApp::AuthorTools() {
    const auto path = TourTarget();
    fs::path source;
    if (!path.empty() && !m_projectRoot.empty() && fs::path(path).extension() == ".tour") {
        auto p = fs::absolute(fs::path(path)).lexically_normal();
        auto rel = p.lexically_relative(fs::absolute(m_projectRoot).lexically_normal());
        if (!rel.empty() && *rel.begin() != "..")
            source = p.string() + ".navigation";
    }
    if (!m_workshop || m_workshop->source != source) {
        m_workshop = std::make_shared<Workshop>();
        auto& t = *m_workshop;
        t.source = source;
        auto& c = t.recipe.collection();
        const auto target = m_editorCams[m_viewports[0].camIdx].target;
        c.x = target.x;
        c.z = target.z;
        if (!source.empty()) {
            std::ifstream in(source);
            if (in && !nav::load(in, t.recipe))
                t.status = "Invalid navigation recipe";
            else if (in.is_open())
                t.saved = nav::save(t.recipe);
        }
    }
    return *m_workshop;
}
fs::path EditorApp::Workshop::output() const {
    auto dir = source;
    dir += ".pages";
    return dir / ("agent_" + std::to_string(recipe.agent) + "_set_" + std::to_string(recipe.group));
}
bool EditorApp::Workshop::save() {
    auto data = nav::save(recipe);
    nav::Recipe check;
    std::istringstream input(data);
    if (source.empty() || !nav::load(input, check)) {
        status = "Check the agent, collection and scene path";
        return false;
    }
    if (!writeFile(source, data, status))
        return false;
    saved = data;
    status = "Recipe saved";
    return true;
}
bool EditorApp::Workshop::stream() {
    route.clear();
    status.clear();
    if (!window.move(
            bake.index,
            tile,
            radius,
            [&](auto key, std::string& data) {
                if (!bake.files.empty()) {
                    auto it = bake.files.find(key);
                    if (it == bake.files.end())
                        return false;
                    data = it->second;
                } else
                    data = bytes(output() / generation / tour::NavPageIndex::Name(key));
                return !data.empty();
            },
            status))
        return false;
    spans.clear();
    const auto& mesh = window.mesh();
    std::map<double, std::set<double>> rows;
    double pitch = double(1 << recipe.collection().cell) * .5;
    for (const auto& tri : mesh.triangles) {
        auto a = mesh.vertices[tri.vertices[0]], b = mesh.vertices[tri.vertices[1]],
             c = mesh.vertices[tri.vertices[2]];
        if (tri.vertices[0] != tri.vertices[1])
            rows[std::min({a.z, b.z, c.z})].insert(std::min({a.x, b.x, c.x}));
    }
    for (auto& [z, xs] : rows)
        for (auto x : xs) {
            if (!spans.empty() && spans.back().first.z == z && spans.back().second.x == x)
                spans.back().second.x += pitch;
            else
                spans.push_back({{x, 0, z}, {x + pitch, 0, z + pitch}});
        }
    status = bake.files.empty() ? "Loaded from disk" : "Preview";
    return true;
}
bool EditorApp::Workshop::reload() {
    auto rev = bytes(output() / "current");
    tour::NavPageIndex idx;
    if (rev.empty() || rev.size() > 36 ||
        rev.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos ||
        !idx.parse(bytes(output() / rev / "index.navpages")) ||
        bytes(output() / rev / "recipe") != nav::save(recipe)) {
        status = "No matching published pages. Cook this collection first.";
        return false;
    }
    generation = rev;
    bake = {};
    bake.index = std::move(idx);
    baked = nav::save(recipe);
    window = {};
    auto& c = recipe.collection();
    tile = tour::NavPageIndex::Address(c.x, c.z);
    radius = std::min(c.radius, 1);
    return stream();
}
void EditorApp::NavSelection(bool block) {
    if (!m_world)
        return;
    auto& t = AuthorTools();
    auto& list = t.recipe.collection().nodes;
    const auto& scene = m_world->m_hierarchy;
    for (auto n : m_selection) {
        if (!tour::IsLiveSlot(scene, n))
            continue;
        nav::Source src{tour::GetNodeUuid(scene, n), tour::getNodeName(scene, n), block};
        auto it = std::find_if(list.begin(), list.end(), [&](const auto& s) {
            return src.uuid.empty() ? s.uuid.empty() && s.name == src.name : s.uuid == src.uuid;
        });
        if (it != list.end())
            *it = src;
        else if (list.size() < 65536)
            list.push_back(src);
    }
}
bool EditorApp::BuildNavigation(bool publish) {
    auto& t = AuthorTools();
    auto& c = t.recipe.collection();
    if (!m_world || (c.terrain && !m_world->terrainSource.hasTerrain)) {
        t.status = "No terrain in scene. Disable terrain and include walkable nodes.";
        return false;
    }
    const auto& scene = m_world->m_hierarchy;
    std::vector<nav::Face> faces;
    if (!c.nodes.empty()) {
        std::unordered_map<std::string, int> ids;
        auto add = [&](std::string key, int i) {
            auto [it, ok] = ids.try_emplace(std::move(key), i);
            if (!ok)
                it->second = -1;
        };
        for (int i = 0; i < int(scene.hierarchy.size()); ++i)
            if (tour::IsLiveSlot(scene, i)) {
                const auto& uuid = tour::GetNodeUuid(scene, i);
                if (!uuid.empty())
                    add("#" + uuid, i);
                add("/" + tour::getNodeName(scene, i), i);
            }
        std::unordered_set<uint64_t> seen;
        for (auto& src : c.nodes) {
            auto it = ids.find(src.uuid.empty() ? "/" + src.name : "#" + src.uuid);
            if (it == ids.end() || it->second < 0) {
                t.status = "Missing or ambiguous source " + src.name;
                return false;
            }
            std::vector<int> stack{it->second};
            while (!stack.empty()) {
                int n = stack.back();
                stack.pop_back();
                if (!tour::IsLiveSlot(scene, n) || !seen.insert(uint64_t(n) * 2 + src.block).second)
                    continue;
                for (int k = scene.hierarchy[n].firstChild; k >= 0;
                     k = scene.hierarchy[k].nextSibling)
                    stack.push_back(k);
                auto* row = FindMesh(scene, n);
                if (!row)
                    continue;
                auto* m = MeshUploadOf(row->mesh);
                if (!m || !m->skin.empty()) {
                    t.status = "Navigation needs retained static meshes";
                    return false;
                }
                auto point = [&](size_t i) {
                    glm::vec3 p(scene.globalTransform[n] *
                                glm::vec4(m->vertices[m->indices[i]].pos, 1));
                    return tour::NavPoint{p.x, p.y, p.z};
                };
                for (size_t i = 0; i + 2 < m->indices.size(); i += 3) {
                    if (std::max({m->indices[i], m->indices[i + 1], m->indices[i + 2]}) >=
                            m->vertices.size() ||
                        faces.size() >= 4000000) {
                        t.status = "Invalid mesh or over 4M input triangles";
                        return false;
                    }
                    faces.push_back({point(i), point(i + 1), point(i + 2), src.block});
                }
            }
        }
    }
    const auto& field = m_world->terrainSource.hfield;
    nav::Bake bake;
    if (!nav::cook(
            t.recipe.profile(),
            c,
            faces,
            [&](double x, double z) -> std::optional<double> {
                const auto& m = field.meta;
                if (x < m.originX || x > m.originX + m.worldSize || z < m.originZ ||
                    z > m.originZ + m.worldSize)
                    return {};
                return smvk::terrain::SampleHeight(field, float(x), float(z));
            },
            bake)) {
        t.status = "Invalid agent or no walkable surface in these pages";
        return false;
    }
    if (publish) {
        if (!t.save())
            return false;
        auto rev = tour::GenerateUuid();
        auto dir = t.output() / rev;
        std::error_code ec;
        if (!fs::create_directories(dir, ec)) {
            t.status = "Cannot create navigation generation";
            return false;
        }
        for (const auto& [key, data] : bake.files)
            if (!writeFile(dir / tour::NavPageIndex::Name(key), data, t.status))
                return false;
        if (!writeFile(dir / "recipe", t.saved, t.status) ||
            !writeFile(dir / "index.navpages", bake.manifest(), t.status) ||
            !writeFile(t.output() / "current", rev, t.status))
            return false;
        return t.reload();
    }
    t.bake = std::move(bake);
    t.baked = nav::save(t.recipe);
    t.window = {};
    t.tile = tour::NavPageIndex::Address(c.x, c.z);
    t.radius = std::min(c.radius, 1);
    return t.stream();
}
void EditorApp::DrawNavigation() {
    auto& t = AuthorTools();
    auto& r = t.recipe;
    if (ImGui::CollapsingHeader("Agent profiles", ImGuiTreeNodeFlags_DefaultOpen)) {
        choose("+ Agent", r.agents, r.agent, 64);
        auto& a = r.profile();
        ImGui::DragFloat("Height (m)", &a.height, .01f, .1f, 12, "%.2f");
        ImGui::DragFloat("Radius (m)", &a.radius, .01f, .05f, 5, "%.2f");
        ImGui::DragFloat("Step (m)", &a.step, .01f, 0, a.height, "%.2f");
        ImGui::DragFloat("Slope (deg)", &a.slope, .25f, 0, 88, "%.1f");
    }
    choose("+ Collection", r.sets, r.group, 256);
    auto& c = r.collection();
    ImGui::Checkbox("Include terrain", &c.terrain);
    ImGui::SameLine();
    if (ImGui::Button("+ Walkable"))
        NavSelection(false);
    ImGui::SameLine();
    if (ImGui::Button("+ Blocker"))
        NavSelection(true);
    for (size_t i = 0; i < c.nodes.size(); ++i) {
        auto& n = c.nodes[i];
        ImGui::PushID(int(i));
        bool del = ImGui::SmallButton("x");
        ImGui::SameLine();
        ImGui::Checkbox("Block", &n.block);
        ImGui::SameLine();
        ImGui::TextUnformatted(n.name.c_str());
        ImGui::PopID();
        if (del) {
            c.nodes.erase(c.nodes.begin() + i);
            break;
        }
    }
    float center[]{c.x, c.z};
    if (ImGui::InputFloat2("Center XZ", center, "%.2f")) {
        c.x = center[0];
        c.z = center[1];
    }
    if (ImGui::SmallButton("View pivot")) {
        auto p = m_editorCams[m_viewports[0].camIdx].target;
        c.x = p.x;
        c.z = p.z;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Selection") && m_world &&
        m_selected < m_world->m_hierarchy.globalTransform.size()) {
        auto p = m_world->m_hierarchy.globalTransform[m_selected][3];
        c.x = p.x;
        c.z = p.z;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%d x %d pages of 64 m", c.radius * 2 + 1, c.radius * 2 + 1);
    ImGui::SliderInt("Page radius", &c.radius, 0, 4);
    ImGui::Combo("Sample spacing", &c.cell, "0.5 m\0001 m\0002 m\0004 m\000");
    if (ImGui::Button("Build preview"))
        BuildNavigation(false);
    ImGui::SameLine();
    ImGui::BeginDisabled(t.source.empty());
    if (ImGui::Button("Cook pages"))
        BuildNavigation(true);
    ImGui::SameLine();
    if (ImGui::Button("Reload"))
        t.reload();
    ImGui::SameLine();
    if (ImGui::Button(nav::save(r) == t.saved ? "Save" : "Save *"))
        t.save();
    ImGui::EndDisabled();
    if (t.source.empty())
        ImGui::TextWrapped("Save a .tour in the project to publish pages.");
    ImGui::TextWrapped("%s", t.status.c_str());
    if (!t.baked.empty()) {
        if (t.baked != nav::save(r))
            ImGui::TextColored({1, .72f, .24f, 1}, "Settings changed. Rebuild the preview.");
        int xy[] = {t.tile.x, t.tile.z};
        bool change = ImGui::InputInt2("Resident XZ", xy);
        change |= ImGui::SliderInt("Load radius", &t.radius, 0, 4);
        if (change) {
            t.tile = {xy[0], xy[1]};
            t.stream();
        }
        const auto& mesh = t.window.mesh();
        ImGui::Text("%zu / %zu pages   %zu faces   %zu active links",
                    t.window.resident(),
                    t.bake.index.tiles.size(),
                    mesh.triangles.size(),
                    t.window.connected());
        const float side = std::clamp(ImGui::GetContentRegionAvail().x, 80.f, 360.f);
        auto origin = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##routeMap", {side, side});
        auto* dl = ImGui::GetWindowDrawList();
        const ImVec2 corner{origin.x + side, origin.y + side};
        dl->PushClipRect(origin, corner, true);
        dl->AddRectFilled(origin, corner, IM_COL32(23, 28, 33, 255));
        const auto scale = side / (64. * (2 * t.radius + 1));
        const double x0 = (double(t.tile.x) - t.radius) * 64.,
                     z0 = (double(t.tile.z) - t.radius) * 64.;
        auto map = [&](tour::NavPoint p) {
            return ImVec2(origin.x + float((p.x - x0) * scale),
                          origin.y + float((p.z - z0) * scale));
        };
        // Cached spans avoid a draw per triangle on dense pages.
        for (auto span : t.spans)
            dl->AddRectFilled(map(span.first), map(span.second), IM_COL32(53, 128, 112, 255));
        for (int i = 1; i <= 2 * t.radius; ++i) {
            float d = float(scale * 64 * i);
            dl->AddLine({origin.x + d, origin.y}, {origin.x + d, corner.y}, 0x80666666);
            dl->AddLine({origin.x, origin.y + d}, {corner.x, origin.y + d}, 0x80666666);
        }
        for (auto& l : c.links)
            dl->AddLine(map(l.a), map(l.b), l.bridge ? 0xffffbb77 : 0xff69c8ff, 2);
        for (size_t i = 1; i < t.route.size(); ++i)
            dl->AddLine(map(t.route[i - 1]), map(t.route[i]), 0xffffffff, 2);
        dl->AddCircleFilled(map(t.link.a), 4, 0xff88ffff);
        dl->AddCircleFilled(map(t.link.b), 4, 0xff7888ff);
        dl->PopClipRect();
        if (ImGui::IsItemClicked()) {
            auto pos = ImGui::GetMousePos();
            tour::NavPoint p{x0 + (pos.x - origin.x) / scale, 0, z0 + (pos.y - origin.y) / scale};
            if (auto tri = tour::LocateNavTriangle(mesh, p)) {
                auto v = mesh.triangles[*tri].vertices;
                p.y = tour::nav_detail::HeightAt(
                          mesh.vertices[v[0]], mesh.vertices[v[1]], mesh.vertices[v[2]], p)
                          .value_or(0);
                (t.end ? t.link.b : t.link.a) = p;
                t.end = !t.end;
                t.route.clear();
                if (!t.end)
                    t.status = tour::FindNavPath(mesh, t.link.a, t.link.b, t.route)
                                   ? "Path found"
                                   : "No route between points";
            }
        }
        ImGui::TextDisabled("Click a walkable surface for %s", t.end ? "end B" : "start A");
    }
    if (ImGui::CollapsingHeader("Portals and bridges", ImGuiTreeNodeFlags_DefaultOpen)) {
        auto coords = [](const char* title, tour::NavPoint& p) {
            float a[]{float(p.x), float(p.y), float(p.z)};
            if (ImGui::InputFloat3(title, a, "%.2f"))
                p = {a[0], a[1], a[2]};
        };
        coords("Start A", t.link.a);
        coords("End B", t.link.b);
        ImGui::DragScalar("Width (m)", ImGuiDataType_Double, &t.link.width, .05f);
        ImGui::Checkbox("Two-way", &t.link.both);
        ImGui::SameLine();
        bool portal = ImGui::Button("Add portal");
        ImGui::SameLine();
        bool bridge = ImGui::Button("Add bridge");
        if (portal || bridge) {
            t.link.bridge = bridge;
            c.links.push_back(t.link);
            if (!nav::valid(c)) {
                c.links.pop_back();
                t.status = "Set distinct endpoints and a valid width";
            }
        }
        for (size_t i = 0; i < c.links.size(); ++i) {
            auto& l = c.links[i];
            ImGui::PushID(int(i));
            bool del = ImGui::SmallButton("Remove link");
            ImGui::SameLine();
            if (ImGui::SmallButton("Edit")) {
                t.link = l;
                del = true;
            }
            ImGui::SameLine();
            ImGui::Text("%s %zu   %.2f m   %s",
                        l.bridge ? "Bridge" : "Portal",
                        i + 1,
                        l.width,
                        l.both ? "both" : "A to B");
            ImGui::PopID();
            if (del) {
                c.links.erase(c.links.begin() + i);
                break;
            }
        }
    }
}
void EditorApp::DrawWorkshop() {
    if (m_showNavigation) {
        ImGui::SetNextWindowSize({424, 738}, ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Navigation", &m_showNavigation))
            DrawNavigation();
        ImGui::End();
    }
}
void EditorApp::RefreshGallery() {
    auto& t = AuthorTools();
    t.message.clear();
    t.records.clear();
    t.visible.clear();
    t.indexed = m_assetDb.All(t.records, t.message);
    t.page = 0;
    t.pages.clear();
    if (!t.indexed)
        return;
    std::sort(t.records.begin(), t.records.end(), [](auto& a, auto& b) { return a.path < b.path; });
    std::string f = t.filter;
    auto fold = [](unsigned char c) { return char(std::tolower(c)); };
    std::transform(f.begin(), f.end(), f.begin(), fold);
    for (size_t i = 0; i < t.records.size(); ++i) {
        auto& a = t.records[i];
        if (t.spatial &&
            (!spatial(a) || (fs::path(a.path).extension() == ".tour" &&
                             fs::path(m_assetDb.ResolvePath(a.path)).lexically_normal() ==
                                 fs::path(TourTarget()).lexically_normal())))
            continue;
        auto name = a.path + " " + a.kind;
        std::transform(name.begin(), name.end(), name.begin(), fold);
        if (name.find(f) != std::string::npos)
            t.visible.push_back(i);
    }
    t.layout = {};
    const auto key = f.empty() ? "all" : std::to_string(gallery::hash(f));
    t.directory = fs::path(m_projectRoot) / ".tourmaline" / "galleries" / key;
    const auto index = t.directory / "layout";
    std::error_code ec;
    if (fs::file_size(index, ec) < 128 * 1024 * 1024 && !ec)
        t.layout.read(bytes(index));
    std::vector<std::string> ids;
    for (auto i : t.visible)
        if (spatial(t.records[i]))
            ids.push_back(t.records[i].guid);
    t.layout.reconcile(std::move(ids));
    if (t.spatial) {
        std::sort(t.visible.begin(), t.visible.end(), [&](size_t l, size_t r) {
            return t.layout.slots.at(t.records[l].guid) < t.layout.slots.at(t.records[r].guid);
        });
        for (auto i : t.visible) {
            auto page = t.layout.slots.at(t.records[i].guid) / t.pageSize;
            if (t.pages.empty() || page != t.pages.back())
                t.pages.push_back(page);
        }
    }
}
void EditorApp::QueueGalleryPage() {
    auto& t = AuthorTools();
    if (m_prefab.dirty || m_prefabAnimationPreview || m_workspace != Workspace::World) {
        t.message = "Finish the current prefab or animation and return to World.";
        return;
    }
    tour::Doc doc;
    std::vector<size_t> bays;
    // Empty projects still have a catalog, registration controls and a floor.
    const bool pageAvailable = t.spatial && t.page >= 0 && t.page < int(t.pages.size());
    const auto page = pageAvailable ? t.pages[t.page] : size_t(-1);
    std::vector<int> positions;
    for (auto i : t.visible) {
        if (!pageAvailable)
            break;
        const auto& a = t.records[i];
        const size_t slot = t.layout.slots.at(a.guid);
        if (slot / t.pageSize != page)
            continue;
        auto path = m_assetDb.ResolvePath(a.path);
        std::error_code ec;
        if (!fs::is_regular_file(path, ec) || fs::equivalent(path, TourTarget(), ec))
            continue;
        auto& ref = doc.references.emplace_back();
        ref.guid = a.guid;
        ref.source = a.path;
        ref.name = "Bay" + std::to_string(slot % t.pageSize + 1);
        ref.asset = fs::path(a.path).extension() != ".tour";
        bays.push_back(i);
        positions.push_back(int(slot % t.pageSize));
    }
    t.positions = std::move(positions);
    t.sceneFile.clear();
    if (t.persist && pageAvailable && !m_projectRoot.empty()) {
        std::error_code ec;
        fs::create_directories(t.directory, ec);
        auto rel = fs::relative(t.directory, m_projectRoot, ec);
        if (ec || rel.empty() || rel.is_absolute() || *rel.begin() == ".." ||
            !gallery::update(t.directory / "layout", t.layout.serialize(), t.message)) {
            t.message = "Cannot save gallery layout";
            return;
        }
        t.sceneFile = t.directory / ("page_" + std::to_string(page) + ".tour");
    }
    t.bays = std::move(bays);
    t.gallery = std::move(doc);
    t.pick = -1;
    t.message.clear();
    if (!m_galleryWorld) {
        m_prefabDocked = m_showViewportPanel = m_uiMode = true;
        m_requestedPanel = "Viewport";
        m_showGallery = false;
    }
    m_showPrefabWindow = true;
    m_prefabRequestClose = false;
    m_prefabRequestedPath = ":asset-gallery:";
}
void EditorApp::ArrangeGallery(tour::WorldPage& page, const std::vector<int>& roots) {
    auto& t = AuthorTools();
    t.roots = roots;
    t.bounds.assign(roots.size(), {});
    auto& h = page.m_hierarchy;
    tour::recalculateGlobalTransforms(h);
    for (int j = 0; j < int(roots.size()); ++j) {
        int root = roots[j];
        if (root < 0)
            continue;
        glm::vec3 lo(FLT_MAX), hi(-FLT_MAX);
        std::vector<int> pending{root};
        while (!pending.empty()) {
            int n = pending.back();
            pending.pop_back();
            for (int k = h.hierarchy[n].firstChild; k >= 0; k = h.hierarchy[k].nextSibling)
                pending.push_back(k);
            const auto* row = FindMesh(h, n);
            if (!row)
                continue;
            auto* mesh = page.GetRetainedUpload(page.staticMeshes.getHandle(row->mesh));
            if (!mesh)
                continue;
            for (int i = 0; i < 8; i++) {
                auto p = glm::mix(mesh->aabbMin, mesh->aabbMax, glm::bvec3(i & 1, i & 2, i & 4));
                p = glm::vec3(h.globalTransform[n] * glm::vec4(p, 1));
                lo = glm::min(lo, p);
                hi = glm::max(hi, p);
            }
        }
        if (lo.x > hi.x)
            continue;
        auto d = hi - lo;
        float scale = 4.f / std::max({.001f, d.x, d.y, d.z});
        glm::vec3 center = (lo + hi) * .5f;
        center.y = lo.y;
        const int slot = t.positions.at(j);
        glm::vec3 grid((slot % 3 - 1) * 5.5f, 0, (slot / 3 - 1) * 5.5f);
        auto& ref = t.gallery.references.at(j);
        t.bounds[j] = {grid + (lo - center) * scale, grid + (hi - center) * scale};
        ref.translate = grid - center * scale;
        ref.hasTranslate = true;
        ref.scale = glm::vec3(scale);
        ref.hasScale = true;
        h.localTransform[root] = glm::translate(glm::mat4(1), grid) *
                                 glm::scale(glm::mat4(1), glm::vec3(scale)) *
                                 glm::translate(glm::mat4(1), -center) * h.localTransform[root];
        tour::markAsChanged(h, root);
    }
    // The registry supplies all input. Regenerate the requested page on
    // opening, and leave the identical auxiliary scene untouched on disk.
    if (!t.sceneFile.empty()) {
        auto tmp = t.directory / (tour::GenerateUuid() + ".tmp");
        std::string err;
        if (!tour::SaveTour(tmp.generic_string(),
                            t.gallery,
                            err,
                            tour::HeightEncoding::Individual,
                            t.sceneFile.filename().string()) ||
            !gallery::update(t.sceneFile, gallery::stableScene(bytes(tmp)), err))
            t.message = "Gallery save failed: " + err;
        std::error_code ec;
        fs::remove(tmp, ec);
    }
    // A single horizon-sized floor extends beyond the orbit camera's travel.
    tour::MeshData floor;
    floor.aabbMin = {-4096, 0, -4096};
    floor.aabbMax = {4096, 0, 4096};
    for (int k = 0; k < 4; ++k) {
        tour::MeshVertex v{};
        v.pos = {(k & 1) ? 4096.f : -4096.f, 0, (k & 2) ? 4096.f : -4096.f};
        v.normal = {0, 1, 0};
        v.tangent = {1, 0, 0, 1};
        v.color = glm::vec4(1);
        v.texCoord = {float(k & 1), float(k >> 1)};
        floor.vertices.push_back(v);
    }
    floor.indices = {0, 2, 1, 1, 2, 3};
    auto mh = page.UploadMesh(floor);
    tour::MaterialCreateInfo floorInfo{};
    floorInfo.baseColorFactor = {.18f, .18f, .18f, 1.f};
    floorInfo.metallicFactor = 0;
    floorInfo.roughnessFactor = 1;
    auto mat = page.CreateMaterial(floorInfo);
    if (!mh.empty() && !mat.empty()) {
        int n = addNode(h, 0, 1);
        SetMesh(h, n, mh.index());
        SetMaterial(h, n, mat.index());
        tour::markAsChanged(h, n);
    }
    tour::recalculateGlobalTransforms(h);
}
void EditorApp::SelectGalleryNode(uint32_t node) {
    auto& t = AuthorTools();
    t.pick = -1;
    if (!m_galleryWorld || !m_prefab.world)
        return;
    auto& h = m_prefab.world->pages.front()->m_hierarchy;
    while (node < h.hierarchy.size()) {
        for (size_t i = 0; i < t.roots.size(); ++i)
            if (t.roots[i] == int(node)) {
                t.pick = int(i);
                return;
            }
        node = uint32_t(h.hierarchy[node].parent);
    }
    m_prefab.selected = UINT32_MAX;
}
bool EditorApp::PlaceGalleryAsset(size_t index) {
    auto& t = AuthorTools();
    if (!m_galleryWorld || index >= t.gallery.references.size() || index >= t.roots.size() ||
        t.roots[index] < 0 || !t.available(int(index)))
        return false;
    auto& ref = t.gallery.references[index];
    smvk::cache::AssetRecord record;
    if (!m_assetDb.FindGuid(ref.guid, record))
        return false;
    if (!m_world || m_cookRunning || m_pendingReference || !m_pendingGltf.empty() || TourDirty() ||
        t.source.empty())
        return false;
    std::string abs, rel, id;
    if (!ResolveReferenceAssetEx(ref.guid, true, abs, rel, id) || id != ref.guid)
        return false;
    tour::ReferenceCmd item;
    item.source = rel;
    item.guid = id;
    item.asset = fs::path(rel).extension() != ".tour";
    const auto stem = fs::path(rel).stem().string();
    item.name = stem;
    for (int n = 2; std::any_of(m_references.begin(),
                                m_references.end(),
                                [&](const auto& other) { return other.name == item.name; });
         ++n)
        item.name = stem + "_" + std::to_string(n);
    item.hasTranslate = true;
    item.translate = m_editorCams[m_viewports[0].camIdx].target;
    m_references.push_back(item);
    if (!SaveTour()) {
        m_references.pop_back();
        return false;
    }
    return QueueReference();
}
void EditorApp::Workshop::camera(EditorApp& app, ImVec2 size, bool hovered) {
    auto& view = app.m_prefab;
    // The gallery selects the whole reference, regardless of which child
    // or catalog entry was picked. The floor is never a placement target.
    view.selected = UINT32_MAX;
    if (available(pick) && view.world && !view.world->pageMergedNodes.empty()) {
        const auto& merged = view.world->pageMergedNodes.front();
        if (size_t(roots[pick]) < merged.size())
            view.selected = merged[roots[pick]];
    }
    const auto& io = ImGui::GetIO();
    const bool keyboard = !io.WantTextInput && !io.KeyAlt && !io.KeyCtrl && !io.KeySuper &&
                          !app.m_tcpOwner &&
                          ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (keyboard && ImGui::IsKeyPressed(ImGuiKey_F, false))
        framing = io.KeyShift ? Frame::All : Frame::Pick;
    if (keyboard && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        app.m_prefabRequestClose = true;
        app.m_showPrefabWindow = false;
    }
    EditorCam cam;
    cam.type = view.orthographic ? EditorCam::Type::Orthographic : EditorCam::Type::Perspective;
    cam.pitch = -view.pitch;
    cam.yaw = view.yaw;
    cam.target = view.focus;
    cam.dist = view.distance;
    cam.fovYDeg = 45.f;
    const float tangent = std::tan(glm::radians(cam.fovYDeg * .5f));
    cam.orthoHalfH = view.distance * tangent;
    if (framing != Frame::None) {
        const bool one = framing == Frame::Pick && available(pick);
        Bounds box;
        for (int i = 0; i < int(bounds.size()); ++i) {
            if (!available(i) || (one && i != pick))
                continue;
            box.lo = glm::min(box.lo, bounds[i].lo);
            box.hi = glm::max(box.hi, bounds[i].hi);
        }
        if (box.valid()) {
            cam.target = (box.lo + box.hi) * .5f;
            const auto fit = gizmo::FitBox((box.hi - box.lo) * .5f,
                                           glm::mat3(EditorCamView(cam)),
                                           size.x / size.y,
                                           cam.fovYDeg,
                                           cam.nearClip,
                                           cam.farClip,
                                           view.orthographic);
            cam.dist = fit.distance;
            cam.orthoHalfH = fit.halfHeight;
            if (app.m_prefabRenderer)
                app.m_prefabRenderer->NotifyCameraCut();
        }
        framing = Frame::None;
    }
    if (hovered) {
        const bool right = ImGui::IsMouseDragging(ImGuiMouseButton_Right);
        const bool left = ImGui::IsMouseDragging(ImGuiMouseButton_Left);
        OrbitGesture{io.MouseDelta.x,
                     io.MouseDelta.y,
                     io.MouseWheel,
                     right || (left && (io.KeyAlt || pick < 0)),
                     ImGui::IsMouseDragging(ImGuiMouseButton_Middle),
                     right && (io.KeyCtrl || io.KeyAlt)}
            .apply(cam, 500.f);
    }
    view.focus = cam.target;
    view.pitch = -cam.pitch;
    view.yaw = cam.yaw;
    view.distance = view.orthographic ? cam.orthoHalfH / tangent : cam.dist;
}
void EditorApp::DrawGalleryStrip() {
    auto& t = AuthorTools();
    const bool ready = t.available(t.pick) && t.pick < int(t.gallery.references.size());
    const float width = ImGui::GetContentRegionAvail().x;
    const auto unit = ImGui::GetFontSize();
    if (m_prefabDocked && width > unit * 34.f) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Asset gallery");
        ImGui::SameLine();
    }
    if (ImGui::Button("Catalog"))
        m_showGallery = !m_showGallery;
    ImGui::SameLine();
    if (ImGui::Button(width < unit * 32.f ? "F" : "Frame (F)"))
        t.framing = Workshop::Frame::Pick;
    ImGui::SameLine();
    if (ImGui::Button(width < unit * 38.f ? "All" : "Frame all (Shift+F)"))
        t.framing = Workshop::Frame::All;
    ImGui::SameLine();
    ImGui::BeginDisabled(!ready || TourDirty());
    if (ImGui::Button("Place at pivot") && !PlaceGalleryAsset(t.pick))
        t.message = "Placement failed. Check Console.";
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(
            "%s",
            TourDirty()
                ? "Save scene edits before placement"
                : "Place at the main camera pivot and save the scene reference at original scale.");
    ImGui::EndDisabled();
    if (width > unit * 43.f) {
        ImGui::SameLine();
        const auto cursor = ImGui::GetCursorScreenPos();
        ImGui::PushClipRect(
            cursor,
            {cursor.x + ImGui::GetContentRegionAvail().x - 2.5f * ImGui::GetFrameHeight(),
             cursor.y + ImGui::GetFrameHeight()},
            true);
        ImGui::TextDisabled(
            "%s",
            ready ? fs::path(t.gallery.references[t.pick].source).filename().string().c_str()
                  : "Pick a model");
        ImGui::PopClipRect();
    }
}
void EditorApp::DrawGallery() {
    auto& t = AuthorTools();
    if (!t.indexed)
        RefreshGallery();
    ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Refresh").x - 22.f);
    if (ImGui::InputTextWithHint(
            "##catalog", "Filter by folder, name or type", t.filter, sizeof t.filter))
        RefreshGallery();
    ImGui::SameLine();
    if (ImGui::Button("Refresh"))
        RefreshGallery();
    if (ImGui::Button("Register prefabs")) {
        // A .tour made outside the editor may not have a GUID yet.
        // Never treat generated scenes or an external link as an input.
        std::error_code ec;
        auto root = fs::path(m_projectRoot) / "content";
        if (!m_projectRoot.empty() && m_assetDb.IsOpen() && !fs::is_symlink(root, ec)) {
            for (fs::recursive_directory_iterator
                     it(root, fs::directory_options::skip_permission_denied, ec),
                 end;
                 !ec && it != end;
                 it.increment(ec)) {
                if (it->is_symlink(ec)) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (it->path().extension() != ".tour" || !it->is_regular_file(ec))
                    continue;
                auto abs = it->path().generic_string();
                std::string guid;
                if (m_assetDb.GuidForPath(abs, guid))
                    continue;
                const auto canonical = fs::canonical(it->path(), ec);
                if (ec || !InProjectDir(canonical.generic_string()) ||
                    fs::exists(abs + ".meta", ec))
                    continue;
                AdoptProjectAsset(abs, "scene");
            }
        }
        RefreshGallery();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Create missing GUID sidecars for scenes and prefabs under content.");
    if (ImGui::Checkbox("Models and prefabs only", &t.spatial))
        RefreshGallery();
    const int pages = std::max(
        1, int(t.spatial ? t.pages.size() : (t.visible.size() + t.pageSize - 1) / t.pageSize));
    ImGui::BeginDisabled(t.page == 0);
    if (ImGui::Button("<")) {
        --t.page;
        if (t.spatial)
            QueueGalleryPage();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Text("%d / %d  (%zu)", t.page + 1, pages, t.visible.size());
    ImGui::SameLine();
    ImGui::BeginDisabled(t.page + 1 >= pages);
    if (ImGui::Button(">")) {
        ++t.page;
        if (t.spatial)
            QueueGalleryPage();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (t.spatial && ImGui::Button("Load page"))
        QueueGalleryPage();
    if (!t.message.empty())
        ImGui::TextWrapped("%s", t.message.c_str());
    for (size_t i = 0; i < t.visible.size(); ++i) {
        auto& a = t.records[t.visible[i]];
        if (t.spatial ? t.layout.slots.at(a.guid) / t.pageSize != t.pages[t.page]
                      : i / t.pageSize != size_t(t.page))
            continue;
        bool active = m_galleryWorld && t.pick >= 0 && t.pick < int(t.gallery.references.size()) &&
                      t.gallery.references[t.pick].guid == a.guid;
        ImGui::PushID(int(i));
        const auto path = fs::path(a.path);
        const auto label = (path.parent_path().filename() / path.filename()).generic_string();
        if (ImGui::Selectable(label.c_str(), active)) {
            if (t.spatial && spatial(a)) {
                if (std::none_of(t.gallery.references.begin(),
                                 t.gallery.references.end(),
                                 [&](const auto& ref) { return ref.guid == a.guid; }))
                    QueueGalleryPage();
                for (int k = 0; k < int(t.gallery.references.size()); ++k)
                    if (t.gallery.references[k].guid == a.guid) {
                        t.pick = k;
                        t.framing = Workshop::Frame::Pick;
                        if (m_prefabRequestedPath.empty() && !t.available(k))
                            t.message = "Missing model geometry. Check the asset registration.";
                    }
            } else
                m_assetsSel = m_assetDb.ResolvePath(a.path);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", a.path.c_str());
        ImGui::PopID();
    }
    ImGui::SeparatorText("Camera");
    ImGui::TextWrapped("RMB or Alt+LMB to orbit, MMB to pan, wheel or Ctrl/Alt+RMB to zoom.");
    ImGui::TextWrapped("Double-click or press F to frame a model. Shift+F frames all.");
    ImGui::Separator();
    ImGui::TextWrapped("Previews fit each bay. Placement uses the original scale.");
}
bool EditorApp::CreateLayeredMaterial(uint32_t mat, const std::string& name, std::string& err) {
    if (!m_world || !m_world->GetMaterial(mat) ||
        !tour::IsLiveSlot(m_world->m_hierarchy, m_selected) || WorldToCluster(m_selected) < 0 ||
        !FindMesh(m_world->m_hierarchy, m_selected)) {
        err = "Select a mesh to receive the new layered material";
        return false;
    }
    const auto guidOf = [&](uint32_t slot) -> std::string {
        if (slot >= m_world->materialLocations.size())
            return {};
        const auto& loc = m_world->materialLocations[slot];
        if (!loc.cluster)
            return {};
        std::string id = loc.cluster->GetMaterialUri(loc.handle).Str();
        if (id.starts_with("asset:/"))
            id.erase(0, 7);
        while (id.starts_with('/'))
            id.erase(0, 1);
        return smvk::cache::IsValidAssetGuid(id) ? id : std::string{};
    };
    smvk::assets::MaterialAsset base;
    auto& v = m_world->GetMaterial(mat)->values;
    auto guid = guidOf(mat);
    std::string source;
    if (!guid.empty() && m_assetDb.PathForGuid(guid, source)) {
        if (!smvk::assets::LoadMaterialAsset(source, base, err))
            return false;
        for (auto* tex : {&base.baseColor,
                          &base.metallicRoughness,
                          &base.normalTex,
                          &base.occlusion,
                          &base.cavity,
                          &base.emissiveTex}) {
            if (tex->path.empty() || tex->path.find("://") != std::string::npos)
                continue;
            std::error_code ec;
            auto p = fs::relative(fs::path(source).parent_path() / tex->path,
                                  fs::path(m_projectRoot) / "content" / "materials",
                                  ec);
            if (ec || p.empty()) {
                err = "Cannot resolve source texture";
                return false;
            }
            tex->path = p.generic_string();
        }
    } else if (v.textures.x >= 0 || v.textures.y >= 0 || v.textures.z >= 0 || v.textures.w >= 0 ||
               v.textures2.x >= 0 || v.textures2.y >= 0) {
        err = "Register the textured base material in this project first";
        return false;
    }
    auto& info = base.info;
    info.baseColorFactor = v.diffuse;
    info.roughnessFactor = v.params.z;
    info.metallicFactor = v.params.y;
    info.alphaCutoff = v.params.x;
    info.emissiveFactor = glm::vec3(v.emissiveFactor);
    info.occlusionStrength = v.params2.x;
    info.normalScale = v.params2.y;
    info.emissiveStrength = v.params2.z;
    layers::Recipe recipe;
    recipe.count = std::clamp(v.layerMaterials.w, 1, 4);
    for (int k = 0; k < 3; ++k)
        if (v.layerMaterials[k] >= 0) {
            auto id = guidOf(uint32_t(v.layerMaterials[k]));
            if (id.empty() || !m_assetDb.PathForGuid(id, source)) {
                err = "Layer needs a registered project material";
                return false;
            }
            recipe.guids[k] = id;
        }
    std::string target;
    if (!layers::save(m_assetDb, m_projectRoot, name, base, recipe, target, err))
        return false;
    auto before = m_world->materialLocations.size();
    AssignMaterialAsset(target);
    if (m_world->materialLocations.size() == before) {
        err = "Asset saved but assignment failed";
        return false;
    }
    m_materialFocus = uint32_t(m_world->materialLocations.size() - 1);
    if (m_workshop)
        m_workshop->indexed = false;
    err.clear();
    return true;
}

tcp::Result EditorApp::TcpWorkshop(const tcp::Action& a) {
    using Op = tcp::Action::StudioOp;
    auto op = a.studio;
    if (op != Op::Gallery && op != Op::Nav && a.mode != tcp::WorkMode::Active)
        return {"active_required"};
    if ((op == Op::GalleryPlace || op == Op::NavPublish || op == Op::Layered) &&
        !m_tcpConfig.projectWrites)
        return {"writes_disabled"};
    auto& t = AuthorTools();
    auto& c = t.recipe.collection();
    auto& p = a.points;
    std::ostringstream s;
    if (op == Op::Layered) {
        std::string err;
        if (!CreateLayeredMaterial(a.channelBit, a.term.data(), err))
            return {"material_failed"};
        s << "layered=1";
    } else if (op >= Op::Gallery && op <= Op::GalleryClose) {
        if (!t.indexed)
            RefreshGallery();
        if (op == Op::GalleryOpen || op == Op::GalleryPage) {
            if (op == Op::GalleryPage) {
                if (a.channelBit >= t.pages.size())
                    return {"bad_page"};
                t.page = int(a.channelBit);
            }
            t.persist = m_tcpConfig.projectWrites;
            QueueGalleryPage();
            t.persist = true;
            if (!t.message.empty())
                return {"gallery_failed"};
            m_prefabDocked = m_showViewportPanel = true;
            m_requestedPanel = "Viewport";
        } else if (op == Op::GalleryClose) {
            m_showGallery = false;
            if (m_galleryWorld) {
                m_prefabRequestClose = true;
                m_showPrefabWindow = false;
            }
        } else if (op == Op::GalleryFrame || op == Op::GalleryFrameAll) {
            if (!m_galleryWorld)
                return {"gallery_closed"};
            t.framing = op == Op::GalleryFrameAll ? Workshop::Frame::All : Workshop::Frame::Pick;
        } else if (op == Op::GalleryPick || op == Op::GalleryPlace) {
            if (!m_galleryWorld || a.channelBit >= t.roots.size() ||
                !t.available(int(a.channelBit)))
                return {"bad_bay"};
            t.pick = int(a.channelBit);
            if (op == Op::GalleryPlace && !PlaceGalleryAsset(t.pick))
                return {"placement_failed"};
        }
        s << "gallery=" << m_galleryWorld << " total=" << t.records.size()
          << " filtered=" << t.visible.size() << " page=" << t.page
          << " bays=" << (m_galleryWorld ? t.gallery.references.size() : 0)
          << " picked=" << (m_galleryWorld ? t.pick : -1);
        if (m_galleryWorld)
            s << " exclusive=" << m_prefabDocked << " distance=" << m_prefab.distance
              << " focus=" << m_prefab.focus.x << ',' << m_prefab.focus.y << ','
              << m_prefab.focus.z;
        if (m_galleryWorld && t.pick >= 0 && t.pick < int(t.gallery.references.size()))
            s << " guid=" << t.gallery.references[t.pick].guid;
    } else {
        if (op == Op::NavOpen)
            m_showNavigation = true;
        if (op == Op::NavBuild || op == Op::NavPublish) {
            if (!BuildNavigation(op == Op::NavPublish))
                return {"nav_build_failed"};
        }
        if (op == Op::NavCenter) {
            c.x = p[0];
            c.z = p[1];
        }
        if (op == Op::NavTerrain)
            c.terrain = p[0] != 0;
        if (op == Op::NavInclude || op == Op::NavBlock)
            NavSelection(op == Op::NavBlock);
        if (op == Op::NavAgent) {
            nav::Agent agent{t.recipe.profile().name, p[0], p[1], p[2], p[3]};
            if (!agent.valid())
                return {"invalid_agent"};
            t.recipe.profile() = agent;
        }
        if (op == Op::NavPortal || op == Op::NavBridge) {
            c.links.push_back({{p[0], p[1], p[2]}, {p[3], p[4], p[5]}, true, op == Op::NavBridge});
            if (!nav::valid(c)) {
                c.links.pop_back();
                return {"invalid_link"};
            }
        }
        s << "terrain=" << c.terrain << " x=" << c.x << " z=" << c.z
          << " sources=" << c.nodes.size() << " links=" << c.links.size()
          << " pages=" << t.bake.index.tiles.size() << " resident=" << t.window.resident()
          << " faces=" << t.window.mesh().triangles.size()
          << " stale=" << (t.baked != nav::save(t.recipe))
          << " dirty=" << (t.saved != nav::save(t.recipe));
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    result.data = tcp::StudioInfo{s.str()};
    return result;
}
} // namespace editor
