// SPDX-License-Identifier: MIT
#include "session.h"
#include "edit_history.h"
#include <Engine/Scene/scene.h>
#include <project_pipeline/project.h>
#include <source_import/tour_world.h>
#include <stdexcept>

namespace editor {
namespace fs = std::filesystem;

Session::Session(const fs::path& project, const fs::path& input) {
    std::string error;
    auto opened = smvk::project::Project::Open(project.generic_string(), error);
    if (!opened.Valid())
        throw std::runtime_error(error);
    root_ = opened.root;
    const auto path = fs::canonical(root_ / input);
    if (path.extension() != ".tour" || opened.RelativeTo(path.generic_string()).empty())
        throw std::runtime_error("Expected a source .tour inside the project");
    std::vector<std::string> warnings;
    if (!tour::LoadTour(path.generic_string(), doc_, error, &warnings))
        throw std::runtime_error(error);
    if (!warnings.empty())
        throw std::runtime_error("Unsafe to rewrite a partially loaded scene: " + warnings.front());
    baseline_ = doc_.commands.size();
    Replay();
}

void Session::Replay() {
    doc_.commands.resize(baseline_);
    doc_.commands.insert(doc_.commands.end(), edits_.begin(), edits_.begin() + cursor_);
    tourworld::BuildOptions options;
    options.contentDir = root_.generic_string();
    options.importTextureAssets = options.importMaterialAssets = true;
    std::vector<std::string> warnings;
    std::string error;
    auto built = tourworld::BuildWorldFromDoc(doc_, options, warnings, error);
    if (!built)
        throw std::runtime_error("Scene replay failed: " + error);
    if (built->refsApplied < built->refsTopLevel || !warnings.empty())
        throw std::runtime_error(warnings.empty() ? "Unresolved scene reference" : warnings.front());
    built->world->ResolveAndFixup_pages();
    world_ = std::move(built->world);
}

uint32_t Session::Find(const std::string& uuid) const {
    const auto& scene = world_->m_hierarchy;
    if (uuid.size() != 32 || uuid.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        throw std::runtime_error("Expected a 32-digit hexadecimal UUID");
    for (uint32_t n = 0; n < scene.hierarchy.size(); ++n)
        if (tour::IsNodeAlive(scene, n) && tour::GetNodeUuid(scene, n) == uuid)
            return n;
    throw std::runtime_error("No live node with UUID " + uuid);
}

void Session::Rename(const std::string& uuid, const std::string& name) {
    if (name.empty() || name.find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("Invalid node name");
    tour::Command cmd;
    cmd.verb = tour::Verb::Rename;
    cmd.node = Find(uuid);
    cmd.uuid = uuid;
    cmd.text = name;
    AppendEdit(edits_, cursor_, std::move(cmd));
    Replay();
    if (tour::getNodeName(world_->m_hierarchy, Find(uuid)) != name)
        throw std::runtime_error("Rename did not survive replay");
}

void Session::Parent(const std::string& uuid, const std::string& parentUuid) {
    tour::Command cmd;
    cmd.verb = tour::Verb::Parent;
    cmd.node = Find(uuid);
    cmd.uuid = uuid;
    cmd.parentRef = parentUuid;
    cmd.node2 = Find(parentUuid);
    const auto& hierarchy = world_->m_hierarchy.hierarchy;
    for (int n = int(cmd.node2); n >= 0; n = hierarchy[n].parent)
        if (uint32_t(n) == cmd.node)
            throw std::runtime_error("Parent cycle");
    AppendEdit(edits_, cursor_, std::move(cmd));
    Replay();
    if (world_->m_hierarchy.hierarchy[Find(uuid)].parent != int(Find(parentUuid)))
        throw std::runtime_error("Parent did not survive replay");
}

void Session::Undo() {
    if (!cursor_)
        throw std::runtime_error("No batch edit to undo");
    --cursor_;
    Replay();
}

void Session::Redo() {
    if (cursor_ == edits_.size())
        throw std::runtime_error("No batch edit to redo");
    ++cursor_;
    Replay();
}

void Session::SaveCopy(const fs::path& output) const {
    const auto target = root_ / output;
    const auto relative = fs::relative(target, root_);
    if (output.is_absolute() || relative.empty() || relative.is_absolute() ||
        *relative.begin() == ".." || target.extension() != ".tour" || fs::exists(target))
        throw std::runtime_error("Choose a new .tour output file inside the project");
    const auto temp = target.parent_path() / (tour::GenerateUuid() + ".tour");
    try {
        std::string error;
        if (!tour::SaveTour(temp.generic_string(), doc_, error, tour::HeightEncoding::Individual,
                            target.filename().string()))
            throw std::runtime_error(error);
        Session verified(root_, temp);
        fs::create_hard_link(temp, target);
    } catch (...) {
        std::error_code ec;
        fs::remove(temp, ec);
        throw;
    }
    std::error_code ec;
    fs::remove(temp, ec);
}
} // namespace editor
