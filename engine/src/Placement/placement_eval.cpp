// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Placement/placement_eval.h>

#include <Engine/Placement/placement_field_plan.h>
#include <algorithm>
#include <cmath>

namespace tour {

float ValueNoise2D(float x, float z, uint64_t seed) {
    // Integer lattice, hash-based gradient-free value noise (32-bit lanes).
    // Finite operands can still overflow on coordinate scaling.
    if (!(x >= -0x1p63f && x < 0x1p63f && z >= -0x1p63f && z < 0x1p63f))
        return 0.f;
    int64_t xi = (int64_t)std::floor(x);
    int64_t zi = (int64_t)std::floor(z);
    float fx = x - (float)xi;
    float fz = z - (float)zi;
    const uint32_t seedLo = (uint32_t)(seed & 0xFFFFFFFFull);
    const uint32_t seedHi = (uint32_t)(seed >> 32);
    auto lattice = [seedLo, seedHi](int64_t lx, int64_t lz) -> float {
        uint32_t h = seedLo ^ (seedHi + 0x9e3779b9u);
        h = HashMix32(h, (uint32_t)(lx & 0xFFFFFFFF));
        h = HashMix32(h, (uint32_t)(lz & 0xFFFFFFFF));
        return (float)(h >> 8) * (1.0f / 16777216.0f);
    };
    float v00 = lattice(xi, zi), v10 = lattice(xi + 1, zi);
    float v01 = lattice(xi, zi + 1), v11 = lattice(xi + 1, zi + 1);
    // Smootherstep weights.
    float ux = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
    float uz = fz * fz * fz * (fz * (fz * 6.0f - 15.0f) + 10.0f);
    float a = v00 + (v10 - v00) * ux;
    float b = v01 + (v11 - v01) * ux;
    return a + (b - a) * uz;
}

static float Smoothstep(float e0, float e1, float x) {
    if (!(e1 > e0))
        return x >= e1 ? 1.0f : 0.0f;
    float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// The reference SSA loop and the register schedule share primitive math only.
static float EvaluateOp(const FieldInstr& in,
                        float a,
                        float b,
                        uint64_t seed,
                        const DomainSample& s,
                        const EcotopeMaskData* eco) {
    switch (in.op) {
    case FieldOp::Const:
        return in.params[0];
    case FieldOp::PosX:
        return s.p.x;
    case FieldOp::PosY:
        return s.p.y;
    case FieldOp::PosZ:
        return s.p.z;
    case FieldOp::NormalY:
        return s.n.y;
    case FieldOp::Noise2:
        return ValueNoise2D(
            s.p.x * in.params[0] + in.params[1], s.p.z * in.params[0] + in.params[2], seed);
    case FieldOp::Add:
        return a + b;
    case FieldOp::Mul:
        return a * b;
    case FieldOp::Min:
        return std::min(a, b);
    case FieldOp::Max:
        return std::max(a, b);
    case FieldOp::Clamp01:
        return std::clamp(a, 0.0f, 1.0f);
    case FieldOp::Remap: {
        float denom = in.params[1] - in.params[0];
        float t = (denom != 0.0f) ? (a - in.params[0]) / denom : 0.0f;
        return in.params[2] + t * (in.params[3] - in.params[2]);
    }
    case FieldOp::Smoothstep:
        return Smoothstep(in.params[0], in.params[1], a);
    case FieldOp::Power:
        return std::pow(std::max(a, 0.0f), in.params[0]);
    case FieldOp::Invert:
        return 1.0f - a;
    case FieldOp::SlopeMask: {
        const float slopeDeg = (s.n.y >= 1.0f) ? 0.0f
                               : (s.n.y <= 0.0f)
                                   ? 90.0f
                                   : std::acos(std::clamp(s.n.y, -1.0f, 1.0f)) * 57.29578f;
        return 1.0f - Smoothstep(in.params[0], in.params[1], slopeDeg);
    }
    case FieldOp::AltitudeMask: {
        float lo = Smoothstep(in.params[0], in.params[1], s.p.y);
        float hi = 1.0f - Smoothstep(in.params[2], in.params[3], s.p.y);
        return lo * hi;
    }
    case FieldOp::EcotopeMask: {
        // params[0] = the paint channel. Out-of-range channels (a
        // malformed program — the GPU gate refuses them) read 0
        // defensively, mirroring the HLSL evaluator.
        if (!(in.params[0] >= 0.0f && in.params[0] < 4294967296.0f))
            return 0.0f;
        const uint32_t ch = uint32_t(in.params[0]);
        return eco ? eco->Sample(ch, s.p.x, s.p.z) : 0.0f;
    }
    }
    return 0.0f;
}

std::vector<float> EvaluateProgram(const PlacementProgram& prog,
                                   const DomainSample& s,
                                   const EcotopeMaskData* eco) {
    std::vector<float> v(prog.instrs.size(), 0.0f);
    for (size_t i = 0; i < prog.instrs.size(); ++i) {
        const FieldInstr& in = prog.instrs[i];
        const float a = (in.a < v.size()) ? v[in.a] : 0.0f;
        const float b = (in.b < v.size()) ? v[in.b] : 0.0f;
        v[i] = EvaluateOp(in, a, b, prog.graphSeed, s, eco);
    }
    return v;
}

float EvaluatePlannedField(const PlacementFieldPlan& plan,
                           const DomainSample& sample,
                           const EcotopeMaskData* eco,
                           float* scratch,
                           size_t scratchCount) {
    if (!plan.StepCount() || !scratch || scratchCount < plan.ScalarCount())
        return 0.0f;
    // Input ops ignore both operands. They address slot zero, which must
    // be initialized on the first step even for caller-provided storage.
    scratch[0] = 0.f;
    for (size_t i = 0; i < plan.StepCount(); ++i) {
        const auto& step = plan.Steps()[i];
        const auto& op = step.op;
        const float a = scratch[op.a], b = scratch[op.b];
        scratch[step.dst] = EvaluateOp(op, a, b, plan.Seed(), sample, eco);
    }
    return scratch[plan.Steps()[plan.StepCount() - 1].dst];
}

} // namespace tour
