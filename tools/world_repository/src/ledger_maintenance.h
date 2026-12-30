// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <string>

namespace tour::authoring {
enum class LedgerTask { Verify, Backup, Restore };
// Local WorldPages operations. The returned report contains no credentials.
std::string MaintainLedger(const std::string& path,
                           const std::string& destination,
                           const std::string& workspace,
                           LedgerTask task);
} // namespace tour::authoring
