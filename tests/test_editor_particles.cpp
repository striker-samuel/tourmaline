// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_particle_lab.h"
#include <iostream>
#include <limits>
#include <stdexcept>

int main() try {
    using namespace editor::particles;
    Lab lab;
    const auto require = [](bool pass, const char* why) {
        if (!pass)
            throw std::runtime_error(why);
    };
    Info out;
    auto run = [&](Command c, bool continuation = false) {
        if (auto error = lab.apply(c, out, continuation))
            throw std::runtime_error(error);
        return out;
    };
    auto invalid = [&](Command c) {
        auto before = run({});
        require(lab.apply(c, out) != nullptr, "edit accepted");
        auto after = run({});
        require(before.nodes == after.nodes && before.links == after.links &&
                    before.undo == after.undo && before.redo == after.redo &&
                    before.selected == after.selected,
                "rejected edit modified graph");
    };
    require(run({}).nodes == 2 && out.links == 1, "defaults");
    invalid({Op::Remove, 2});
    invalid({Op::Connect, 1, 2});
    invalid({Op::Connect, 2, 1});
    invalid({Op::Disconnect, 99});
    invalid({Op::Insert, 3});
    require(run({Op::Add, 0, 2, Kind::Terrain}).request.id == 3 && out.links == 2, "add terrain");
    require(run({Op::Add, 0, 3, Kind::Emitter}).request.id == 4 && out.links == 3,
            "second emitter");
    require(run({Op::Insert, 2}).request.id == 5 && out.links == 4, "insert filter");
    require(run({Op::Insert, 2}).request.id == 6 && out.links == 5, "serial filters");
    invalid({Op::Connect, 5, 6});
    require(lab.graph.topology.links.at(2).from == 3, "cycle rejection keeps incoming edge");
    require(run({Op::Connect, 1, 6}).links == 5, "replace single input");
    require(run({Op::Undo}).links == 5 && lab.graph.topology.links.at(2).from == 3, "undo replace");
    require(run({Op::Redo}).links == 5 && lab.graph.topology.links.at(2).from == 1, "redo replace");
    run({Op::Set, 4, 0, {}, Property::Rate, {21.f}});
    auto counter = out.undo;
    for (int i = 1; i <= 8; i++)
        run({Op::Set, 4, 0, {}, Property::Rate, {21.f + i}}, true);
    require(run({Op::Read, 4, 0, {}, Property::Rate}).request.value[0] == 29.f &&
                out.undo == counter,
            "drag history");
    run({Op::Undo});
    require(run({Op::Read, 4, 0, {}, Property::Rate}).request.value[0] == 18.f, "undo entire drag");
    invalid({Op::Set, 5, 0, {}, Property::Rate, {1.f}});
    invalid({Op::Set, 4, 0, {}, Property::Rate, {std::numeric_limits<float>::quiet_NaN()}});
    invalid({Op::Set, 6, 0, {}, Property::Height, {20, 19}});
    invalid({Op::Set, 4, 0, {}, Property::Mesh, {float(smvk::kMeshParticlesMaxBins)}});
    run({Op::Redo});
    auto move = run({Op::Move, 3, 0, {}, {}, {400, 90}});
    require(move.changed && move.x == 400 && move.y == 90, "move");
    require(!run({Op::Move, 3, 0, {}, {}, {400, 90}}).changed && out.undo == move.undo, "no op");
    run({Op::Remove, 3});
    require(!lab.canvas.positions.contains(3), "cleanup layout");
    run({Op::Undo});
    require(lab.canvas.positions.at(3).x == 400 && lab.graph.topology.links.size() == 5,
            "restore removed node");
    for (int i = 0; i < 100; i++)
        run({Op::Move, 3, 0, {}, {}, {float(i), 90}});
    require(out.undo == 64 && out.redo == 0, "history bound");
    lab.load(tour::Graph::Default());
    require(run({}).nodes == 2 && out.undo == 0 && out.redo == 0 &&
                !lab.canvas.positions.contains(3),
            "independent history on load");
    std::cout << "Editor particle graph checks passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
