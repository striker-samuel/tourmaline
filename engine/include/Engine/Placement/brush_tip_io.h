// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/brush_tip.h>
#include <iomanip>
#include <sstream>
#include <string>

namespace tour::brush {

// One stream per ordered command list. Only the first use of an image
// needs the pixels, even as the angle changes on every subsequent dab.
// Presets each use an independent stream, so they are self-contained.
class TipStream {
    std::shared_ptr<const Alpha> previous;

  public:
    std::string encode(const Tip& t) {
        std::ostringstream out;
        out << std::setprecision(9) << t.angle << ' ' << t.teeth << ' ' << t.width << ' '
            << t.invert << ' ' << t.follow << ' ';
        if (!t.alpha)
            out << '-';
        else if (previous == t.alpha)
            out << '=';
        else {
            constexpr char hex[] = "0123456789abcdef";
            for (auto v : t.alpha->pixels)
                out << hex[v >> 4] << hex[v & 15];
            previous = t.alpha;
        }
        return out.str();
    }

    bool decode(const std::string& value, Tip& dst) {
        std::istringstream in(value);
        Tip t;
        std::string data, extra;
        if (!(in >> t.angle >> t.teeth >> t.width >> t.invert >> t.follow >> data) || !t.valid() ||
            (in >> extra))
            return false;
        if (data == "=") {
            if (!previous)
                return false;
            t.alpha = previous;
        } else if (data != "-") {
            if (data.size() != 2 * Alpha::side * Alpha::side)
                return false;
            const auto nibble = [](char ch) {
                if (ch >= '0' && ch <= '9')
                    return ch - '0';
                return ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
            };
            auto image = std::make_shared<Alpha>();
            for (size_t i = 0; i < image->pixels.size(); ++i) {
                int hi = nibble(data[2 * i]), lo = nibble(data[2 * i + 1]);
                if (hi < 0 || lo < 0)
                    return false;
                image->pixels[i] = uint8_t(hi * 16 + lo);
            }
            t.alpha = previous = image;
        }
        dst = t;
        return true;
    }
};
} // namespace tour::brush
