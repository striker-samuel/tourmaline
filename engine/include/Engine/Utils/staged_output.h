// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

namespace tour::io {

// Stage beside the destination so replacement stays on one filesystem.
// Exclusive creation prevents concurrent writers from sharing a scratch file.
class StagedOutput {
  public:
    explicit StagedOutput(const std::filesystem::path& target) : target_(target) {
        namespace fs = std::filesystem;
        if (target.empty() || target.filename().empty())
            return;
        std::error_code ec;
        const auto status = fs::symlink_status(target, ec);
        if (status.type() != fs::file_type::not_found && !fs::is_regular_file(status))
            return;
        static std::atomic<unsigned long long> serial{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 16; ++attempt) {
            temp_ = target;
            temp_ += ".tmp-" + std::to_string(stamp) + "-" + std::to_string(serial++);
#ifdef _WIN32
            file_ = _wfopen(temp_.c_str(), L"wbx");
#else
            file_ = std::fopen(temp_.c_str(), "wbx");
#endif
            if (file_) {
                owned_ = true;
                return;
            }
        }
    }

    StagedOutput(const StagedOutput&) = delete;
    StagedOutput& operator=(const StagedOutput&) = delete;

    ~StagedOutput() {
        if (file_)
            std::fclose(file_);
        if (owned_) {
            std::error_code ec;
            std::filesystem::remove(temp_, ec);
        }
    }

    std::FILE* File() const {
        return file_;
    }
    const std::filesystem::path& Path() const {
        return temp_;
    }

    bool Write(const void* data, size_t size) {
        if (!file_ || (size && std::fwrite(data, 1, size, file_) != size)) {
            failed_ = true;
            return false;
        }
        return true;
    }

    bool Close() {
        if (!file_)
            return owned_ && !failed_;
        const bool clean = std::ferror(file_) == 0;
        const bool closed = std::fclose(file_) == 0;
        file_ = nullptr;
        failed_ = failed_ || !clean || !closed;
        return !failed_;
    }

    bool Publish(bool replace = true) {
        std::error_code ec;
        return Publish(replace, ec);
    }

    bool Publish(bool replace, std::error_code& ec) {
        if (!Close()) {
            ec = std::make_error_code(std::errc::io_error);
            return false;
        }
        if (replace) {
            std::filesystem::rename(temp_, target_, ec);
            if (!ec)
                owned_ = false;
        } else {
            // A hard link creates the name only if absent. The destructor
            // removes our staging name after a successful publication.
            std::filesystem::create_hard_link(temp_, target_, ec);
        }
        return !ec;
    }

  private:
    std::filesystem::path target_, temp_;
    std::FILE* file_ = nullptr;
    bool owned_ = false;
    bool failed_ = false;
};

} // namespace tour::io
