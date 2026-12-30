// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "world_repository.h"

namespace tour::authoring::ipc {
std::unique_ptr<Repository> Connect(std::string name, WorkspaceInfo info, std::string credential);
void Serve(const std::string& name, Ledger& ledger, const std::string& registry);
} // namespace tour::authoring::ipc
