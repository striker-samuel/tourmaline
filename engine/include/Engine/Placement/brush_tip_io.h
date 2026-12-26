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
    using Image = std::shared_ptr<const Alpha>;
    Image previous, previousTexture;

    static void writeImage(std::ostream& out, const Image& image, Image& prior) {
        if (!image)
            out << '-';
        else if (prior == image)
            out << '=';
        else {
            constexpr char hex[] = "0123456789abcdef";
            for (auto v : image->pixels)
                out << hex[v >> 4] << hex[v & 15];
            prior = image;
        }
    }

    static bool readImage(const std::string& data, Image& dst, const Image& prior) {
        if (data == "=") {
            dst = prior;
            return bool(dst);
        }
        if (data == "-")
            return true;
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
        dst = image;
        return true;
    }

  public:
    std::string encode(const Tip& t) {
        std::ostringstream out;
        out << std::setprecision(9) << t.angle << ' ' << t.teeth << ' ' << t.width << ' '
            << t.invert << ' ' << t.follow << ' ';
        writeImage(out, t.alpha, previous);
        out << " v2 " << int(t.profile) << ' ' << t.focus << ' ' << int(t.stencil) << ' ' << t.depth
            << ' ' << t.imbed << ' ' << t.textureMeters << ' ' << t.textureMix << ' ';
        writeImage(out, t.texture, previousTexture);
        return out.str();
    }

    bool decode(const std::string& value, Tip& dst) {
        std::istringstream in(value);
        Tip t;
        std::string data, version, texture = "-";
        if (!(in >> t.angle >> t.teeth >> t.width >> t.invert >> t.follow >> data))
            return false;
        if (in >> version) {
            int profile, stencil;
            if (version != "v2" ||
                !(in >> profile >> t.focus >> stencil >> t.depth >> t.imbed >> t.textureMeters >>
                  t.textureMix >> texture) ||
                (in >> version) || profile < 0 || profile > int(Profile::Linear) || stencil < 0 ||
                stencil > int(Stencil::Chisel))
                return false;
            t.profile = Profile(profile);
            t.stencil = Stencil(stencil);
        }
        if (!readImage(data, t.alpha, previous) ||
            !readImage(texture, t.texture, previousTexture) || !t.valid())
            return false;
        // Never poison either reference on a truncated or malformed stamp.
        if (t.alpha)
            previous = t.alpha;
        if (t.texture)
            previousTexture = t.texture;
        dst = t;
        return true;
    }
};
} // namespace tour::brush
