// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Utils/simd.h>
#include <bit>

namespace tour::simd::detail {

// Keep ISA-dependent values inside their own translation unit.
struct Kernels {
    unsigned width;
    size_t (*select)(std::span<const uint32_t>, uint32_t, uint32_t*);
    void (*dot)(Columns3, Columns3, float*);
};

[[nodiscard]] const Kernels& Choose(unsigned maxWidth) noexcept;

// A backend supplies unaligned loads, arithmetic and mask extraction.
// A custom predicate can reuse this loop and the backend's ordered writer.
template <class Ops, class Predicate, class ScalarPredicate>
size_t Compact(size_t count, uint32_t* out, Predicate match, ScalarPredicate matchOne) {
    size_t written = 0;
    ForEachBlock<Ops::Width>(
        count,
        [&](size_t i) {
            const unsigned mask = match(i);
            if (mask)
                written += Ops::Write(out + written, static_cast<uint32_t>(i), mask);
        },
        [&](size_t i) {
            if (matchOne(i))
                out[written++] = static_cast<uint32_t>(i);
        });
    return written;
}

template <class Ops>
size_t Select(std::span<const uint32_t> flags, uint32_t required, uint32_t* out) {
    const auto bits = Ops::Broadcast(required);
    return Compact<Ops>(
        flags.size(), out,
        [&](size_t i) { return Ops::Contains(flags.data() + i, bits); },
        [&](size_t i) { return (flags[i] & required) == required; });
}

template <class Ops>
void Dot(Columns3 a, Columns3 b, float* out) {
    ForEachBlock<Ops::Width>(
        a.x.size(),
        [&](size_t i) {
            const auto term = [i](auto u, auto v) {
                return Ops::Mul(Ops::Load(u.data() + i), Ops::Load(v.data() + i));
            };
            const auto xy = Ops::Add(term(a.x, b.x), term(a.y, b.y));
            Ops::Store(out + i, Ops::Add(xy, term(a.z, b.z)));
        },
        [&](size_t i) { out[i] = a.x[i] * b.x[i] + a.y[i] * b.y[i] + a.z[i] * b.z[i]; });
}

template <class Ops>
constexpr Kernels MakeKernels() {
    return {Ops::Width, &Select<Ops>, &Dot<Ops>};
}

} // namespace tour::simd::detail
