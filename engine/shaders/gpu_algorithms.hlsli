// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// One lane per physical slot. All lanes enter every group operation, even
// when count is zero. Use a unique scratch array of at least width slots.
// The final barrier releases that array for immediate reuse by the caller.
#ifdef __cplusplus
#include <cstdint>
namespace tour {
#endif
namespace gpu {
#ifdef __cplusplus
using uint = std::uint32_t;
#endif

template<typename T> struct Plus {
    T Combine(T a, T b) { return a + b; }
};

template<typename T> struct Less {
    bool Before(T a, T b) { return a < b; }
};

template<typename T> struct Greater {
    bool Before(T a, T b) { return a > b; }
};

// Half-open interval. A Source supplies Load(i), a comparator supplies
// Before(a,b). Returning count is valid, including for an empty source.
template<typename Source, typename K, typename Order>
uint LowerBound(Source src, uint count, K key, Order order) {
    uint begin = 0u;
    while (begin < count) {
        uint mid = begin + (count - begin) / 2u;
        if (order.Before(src.Load(mid), key)) begin = mid + 1u;
        else count = mid;
    }
    return begin;
}

template<typename Source, typename K, typename Order>
uint UpperBound(Source src, uint count, K key, Order order) {
    uint begin = 0u;
    while (begin < count) {
        uint mid = begin + (count - begin) / 2u;
        if (order.Before(key, src.Load(mid))) count = mid;
        else begin = mid + 1u;
    }
    return begin;
}

template<typename Scratch> void GroupSync(Scratch data) {
#ifdef __cplusplus
    data.Sync();
#else
    GroupMemoryBarrierWithGroupSync();
#endif
}

template<typename T> struct Prefix {
    T inclusive;
    T exclusive;
    T total;
};

// Op is associative with a two-sided identity. Keep the left interval
// first so that a noncommutative operation also works.
template<typename T, typename Scratch, typename Op>
Prefix<T> GroupScan(uint lane, uint width, uint count, T value, T identity, Scratch data, Op op) {
    if (lane >= count) value = identity;
    data.Store(lane, value);
    GroupSync(data);
    for (uint step = 1u; step < width; step <<= 1u) {
        if (lane >= step) value = op.Combine(data.Load(lane - step), value);
        GroupSync(data);
        data.Store(lane, value);
        GroupSync(data);
    }
    Prefix<T> result;
    result.inclusive = value;
    result.exclusive = identity;
    if (lane != 0u) result.exclusive = data.Load(lane - 1u);
    result.total = data.Load(width - 1u);
    GroupSync(data);
    return result;
}

// Each pair has a single writer. Other lanes never read either operand
// during that step, so one barrier per merge level is sufficient.
template<typename T, typename Scratch, typename Op>
T GroupReduce(uint lane, uint width, uint count, T value, T identity, Scratch data, Op op) {
    if (lane >= count) value = identity;
    data.Store(lane, value);
    GroupSync(data);
    for (uint step = 1u; step < width; step <<= 1u) {
        uint left = lane * (step * 2u);
        if (left + step < width)
            data.Store(left, op.Combine(data.Load(left), data.Load(left + step)));
        GroupSync(data);
    }
    T result = data.Load(0u);
    GroupSync(data);
    return result;
}

template<typename K, typename V> struct SortItem {
    K key;
    V payload;
    uint original;
};

// Padding sorts after every real key without reserving any key value.
template<typename K, typename V, typename Order>
bool ComesFirst(SortItem<K,V> a, SortItem<K,V> b, uint count, Order order) {
    if (a.original >= count || b.original >= count) return a.original < b.original;
    if (order.Before(a.key, b.key)) return true;
    if (order.Before(b.key, a.key)) return false;
    return a.original < b.original;
}

// Bitonic network. Physical width must be a power of two, count may
// be any length in [0,width]. Only the first count outputs are live.
template<typename K, typename V, typename Scratch, typename Order>
SortItem<K,V> GroupStableSort(uint lane, uint width, uint count, K key, V payload,
                              Scratch data, Order order) {
    SortItem<K,V> self;
    self.key = key;
    self.payload = payload;
    self.original = lane;
    data.Store(lane, self);
    GroupSync(data);
    for (uint span = 2u; span <= width; span <<= 1u) {
        for (uint gap = span / 2u; gap > 0u; gap >>= 1u) {
            uint peer = lane ^ gap;
            SortItem<K,V> other = data.Load(peer);
            bool wantFirst = (lane < peer) == ((lane & span) == 0u);
            if (ComesFirst(other, self, count, order) == wantFirst) self = other;
            GroupSync(data);
            data.Store(lane, self);
            GroupSync(data);
        }
    }
    return self;
}
} // namespace gpu
#ifdef __cplusplus
} // namespace tour
#endif
