// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/placement_ir.h>
#include <cmath>
#include <cstddef>
#include <limits>
#include <utility>

namespace tour {

// A slot is one live scalar, not a physical GPU register. Budgets control
// dispatch eligibility only. The CPU can execute the full valid plan.
struct PlacementFieldBudget {
    uint32_t scalars = 16;
    uint32_t instructions = 64;
    uint32_t externalViews = 4;
};

class PlacementFieldPlan {
  public:
    struct Step {
        FieldInstr op; // a/b address temporary slots, not original SSA values
        uint32_t source;
        uint32_t dst;
    };
    enum class Error { None, Output, Opcode, Operand, Parameter, Channel };

    // The CPU and GPU must agree about malformed operands even on dead paths.
    static Error Validate(const PlacementProgram& program, uint32_t channels) {
        const auto& code = program.instrs;
        if (!program.valid() || code.size() > std::numeric_limits<uint32_t>::max())
            return Error::Output;
        for (size_t i = 0; i < code.size(); ++i) {
            const auto& op = code[i];
            if (op.op > FieldOp::EcotopeMask)
                return Error::Opcode;
            if ((UsesA(op.op) && op.a >= i) || (UsesB(op.op) && op.b >= i))
                return Error::Operand;
            for (float v : op.params)
                if (!std::isfinite(v))
                    return Error::Parameter;
            if (op.op == FieldOp::EcotopeMask) {
                const float ch = op.params[0];
                if (ch < 0 || ch != std::floor(ch) || double(ch) >= double(channels))
                    return Error::Channel;
            }
        }

        return Error::None;
    }

    // Never retain an old plan on error. No source pointers survive compilation.
    Error Compile(const PlacementProgram& program, uint32_t channels) {
        *this = {};
        const auto error = Validate(program, channels);
        if (error != Error::None)
            return error;
        const auto& code = program.instrs;
        // A nonzero count means the value feeds at least one live use.
        std::vector<size_t> uses(code.size());
        uses[program.acceptIndex] = 1;
        for (size_t i = code.size(); i-- > 0;) {
            if (!uses[i])
                continue;
            const auto& op = code[i];
            if (UsesA(op.op))
                ++uses[op.a];
            if (UsesB(op.op))
                ++uses[op.b];
        }

        std::vector<uint32_t> slot(code.size()), freeSlots;
        auto consume = [&](uint32_t index) {
            if (--uses[index] == 0)
                freeSlots.push_back(slot[index]);
            return slot[index];
        };
        for (uint32_t i = 0; i < code.size(); ++i) {
            if (!uses[i])
                continue;
            FieldInstr op = code[i];
            height_ |= op.op == FieldOp::PosY || op.op == FieldOp::AltitudeMask;
            normal_ |= op.op == FieldOp::NormalY || op.op == FieldOp::SlopeMask;
            mask_ |= op.op == FieldOp::EcotopeMask;
            // Both operands are read before writing dst, even for x*x.
            op.a = UsesA(op.op) ? consume(op.a) : 0;
            op.b = UsesB(op.op) ? consume(op.b) : 0;
            if (freeSlots.empty())
                slot[i] = scalars_++;
            else {
                slot[i] = freeSlots.back();
                freeSlots.pop_back();
            }
            steps_.push_back({op, i, slot[i]});
        }
        seed_ = program.graphSeed;
        return Error::None;
    }

    bool Fits(PlacementFieldBudget budget) const {
        return !steps_.empty() && scalars_ <= budget.scalars &&
               steps_.size() <= budget.instructions && uint32_t(mask_) <= budget.externalViews;
    }
    bool NeedsHeight() const {
        return height_;
    }
    bool NeedsNormal() const {
        return normal_;
    }
    bool NeedsMask() const {
        return mask_;
    }
    uint32_t ScalarCount() const {
        return scalars_;
    }
    uint64_t Seed() const {
        return seed_;
    }
    const Step* Steps() const {
        return steps_.data();
    }
    size_t StepCount() const {
        return steps_.size();
    }

  private:
    static bool UsesA(FieldOp op) {
        return op >= FieldOp::Add && op <= FieldOp::Invert;
    }
    static bool UsesB(FieldOp op) {
        return op >= FieldOp::Add && op <= FieldOp::Max;
    }

    std::vector<Step> steps_;
    uint64_t seed_ = 0;
    uint32_t scalars_ = 0;
    bool height_ = false, normal_ = false, mask_ = false;
};

} // namespace tour
