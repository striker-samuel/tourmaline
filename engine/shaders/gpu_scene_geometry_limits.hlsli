// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Mirror tour::gpu_scene::kMaxRasterDrawGroups. Transient aliases and
// persistent geometry slots are 32-bit indices. The 65,535 dispatch-group
// limit does not constrain either table. Check actual counts at each load.
#define GS_MAX_GEO 524288u
