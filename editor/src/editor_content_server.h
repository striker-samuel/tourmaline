// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Authoring source change service. Unlike the runtime ContentRegistry
// (cooked content providers), this owns the editor's native OS watcher,
// project ignore policy, event classification and overflow recovery.
// All actual world/texture mutations remain on EditorApp's update boundary.
#include "editor_animation_cues.h"
#include "editor_asset_updates.h"
#include "editor_watch_routes.h"
#include <Engine/Utils/file_watcher.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace editor {

class EditorContentServer {
  public:
    struct Change {
        std::string path;
        smvk::FileWatcher::Event event = smvk::FileWatcher::Event::Modified;
        WatchRoute route = WatchRoute::Other;
        uint64_t version{};
    };
    struct Batch {
        std::vector<Change> changes;
        bool recoveredOverflow = false;
        std::string warning;
    };

    [[nodiscard]] bool Start(const std::string& projectRoot, std::string& err) {
        Stop(); // Project switches must never leak old-root events.
        err.clear();
        if (projectRoot.empty()) {
            err = "no project root";
            return false;
        }
        auto watcher = std::make_unique<smvk::FileWatcher>();
        auto policy = smvk::FileWatcher::Policy::ProjectDefault();
        std::error_code ec;
        policy.filterRoot =
            std::filesystem::absolute(projectRoot, ec).lexically_normal().generic_string();
        if (ec) {
            err = ec.message();
            return false;
        }
        for (const char* dir : {"artifacts", "gi"})
            policy.ignoredDirNames.emplace_back(dir);
        // Editor-only authoring link metadata cannot trigger a source
        // reimport or a self-induced watcher feedback loop.
        policy.ignoredExtensions.emplace_back(".dccsource");
        // Standalone authored clips now use .anim too. Manifest-derived
        // siblings have no individual sidecar and are filtered below.
        std::erase(policy.ignoredExtensions, ".anim");
        if (!watcher->Start(policy, err) || !watcher->AddDirectory(projectRoot, err))
            return false;
        // Establish the baseline once; later reconciliation is reserved
        // for lost OS events, never a per-frame filesystem scan.
        (void)watcher->Reconcile(err);
        if (!err.empty())
            return false;
        m_watcher = std::move(watcher);
        return true;
    }

    void Stop() {
        m_watcher.reset();
        m_pending = {}; // Join and discard revisions from the previous project.
    }
    [[nodiscard]] bool Running() const {
        return m_watcher && m_watcher->Running();
    }

    // Last event for a path wins if OS events and reconciliation overlap.
    // A removal must not probe for a now-vanished sidecar.
    [[nodiscard]] static std::vector<Change> RouteChanges(
        const std::vector<smvk::FileWatcher::Change>& raw) {
        std::map<std::string, smvk::FileWatcher::Change> latest;
        for (const auto& change : raw)
            latest[change.path] = change;
        std::vector<Change> result;
        result.reserve(latest.size());
        for (const auto& [path, change] : latest) {
            auto route = change.event == smvk::FileWatcher::Event::Removed
                             ? WatchRoute::Removed
                             : ClassifyWatchedChange(std::filesystem::path(path));
            if (route == WatchRoute::AnimationSource) {
                std::error_code ec;
                if (!std::filesystem::is_regular_file(path + ".meta", ec))
                    continue;
            }
            result.push_back({path, change.event, route});
        }
        return result;
    }

    // Main thread only, before frame recording. The native watcher
    // handles settle/debounce; only overflow incurs a stat reconcile.
    [[nodiscard]] Batch Poll(int settleMs = 150) {
        Batch batch;
        if (!Running())
            return batch;
        if (m_pending.valid()) {
            if (m_pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                return m_pending.get();
            return batch;
        }
        auto changes = m_watcher->Poll(settleMs);
        if (m_watcher->Overflowed()) {
            std::string err;
            auto recovered = m_watcher->Reconcile(err);
            if (!err.empty())
                batch.warning = "content watcher reconcile failed: " + err;
            else {
                batch.recoveredOverflow = true;
                changes.insert(changes.end(), recovered.begin(), recovered.end());
            }
        }
        batch.changes = RouteChanges(changes);
        // Keep the sidecar reconciliation and source notifications ordered.
        // The native watcher continues collecting events while this batch is
        // fingerprinted. No database or editor access on the worker.
        auto needsRevision = [](const Change& change) {
            return change.route == WatchRoute::TourDoc ||
                   change.route == WatchRoute::AnimationSource ||
                   change.route == WatchRoute::GraphSource;
        };
        if (std::none_of(batch.changes.begin(), batch.changes.end(), needsRevision))
            return batch;
        m_pending =
            std::async(std::launch::async, [batch = std::move(batch), needsRevision]() mutable {
                std::string bytes;
                for (auto& change : batch.changes)
                    if (needsRevision(change) &&
                        ReadCueSource(change.path, bytes, 16u * 1024u * 1024u))
                        change.version = AssetUpdates::revision(bytes);
                return std::move(batch);
            });
        return {};
    }

  private:
    std::future<Batch> m_pending;
    std::unique_ptr<smvk::FileWatcher> m_watcher;
};

} // namespace editor
