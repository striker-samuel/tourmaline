// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "Host.h"
#include <utility>

int main(int argc, const char* argv[]) {
    app::PakAppConfig cfg;
    int exitCode = 0;
    if (!app::ParsePakAppArgs(argc, argv, cfg.cli, exitCode))
        return exitCode;
    cfg.run = tour::RunConfig::Parse();
    cfg.run.Log();
    tour::RunConfig::WarnUnknown();
    app::InitializeViewer(cfg);
    return app::RunPakApp(std::move(cfg));
}
