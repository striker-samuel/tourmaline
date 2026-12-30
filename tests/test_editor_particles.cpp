// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_particle_asset.h"
#include <chrono>
#include <fstream>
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
    auto stage = [](Transport control, uint32_t id = 0) {
        Command c{Op::Stage, id};
        c.control = control;
        return c;
    };
    invalid(stage(Transport::Step));
    invalid(stage(Transport::Solo, 1));
    run(stage(Transport::Solo, 2));
    require(lab.showStage && lab.playback.solo == 2 && lab.isolatedRows().size() == 1 &&
                lab.isolatedRows().front().life.z == 18,
            "isolated emitter");
    require(lab.advance(.5f) == 1.f / 30 && lab.playback.tick == 2, "stall clamp");
    run(stage(Transport::Pause));
    require(lab.advance(.1f) == 0 && lab.playback.tick == 2, "freeze stage");
    run(stage(Transport::Step));
    require(lab.advance(.1f) == 1.f / 60 && lab.advance(.1f) == 0 && lab.playback.tick == 3,
            "step exactly once");
    const auto revision = lab.revision;
    run(stage(Transport::Restart));
    require(lab.revision != revision && lab.playback.seconds == 0 && !lab.playback.playing,
            "restart while paused");
    auto camera = stage(Transport::Camera);
    camera.value = {40, 91, 5};
    invalid(camera);
    camera.value = {40, -30, 10};
    run(camera);
    require(lab.playback.camera == camera.value && out.undo == 0, "non-authoring camera");
    run(stage(Transport::Graph));
    tour::Result samples;
    samples.ok = true;
    samples.emitters.resize(2);
    samples.emitters.at(0).position = {12000, 500, 13000, .5f};
    samples.emitters.at(1).position = {12002, 508, 12996, 2.f};
    lab.update(samples);
    const auto local = lab.isolatedRows();
    require(local.size() == 2 && local[0].position == glm::vec4(-1, -4, 2, .5f) &&
                local[1].position == glm::vec4(1, 4, -2, 2.f) && lab.rows[0].position.x == 12000,
            "recenter stage, keep world rows");
    run(stage(Transport::Solo, 2));
    run({Op::Set, 2, 0, {}, Property::Mesh, {0}});
    require(lab.playback.mode == PreviewMode::Off, "stop solo when emitter becomes mesh");
    invalid(stage(Transport::Solo, 2));
    run({Op::Undo});
    run(stage(Transport::Solo, 2));
    lab.load(tour::Graph::Default());
    require(!lab.showStage && lab.playback.mode == PreviewMode::Off, "close old stage");
    namespace fs = std::filesystem;
    struct Fixture {
        fs::path directory;
        ~Fixture() {
            std::error_code ec;
            fs::remove_all(directory, ec);
        }
    };
    const auto temp = fs::temp_directory_path() /
                      ("tourmaline-fx-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    require(fs::create_directory(temp), "create fixture");
    Fixture cleanup{temp};
    const auto file = temp / "solo.tourfx";
    Effect fx;
    require(fx.lab.selected() == 2 && fx.lab.graph.topology.nodes.at(1).type == anchor &&
                fx.write(file, true) && !fx.dirty,
            "save untitled");
    const std::string first = fx.source;
    require(!fx.write(file, true), "refuse destination collision");
    require(!fx.lab.apply({Op::Set, 2, 0, {}, Property::Rate, {33}}, out), "adjust rate");
    fx.edited();
    require(fx.dirty && !fx.open(file), "protect draft");
    require(!fx.lab.apply({Op::Undo}, out), "undo draft");
    fx.edited();
    require(!fx.dirty && fx.text() == first, "undo to clean");
    require(!fx.lab.apply({Op::Redo}, out), "redo draft");
    require(!fx.lab.apply({Op::Move, 2, 0, {}, {}, {-7, 1.235f}}, out), "move asset");
    fx.edited();
    require(fx.write(file, false) && fx.open(file) && fx.lab.graph.attrs.at(2).rate == 33 &&
                fx.lab.canvas.positions.at(2).x == -7 && fx.text() == fx.source,
            "source round trip");
    const auto second = fx.source;
    std::ofstream(file, std::ios::binary) << first;
    require(!fx.write(file, false) && fx.external && fx.text() == second, "conflict refusal");
    require(fx.write(temp / "copy.tourfx", true) && !fx.external && fx.source == second,
            "copy dirty draft after conflict");
    require(fx.open(file) && fx.source == first, "original intact");
    auto behavior = [&](Motion choice, float value = 0) {
        Command c{Op::MotionProgram, 2};
        c.motion = choice;
        c.value[0] = value;
        return fx.lab.apply(c, out);
    };
    require(first.starts_with("tourfx 2\n") && !behavior(Motion::Wall) && out.motion.count == 256,
            "wall preset");
    auto key = out.motion.key;
    require(!behavior(Motion::Settle, .33f) && key == out.motion.key, "stable pipeline");
    require(behavior(Motion::Limit, 12) && behavior(Motion::Settle, 0) &&
                behavior(Motion::Count, 65537),
            "invalid overrides");
    auto bound = fx.text();
    require(!fx.lab.apply({Op::Undo}, out) && !behavior(Motion::Inspect) &&
                out.motion.settle == .5f,
            "undo program edit");
    require(!fx.lab.apply({Op::Redo}, out) && fx.text() == bound, "redo program edit");
    require(fx.write(file, false) && fx.open(file) && fx.text() == bound, "program round trip");
    require(!behavior(Motion::Surface) && !behavior(Motion::Release, .3f), "attach");
    const auto surfaceKey = out.motion.key;
    require(!behavior(Motion::Skinned) && out.motion.key == surfaceKey &&
                !behavior(Motion::Release, .7f) && fx.write(file, false) && fx.open(file) &&
                !behavior(Motion::Inspect) && out.motion.kind == Motion::Skinned &&
                out.motion.release == .7f,
            "skinned surface round trip");
    require(!behavior(Motion::Fracture) && !behavior(Motion::Strength, 2), "break");
    require(!behavior(Motion::Continuous) && fx.text() == first, "remove program");
    for (auto invalid : {std::string("tourfx 1\n") + first.substr(9),
                         bound + "edge 2 5 1 out 2 in\n",
                         bound + "op 2 6 unknown.node 0\n",
                         bound + "program 1 1 100 1 4 a b\n",
                         first + "wire 2 1 points 99 sources\n",
                         first + "node 2147483648\n",
                         first + "unknown\n",
                         first + "wire -1 1 points 2 sources\n",
                         std::string("tourfx 99\n")}) {
        std::ofstream(file, std::ios::binary) << invalid;
        require(!fx.open(file) && fx.text() == first, "malformed asset rejected atomically");
    }
    std::cout << "Editor particle graph checks passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
