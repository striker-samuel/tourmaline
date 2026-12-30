// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Placement/placement_field_plan.h>
#ifdef NDEBUG
#undef NDEBUG // These checks must run in Release too.
#endif
#include <cassert>
#include <random>

int main() {
    using namespace tour;
    using Error = PlacementFieldPlan::Error;
    PlacementProgram p;
    PlacementFieldPlan plan;
    assert(plan.Compile(p, 0) == Error::Output);
    p.instrs = {{FieldOp::PosY},
                {FieldOp::NormalY},
                {FieldOp::EcotopeMask},
                OpMul(2, 2),
                OpAdd(2, 3),
                OpConst(1)};
    p.acceptIndex = 4;
    assert(plan.Compile(p, 1) == Error::None);
    assert(plan.StepCount() == 3 && plan.Steps()[0].source == 2);
    assert(!plan.NeedsHeight() && !plan.NeedsNormal() && plan.NeedsMask());
    assert(plan.ScalarCount() == 2 && plan.Fits({2, 3, 1}));
    assert(!plan.Fits({1, 3, 1}) && !plan.Fits({2, 2, 1}) && !plan.Fits({2, 3, 0}));
    assert(plan.Compile(p, 0) == Error::Channel && !plan.Fits({}));
    p.instrs[2].params[0] = .25f;
    assert(plan.Compile(p, 1) == Error::Channel);
    p.instrs[2].params[0] = 4294967296.f;
    assert(plan.Compile(p, UINT32_MAX) == Error::Channel);
    p.instrs[2].params[0] = 0;
    p.instrs.back() = OpAdd(5, 0);
    assert(plan.Compile(p, 1) == Error::Operand);
    p.instrs.back() = OpConst(std::numeric_limits<float>::infinity());
    assert(plan.Compile(p, 1) == Error::Parameter);
    p.instrs.back() = {FieldOp(99)};
    assert(plan.Compile(p, 1) == Error::Opcode);
    p.instrs.back() = OpMul(0, 1);
    p.acceptIndex = 5;
    assert(plan.Compile(p, 1) == Error::None);
    assert(plan.NeedsHeight() && plan.NeedsNormal() && !plan.NeedsMask());

    // Compare fresh SSA storage against reused registers on shared DAGs.
    std::mt19937 rng(173);
    for (unsigned trial = 0; trial < 1000; ++trial) {
        p.instrs = {OpConst(0.5f), OpConst(0.25f)};
        std::vector<float> ref{0.5f, 0.25f};
        for (uint32_t i = 2; i < 65; ++i) {
            const uint32_t a = rng() % i, b = rng() % i;
            const bool add = (rng() & 1u) != 0;
            p.instrs.push_back(add ? OpAdd(a, b) : OpMul(a, b));
            ref.push_back(add ? ref[a] + ref[b] : ref[a] * ref[b]);
        }
        p.acceptIndex = rng() % 65;
        assert(plan.Compile(p, 0) == Error::None);
        std::vector<float> scratch(plan.ScalarCount());
        for (size_t k = 0; k < plan.StepCount(); ++k) {
            const auto& step = plan.Steps()[k];
            const auto& op = step.op;
            const float a = scratch.at(op.a), b = scratch.at(op.b);
            scratch.at(step.dst) = op.op == FieldOp::Const ? op.params[0]
                                   : op.op == FieldOp::Add ? a + b
                                                           : a * b;
            assert(scratch[step.dst] == ref[step.source]);
        }
        assert(plan.Steps()[plan.StepCount() - 1].source == p.acceptIndex);
    }
}
