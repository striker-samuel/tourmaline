// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "world_repository_ipc.h"
#include <functional>

namespace tour::authoring::ipc {
using Handler = std::function<std::string(const std::string&)>;
void Listen(const std::string& name, const Handler& handle);
std::string Call(const std::string& name, const std::string& request);
} // namespace tour::authoring::ipc
