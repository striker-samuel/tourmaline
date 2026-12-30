// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <sqlite3.h>

namespace inspection {
void Check(sqlite3* db, int rc);
// One query on a private connection populated only by the caller.
void Query(sqlite3* db, const char* sql);
}
