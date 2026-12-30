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
    // Failure injection stays on the calling thread, including nested
    // writes to the project registry. Normal callers never set this hook.
    enum class Step { Close, Install };
    using Fault = std::error_code (*)(Step, const std::filesystem::path&);
    inline static thread_local Fault testFault = nullptr;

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
        Discard();
    }

    // A failed rollback needs the closed backup to survive this object's lifetime.
    void KeepForRecovery() {
        if (!file_ && !failed_)
            owned_ = false;
    }

    std::error_code Discard() {
        std::error_code ec;
        Close();
        if (owned_) {
            std::filesystem::remove(temp_, ec);
            if (!ec)
                owned_ = false;
        }
        return ec;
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
        failed_ = failed_ || !clean || !closed || (testFault && testFault(Step::Close, target_));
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
        if (testFault && (ec = testFault(Step::Install, target_)))
            return false;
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

    bool WriteAndPublish(const void* bytes, size_t count, std::string& err) {
        err.clear();
        std::error_code ec;
        const char* action = "stage";
        if (Write(bytes, count)) {
            action = "close";
            if (Close()) {
                action = "install";
                if (Publish(true, ec))
                    return true;
            }
        }
        err = std::string("Cannot ") + action + " '" + target_.generic_string() + "'";
        if (ec)
            err += ": " + ec.message();
        if (const auto cleanup = Discard())
            err += ". Cleanup failed for '" + temp_.generic_string() + "': " + cleanup.message();
        return false;
    }

  private:
    std::filesystem::path target_, temp_;
    std::FILE* file_ = nullptr;
    bool owned_ = false;
    bool failed_ = false;
};

} // namespace tour::io
