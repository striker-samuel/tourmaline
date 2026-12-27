// SPDX-License-Identifier: MIT
#include <Engine/Rendergraph/ddgi_bake_pages.h>
#include <cassert>

int main() {
    using namespace smvk::ddgi;
    // Even with no diffuse continuation a remote sun blocker can affect a hit.
    static_assert(BakeInfluenceRadius(60.f, 0, 2.f) == 262.f);
    constexpr float influence = BakeInfluenceRadius(60.f, 3, 2.f);
    static_assert(influence == 442.f);
    BakePageQueue remote;
    assert(remote.Register({0, 0, 0}));
    static_assert(BakeInfluenceRadius(300, 0, 2) == 602.f);
    auto peek = remote.Peek({0, 0, 0}, 1);
    assert(peek && !remote.Current(*peek) && remote.ReservedCount() == 1);
    assert(remote.Reserved({0, 0, 0}) && !remote.Reserved({0, 1, 0}));
    auto job = remote.Acquire({0, 0, 0}, 1);
    assert(job && remote.Current(*peek) && !remote.Peek({0, 0, 0}, 1));
    assert(job && remote.Complete(*job, true));
    // The page ends at x=14. Include the boundary and exclude edits beyond it.
    remote.InvalidateRegion({457, 0, 0}, {458, 1, 1}, 14, influence);
    assert(remote.DirtyCount(1) == 0);
    remote.InvalidateRegion({456, 0, 0}, {457, 1, 1}, 14, influence);
    assert(remote.DirtyCount(1) == 1);

    BakePageQueue q;
    q.Register({0, 0, 0});
    q.Register({3, 0, 0});
    assert(q.Size() == 2);
    assert(q.DirtyCount(2) == 2); // both registered pages need baking
    auto a = q.Acquire({0, 0, 0}, 2);
    assert(a && a->key.x == 0 && a->iteration == 0);
    auto b = q.Acquire({0, 0, 0}, 2);
    assert(b && b->key.x == 3);
    assert(!q.Acquire({0, 0, 0}, 2));
    q.InvalidateRegion({0, 0, 0}, {1, 1, 1}, 16, 0);
    assert(!q.Current(*a) && q.Current(*b));
    assert(!q.Complete(*a, true));
    assert(q.Complete(*b, true));
    // Keep the working volume on the partially baked page, even though
    // the invalidated page is closer. A failed publication must retry.
    auto c = q.Acquire({0, 0, 0}, 2);
    assert(c && c->key.x == 3 && c->iteration == 1);
    assert(!q.Complete(*c, false));
    assert(q.DirtyCount(2) == 2);
    c = q.Acquire({0, 0, 0}, 2);
    assert(c && c->key.x == 3 && c->iteration == 1);
    assert(q.Complete(*c, true));
    c = q.Acquire({0, 0, 0}, 2);
    assert(c && c->key.x == 0 && c->iteration == 0);
    assert(q.Complete(*c, true));
    c = q.Acquire({0, 0, 0}, 2);
    assert(c && c->key.x == 0 && c->iteration == 1);
    assert(q.Complete(*c, true));
    assert(!q.Acquire({0, 0, 0}, 2));
    assert(q.DirtyCount(2) == 0); // both converged
    q.InvalidateAll();
    assert(q.DirtyCount(2) == 2); // re-dirtied
    c = q.Acquire({3, 0, 0}, 2);
    assert(c && c->key.x == 3);

    // Loaded snapshots and newly registered keys share a single capacity.
    q.Clear();
    for (uint32_t i = 0; i < kDdgiMaxBakedPages; ++i)
        assert(q.Reserve({int32_t(i), 0, 0}));
    assert(q.Size() == 0);
    assert(!q.Register({-1, 0, 0}));
    assert(q.Register({0, 0, 0}) && q.Size() == 1);
    q.Clear();
    assert(q.Register({-1, 0, 0}));
}
