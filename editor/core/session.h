// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/App/world.h>
#include <Engine/Asset/tour.h>
#include <filesystem>

namespace editor {
// Batch edits are a separate undo group over an immutable saved document.
// Reconstructing from the baseline also validates the exact commands a cook will see.
class Session {
  public:
    Session(const std::filesystem::path& project, const std::filesystem::path& input);
    void Rename(const std::string& uuid, const std::string& name);
    void Parent(const std::string& uuid, const std::string& parentUuid);
    void Undo();
    void Redo();
    void SaveCopy(const std::filesystem::path& output) const;
    tour::World& world() const { return *world_; }
    const tour::Doc& document() const { return doc_; }
    const std::filesystem::path& root() const { return root_; }

  private:
    void Replay();
    uint32_t Find(const std::string& uuid) const;
    std::filesystem::path root_;
    tour::Doc doc_;
    size_t baseline_ = 0, cursor_ = 0;
    std::vector<tour::Command> edits_;
    std::unique_ptr<tour::World> world_;
};
void BakeCookie(const Session& session, const std::string& light);
} // namespace editor
