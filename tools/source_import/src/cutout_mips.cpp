// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <source_import/cutout_mips.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace tour {
namespace {
struct Tap {
    uint32_t a, b;
    float f;
};

std::vector<Tap> Taps(uint32_t src, uint32_t dst) {
    std::vector<Tap> result(dst);
    for (uint32_t i = 0; i < dst; ++i) {
        const double x = std::clamp((i + .5) * src / dst - .5, 0., double(src - 1));
        const auto a = uint32_t(x);
        result[i] = {a, std::min(src - 1, a + 1), float(x - a)};
    }
    return result;
}

// Keep sub-byte precision. A histogram of the mip texels alone misses
// stems whose peaks fall below the cutoff between neighbouring texels.
constexpr int Bins = 4096;
using Histogram = std::array<uint32_t, Bins>;

struct Tile {
    uint8_t* alpha;
    uint32_t stride, w, h;

    template <class Fn> void Visit(Fn f) const {
        for (uint32_t j = 0; j < h; ++j)
            for (uint32_t i = 0; i < w; ++i)
                f(alpha[j * stride + i * 4]);
    }

    double Measure(const std::vector<Tap>& xs,
                   const std::vector<Tap>& ys,
                   float cutoff,
                   Histogram* hist = nullptr) const {
        uint64_t covered = 0;
        for (const auto& y : ys) {
            const auto* lo = alpha + y.a * stride;
            const auto* hi = alpha + y.b * stride;
            for (const auto& x : xs) {
                const float a = lo[4 * x.a] + x.f * (lo[4 * x.b] - lo[4 * x.a]);
                const float b = hi[4 * x.a] + x.f * (hi[4 * x.b] - hi[4 * x.a]);
                const float v = a + y.f * (b - a);
                if (hist)
                    ++(*hist)[size_t(v * ((Bins - 1) / 255.f) + .5f)];
                covered += v >= cutoff;
            }
        }
        return double(covered) / (xs.size() * ys.size());
    }

    double Fit(const std::vector<Tap>& xs,
               const std::vector<Tap>& ys,
               float cutoff,
               double target,
               CutoutMipSample& sample) const {
        Histogram hist{};
        const double before = Measure(xs, ys, cutoff, &hist);
        sample.target = target;
        sample.before = sample.after = before;
        if (before == target)
            return 1.;
        const auto want = std::llround(target * xs.size() * ys.size());
        int64_t count = 0;
        int bin = Bins - 1;
        for (; bin > 0; --bin) {
            count += hist[bin];
            if (count >= want)
                break;
        }
        // No nonzero texel survives an arbitrarily small footprint. Do
        // not blow zero or a constant tail up into a solid rectangle.
        if (!bin)
            return 1.;
        const double pivot = bin * (255. / (Bins - 1));
        double scale = want ? cutoff / pivot : 0.;
        // A uniform level has only two cutout areas. Land just to the
        // appropriate side of the threshold for trilinear transitions.
        const bool uniform = hist[bin] == xs.size() * ys.size();
        if (uniform && want)
            scale = (std::ceil(cutoff) - (target < .5 ? 1 : 0)) / pivot;
        std::vector<uint8_t> original;
        original.reserve(size_t(w) * h);
        Visit([&](uint8_t v) { original.push_back(v); });
        auto apply = [&](double gain) {
            size_t i = 0;
            Visit(
                [&](uint8_t& v) { v = uint8_t(std::min(255., std::round(original[i++] * gain))); });
        };
        apply(scale);
        double after = Measure(xs, ys, cutoff);
        // Flat regions are common in tiny mips. Quantising a pivot to
        // 127 instead of 128 can lose an entire plateau. For significant
        // ties test the adjacent byte, always from the unmodified level.
        if (want && !uniform && hist[bin] * 100ull >= xs.size() * ys.size() && after != target) {
            const double other = (std::ceil(cutoff) - (after > target ? 1 : 0)) / pivot;
            apply(other);
            const double alternative = Measure(xs, ys, cutoff);
            if (std::abs(alternative - target) < std::abs(after - target)) {
                scale = other;
                after = alternative;
            } else {
                apply(scale);
            }
        }
        // Saturation and rounding can change the order around the pivot.
        // Keep the unadjusted level if the byte result was already closer.
        if (std::abs(after - target) > std::abs(before - target) || (!uniform && after == before)) {
            apply(1.);
            return 1.;
        }
        sample.after = after;
        return scale;
    }
};
} // namespace

bool CorrectCutoutMips(std::vector<std::vector<uint8_t>>& mips,
                       uint32_t width,
                       uint32_t height,
                       const CutoutMipSettings& cfg,
                       std::string& error) {
    if (mips.empty() || !width || !height || !cfg.columns || !cfg.rows || width % cfg.columns ||
        height % cfg.rows || !(cfg.cutoff > 0.f && cfg.cutoff < 1.f) || cfg.sampleSize == 0 ||
        cfg.sampleSize > 8192 || uint64_t(cfg.columns) * cfg.rows > CutoutMipSettings::MaxCells ||
        uint64_t(width) * height > UINT32_MAX / 4 ||
        mips.front().size() != size_t(width) * height * 4) {
        error = "Expected an RGBA8 image with a matching grid of up to 65536 cells, "
                "cutoff in (0,1) and sample size in [1,8192]";
        return false;
    }
    if (cfg.report)
        cfg.report->clear();
    if (!cfg.minCellSize)
        return true;
    const float cutoff = 255.f * cfg.cutoff;
    const auto columns = cfg.columns, rows = cfg.rows;
    const auto longest = std::max(width, height);
    const auto samples = [&](uint32_t extent) {
        return std::max(1u, uint32_t(std::llround(double(extent) * cfg.sampleSize / longest)));
    };
    const auto sw = samples(width / columns), sh = samples(height / rows);
    std::vector<double> target(size_t(columns) * rows);
    for (size_t level = 0; level < mips.size(); ++level) {
        // Once an atlas cell shares a texel with a different plant it no
        // longer has independent coverage. Leave the regular tail intact.
        const uint32_t w = width / columns, h = height / rows;
        if (width % columns || height % rows || std::min(w, h) < cfg.minCellSize)
            break;
        if (mips[level].size() != size_t(width) * height * 4) {
            error = "Malformed RGBA8 mip chain";
            return false;
        }
        const auto xs = Taps(w, sw), ys = Taps(h, sh);
        for (uint32_t j = 0; j < rows; ++j) {
            for (uint32_t i = 0; i < columns; ++i) {
                Tile tile{
                    mips[level].data() + (size_t(j) * h * width + i * w) * 4 + 3, 4 * width, w, h};
                auto& reference = target[j * columns + i];
                if (!level) {
                    size_t covered = 0;
                    tile.Visit([&](uint8_t v) { covered += v >= cutoff; });
                    reference = double(covered) / (size_t(w) * h);
                    continue;
                }
                CutoutMipSample sample{uint32_t(level), i, j, w, h, 0., 0., 0., 1.};
                sample.scale = tile.Fit(xs, ys, cutoff, reference, sample);
                if (cfg.report)
                    cfg.report->push_back(sample);
            }
        }
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }
    return true;
}
} // namespace tour
