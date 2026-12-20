// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// HLSL 2021 counterpart of smvk::table. Counts and indices are in records.
// Only Table and Row describe buffer storage. Handle and Slice are local
// values, so no additional words are required in a pass's push constants.
#include "gpu_platform.hlsli"

namespace gpu {

template<typename T> struct Row {
    T value;
    uint4 identity; // generation, alive, reserved, reserved
};

template<typename Entry, uint Capacity> struct Table {
    Entry rows[Capacity];
};

template<typename T> struct Handle {
    uint slot;
    uint generation;
};

template<typename T> Handle<T> MakeHandle(uint2 pair) {
    Handle<T> h;
    h.slot = pair.x;
    h.generation = pair.y;
    return h;
}

template<typename T> bool IsLive(Row<T> row) {
    return row.identity.y == 1u && row.identity.x != 0u;
}

template<typename T> bool Matches(Row<T> row, uint generation) {
    return IsLive(row) && row.identity.x == generation;
}

// For a GPU-owned output, e.g. synthetic instances. Slot allocation and
// generation advancement remain the owner's responsibility.
template<typename T> Row<T> MakeRow(T value, uint generation) {
    Row<T> row = (Row<T>)0;
    if (generation != 0u) {
        row.value = value;
        row.identity = uint4(generation, 1u, 0u, 0u);
    }
    return row;
}

struct Slice {
    uint first;
    uint count;
};

// An empty span at the end is valid. Never use first+count for validation.
bool ContainsRange(uint size, uint first, uint count) {
    return first <= size && count <= size - first;
}

bool TryIndex(uint size, Slice slice, uint local, out uint slot) {
    slot = 0u;
    if (!ContainsRange(size, slice.first, slice.count) || local >= slice.count)
        return false;
    slot = slice.first + local;
    return true;
}

// For a pointer to the entire ring. A pointer already offset to the
// acquired flight is a regular table and its indices start at zero.
bool TryFrameSlice(uint size, uint flight, uint stride, uint count, out Slice slice) {
    slice = (Slice)0;
    if (stride == 0u || count > stride)
        return false;
    if (flight >= size / stride)
        return false;
    slice.first = flight * stride;
    slice.count = count;
    return true;
}

// Hide the template comma from GPU_PTR. Keep backend syntax in gpu_platform.
// A nonempty view requires a valid BDA. Pass zero slots for an absent table.
// Never pass a Table by value or dereference a pointer before its bounds test.
#define GPU_TABLE_TYPE(E, N) Table<E, N>

template<typename E, uint N>
bool TryLoad(GPU_PTR(GPU_TABLE_TYPE(E, N)) src, uint slots, uint slot, out E value) {
    value = (E)0;
    if (slot >= min(slots, N))
        return false;
    value = src.Get().rows[slot];
    return true;
}

template<typename E, uint N>
bool TryStore(GPU_PTR(GPU_TABLE_TYPE(E, N)) dst, uint slots, uint slot, E value) {
    if (slot >= min(slots, N))
        return false;
    dst.Get().rows[slot] = value;
    return true;
}

#undef GPU_TABLE_TYPE

// Descriptor-backed tables use the same published count. The descriptor's
// range can include unused capacity, so respect both bounds.
template<typename E>
bool TryLoad(StructuredBuffer<E> src, uint slots, uint slot, out E value) {
    value = (E)0;
    if (slot >= slots)
        return false;
    uint capacity, stride;
    src.GetDimensions(capacity, stride);
    if (slot >= capacity)
        return false;
    value = src[slot];
    return true;
}

template<typename E>
bool TryLoad(RWStructuredBuffer<E> src, uint slots, uint slot, out E value) {
    value = (E)0;
    if (slot >= slots)
        return false;
    uint capacity, stride;
    src.GetDimensions(capacity, stride);
    if (slot >= capacity)
        return false;
    value = src[slot];
    return true;
}

template<typename E>
bool TryStore(RWStructuredBuffer<E> dst, uint slots, uint slot, E value) {
    if (slot >= slots)
        return false;
    uint capacity, stride;
    dst.GetDimensions(capacity, stride);
    if (slot >= capacity)
        return false;
    dst[slot] = value;
    return true;
}

// For an owned contiguous range without a separate generation per index.
template<typename Source, typename T>
bool TryLoadLive(Source src, uint slots, uint slot, out T value) {
    value = (T)0;
    Row<T> row;
    if (!TryLoad(src, slots, slot, row))
        return false;
    if (!IsLive(row))
        return false;
    value = row.value;
    return true;
}

// External references must match the generation of this flight's snapshot.
template<typename Source, typename T>
bool TryResolve(Source src, uint slots, Handle<T> h, out T value) {
    value = (T)0;
    if (h.generation == 0u)
        return false;
    Row<T> row;
    if (!TryLoad(src, slots, h.slot, row))
        return false;
    if (!Matches(row, h.generation))
        return false;
    value = row.value;
    return true;
}

} // namespace gpu
