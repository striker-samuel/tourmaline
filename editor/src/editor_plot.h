// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#ifdef _WIN32
#include "editor_property_form.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace editor::native {
// Small CPU previews for wire shapes and atlas bounds. A preview is shown
// by the Windows property page and owns no graphics device resources.
class Plot {
    int w, h;
    uint64_t revision = 0;
    std::vector<uint32_t> rgba;
    void Dot(int x, int y, uint32_t color) {
        if (x >= 0 && y >= 0 && x < w && y < h) {
            rgba[y * w + x] = color;
            revision = (revision ^ (uint64_t(y * w + x) << 32 | color)) * 1099511628211ULL;
        }
    }

  public:
    Plot(int width, int height) : w(width), h(height), rgba(size_t(w) * h, 0xff221c19u) {}
    template <class P> void AddLine(P a, P b, uint32_t color, float = 1) {
        float dx = b.x - a.x, dy = b.y - a.y;
        float length = std::max(std::abs(dx), std::abs(dy));
        if (!std::isfinite(length) || length > 2 * (w + h) || !std::isfinite(a.x) ||
            !std::isfinite(a.y) || std::abs(a.x) > 4 * w || std::abs(a.y) > 4 * h)
            return;
        int n = std::max(1, int(std::ceil(length)));
        for (int i = 0; i <= n; ++i) {
            float t = float(i) / n;
            Dot(int(a.x + t * dx), int(a.y + t * dy), color);
        }
    }
    template <class P> void AddCircleFilled(P center, float radius, uint32_t color) {
        if (!(center.x >= 0 && center.x < w && center.y >= 0 && center.y < h))
            return;
        for (int y = -int(radius); y <= int(radius); ++y)
            for (int x = -int(radius); x <= int(radius); ++x)
                if (float(x * x + y * y) <= radius * radius)
                    Dot(int(center.x) + x, int(center.y) + y, color);
    }
    template <class P> void AddRect(P a, P b, uint32_t color) {
        P top{b.x, a.y}, bottom{a.x, b.y};
        AddLine(a, top, color);
        AddLine(top, b, color);
        AddLine(b, bottom, color);
        AddLine(bottom, a, color);
    }
    void Present(const char* key) {
        PropertyForm::Current()->Image(
            key, reinterpret_cast<const uint8_t*>(rgba.data()), w, h, h, revision);
    }
};
} // namespace editor::native
#endif
