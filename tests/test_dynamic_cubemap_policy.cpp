// SPDX-License-Identifier: MIT
#include <Engine/Renderer/dynamic_cubemap_policy.h>
#include <cmath>
#include <cstdio>
#include <limits>

using namespace smvk::dynamic_cubemap;
static int failures = 0;
#define CHECK(x) do { if (!(x)) { ++failures; std::fprintf(stderr, "FAIL:%d %s\n", __LINE__, #x); } } while (false)

int main() {
    Settings s;
    CHECK(!s.enabled && s.Valid() && s.resolution == 128);
    CHECK(RadianceHistoryBytes(s) == 33553920ull);
    for (auto q : {Quality::Low, Quality::Medium, Quality::High, Quality::Ultra})
        CHECK(Settings::Preset(q).Valid());
    Sweep sweep;
    CHECK(sweep.Reset(s, 2));
    CHECK(sweep.Acquire().count == 0);
    s.enabled = true;
    s.facesPerFrame = 5;
    CHECK(sweep.Reset(s, 2));
    auto a = sweep.Acquire();
    CHECK(a.count == 5 && !a.historyValid && a.readSlot == 0 && a.writeSlot == 1);
    CHECK(sweep.Acquire().count == 0);
    CHECK(!sweep.Complete(a, false));
    auto retry = sweep.Acquire();
    CHECK(retry.first == 0 && retry.serial != a.serial);
    CHECK(!sweep.Complete(a, true));
    CHECK(!sweep.Complete(retry, true));
    auto b = sweep.Acquire();
    CHECK(b.first == 5 && b.count == 5 && b.At(0).layer == 5 && b.At(1).probe == 1);
    CHECK(!sweep.Complete(b, true));
    auto c = sweep.Acquire();
    CHECK(c.count == 2 && c.At(1).layer == 5);
    CHECK(sweep.Complete(c, true) && sweep.HistoryValid() && sweep.ReadSlot() == 1);
    auto next = sweep.Acquire();
    CHECK(next.historyValid && next.readSlot == 1 && next.writeSlot == 0);
    CHECK(sweep.Reset(s, 1) && !sweep.HistoryValid());
    CHECK(!sweep.Complete(next, true));
    s.historyWeight = std::numeric_limits<float>::quiet_NaN();
    CHECK(!s.Valid() && !sweep.Reset(s, 1) && sweep.Acquire().count == 0);
    CHECK(Accumulate(100, 2, 0.8f, false) == 2);
    CHECK(std::abs(Feedback(1, 0, 3.14159265f, 0.5f, 0, 0.8f) - 1.4f) < 1e-5f);
    CHECK(Feedback(1, 0, 10, 1, 1, 0.8f) == 1);
    // A constant two-surface transfer model: L = 1 + 0.4 L.
    float l = 0;
    for (int i = 0; i < 200; ++i)
        l = Accumulate(l, Feedback(1, 0, l * 3.14159265f, 0.5f, 0, 0.8f), 0.8f, i != 0);
    CHECK(std::abs(l - 1.0f / 0.6f) < 1e-4f);
    return failures ? 1 : 0;
}
