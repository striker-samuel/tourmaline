// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Utils/staged_output.h>
#include <array>
#include <fstream>
#include <memory>
#include <vector>

namespace tour::io {

// Undo a group of local file replacements on reported I/O errors. The caller
// serializes writers and publishes its index/manifest last. Readers can
// observe intermediate files. This is not a crash recovery journal.
class FileUpdate {
  public:
    using Path = std::filesystem::path;
    enum class Step { Move, Copy, Restore };
    using Fault = std::error_code (*)(Step, const Path&);
    inline static thread_local Fault testFault = nullptr;

    explicit FileUpdate(std::string& err) : err_(err) {}
    FileUpdate(const FileUpdate&) = delete;
    FileUpdate& operator=(const FileUpdate&) = delete;

    ~FileUpdate() {
        for (auto it = changes_.rbegin(); it != changes_.rend(); ++it) {
            if (!it->installed)
                continue;
            std::error_code ec = Check(Step::Restore, it->target);
            if (!ec) {
                if (it->backup)
                    it->backup->Publish(true, ec);
                else
                    std::filesystem::remove(it->target, ec);
            }
            if (ec) {
                if (it->backup)
                    it->backup->KeepForRecovery();
                err_ +=
                    ". Rollback failed for '" + it->target.generic_string() + "': " + ec.message();
                if (it->backup)
                    err_ += ". Recover from '" + it->backup->Path().generic_string() + "'";
                else
                    err_ += ". Remove the newly installed file before retrying";
            }
        }
    }

    void Commit() {
        changes_.clear();
    }

    bool Write(const Path& target, const void* bytes, size_t count) {
        if (!Protect(target) || !StagedOutput(target).WriteAndPublish(bytes, count, err_))
            return false;
        changes_.back().installed = true;
        return true;
    }

    bool Install(const Path& source, const Path& target) {
        if (!Protect(target))
            return false;
        auto ec = Check(Step::Move, target);
        if (!ec)
            std::filesystem::rename(source, target, ec);
        if (ec) {
            // Cross-device staging still installs via one sibling rename.
            StagedOutput local(target);
            ec = Check(Step::Copy, target);
            if (ec || !Copy(source, local) || !local.Publish(true, ec)) {
                err_ = "Cannot install '" + target.generic_string() + "'";
                if (ec)
                    err_ += ": " + ec.message();
                return false;
            }
        }
        changes_.back().installed = true;
        return true;
    }

    bool Remove(const Path& target) {
        if (!Protect(target))
            return false;
        if (!changes_.back().backup)
            return true;
        std::error_code ec;
        if (!std::filesystem::remove(target, ec)) {
            err_ = "Cannot retire '" + target.generic_string() + "': " + ec.message();
            return false;
        }
        changes_.back().installed = true;
        return true;
    }

  private:
    struct Change {
        Path target;
        std::unique_ptr<StagedOutput> backup;
        bool installed = false;
    };
    std::string& err_;
    std::vector<Change> changes_;

    static std::error_code Check(Step step, const Path& target) {
        return testFault ? testFault(step, target) : std::error_code{};
    }

    static bool Copy(const Path& source, StagedOutput& dest) {
        std::ifstream in(source, std::ios::binary);
        if (!in)
            return false;
        std::array<char, 65536> bytes;
        do {
            in.read(bytes.data(), bytes.size());
            if (!dest.Write(bytes.data(), size_t(in.gcount())))
                return false;
        } while (in);
        return in.eof() && !in.bad() && dest.Close();
    }

    bool Protect(const Path& target) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto status = fs::symlink_status(target, ec);
        auto& row = changes_.emplace_back();
        row.target = target;
        if (status.type() == fs::file_type::not_found)
            return true;
        if (!ec && fs::is_regular_file(status)) {
            row.backup = std::make_unique<StagedOutput>(target);
            if (Copy(target, *row.backup))
                return true;
        }
        err_ = "Cannot back up '" + target.generic_string() + "'";
        if (ec)
            err_ += ": " + ec.message();
        return false;
    }
};
} // namespace tour::io
