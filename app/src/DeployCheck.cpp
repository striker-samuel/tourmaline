// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// The deployment validation gate (see DeployCheck.h). Runs BEFORE
// any graphics/window work: all launch paks prove themselves
// (existence + a valid image + the content-addressed NAME matching
// the actual bytes) and an engine shader source exists. A broken
// deployment fails loud + actionable; it never reaches app init.

#include "DeployCheck.h"

#include <filesystem>

#include <artifact_cache/artifact_cache.h> // HashFileBytes

#include <Engine/Asset/asset_plan.h>
#include <Engine/Asset/pak.h>
#include <Engine/Utils/shader_library.h>

namespace app {

namespace fs = std::filesystem;

bool ValidatePakFile(const std::string& pakPath, std::string& err) {
    err.clear();
    std::error_code ec;
    if (!fs::is_regular_file(fs::path(pakPath), ec)) {
        err = "pak missing from the deployment: '" + pakPath +
              "' — check the launch path or redeploy";
        return false;
    }
    const auto size = fs::file_size(pakPath, ec);
    if (ec || size == 0) {
        err = "pak unreadable or empty: '" + pakPath + "'";
        return false;
    }
    // Validate stored pages with one reusable page buffer. A multi-GB
    // terrain package must not require another full image at startup.
    {
        std::string openErr;
        auto reader = tour::PakReader::OpenFile(pakPath, openErr);
        if (!reader) {
            err = "pak failed its integrity check: '" + pakPath + "' (" + openErr +
                  ") — the file is corrupt or"
                  " truncated; redeploy it";
            return false;
        }
        std::string pageErr;
        if (!reader->VerifyAll(pageErr)) {
            err = "pak page corruption: '" + pakPath + "' (" + pageErr +
                  ") — the file is corrupt; redeploy it";
            return false;
        }
    }
    // The DEPLOYMENT CONTRACT: a content-addressed name carries the
    // fnv1a64 digest of the exact bytes the publish pass wrote — the
    // file under that name must still hash to it (a stale/wrong pak
    // parked under the expected name fails even though its own image
    // is internally valid).
    const std::string name = fs::path(pakPath).filename().generic_string();
    const std::string digest = tour::PakContentDigest(name);
    if (!digest.empty()) {
        const std::string actual = smvk::cache::HashFileBytes(pakPath, size);
        if (actual.empty()) {
            err = "could not read pak for content-address check: '" + pakPath + "'";
            return false;
        }
        if (actual != digest) {
            err = "content-address mismatch: '" + name + "' names digest " + digest +
                  " but the file hashes to " + actual +
                  " — a stale or wrong pak sits under the"
                  " expected name; redeploy the correct generation";
            return false;
        }
    }
    return true;
}

bool ValidateEngineShaderSource(std::string& err) {
    err.clear();
    tour::Init();
    if (tour::HasAnySource())
        return true;
    err = "no engine shader source: neither an engine-shaders.pak"
          " package nor a content/shaders/ dev tree exists next to the"
          " executable — the engine shader package is a MANDATORY"
          " runtime dependency (deploy it with the build's host setup)";
    return false;
}

} // namespace app
