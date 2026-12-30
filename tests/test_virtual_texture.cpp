// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Renderer/virtual_texture.h>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <vector>

namespace {
using namespace tour::vt;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::cerr << __LINE__ << ": " #x "\n";                                                 \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

void LayoutTests() {
    CHECK(!Layout(0, 1).PageCount());
    CHECK(!Layout(65537, 1).PageCount());
    CHECK(!Cache::Create(Layout(1, 1), 1, 0));
    CHECK(!Cache::Create(Layout(1, 1), 0, 1));
    Layout largest(65536, 65536);
    CHECK(largest.PageCount() == 349525 && largest.LastMip() == 9);
    CHECK(largest.Locate(1, 1, 0).page == 262143);
    CHECK(largest.Locate(0, 0, 100).page == largest.Root());
    CHECK(largest.Locate(std::numeric_limits<float>::quiet_NaN(), 0, 0).page == Missing);
    Layout thin(1, 257);
    CHECK(thin.PageCount() == 4 && thin.Locate(1, 1, 1).page == 3);
    Page page;
    CHECK(!thin.Decode(4, page));
    CHECK(thin.Decode(2, page) && page.y == 2 && page.x == 0 && page.mip == 0);
    uint32_t pixel = 17;
    std::vector<uint32_t> dst(Pitch * Pitch);
    Layout tiny(1, 1);
    CHECK(!tiny.Extract(0, &pixel, 0, dst.data(), dst.size()));
    CHECK(!tiny.Extract(0, &pixel, 1, dst.data(), dst.size() - 1));
    CHECK(tiny.Extract(0, &pixel, 1, dst.data(), dst.size()));
    for (auto v : dst)
        CHECK(v == pixel);
}

float Bilinear(const float* pixels, int width, int height, float u, float v) {
    float x = std::clamp(u * float(width) - .5f, 0.f, float(width - 1));
    float y = std::clamp(v * float(height) - .5f, 0.f, float(height - 1));
    int x0 = int(x), y0 = int(y);
    auto row = [&](int j) {
        const float* p = pixels + j * width;
        return std::lerp(p[x0], p[std::min(width - 1, x0 + 1)], x - float(x0));
    };
    return std::lerp(row(y0), row(std::min(height - 1, y0 + 1)), y - float(y0));
}

// Exercise the whole path from sparse feedback through layer writes to
// filtered sampling. Use a high-frequency signal so a duplicated gutter
// or a half-texel shift cannot hide in a smooth gradient.
void ImageTests() {
    Layout layout(513, 257);
    CHECK(layout.PageCount() == 18);
    auto cache = Cache::Create(layout, 42, layout.PageCount());
    std::vector<std::vector<float>> mips;
    for (unsigned m = 0; m <= layout.LastMip(); ++m) {
        auto& pixels = mips.emplace_back((513u >> m) * (257u >> m));
        for (size_t i = 0; i < pixels.size(); ++i)
            pixels[i] = float((i * 73 + i / 7 + m * 59) % 101) / 100.f;
    }
    std::vector<float> atlas(layout.PageCount() * Pitch * Pitch);
    auto upload = [&](Ticket t) {
        Page page;
        CHECK(layout.Decode(t.page, page));
        const auto& src = mips[page.mip];
        CHECK(layout.Extract(
            t.page, src.data(), src.size(), atlas.data() + t.layer * Pitch * Pitch, Pitch * Pitch));
        CHECK(cache->Finish(t, true));
    };
    Ticket tickets[3];
    uint32_t bits = UINT32_MAX;
    CHECK(cache->Plan(42, &bits, 1, 0, tickets, 3).issued == 1);
    upload(tickets[0]);
    CHECK(cache->Resolve(1, 1, 0).page == layout.Root());
    CHECK(cache->Plan(42, &bits, 1, 0, tickets, 2).issued == 2);
    upload(tickets[1]);
    upload(tickets[0]);
    CHECK(cache->Resolve(1, 1, 0).page == 16);
    for (;;) {
        auto stats = cache->Plan(42, &bits, 1, 0, tickets, 3);
        CHECK(stats.misses + stats.hits == 18 && stats.issued <= 3);
        if (!stats.issued) {
            CHECK(stats.hits == 18);
            break;
        }
        for (uint32_t i = 0; i < stats.issued; ++i)
            upload(tickets[i]);
    }
    size_t samples = 0;
    for (uint32_t m = 0; m <= layout.LastMip(); ++m) {
        int w = 513 >> m, h = 257 >> m;
        for (int j = -1; j <= 2 * h + 1; ++j)
            for (int i = -1; i <= 2 * w + 1; ++i) {
                float u = float(i) * .5f / float(w), v = float(j) * .5f / float(h);
                auto a = cache->Resolve(u, v, m);
                CHECK(a.layer < layout.PageCount());
                float got =
                    Bilinear(atlas.data() + a.layer * Pitch * Pitch, Pitch, Pitch, a.u, a.v);
                float expected = Bilinear(mips[m].data(), w, h, u, v);
                CHECK(std::abs(got - expected) < .00005f);
                ++samples;
            }
    }
    std::cout << samples << " bilinear comparisons passed\n";
}

void LifetimeTests() {
    Layout layout(513, 257);
    auto c = Cache::Create(layout, 5, 3);
    uint32_t bits = 3, old[18], next[18];
    Ticket jobs[3];
    auto plan = [&](uint64_t completed, size_t budget = 3) {
        return c->Plan(5, &bits, 1, completed, jobs, budget);
    };
    CHECK(!c->Snapshot(1, old, 18));
    CHECK(!plan(0, 0).issued);
    CHECK(plan(0).issued == 1 && jobs[0].page == 17);
    CHECK(!plan(0).issued);
    CHECK(c->Finish(jobs[0], false));
    CHECK(plan(0).issued == 1 && c->Finish(jobs[0], true));
    CHECK(plan(0).issued == 2);
    CHECK(!plan(0).issued);
    CHECK(c->Snapshot(1, old, 18) && old[0] == Missing && old[1] == Missing);
    Ticket stale = jobs[0];
    CHECK(c->Finish(jobs[1], true) && c->Finish(stale, true));
    CHECK(!c->Finish(stale, true));
    CHECK(!c->Snapshot(1, old, 18) && !c->Snapshot(2, old, 17));
    CHECK(c->Snapshot(2, old, 18) && old[1] == stale.layer);
    bits = 5;
    auto stats = plan(1);
    CHECK(stats.evictions == 1 && !stats.issued && stats.hits == 1);
    CHECK(c->Snapshot(3, next, 18) && next[1] == Missing && next[0] == old[0]);
    CHECK(old[1] == stale.layer && !plan(1).issued);
    CHECK(!c->Plan(4, &bits, 1, 2, jobs, 1).issued);
    CHECK(!c->Plan(5, &bits, 0, 2, jobs, 1).issued);
    CHECK(plan(2).issued == 1 && jobs[0].layer == stale.layer && jobs[0].page == 2);
    stale.page = 2;
    CHECK(!c->Finish(stale, true));
    Ticket wrong = jobs[0];
    ++wrong.revision;
    CHECK(!c->Finish(wrong, true));
    CHECK(c->Finish(jobs[0], false));
    CHECK(plan(2).issued == 1 && c->Finish(jobs[0], true));
    bits = 7;
    stats = plan(3);
    CHECK(stats.hits == 2 && stats.misses == 1 && !stats.issued && !stats.evictions);
    CHECK(c->Snapshot(4, next, 18) && next[17] == 0 && next[2] == old[1]);
}

void FeedbackTests() {
    Layout l(8192, 128);
    auto c = Cache::Create(l, 1, 3);
    uint32_t bits[4] = {1u << 31, 1, 0, 1u << 31};
    Ticket t[2];
    CHECK(l.PageCount() == 127 && l.FeedbackWords() == 4);
    CHECK(c->Plan(1, bits, 4, 0, t, 2).issued == 1 && c->Finish(t[0], true));
    auto stats = c->Plan(1, bits, 4, 0, t, 2);
    CHECK(stats.misses == 2 && stats.issued == 2 && t[0].page == 32 && t[1].page == 31);
    CHECK(c->Finish(t[0], true) && c->Finish(t[1], true));
    bits[0] = 0;
    CHECK(c->Plan(1, bits, 4, 0, t, 0).hits == 1);
    bits[1] = 2;
    CHECK(c->Plan(1, bits, 4, 0, t, 1).issued == 1 && t[0].layer == t[1].layer);
}

// Treat each submitted table as an independent reader. A writer must never
// touch any layer referenced by the last three submissions, even if the
// current CPU table has forgotten that layer.
void StressTests() {
    Layout l(8192, 128);
    auto c = Cache::Create(l, 7, 9);
    uint32_t readers[3][127]{}, contents[9]{}, bits[4]{};
    Ticket jobs[4], pending[9]{};
    uint32_t seed = 123;
    auto randomWord = [&]() {
        seed = 1664525u * seed + 1013904223u;
        return seed;
    };
    CHECK(c->Plan(7, bits, 4, 0, jobs, 1).issued == 1 && c->Finish(jobs[0], true));
    contents[0] = l.Root();
    size_t writes = 0;
    for (uint32_t frame = 0; frame < 10000; ++frame) {
        for (auto& t : pending) {
            if (!t.serial || (randomWord() >> 30) == 0)
                continue;
            bool ok = (randomWord() >> 29) != 0;
            CHECK(c->Finish(t, ok));
            contents[t.layer] = ok ? t.page : Missing;
            t = {};
        }
        std::fill_n(bits, 4, 0u);
        for (int i = 0; i < 6; ++i) {
            uint32_t id = (randomWord() >> 16) % 126;
            bits[id / 32] |= 1u << (id % 32);
        }
        size_t budget = (randomWord() >> 16) % 5;
        auto stats = c->Plan(7, bits, 4, frame > 3 ? frame - 3 : 0, jobs, budget);
        CHECK(stats.issued <= budget);
        for (uint32_t i = 0; i < stats.issued; ++i) {
            auto t = jobs[i];
            CHECK(t.layer > 0 && t.layer < 9 && !pending[t.layer].serial);
            for (const auto& other : pending)
                CHECK(!other.serial || other.page != t.page);
            for (uint32_t j = 0; j < std::min(frame, 3u); ++j)
                for (auto layer : readers[j])
                    CHECK(layer != t.layer);
            pending[t.layer] = t;
            contents[t.layer] = Missing;
            ++writes;
        }
        auto& table = readers[frame % 3];
        CHECK(c->Snapshot(frame + 1, table, 127) && table[l.Root()] == 0);
        for (uint32_t id = 0; id < 127; ++id)
            CHECK(table[id] == Missing || (table[id] < 9 && contents[table[id]] == id));
    }
    CHECK(writes > 5000);
    std::cout << writes << " safe layer assignments in 10000 frames\n";
}
} // namespace

int main() {
    LayoutTests();
    ImageTests();
    LifetimeTests();
    FeedbackTests();
    StressTests();
}
