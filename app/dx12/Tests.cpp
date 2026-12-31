// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "Probe.h"
#include <iostream>

using namespace smvk::dx12;

static void Check(bool value) {
    if (!value)
        throw std::runtime_error("D3D12 probe contract failed");
}

template<class F>
void Reject(F f) {
    try { f(); } catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("expected invalid input");
}

int main() {
    Check(CheckedRef(1, 2, 4, 4, 8).offset == 4);
    Reject([] { CheckedRef(0, 2, 0, 4, 8); });
    Reject([] { CheckedRef(2, 2, 0, 4, 8); });
    Reject([] { CheckedRef(1, 2, 2, 4, 8); });
    Reject([] { CheckedRef(1, 2, 0, 0, 8); });
    Reject([] { CheckedRef(1, 2, 0xfffffffc, 8, 0xffffffff); });

    const auto plan = CompileProbe();
    std::vector<uint32_t> events;
    auto emit = [&](uint32_t id, State from, State to) {
        Check((id == Arguments && from == State::Unordered && to == State::Indirect) ||
              (id == Target && from == State::Render && to == State::CopySource));
        events.push_back(100 + id);
    };
    const auto end = Execute(plan, Initial, emit, [&](uint32_t p) { events.push_back(p); });
    Check(events == std::vector<uint32_t>{Generate, 100 + Arguments, Draw, 100 + Target, Copy});
    Check(end[Arguments] == State::Indirect && end[Target] == State::CopySource);
    Check(plan.timelines[MaterialData].front().passes.size() == 2);

    const auto write = Use(Arguments, State::Unordered, rg::Mode::Write);
    const rg::Pass dispatch{0, rg::Queue::Graphics, {write}};
    auto repeat = rg::Compile({dispatch, dispatch}, Count, 1);
    int barriers = 0;
    Execute(repeat, end, [&](uint32_t id, State from, State to) {
        Check(id == Arguments && to == State::Unordered);
        Check(from == (barriers == 0 ? State::Indirect : State::Unordered));
        ++barriers;
    }, [](auto) {});
    Check(barriers == 2);
    repeat.sections.front().compute.emplace_back();
    Reject([&] { Execute(repeat, Initial, emit, [](auto) {}); });
    std::cout << "Reference and render graph contracts passed\n";
}
