// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_ddgi_coverage.h"
#include "editor_tcp_names.h"
#include "editor_tcp_pixels.h"
#include "editor_tcp_protocol.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <set>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace editor::tcp;
using namespace std::chrono_literals;
namespace {
const std::string key(64, 'a'); // test fixture only
const Time start{};
// Keep the decoded requests of each command family in a separate stack
// frame. MSVC can reserve distinct slots for hundreds of Action temporaries.
void editingProtocol(const auto& action);
void nodeProtocol(const auto& action);
void renderProtocol(const auto& action, const std::string& guid);
void workspaceProtocol(const auto& action, const std::string& guid);
void protocol() {
    Config config;
    for (auto invalid : {"", "-1", "+2", "65536", "1 ", " 3", "0x20", "3.5", "123456789123456789"})
        assert(!config.parsePort(invalid));
    assert(!config.setToken(key));
    assert(config.parsePort("0") && !config.parsePort("1"));
    assert(!config.setToken("short") && !config.setToken(std::string(64, 'G')) &&
           config.setToken(key));
    Config high;
    assert(high.parsePort("65535") && *high.port == 65535);
    bool authorized = false;
    const auto request = [&](std::string_view s) {
        return decode(s, {}, start, "", authorized).reply;
    };
    assert(request("v1 ping") == "v1 ok pong\n");
    assert(request("v1 editor.status") == "v1 error not_ready\n");
    assert(request("v1 save") == "v1 error unknown_command\n");
    assert(request("v00001 ping") == "v1 error unsupported_version\n");
    assert(request("v2 state") == "v1 error unsupported_version\n");
    assert(request("v2 auth " + key) == "v1 error bad_request\n");
    for (auto bad : {"",
                     "v1",
                     "v1\tping",
                     "v1 ping\r\r",
                     "v1 ping ",
                     "v1  ping",
                     "v1 A",
                     "v1 .x",
                     "v2 1",
                     "v1 save x",
                     "v1 pi\xFF",
                     "v1 ping\n",
                     "v-1 ping"})
        assert(request(bad) == "v1 error bad_request\n");
    assert(request(std::string_view("v1 ping\0", 8)) == "v1 error bad_request\n");

    const auto action = [&](std::string_view s) { return decode(s, {}, start, key, authorized); };
    assert(!action("v2 clear 1").action && !authorized);
    assert(!action("v2 brush 1 fit 1").action && !authorized);
    assert(!action("v2 auth invalid").action && !authorized);
    assert(action("v2 auth " + key).reply == "v2 ok authenticated\n" && authorized);
    editingProtocol(action);
    const std::string guid = "0123456789abcdef0123456789abcdef";
    nodeProtocol(action);
    renderProtocol(action, guid);
    workspaceProtocol(action, guid);
    assert(!action("v2 auth " + std::string(64, 'f')).action && !authorized);
    assert(!action("v2 translate 1 4 1 2 3").action && !action("v2 view 1").action);
}

void editingProtocol(const auto& action) {
    assert(action("v2 levelpages 1 preview 00000000000000000000000000000001 42").action->level.op ==
           LevelOp::Preview);
    assert(!action("v2 levelpages 1 preview 00000000000000000000000000000001 0").action);
    assert(action("v2 levelpages 1 placement").action->level.op == LevelOp::Placement);
    const std::string ws = "0123456789abcdef0123456789abcdef";
    assert(action("v2 levelpages 1 select-node " + ws + " " + ws).action->level.op ==
           LevelOp::SelectNode);
    assert(action("v2 levelpages 1 shelves " + ws).action->level.op == LevelOp::Shelves);
    assert(action("v2 levelpages 1 next-shelves 10").action->level.op == LevelOp::NextShelves);
    assert(action("v2 levelpages 1 shelf").action->level.op == LevelOp::Shelf);
    assert(action("v2 levelpages 1 shelf-at 255").action->level.op == LevelOp::ShelfAt);
    auto linked = action("v2 levelpages 1 group-at 75 1023").action;
    assert(linked && linked->level.op == LevelOp::GroupAt && linked->level.token == 75 &&
           linked->level.x == 1023);
    auto shelfPick = action("v2 levelpages 1 review-shelf 987 42").action;
    assert(shelfPick && shelfPick->level.op == LevelOp::ReviewShelf && shelfPick->level.x == 42 &&
           shelfPick->level.token == 987);
    assert(action("v2 levelpages 1 apply-shelf 22").action->level.op == LevelOp::ApplyShelf);
    assert(action("v2 levelpages 1 share-shelf 22 " + ws).action->level.op == LevelOp::ShareShelf);
    assert(action("v2 levelpages 1 unshare-shelf 22 " + ws).action->level.op ==
           LevelOp::UnshareShelf);
    for (auto invalid : {"shelf-at -1",
                         "shelf-at 256",
                         "group-at 0 0",
                         "group-at 1 -1",
                         "group-at 2 1024",
                         "group-at 2",
                         "group-at bad 0",
                         "apply-shelf 0",
                         "review-shelf 1 256",
                         "review-shelf 0 1",
                         "next-shelves 0",
                         "share-shelf 2 bad",
                         "unshare-shelf 0 1"})
        assert(!action(std::string("v2 levelpages 1 ") + invalid).action);
    auto positioned = action("v2 levelpages 1 position " + ws + " 99 -1.125 2 3").action;
    assert(positioned && positioned->level.op == LevelOp::Position &&
           positioned->level.token == 99 && positioned->level.position[0] == -1.125);
    assert(!action("v2 levelpages 1 position " + ws + " 0 1 2 3").action);
    assert(!action("v2 levelpages 1 position " + ws + " 1 nan 2 3").action);
    assert(!action("v2 levelpages 1 position " + ws + " 1 1 2 inf").action);
    assert(!action("v2 levelpages 1 position " + ws + " 1 1 2").action);
    assert(action("v2 levelpages 1 review-group " + ws + " -1 0").action->level.op ==
           LevelOp::ReviewGroup);
    assert(action("v2 levelpages 1 commit-group " + ws + " 55").action->level.op ==
           LevelOp::CommitGroup);
    assert(!action("v2 levelpages 1 commit-group " + ws + " 0").action);
    const auto light = action("v2 levelpages 1 commit-light " + ws + " -1 0 Clear%20trail");
    assert(light.action && light.action->level.light && light.action->level.op == LevelOp::Commit &&
           std::string(light.action->level.goal.data()) == "Clear trail");
    assert(action("v2 levelpages 1 commit-group-light " + ws + " 55 Group").action->level.light);
    assert(action("v2 levelpages 1 checkout-light " + ws + " 0 1 4").action->level.light);
    assert(!action("v2 levelpages 1 commit-light " + ws + " 0 0").action);
    assert(!action("v2 levelpages 1 commit-light " + ws + " 0 0 A%0aB").action);
    assert(action("v2 levelpages 1 selection").action->level.op == LevelOp::Selection);
    assert(action("v2 levelpages 1 service").action->level.op == LevelOp::Service);
    assert(
        action("v2 levelpages 1 sync 00000000000000000000000000000001 -1 0 0").action->level.op ==
        LevelOp::Sync);
    assert(!action("v2 levelpages 1 sync 00000000000000000000000000000001 -1 0 -1").action);
    assert(
        action("v2 levelpages 1 commit 00000000000000000000000000000001 -1 0").action->level.op ==
        LevelOp::Commit);
    for (auto bad : {"v2 clear 0",
                     "v2 state 1",
                     "v2 select 1 4294967295",
                     "v2 tool 1 delete",
                     "v2 save 1",
                     "v2 redo 1 a",
                     "v2  undo 1",
                     "v2 stroke 1 0 0 1 1",
                     "v2 paint 1 0 0 nan 1",
                     "v2 stroke 1 -0.5 0 0 0",
                     "v2 paint 1 inf 0 2 3"})
        assert(!action(bad).action);
    assert(action("v2 paint 42 -123 0 42 100").action->points[0] == -123);
    assert(action("v2 stroke 1 .1 .1 .8 .9").action->verb == Verb::Stroke);
    assert(action("v2 tool 1 channels").action->tool == Tool::Channels);
    assert(action("v2 select 1 0").action->node == 0);
    const auto renameNode = action("v2 rename 4 2 Stone%20arch").action;
    assert(renameNode && renameNode->verb == Verb::Rename && renameNode->node == 2 &&
           std::string_view(renameNode->tag.data()) == "Stone arch");
    assert(!action("v2 rename 4 2 prefix%0Anew").action);
    assert(!action("v2 rename 4 4294967295 test").action);
    assert(action("v2 select 1 world").action->verb == Verb::SelectWorld);
    assert(!action("v2 toggle 1 world").action);
    assert(!action("v2 select 1 world 0").action);
    assert(format(Result{.scene = 1, .inspector = "world"})
               .find("selected_nodes=0 primary=none inspector=world ") != std::string::npos);
    assert(action("v2 range 1 233").action->node == 233);
    assert(action("v2 toggle 1 233").action->verb == Verb::Toggle);
    assert(action("v2 undo 1").action->verb == Verb::Undo);
    assert(action("v2 redo 1").action->verb == Verb::Redo);
    assert(action("v2 prefab 2 0").action->prefab.op == PrefabOp::Inspect);
    assert(action("v2 prefab 2 1 row 4").action->prefab.row == 4);
    assert(action("v2 prefab 2 1 layer 3").action->prefab.layer == 3);
    assert(action("v2 prefab 2 1 apply 2 all").action->prefab.op == PrefabOp::Apply);
    assert(action("v2 prefab 2 1 revert 1").action->prefab.op == PrefabOp::Revert);
    auto variant = action("v2 prefab 2 1 variant Sentinel-1 empty").action;
    assert(variant && variant->prefab.op == PrefabOp::Variant &&
           variant->prefab.row == UINT32_MAX &&
           std::string(variant->prefab.name.data()) == "Sentinel-1");
    for (auto invalid : {"v2 prefab 2 -1",
                         "v2 prefab 2 0 row all",
                         "v2 prefab 2 0 revert",
                         "v2 prefab 2 1 apply 0 all",
                         "v2 prefab 2 1 layer 0",
                         "v2 prefab 2 1 apply 1 0",
                         "v2 prefab 2 1 revert 4294967295",
                         "v2 prefab 2 1 variant ../out all",
                         "v2 prefab 2 1 variant scene.tour empty",
                         "v2 prefab 2 1 apply 1 empty"})
        assert(!action(invalid).action);
    assert(action("v2 game 7").action->game == GameOp::Status);
    assert(action("v2 game 7 play 1").action->gameInstance == 1);
    assert(action("v2 game 7 restart").action->game == GameOp::Restart);
    assert(action("v2 game 7 stop").action->game == GameOp::Stop);
    const auto replay = action("v2 game 7 replay 3 5200ff").action;
    assert(replay && replay->verb == Verb::Game && replay->recordingBytes == 3 &&
           replay->recording[0] == 82 && !replay->recording[1] && replay->recording[2] == 255);
    for (auto bad :
         {"v2 game 7 play 0",
          "v2 game 7 play",
          "v2 game 7 replay 1",
          "v2 game 7 replay 1 123",
          "v2 game 7 replay 1 1z",
          "v2 game 7 stop 1",
          "v2 game 7 replay 3 012345678901234567890123456789012345678901234567890123456789012345"})
        assert(!action(bad).action);
    const auto pacing = action("v2 pacing 7").action;
    assert(pacing && pacing->verb == Verb::Pacing && !pacing->present);
    const auto uncapped = action("v2 pacing 7 fifo 0").action;
    assert(uncapped && uncapped->present == 0 && !uncapped->maxFps);
    const auto capped = action("v2 pacing 7 mailbox 90").action;
    assert(capped && capped->present == 1 && capped->maxFps == 90);
    assert(action("v2 pacing 7 immediate 1000").action->present == 2);
    assert(action("v2 pacing 7 relaxed 1").action->present == 3);
    assert(action("v2 map 7").action->map == MapAction::Status);
    assert(action("v2 map 7 channels").action->map == MapAction::Channels);
    assert(action("v2 map 7 paint").action->map == MapAction::Paint);
    assert(action("v2 map 7 clear").action->map == MapAction::Clear);
    assert(action("v2 preview 7").action->verb == Verb::Preview);
    using Studio = Action::StudioOp;
    assert(action("v2 nav 7 build").action->studio == Studio::NavBuild);
    assert(action("v2 nav 7 center -200 150").action->studio == Studio::NavCenter);
    assert(action("v2 nav 7 portal -2 0 1 4 5 6").action->studio == Studio::NavPortal);
    assert(!action("v2 nav 7 terrain 2").action);
    assert(!action("v2 nav 7 bridge 1 2").action);
    assert(action("v2 gallery 7 pick 0").action->studio == Studio::GalleryPick);
    assert(action("v2 gallery 7 frame").action->studio == Studio::GalleryFrame);
    assert(action("v2 gallery 7 all").action->studio == Studio::GalleryFrameAll);
    assert(!action("v2 gallery 7 frame 1").action);
    assert(!action("v2 gallery 7 pick -1").action);
    assert(action("v2 layered 7 1 Carpet").action->studio == Studio::Layered);
    assert(action("v2 flags 7 8").action->verb == Verb::NodeFlags);
    using AO = Action::AmbienceOp;
    assert(action("v2 ambience 7").action->ambience == AO::Inspect);
    assert(action("v2 ambience 7 point 1 content/birds.wav").action->ambience == AO::Point);
    assert(action("v2 ambience 7 bed 2 content/Wind%20Hill.wav").action->ambience == AO::Bed);
    for (const char* bad : {"v2 ambience 7 bake 1",
                            "v2 ambience 7 clear 1",
                            "v2 ambience 7 point 1 content/../birds.wav",
                            "v2 ambience 7 bed 1 C:/bird.wav",
                            "v2 ambience 7 bed 2 content/w.ogg",
                            "v2 ambience 7 clear",
                            "v2 ambience 7 bed 1 content/w%00.wav"})
        assert(!action(bad).action);
    using AF = Action::AudioField;
    assert(action("v2 audio-source 7 8").action->audioField == AF::Inspect);
    assert(action("v2 audio-source 7 8 spatial 1").action->flagValue);
    assert(action("v2 audio-source 7 8 play_on_load 0").action->audioField == AF::PlayOnLoad);
    assert(action("v2 audio-source 7 8 volume 0.25").action->points[0] == .25f);
    assert(action("v2 audio-source 7 8 min_distance 0").action->audioField == AF::MinDistance);
    assert(action("v2 audio-source 7 8 max_distance 10000").action->audioField == AF::MaxDistance);
    for (const char* invalid : {"v2 audio-source 0 8",
                                "v2 audio-source 7 -1",
                                "v2 audio-source 7 8 spatial 2",
                                "v2 audio-source 7 8 play_on_load",
                                "v2 audio-source 7 8 volume nan",
                                "v2 audio-source 7 8 volume 17",
                                "v2 audio-source 7 8 max_distance 0",
                                "v2 audio-source 7 8 min_distance -1",
                                "v2 audio-source 7 8 slot 1"})
        assert(!action(invalid).action);
    assert(action("v2 flags 7 8 enabled 1").action->flagValue);
    assert(!action("v2 flags 7 8 static 0").action->flagValue);
    assert(action("v2 flags 7 8 receive 31 1").action->channelBit == 31);
    assert(!action("v2 flags 7 8 emit 32 1").action);
    assert(!action("v2 flags 7 8 enabled 2").action);
    assert(action("v2 preview 7 focus").action->preview == PreviewSetting::Focus);
    const auto pickFocus = action("v2 preview 7 focus .25 .5 12").action;
    assert(pickFocus && pickFocus->preview == PreviewSetting::PickFocus &&
           pickFocus->points[0] == .25f && pickFocus->points[2] == 12);
    assert(!action("v2 preview 7 focus .5 1 4").action);
    assert(!action("v2 preview 7 focus .5 .5 -1").action);
    assert(!action("v2 preview 7 focus nan .5 8").action);
    assert(!action("v2 preview 7 focus .5 .5 65").action);
    assert(action("v2 preview 7 passes").action->preview == PreviewSetting::Passes);
    assert(action("v2 preview 7 shadows").action->preview == PreviewSetting::Shadows);
    const auto shadowPages = action("v2 preview 7 shadows feedback 64").action;
    assert(shadowPages && shadowPages->preview == PreviewSetting::SetShadows &&
           shadowPages->viewSwitch == 2 && shadowPages->points[0] == 64);
    assert(!action("v2 preview 7 shadows feedback nan").action);
    assert(!action("v2 preview 7 shadows camera 257").action);
    assert(!action("v2 preview 7 shadows camera").action);
    assert(!action("v2 preview 7 shadows other 40").action);
    assert(action("v2 preview 7 lit 0").action->preview == PreviewSetting::Lit);
    assert(action("v2 reference 7 3 import").action->reference == ReferenceOp::Import);
    assert(action("v2 reference 7 3 open_prefab").action->reference == ReferenceOp::OpenPrefab);
    assert(action("v2 reference 7 3 open_beside").action->reference == ReferenceOp::PrefabBeside);
    assert(action("v2 reference 7 3 edit_prefab").action->reference == ReferenceOp::EditPrefab);
    assert(!action("v2 preview 7 lit 2").action);
    assert(action("v2 select 7 export").action->verb == Verb::SelectExport);
    assert(!action("v2 preview 7 pass motion_blur 0.1").action);
    assert(!action("v2 preview 7 pass anything 0").action);
    {
        editor::LitPreview preview;
        for (const auto& sw : editor::viewSwitches) {
            const auto v = action("v2 preview 7 pass " + std::string(sw.key) + " 0").action;
            assert(v && v->preview == PreviewSetting::Pass);
            assert(&sw == &editor::viewSwitches[v->viewSwitch]);
        }
        const auto defaults = preview.passes(tour::WorldRendererConfig::All());
        assert(!defaults.msaa && !defaults.smaa);
        assert(defaults.motionVectors && defaults.forwardPlusPrepass);
        assert(defaults.TestMeshletSamples(false) && !defaults.TestMeshletSamples(true));
        preview.aa = true;
        const auto enabled = preview.passes(tour::WorldRendererConfig::All());
        const auto reduced = preview.passes(tour::WorldRendererConfig::Minimal());
        assert(enabled.msaa && enabled.smaa && !reduced.msaa && !reduced.smaa);
        assert(!enabled.TestMeshletSamples(false));
        preview.blur = false;
        const auto lit = preview.passes(tour::WorldRendererConfig::All());
        assert(!lit.motionBlur && lit.motionVectors && lit.directionalShadows && lit.ssr);
        assert(!preview.passes(tour::WorldRendererConfig::Minimal()).particles);
    }
    assert(action("v2 preview 7 map_layer cloud_cover").action->preview ==
           PreviewSetting::MapLayer);
    assert(action("v2 preview 7 matcap_water 0").action->preview == PreviewSetting::MatCapWater);
    assert(action("v2 preview 7 overlay 0").action->preview == PreviewSetting::Overlay);
    assert(action("v2 preview 7 grid 1 .05 2").action->preview == PreviewSetting::Grid);
    assert(action("v2 preview 7 grid 0 50 512").action->points[2] == 512);
    const auto quality = action("v2 preview 7 quality .5 1").action;
    assert(quality && quality->preview == PreviewSetting::Quality && quality->points[0] == .5f &&
           quality->points[1] == 1.f);
    const auto cap = action("v2 preview 7 matcap silver -180 4").action;
    assert(cap && cap->preview == PreviewSetting::MatCap && cap->finish == Finish::Silver &&
           cap->points[0] == -180 && cap->points[1] == 4);
    assert(action("v2 brush 7").action->setting == BrushSetting::Current);
    assert(action("v2 brush 7 radius 256").action->setting == BrushSetting::Radius);
    assert(action("v2 brush 7 strength .01").action->points[0] == .01f);
    assert(action("v2 brush 7 spacing 2").action->setting == BrushSetting::Spacing);
    assert(action("v2 brush 7 layer density").action->channel == Channel::Density);
    assert(action("v2 brush 7 layer coverage").action->channel == Channel::Coverage);
    assert(action("v2 brush 7 rows 0").action->secondRow == -1);
    const auto rows = action("v2 brush 7 rows 1 4 .75").action;
    assert(rows && rows->setting == BrushSetting::Rows && rows->firstRow == 1 &&
           rows->secondRow == 4 && rows->points[0] == .75f);
    assert(action("v2 brush 7 tip").action->setting == BrushSetting::Tip);
    unsigned gesture = 0;
    for (auto name : {"freehand", "dot", "drag_dot", "line", "drag_size", "drag_force"}) {
        const auto choice = action(std::string("v2 brush 7 gesture ") + name).action;
        assert(choice && choice->setting == BrushSetting::Gesture && choice->tipIndex == gesture++);
    }
    assert(action("v2 brush 7 reset_tip").action->setting == BrushSetting::ResetTip);
    assert(action("v2 brush 7 orientation 0 -180").action->points[1] == -180);
    assert(action("v2 brush 7 depth 0 0").action->setting == BrushSetting::Depth);
    assert(action("v2 brush 7 depth 4096 -4096").action->points[1] == -4096);
    assert(action("v2 brush 7 focus -.95").action->points[0] == -.95f);
    assert(action("v2 brush 7 invert 1").action->points[0] == 1);
    assert(action("v2 brush 7 presets").action->cursor == 0);
    assert(action("v2 brush 7 presets 9").action->cursor == 9);
    const auto preset = action("v2 brush 7 preset Clay%20%25%3D%C3%A9").action;
    assert(preset && preset->setting == BrushSetting::Preset &&
           std::string_view(preset->presetName.data()) == "Clay %=\xC3\xA9");
    assert(!action("v2 brush 7 preset " + std::string(128, 'a')).action);
    const auto pressure = action("v2 brush 7 pressure 0 1").action;
    assert(pressure && pressure->setting == BrushSetting::Pressure && pressure->points[0] == 0 &&
           pressure->points[1] == 1);
    assert(action("v2 brush 7 profile crease").action->tipIndex == 3);
    assert(action("v2 brush 7 alpha chisel").action->tipIndex == 2);
    const auto listOps = action("v2 brush 7 ops ecotope 1").action;
    assert(listOps && listOps->setting == BrushSetting::Operations &&
           listOps->channel == Channel::Ecotope && listOps->cursor == 1);
    const auto setOp = action("v2 brush 7 op density game.boost-2").action;
    assert(setOp && setOp->setting == BrushSetting::Operation &&
           setOp->channel == Channel::Density &&
           std::string_view(setOp->term.data()) == "game.boost-2");
    assert(!action("v2 brush 7 op coverage").action->term[0]);
    auto cell = action("v2 brush 7 test -415 -8801").action;
    assert(cell && cell->setting == BrushSetting::Test && cell->points[0] == -415 &&
           cell->points[1] == -8801);
    assert(action("v2 brush 7 filters").action->setting == BrushSetting::Filters);
    auto limits = action("v2 brush 7 elevation -512 990").action;
    assert(limits && limits->setting == BrushSetting::Elevation && !limits->filterOff &&
           limits->points[0] == -512 && limits->points[1] == 990);
    assert(action("v2 brush 7 elevation off").action->filterOff);
    assert(action("v2 brush 7 slope off").action->filterOff);
    assert(action("v2 brush 7 slope 0").action->setting == BrushSetting::Slope);
    assert(action("v2 brush 7 history").action->setting == BrushSetting::History);
    assert(action("v2 brush 7 inputs").action->setting == BrushSetting::Inputs);
    const auto pick = action("v2 brush 7 pick -415 -8801").action;
    assert(pick && pick->setting == BrushSetting::Pick && pick->points[1] == -8801.f);
    assert(action("v2 brush 7 weights .5 1 0").action->setting == BrushSetting::Weights);
    assert(action("v2 brush 7 targets 0 .25").action->points[1] == .25f);
    assert(action("v2 brush 7 target .6").action->setting == BrushSetting::Target);
    assert(action("v2 brush 7 flow 1").action->setting == BrushSetting::Flow);
    assert(action("v2 brush 7 hardness 0").action->setting == BrushSetting::Hardness);
    assert(action("v2 brush 7 onion 1").action->setting == BrushSetting::Onion);
    assert(!action("v2 brush 7 onion 0.1").action && !action("v2 brush 7 onion 2").action);
    assert(action("v2 brush 7 fit 0").action->setting == BrushSetting::Fit);
    const auto tap = action("v2 stroke 1 dab .125 .75").action;
    assert(tap && tap->contactCount == 1 && tap->contacts[0].y == .75f &&
           tap->contacts[0].pressure == 1.f);
    const auto tap2d = action("v2 paint 1 -12 3 -12 3").action;
    assert(tap2d && tap2d->contactCount == 1);
    const auto pen = action("v2 paint 1 lower path -12,3,0 -10,-4,.6 12,0,1").action;
    assert(pen && pen->stroke == Stroke::Lower && pen->contactCount == 3 &&
           pen->contacts[0].pressure == 0 && pen->contacts[1].y == -4 &&
           pen->contacts[1].pressure == .6f && pen->contacts[2].x == 12);
    assert(action("v2 stroke 1 dab path .1,.2,.3").action->contacts[0].pressure == .3f);
    assert(action("v2 stroke 1 line path .3,.5,1 .7,.6,0").action->contactCount == 2);
    assert(action("v2 paint 1 erase path 0,1,1 0,2,1 0,3,1 0,4,1 0,5,1 0,6,1 0,7,1 0,8,1")
               .action->contactCount == 8);
    assert(action("v2 paint 1 lower -1 -2 5 6").action->stroke == Stroke::Lower);
    assert(action("v2 paint 1 erase -1 -2 5 6").action->stroke == Stroke::Erase);
    assert(action("v2 undo 1 scatter").action->history == History::Scatter);
    assert(action("v2 redo 1 channels").action->history == History::Channels);
}

void nodeProtocol(const auto& action) {
    assert(!action("v2 node 1").action && !action("v2 node 1 4 extra").action);
    assert(!action("v2 node 1 4294967295").action);
    assert(!action("v2 textures 1").action && !action("v2 textures 1 2 extra").action);
    assert(!action("v2 textures 1 4294967295").action);
    const auto textures = action("v2 textures 1 2").action;
    assert(textures && textures->verb == Verb::Textures && textures->node == 2);
    assert(std::string_view(textures->traceVerb.data()) == "textures");
    const auto node = action("v2 node 1 0").action;
    assert(node && node->verb == Verb::Node && node->node == 0);
    assert(action("v2 transform 1 4").action->node == 4);
    assert(action("v2 frame 1").action->verb == Verb::Frame);
    assert(action("v2 screen 1").action->verb == Verb::Screen);
    assert(action("v2 screen 1 11").action->node == 11);
    assert(!action("v2 screen 1 -2").action);
    assert(!action("v2 screen 1 4294967295").action);
    assert(!action("v2 screen 1 2 3").action);
    assert(action("v2 frame 1 terrain 0.3 0.5").action->verb == Verb::FrameTerrain);
    assert(action("v2 frame 1 camera 100 50 0 0 -1 0").action->verb == Verb::FrameCamera);
    assert(action("v2 frame 1 all").action->verb == Verb::FrameAll);
    assert(action("v2 bounds 1").action->verb == Verb::Bounds);
    assert(action("v2 bounds 1 4").action->node == 4);
    assert(action("v2 bounds 1 all").action->verb == Verb::SceneBounds);
    assert(action("v2 matrix 1 42").action->verb == Verb::Matrix);
    assert(action("v2 reference 1").action->cursor == -1);
    assert(action("v2 reference 1 4").action->cursor == 4);
    assert(action("v2 reference 1 0 unload").action->reference == ReferenceOp::Unload);
    assert(action("v2 reference 1 0 load").action->reference == ReferenceOp::Load);
    assert(action("v2 reference 1 0 reload").action->reference == ReferenceOp::Reload);
    assert(action("v2 gizmo 1").action->gizmo == GizmoSetting::Current);
    assert(action("v2 gizmo 1 pivot node").action->gizmo == GizmoSetting::Node);
    assert(action("v2 gizmo 1 pivot bounds").action->gizmo == GizmoSetting::Bounds);
    assert(action("v2 gizmo 1 space local").action->gizmo == GizmoSetting::Local);
    assert(action("v2 gizmo 1 space world").action->gizmo == GizmoSetting::World);
    assert(action("v2 gizmo 1 mode cycle").action->gizmo == GizmoSetting::Cycle);
    assert(action("v2 gizmo 1 mode move").action->gizmo == GizmoSetting::Move);
    assert(action("v2 gizmo 1 mode rotate").action->gizmo == GizmoSetting::Rotate);
    assert(action("v2 gizmo 1 mode scale").action->gizmo == GizmoSetting::Scale);
    assert(action("v2 rotate 1 4 -90 0 90").action->points[2] == 90);
    assert(action("v2 translate 1 4 0 1 2").action->verb == Verb::Translate);
    assert(action("v2 group 1").action->verb == Verb::Group);
    assert(action("v2 parent 1").action->verb == Verb::Parent);
    assert(action("v2 unparent 1").action->verb == Verb::Unparent);
    assert(!action("v2 group").action);
    assert(!action("v2 parent 1 4").action);
    assert(!action("v2 unparent 1 all").action);
    const auto contact = action("v2 ground 1 4 origin").action;
    assert(contact && contact->verb == Verb::Ground && contact->node == 4 &&
           contact->ground.anchor == editor::GroundAnchor::Origin);
    assert(action("v2 ground 1 4 base").action->ground.anchor == editor::GroundAnchor::Base);
    assert(!contact->ground.rawField && !action("v2 snap 1 base bed").action->ground.rawField);
    assert(action("v2 ground 1 4 origin field").action->ground.rawField);
    assert(action("v2 snap 1 origin field").action->ground.rawField);
    assert(action("v2 snap 1 base 0 39 field").action->ground.rawField);
    assert(!action("v2 snap 1 field").action && !action("v2 ground 1 4 field").action);
    assert(!action("v2 snap 1 origin bed field").action &&
           !action("v2 ground 1 4 base pond").action);
    const auto hit = action("v2 ground 1 4 contact").action;
    assert(hit && hit->ground.anchor == editor::GroundAnchor::Contact && !hit->ground.rawField);
    const auto fit = action("v2 snap 1 contact -.04 12 field").action;
    assert(fit && fit->ground.anchor == editor::GroundAnchor::Contact && fit->ground.rawField &&
           fit->points[1] == 12);
    assert(!action("v2 ground 1 4 contact base").action);
    const auto snap = action("v2 snap 1 base -0.125").action;
    assert(snap && snap->verb == Verb::Snap && snap->ground.anchor == editor::GroundAnchor::Base &&
           snap->points[0] == -.125f);
    assert(action("v2 snap 1 origin").action->points[0] == 0.f);
    const auto embedded = action("v2 snap 1 origin -0.5 39").action;
    assert(embedded && embedded->points[0] == -.5f && embedded->points[1] == 39);
    assert(action("v2 snap 1 base 0 100").action->points[1] == 100);
    for (const auto invalid : {"v2 ground 1 base",
                               "v2 ground 1 4",
                               "v2 ground 1 4 base 1",
                               "v2 ground 1 4 bad",
                               "v2 snap 1",
                               "v2 snap 1 bad",
                               "v2 snap 1 origin nan",
                               "v2 snap 1 base -4097",
                               "v2 snap 1 base 0 101",
                               "v2 snap 1 base 0 -1",
                               "v2 snap 1 origin 0 inf",
                               "v2 snap 1 base 0 0 0"})
        assert(!action(invalid).action);
    assert(action("v2 offset 1 -2 0 1").action->verb == Verb::Offset);
    assert(action("v2 spin 1 0 2 0 45").action->verb == Verb::Spin);
    assert(action("v2 resize 1 1.5").action->verb == Verb::Resize);
    assert(action("v2 scale 1 4 2 2 2").action->verb == Verb::Scale);
    assert(action("v2 ray 1 .5 .5").action->verb == Verb::Ray);
    const auto point = action("v2 project 42 -415 980.5 -8801").action;
    assert(point && point->verb == Verb::Project && point->scene == 42 &&
           point->points[0] == -415 && point->points[1] == 980.5f && point->points[2] == -8801);
    assert(action("v2 trace 1 5 2 1 0 -1 0").action->points[4] == -1);
    const auto footprint = action("v2 footprint 1 dab -415 -8801 .5").action;
    assert(footprint && footprint->verb == Verb::Footprint && footprint->points[2] == .5f);
    assert(footprint->sculptOperation(3) == 3);
    assert(action("v2 footprint 1 erase -1 0 0").action->stroke == Stroke::Erase);
    assert(action("v2 footprint 1 rake -1 0 1").action->sculptOperation(0) == 4);
    assert(action("v2 terrain 1 -415 -8801").action->verb == Verb::Terrain);
    assert(action("v2 canopy 1 -415 -8801").action->verb == Verb::Canopy);
    assert(action("v2 canopy 1 stand -415 -8801").action->verb == Verb::CanopyStand);
    assert(!action("v2 canopy 1 stand 0").action);
    assert(!action("v2 canopy 1 nan 0").action);
    assert(!action("v2 canopy 1 1 2 3").action);
    assert(action("v2 scatter 1 -415 -8801").action->verb == Verb::Scatter);
    assert(!action("v2 scatter 1 nan 0").action);
    assert(action("v2 graph 4").action->verb == Verb::Graph);
    const auto noise = action("v2 graph 4 add 7 noise 150.25 -123").action;
    const auto insert = action("v2 graph 4 insert 7 3 density slope").action;
    const auto preview = action("v2 graph 4 preview 7 0").action;
    assert(noise && noise->graphOp == Action::GraphOp::Add && noise->points[0] == 150.25f &&
           std::string_view(noise->term.data()) == "noise");
    assert(insert && insert->graphOp == Action::GraphOp::Insert && insert->cursor == 3 &&
           std::string_view(insert->wire.input.data()) == "density" &&
           std::string_view(insert->term.data()) == "slope");
    assert(preview && preview->graphOp == Action::GraphOp::Preview && !preview->cursor);
    assert(!action("v2 graph 4 preview 7 -1").action);
    assert(!action("v2 graph 4 add 7 noise nan 0").action);
    assert(!action("v2 graph 4 insert 0 3 density slope").action);
    const auto layout = action("v2 graph 4 move 7 3 -8 12.5").action;
    const auto bundle = action("v2 graph 4 bundle 7 3 oak_1").action;
    assert(bundle && bundle->verb == Verb::Graph && bundle->moveGraph == 7 && bundle->cursor == 3 &&
           std::string_view(bundle->term.data()) == "oak_1");
    assert(!action("v2 graph 4 bundle 7 3 ../outside").action);
    assert(layout && layout->verb == Verb::Graph && layout->moveGraph == 7 && layout->cursor == 3 &&
           layout->points[0] == -8 && layout->points[1] == 12.5f);
    for (auto line : {"v2 graph 3 move 0 4 0 0",
                      "v2 graph 3 move 1 0 0 0",
                      "v2 graph 3 move 1 2 0 nan",
                      "v2 graph 3 move 1 2 1000001 0",
                      "v2 graph 3 move 1 2 1 2 3"})
        assert(!action(line).action);
    assert(action("v2 graph 4 9").action->cursor == 9);
    assert(action("v2 source 4 7 3").action->source.kind == SourceKind::Current);
    assert(action("v2 source 4 7 3 scene").action->source.kind == SourceKind::Scene);
    assert(action("v2 source 4 7 3 analytic").action->source.kind == SourceKind::Analytic);
    const auto groupSource = action("v2 source 4 7 3 group 0").action;
    assert(groupSource && groupSource->verb == Verb::Source && groupSource->source.group == 0 &&
           groupSource->source.kind == SourceKind::Group);
    assert(action("v2 prototype 4 7 3").action->prototype.op == PrototypeOp::Get);
    assert(action("v2 prototype 4 7 3 add").action->prototype.op == PrototypeOp::Add);
    assert(action("v2 prototype 4 7 3 2 remove").action->prototype.op == PrototypeOp::Remove);
    const auto row = action("v2 prototype 4 7 3 2 0.1 3").action;
    assert(row && row->verb == Verb::Prototype && row->prototype.op == PrototypeOp::Set &&
           row->prototype.row == 2 && row->points[0] == .1f && row->points[1] == 3);
    const auto knob = action("v2 knob 4 7 3 origin 10 0 -11.5").action;
    assert(knob && knob->verb == Verb::Knob && knob->knob.count == 3 && knob->knob.graph == 7 &&
           knob->knob.node == 3 && knob->points[2] == -11.5f &&
           std::string_view(knob->knob.name.data()) == "origin");
    assert(!action("v2 knob 4 7 3").action->knob.name[0]);
    assert(!action("v2 knob 4 7 3 origin").action->knob.count);
    const auto wire = action("v2 wire 4 7 3 density 2 out").action;
    assert(wire && wire->verb == Verb::Wire && wire->wire.edit && wire->wire.graph == 7 &&
           wire->wire.to == 3 && wire->wire.from == 2 &&
           std::string_view(wire->wire.input.data()) == "density" &&
           std::string_view(wire->wire.output.data()) == "out");
    assert(!action("v2 wire 4 7 3 density").action->wire.edit);
    assert(action("v2 wire 4 7 3 density clear").action->wire.edit);
    for (auto line : {"v2 graph 3 -1",
                      "v2 graph 3 4294967296",
                      "v2 prototype 4 0 3",
                      "v2 prototype 4 7 0",
                      "v2 prototype 4 7 3 -1",
                      "v2 prototype 4 7 3 1 1",
                      "v2 prototype 4 7 3 add 0",
                      "v2 prototype 4 7 3 2 nan 3",
                      "v2 source 4 0 3",
                      "v2 source 4 3 0",
                      "v2 source 4 3 1 group",
                      "v2 source 4 3 1 group -1",
                      "v2 source 4 3 1 group 2147483647",
                      "v2 source 4 3 1 scene 0",
                      "v2 source 4 3 1 switch",
                      "v2 knob 3 1",
                      "v2 knob 3 0 2",
                      "v2 knob 3 1 0",
                      "v2 knob 3 1 4 origin 1 2 3 4",
                      "v2 knob 3 1 4 bad-name",
                      "v2 knob 3 1 4 scale nan",
                      "v2 knob 3 1 4 scale 1e99",
                      "v2 wire 3 1 4",
                      "v2 wire 3 0 4 density",
                      "v2 wire 3 1 0 density",
                      "v2 wire 3 1 4 b 1",
                      "v2 wire 3 1 4 a-b",
                      "v2 wire 3 1 4 a 0 out",
                      "v2 wire 3 1 4 a 3 out x",
                      "v2 wire 3 1 4 0123456789012345678901234",
                      "v2 wire 3 1 4 a 3 out="})
        assert(!action(line).action);
    assert(action("v2 pin 3").action->pin == Pin::Current);
    assert(action("v2 pin 3 clear").action->pin == Pin::Clear);
    assert(action("v2 pin 3 value 0").action->pin == Pin::Value);
    assert(action("v2 pin 3 rejected 12").action->pin == Pin::Rejected);
    assert(!action("v2 pin 3 rejected -1").action);
    assert(action("v2 graph 3 control 2 5 scale on").action->graphOp == Action::GraphOp::Expose);
    assert(action("v2 graph 3 control 2 5 scale off").action->graphOp == Action::GraphOp::Hide);
    assert(!action("v2 graph 3 control 2 5 scale toggle").action);
    assert(action("v2 pin 3 pick .2 .3").action->pin == Pin::Pick);
    assert(action("v2 pin 3 map -415 -8801 4").action->pin == Pin::Map);
    const auto pin = action("v2 pin 3 id 000000000000002aFEDcba9800000001").action;
    assert(pin && pin->verb == Verb::Pin && pin->pin == Pin::Id && pin->stable[0] == 0 &&
           pin->stable[1] == 42 && pin->stable[2] == 0xfedcba98 && pin->stable[3] == 1);
    for (auto line : {"v2 pin",
                      "v2 pin 0",
                      "v2 pin 3 clear x",
                      "v2 pin 3 pick 1 0",
                      "v2 pin 3 pick 0 nan",
                      "v2 pin 3 value -1",
                      "v2 pin 3 value 4294967295",
                      "v2 pin 3 map 3 2 0",
                      "v2 pin 3 map 0 1 4100",
                      "v2 pin 3 id 0",
                      "v2 pin 3 id 000000000000002afedcba980000000x",
                      "v2 pin 3 id 000000000000002afedcba98000000010"})
        assert(!action(line).action);
    const auto nearPoint = action("v2 nearby 1 -415 -8801 4.5").action;
    assert(nearPoint && nearPoint->verb == Verb::Nearby && nearPoint->points[2] == 4.5f);
    assert(!action("v2 nearby 1 -415 -8801").action);
    assert(!action("v2 nearby 1 5 -10 -4").action);
    assert(!action("v2 nearby 1 5 -10 0").action);
    assert(!action("v2 nearby 1 5 -10 inf").action);
    assert(!action("v2 nearby 1 nan -10 4").action);
    assert(action("v2 ecotope 1 0").action->verb == Verb::Ecotope);
    assert(action("v2 ecotope 1 15").action->cursor == 15);
    assert(action("v2 children 1 0 0").action->verb == Verb::Children);
    assert(action("v2 children 1 32 19").action->node == 32);
    assert(action("v2 children 1 32 19").action->cursor == 19);
    assert(!action("v2 children 1 0").action);
    assert(!action("v2 children 1 0 -1").action);
    assert(!action("v2 children 1 0 4294967295").action);
    assert(!action("v2 children 1 4294967295 0").action);
    assert(action("v2 selection 1 0").action->verb == Verb::Selection);
    assert(action("v2 selection 1 12").action->cursor == 12);
    assert(!action("v2 selection 1").action);
    assert(!action("v2 selection 1 2 3").action);
    assert(!action("v2 selection 1 -1").action);
    assert(!action("v2 selection 1 4294967296").action);
}

void renderProtocol(const auto& action, const std::string& guid) {
    assert(action("v2 box 1 12 0 0 1 1").action->cursor == 12);
    assert(action("v2 box 1 0 0 0 1 1").action->verb == Verb::Box);
    assert(action("v2 marquee 1 replace 0 0 1 1").action->verb == Verb::Marquee);
    assert(action("v2 marquee 1 add 0 0 1 1").action->verb == Verb::AddMarquee);
    assert(!action("v2 box 1 -1 0 0 1 1").action);
    assert(!action("v2 box 1 4294967296 0 0 1 1").action);
    assert(!action("v2 box 1 0 0 1 1").action);
    assert(!action("v2 marquee 1 0 0 1 1").action);
    assert(!action("v2 marquee 1 clear 0 0 1 1").action);
    assert(!action("v2 marquee 1 add 0 1 1 0").action);
    assert(!action("v2 marquee 1 add 0 0 nan 1").action);
    assert(action("v2 region 1 0 0 1 1").action->verb == Verb::Region);
    assert(action("v2 markers 1 0 0 1 1").action->verb == Verb::Markers);
    assert(!action("v2 markers 1 0 0 1 1.1").action);
    assert(!action("v2 markers 1 0 .4 .5 .4").action);
    assert(action("v2 pixels 1 .1 .1 .9 .9").action->verb == Verb::Pixels);
    assert(!action("v2 pixels 1 0 0 2 1").action);
    assert(action("v2 levelpages 1").action->level.op == LevelOp::Status);
    assert(action("v2 levelpages 1 open").action->level.op == LevelOp::Open);
    assert(!action("v2 levelpages 1 connect ../remote").action);
    assert(!action("v2 levelpages 1 keep-local a b").action);
    assert(action("v2 levelpages 1 merge 00000000000000000000000000000001 "
                  "00000000000000000000000000000003")
               .action->level.op == LevelOp::Merge);
    assert(!action("v2 levelpages 1 merge a b").action);
    assert(action("v2 levelpages 1 keep-local 00000000000000000000000000000001 "
                  "00000000000000000000000000000003")
               .action->level.op == LevelOp::KeepLocal);
    assert(!action("v2 levelpages 1 exclusive 00000000000000000000000000000001 -1 0 3601").action);
    assert(action("v2 levelpages 1 checkout 00000000000000000000000000000001 -1 0 0").action);
    assert(!action("v2 levelpages 1 checkout 00000000000000000000000000000001 -1 0 -1").action);
    assert(!action("v2 levelpages 1 checkout 00000000000000000000000000000001 -1 0 0 file").action);
    assert(action("v2 levelpages 1 hold 00000000000000000000000000000001 -1 0 7 120").action);
    assert(!action("v2 levelpages 1 hold 00000000000000000000000000000001 -1 0 0 120").action);
    assert(!action("v2 levelpages 1 hold 00000000000000000000000000000001 -1 0 7 0").action);
    assert(action("v2 levelpages 1 watch 00000000000000000000000000000001 -1 0 notify")
               .action->level.x == -1);
    assert(!action("v2 levelpages 1 watch 00000000000000000000000000000001 0 0 invalid").action);
    {
        using Op = Action::ThumbnailOp;
        assert(action("v2 thumbnail 1").action->thumbnail == Op::Inspect);
        assert(action("v2 thumbnail 1 close").action->thumbnail == Op::Close);
        const auto preview = action("v2 thumbnail 1 show 0123456789abcdef0123456789abcdef cube");
        assert(preview.action->thumbnail == Op::Cube);
        assert(std::string(preview.action->term.data()) == "0123456789abcdef0123456789abcdef");
        assert(action("v2 thumbnail 1 save 0123456789abcdef0123456789abcdef sphere")
                   .action->thumbnail == Op::SaveSphere);
        assert(action("v2 thumbnail 1 show 0123456789abcdef0123456789abcdef plane")
                   .action->thumbnail == Op::Plane);
        assert(action("v2 thumbnail 1 save 0123456789abcdef0123456789abcdef plane")
                   .action->thumbnail == Op::SavePlane);
        assert(!action("v2 thumbnail 1 save ../out.png sphere").action);
        assert(!action("v2 thumbnail 1 show 0123456789abcdef0123456789abcdef grid").action);
        assert(!action("v2 thumbnail 1 save 0123456789abcdef0123456789abcdef").action);
        assert(!action("v2 thumbnail 1 close now").action);
        Result r;
        r.scene = UINT64_MAX;
        auto& info = r.data.emplace<ThumbnailInfo>();
        std::copy_n(preview.action->term.begin(), 32, info.guid.begin());
        info.open = info.ready = true;
        info.shape = "cube";
        info.save = "pending";
        assert(format(r).size() <= maxReply);
        assert(format(r).ends_with(
            " open=1 material=0123456789abcdef0123456789abcdef shape=cube ready=1 save=pending\n"));
    }
    assert(action("v2 rayscene 1").action->verb == Verb::RayScene);
    assert(!action("v2 rayscene 1 on").action);
    assert(action("v2 rayscene 1 inspect").action->rayOp == Action::RayOp::Status);
    assert(action("v2 rayscene 1 close").action->rayOp == Action::RayOp::Close);
    assert(action("v2 rayscene 1 stats").action->rayOp == Action::RayOp::Stats);
    {
        Result r;
        r.scene = UINT64_MAX;
        auto& info = r.data.emplace<RayInspectionInfo>();
        info.generation = UINT64_MAX;
        info.requested = {6, 1, 100, 32};
        info.cell = 1;
        info.openings = 100;
        info.radius = 32;
        info.x = info.z = -31250;
        info.stamps = info.tiles = info.split = info.lower = info.upper = info.holes =
            info.triangles = UINT32_MAX;
        assert(format(r).size() <= maxReply);
        info.statsOnly = true;
        assert(format(r).size() <= maxReply && format(r).find(" tris=") != std::string::npos);
    }
    assert(action("v2 rayscene 1 rebuild-crowns").action->rayOp == Action::RayOp::RebuildCrowns);
    assert(action("v2 rayscene 1 graph").action->rayOp == Action::RayOp::Graph);
    assert(!action("v2 rayscene 1 graph path").action);
    assert(!action("v2 rayscene 1 rebuild-crowns other").action);
    assert(action("v2 rayscene 1 ground").action->rayOp == Action::RayOp::Ground);
    assert(action("v2 rayscene 1 rebuild-ground").action->rayOp == Action::RayOp::RebuildGround);
    assert(!action("v2 rayscene 1 rebuild-ground extra").action);
    assert(action("v2 rayscene 1 rebuild").action->rayOp == Action::RayOp::Rebuild);
    assert(action("v2 rayscene 1 save").action->rayOp == Action::RayOp::Save);
    assert(action("v2 rayscene 1 load").action->rayOp == Action::RayOp::Load);
    assert(action("v2 rayscene 1 inspect base 2 15 32").action->ray.radius == 32);
    assert(!action("v2 rayscene 1 inspect base 2 15 33").action);
    assert(!action("v2 rayscene 1 load file").action);
    const auto rays = action("v2 rayscene 1 inspect layers auto 0");
    assert(rays.action && rays.action->rayOp == Action::RayOp::Set && rays.action->ray.view == 1 &&
           rays.action->ray.cell == 1 && rays.action->ray.openings == 0);
    assert(action("v2 rayscene 1 inspect probe 8 100").action->ray.cell == 4);
    assert(!action("v2 rayscene 1 inspect base 3 20").action);
    assert(!action("v2 rayscene 1 inspect me auto 20").action);
    assert(!action("v2 rayscene 1 inspect base off 101").action);
    assert(!action("v2 rayscene 1 inspect base 2 -1").action);
    assert(!action("v2 rayscene 1 inspect layers 4").action);
    assert(action("v2 memory 1").action->verb == Verb::Memory);
    assert(!action("v2 memory 1 extra").action);
    assert(!action("v2 memory 1").action->uploadsOnly);
    assert(action("v2 memory 1 uploads").action->uploadsOnly);
    assert(!action("v2 memory 1 uploads extra").action);
    assert(action("v2 gpu 1").action->verb == Verb::Gpu);
    assert(action("v2 gpu 1").action->gpuFrame == 0);
    const auto pass = action("v2 gpu 1 18446744073709551615 0").action;
    assert(pass && pass->gpuFrame == UINT64_MAX && pass->cursor == 0);
    for (auto invalid : {"v2 gpu 1 0 0",
                         "v2 gpu 1 1",
                         "v2 gpu 1 1 -1",
                         "v2 gpu 1 2 4294967296",
                         "v2 gpu 1 -1 0",
                         "v2 gpu 1 1 0 detail"})
        assert(!action(invalid).action);
    assert(action("v2 render 1").action->verb == Verb::Render);
    assert(!action("v2 render 1 lit").action);
    assert(action("v2 view 1").action->view == View::Current);
    assert(action("v2 view 1 matcap").action->view == View::MatCap);
    assert(action("v2 exchange 1").action->exchange == ExchangeOp::Query);
    assert(action("v2 exchange 1 review").action->exchange == ExchangeOp::Review);
    assert(action("v2 exchange 1 review photoshop").action->exchange ==
           ExchangeOp::ReviewPhotoshop);
    assert(action("v2 exchange 1 copy").action->exchange == ExchangeOp::Copy);
    {
        const auto ex = action("v2 exchange 1 export tiff all flip").action;
        assert(ex && ex->exchange == ExchangeOp::Export && ex->exchangeMetres &&
               ex->exchangeMasks && ex->exchangeFlip);
        const auto png = action("v2 exchange 1 export png").action;
        assert(png && !png->exchangeMetres && !png->exchangeMasks && !png->exchangeFlip);
        for (auto line : {"v2 exchange 1 open",
                          "v2 exchange 1 copy ../scene",
                          "v2 exchange 1 export",
                          "v2 exchange 1 export raw",
                          "v2 exchange 1 export tiff all all",
                          "v2 exchange 1 export png ../folder",
                          "v2 exchange 1 review folder"})
            assert(!action(line).action);
        Result r;
        r.scene = UINT64_MAX;
        auto& info = r.data.emplace<ExchangeInfo>();
        info.job = "reviewed";
        info.folderId = guid;
        info.tiles = info.height = info.masks = UINT64_MAX;
        assert(format(r).size() <= maxReply);
        info.job = "copied";
        info.asset = info.sceneAsset = guid;
        assert(format(r).size() <= maxReply &&
               format(r).find("scene_asset=" + guid) != std::string::npos);
    }
    assert(action("v2 resolution 1").action->resolution == ResolutionOp::Query);
    assert(action("v2 resolution 1 preset balanced").action->resolution == ResolutionOp::Preset);
    assert(action("v2 resolution 1 spacing 4.5").action->gridSpacing == 4.5f);
    assert(action("v2 resolution 1 grid 8192").action->gridWidth == 8192);
    assert(action("v2 resolution 1 channel 2").action->resolution == ResolutionOp::Channel);
    assert(action("v2 resolution 1 copy").action->resolution == ResolutionOp::Copy);
    assert(action("v2 resolution 1 assets").action->resolution == ResolutionOp::Assets);
    const auto resized = action("v2 resolution 1 resize 2048 4096 8192 nearest");
    assert(resized.action && resized.action->resolution == ResolutionOp::Resize &&
           resized.action->gridWidth == 4096 && resized.action->gridMask == 8192 &&
           resized.action->gridSpacing == 2048 && resized.action->gridFilter == 1);
    {
        Result r;
        r.scene = UINT64_MAX;
        auto& copy = r.data.emplace<ResolutionInfo>();
        copy.source = copy.width = copy.cooked = 8192;
        copy.pitch = copy.sourcePitch = copy.world = 12345.678f;
        copy.divisors.fill(4);
        copy.job = "building";
        assert(format(r).size() <= maxReply);
        copy.job = "ready";
        copy.terrain = copy.sceneAsset = guid;
        assert(format(r).size() <= maxReply &&
               format(r).find("scene_asset=" + guid) != std::string::npos);
    }
    {
        Result r;
        r.scene = UINT64_MAX;
        auto& grid = r.data.emplace<ResolutionInfo>();
        grid.channelCount = 20;
        grid.channel = editor::ecotope::GridChannel{
            "S2", "placement.density", "G > RG.R", "UNORM8", 20480, 10240, 40000};
        const auto text = format(r);
        assert(text.size() <= maxReply &&
               text.find("tpm=0.512 cooked_tpm=0.256") != std::string::npos);
        r.data.emplace<MapInfo>(MapInfo{true, true, true, false, false, "paint", 0, 0, 1});
        assert(format(r).find("opacity=1") != std::string::npos);
    }
    assert(action("v2 resolution 1 saved").action->resolution == ResolutionOp::Saved);
    for (const auto* line : {"v2 resolution 1 channel -1",
                             "v2 resolution 1 channel 1 x",
                             "v2 resolution 1 grid 0",
                             "v2 resolution 1 spacing nan",
                             "v2 resolution 1 resize 0 2048 512 adaptive",
                             "v2 resolution 1 resize 2048 4096 1024 bad",
                             "v2 resolution 1 spacing -1",
                             "v2 resolution 1 copy ../scene",
                             "v2 resolution 1 grid 20.5",
                             "v2 resolution 1 preset /x"})
        assert(!action(line).action);
    {
        using editor::coverage::AddBox;
        struct Cell {
            int32_t x, y, z;
            uint32_t cascade;
            auto operator<=>(const Cell&) const = default;
        };
        std::set<Cell> cells;
        assert(!AddBox(cells, {-14, -14, 0}, {0, 28, 14}, 14, 0, 512));
        assert(cells.size() == 3 && cells.contains({-1, -1, 0, 0}) &&
               cells.contains({-1, 1, 0, 0}));
        assert(!AddBox(cells, {-12, 0, 2}, {-1, 28, 10}, 14, 0, 512) && cells.size() == 3);
        assert(!AddBox(cells, {-14, -14, 0}, {0, 28, 14}, 28, 1, 512) && cells.size() == 5);
        assert(AddBox(cells, {0, 0, 0}, {0, 1, 1}, 14, 0, 512));
        assert(AddBox(cells, {0, 0, 0}, {1e30, 1, 1}, 14, 0, 512));
        assert(AddBox(cells, {0, 0, 0}, {14, 14 * 513, 14}, 14, 0, 512));
        assert(cells.size() == 5);
        assert(AddBox(cells, {0, 0, 0}, {1, 1, 1}, 14, 0, 5));
    }
    assert(action("v2 pages 1").action->pages == PageOp::Status);
    const auto volumes = action("v2 pages 1 plan volumes 0 0 solar 16 512");
    assert(volumes.action && volumes.action->plan.area == PageArea::Volumes);
    assert(!action("v2 pages 1 plan volumes 0 1 solar 16 512").action);
    const auto relief = action("v2 pages 1 start landscape 1 4 fixed 16 512");
    assert(relief.action && relief.action->plan.area == PageArea::Landscape);
    const auto plan = action("v2 pages 1 plan terrain 1 4 solar 16 512");
    assert(plan.action && plan.action->plan.area == PageArea::Terrain &&
           plan.action->plan.radius == 4);
    for (int c : {2, 3}) {
        auto layer = action("v2 pages 1 plan terrain " + std::to_string(c) + " 0 solar 1 16");
        assert(layer.action && layer.action->plan.cascade == c);
    }
    assert(!action("v2 pages 1 plan terrain 4 0 solar 1 16").action);
    assert(action("v2 pages 1 start pins 0 0 fixed 1 16").action->pages == PageOp::Start);
    assert(action("v2 pages 1 hour 12.5").action->points[0] == 12.5f);
    assert(!action("v2 pages 1 hour nan").action && !action("v2 pages 1 hour 24").action);
    assert(!action("v2 pages 1 start pins 0 4 solar 1 64").action);
    assert(!action("v2 pages 1 plan terrain 0 5 solar 1 64").action);
    assert(!action("v2 pages 1 plan pivot -1 0 solar 0 64").action);
    assert(!action("v2 pages 1 plan pivot 0 0 solar 1 1025").action);
    assert(action("v2 probe 1").action->verb == Verb::Probe);
    assert(action("v2 probe 1 arm").action->probe == Probe::Arm);
    assert(action("v2 probe 1 camera").action->probe == Probe::Camera);
    assert(action("v2 probe 1 set 1.65 8").action->probe == Probe::Set);
    assert(action("v2 probe 1 place 0.1 0.9").action->probe == Probe::Place);
    assert(!action("v2 probe 1 place 0.5 1").action && !action("v2 probe 1 set 0 0").action);
    assert(!action("v2 probe 1 place 0 nan").action && !action("v2 probe 1 set -1 8").action);
    assert(action("v2 layout 1").action->verb == Verb::Layout);
    assert(action("v2 layout 1 single").action->layout == Layout::Single);
    assert(action("v2 layout 1 light").action->layout == Layout::Light);
    {
        assert(action("v2 notes 1").action->verb == Verb::Notes);
        assert(action("v2 notes 1 get 5 0 15").action->note.offset == 15);
        const auto add = action("v2 notes 1 add 5 hint 1 4.2 -1 Caf%C3%A9%0Awest");
        assert(add.action && add.action->note.kind == 1 && add.action->note.op == NoteOp::Add);
        assert(std::string_view(add.action->note.text.data()) == "Caf\xc3\xa9\nwest");
        assert(action("v2 notes 1 edit 5 12 task 0 0 0 Rock").action->note.index == 12);
        assert(action("v2 notes 1 delete 5 2").action->note.op == NoteOp::Delete);
        for (auto line : {"v2 notes 1 get 1 0 384",
                          "v2 notes 1 delete 0 0",
                          "v2 notes 1 delete 3 -1",
                          "v2 notes 1 delete 3 256",
                          "v2 notes 1 edit 1 2 none 0 0 0 ok",
                          "v2 notes 1 get 1",
                          "v2 notes 1 add 1 hint nan 0 0 hi",
                          "v2 notes 1 add 1 hint 1 2 3 %00",
                          "v2 notes 1 add 1 lore 0 0 0 %20%0A",
                          "v2 notes 1 add 1 lore 0 0 0 %80"})
            assert(!action(line).action);
        assert(!action("v2 notes 1 add 1 hint 0 0 0 " + std::string(385, 'x')).action);
        Result page;
        page.scene = UINT64_MAX;
        auto& note = page.data.emplace<NotesInfo>();
        note.index = 255;
        note.revision = UINT64_MAX;
        note.position = {-1.234567e-12f, 256, -345.6f};
        for (int i = 0; i < 96; ++i)
            note.text += "\xf0\x9f\x8c\xb2";
        std::string joined;
        do {
            const auto response = format(page);
            assert(response.size() <= maxReply && response.starts_with("v2 ok "));
            const auto begin = response.find(" text=") + 6;
            joined += response.substr(begin, response.size() - begin - 1);
            const auto next = unsigned(std::stoul(response.substr(response.find(" next=") + 6)));
            assert(!next || (next > note.offset && next < note.text.size() && next % 4 == 0));
            note.offset = next;
        } while (note.offset);
        assert(joined.size() == 96 * 12);
        note.offset = 1;
        assert(format(page) == "v2 error bad_offset\n");
    }
    assert(action("v2 lighting 1 readback 1").action->lighting == Lighting::Readback);
    assert(!action("v2 lighting 1 readback 2").action);
    assert(action("v2 vertex-paint 1").action->layerOp == LayerOp::Status);
    assert(action("v2 vertex-paint 1 stroke 0.1,0.2,0.7 0.5,0.2,1").action->contactCount == 2);
    assert(!action("v2 vertex-paint 1 stroke 0.1,-0.5,1").action);
    assert(!action("v2 vertex-paint 1 layer 4").action);
    assert(!action("v2 vertex-paint 1 radius nan").action);
    assert(!action("v2 vertex-paint 1 strength 1.1").action);
    assert(!action("v2 vertex-paint 1 save other").action);
    assert(action("v2 console 1").action->consoleOp == ConsoleOp::Status);
    assert(action("v2 console 1 next 123").action->consoleDefault);
    assert(action("v2 console 1 next 1 error").action->consoleLevel ==
           editor::console::Level::Error);
    assert(action("v2 console 1 level trace").action->consoleOp == ConsoleOp::Level);
    assert(!action("v2 console 1 next -1").action);
    assert(!action("v2 console 1 level verbose").action);
    assert(!action("v2 console 1 clear now").action);
    assert(action("v2 select-mode 1 cycle").action->selection == Selection::Cycle);
    assert(action("v2 select-mode 1").action->selection == Selection::Status);
    assert(!action("v2 select-mode 1 edge").action);
    {
        using L = editor::console::Level;
        editor::console::History h;
        h.append(L::Warning, "warning\r\nnext");
        h.append(L::Trace, "trace");
        h.append(L::Info, "event");
        assert(h.count(L::Error) == 0 && h.count(L::Warning) == 2 && h.count(L::Info) == 3);
        assert(h.after(L::Warning, 1)->text == "next" && !h.after(L::Warning, 2));
        for (size_t i = 0; i < h.capacity; i++)
            h.append(L::Trace, "tick");
        assert(h.first() == 5 && h.size() == h.capacity && h.count(L::Info) == 0);
        h.append(L::Error, "last");
        assert(h.snapshot(L::Info) == "[error] last\n");
        auto last = h.last();
        h.clear();
        assert(h.first() == last + 1 && h.size() == 0 && !h.after(L::Trace, 0));
        std::string longText(h.maxBytes - 4, 'X');
        h.append(L::Info, longText + "\xe2\x82\xac" + "12");
        assert(h.at(L::Info, 0).text == longText + "...");
        Result result{.scene = UINT64_MAX};
        auto& row = result.data.emplace<ConsoleInfo>();
        row.query = true;
        row.level = L::Warning;
        row.first = row.last = row.id = UINT64_MAX;
        row.text = "line 1\n= %" + longText;
        const auto encoded = format(result);
        assert(encoded.size() <= 256 &&
               encoded.find("cut=1 text=line%201%0A%3D%20%25") != std::string::npos);
    }
    assert(action("v2 lighting 1 spot").action->lighting == Lighting::Spot);
    assert(action("v2 lighting 1 face 5").action->lighting == Lighting::Face);
    assert(action("v2 lighting 1 affected").action->lighting == Lighting::Affected);
    assert(action("v2 lighting 1 paths").action->lighting == Lighting::Paths);
    assert(!action("v2 lighting 1 paths 1").action);
    auto passQuery = action("v2 lighting 1 pass GPUSceneCascadeBuild").action;
    assert(passQuery && passQuery->lighting == Lighting::Performance && !passQuery->panelOpen);
    assert(std::string_view(passQuery->term.data()) == "GPUSceneCascadeBuild");
    assert(std::string_view(action("v2 lighting 1 pass Render%20Scene").action->term.data()) ==
           "Render Scene");
    assert(!action("v2 lighting 1 pass Frame").action);
    assert(!action("v2 lighting 1 pass").action);
    assert(!action("v2 lighting 1 pass Main 1").action);
    assert(!action("v2 lighting 1 pass Main%00").action);
    assert(action("v2 lighting 1 tile 3 2").action->tileY == 2);
    assert(!action("v2 lighting 1 tile -1 0").action);
    assert(!action("v2 lighting 1 point 1").action);
    assert(action("v2 lighting 1 faces 0").action->lighting == Lighting::ShadowFaces);
    assert(action("v2 lighting 1 faces 63").action->points[0] == 63.f);
    assert(!action("v2 lighting 1 faces 64").action);
    assert(!action("v2 lighting 1 faces -1").action);
    assert(!action("v2 lighting 1 faces 1.5").action);
    assert(action("v2 lighting 1 bounce 1").action->points[0] == 1.f);
    assert(action("v2 lighting 1 bounce 0").action->points[0] == 0.f);
    assert(!action("v2 lighting 1 bounce 0.5").action);
    assert(!action("v2 lighting 1 bounce 2").action);
    assert(!action("v2 lighting 1 range nan").action);
    assert(!action("v2 lighting 1 outer 90").action);
    assert(!action("v2 lighting 1 face 6").action);
    assert(!action("v2 lighting 1 face 1.5").action);
    assert(!action("v2 lighting 1 overlay 2").action);
    assert(!action("v2 lighting 1 ceiling 0").action);
    assert(action("v2 layout 1 quad").action->layout == Layout::Quad);
    assert(action("v2 layout 1 focus").action->layout == Layout::Focus);
    assert(action("v2 layout 1 panels").action->layout == Layout::Panels);
    assert(action("v2 layout 1 helpers-main").action->layout == Layout::HelpersMain);
    assert(action("v2 layout 1 helpers-all").action->layout == Layout::HelpersAll);
    assert(!action("v2 layout 1 helpers").action);
    assert(!action("v2 layout 1 toggle").action && !action("v2 layout 1 quad focus").action);
    assert(!action("v2 particle 1 motion 2").action->particle.writes());
    assert(action("v2 particle 1 motion 2 skinned").action->particle.writes());
    assert(action("v2 particle 1 motion 2 wall").action->particle.writes());
    assert(action("v2 particle 1 motion 2 settle 0.6").action->particle.value[0] == 0.6f);
    assert(!action("v2 particle 1 motion 2 settle").action);
    assert(!action("v2 particle 1 motion 2 surface 1").action);
    assert(!action("v2 particle 1 stage pixels").action->particle.writes());
    assert(!action("v2 particle 1 stage status 2").action->particle.writes());
    assert(action("v2 particle 1 stage status 2").action->particle.id == 2);
    assert(!action("v2 particle 1 stage status 0").action);
    assert(!action("v2 particle 1 stage status 2 4").action);
    assert(action("v2 particle 1 stage solo 2").action->particle.writes());
    assert(action("v2 particle 1 stage camera -12 23 8").action->particle.value[2] == 8);
    assert(!action("v2 particle 1 stage camera 2 3").action);
    assert(!action("v2 particle 1 stage solo").action);
    assert(!action("v2 particle 1 stage graph 1").action);
    assert(!action("v2 particle 1 stage pause 1").action);
    assert(action("v2 workspace 1 particles").action->workspace == editor::Workspace::Particles);
    assert(action("v2 effect 1").action->verb == Verb::Effect);
    assert(action("v2 effect 1 copy").action->effect == editor::particles::FileOp::Copy);
    assert(!action("v2 effect 1 save other.tourfx").action);
    const auto particle = action("v2 particle 1 param 2 color .2 .3 .4").action;
    assert(particle && particle->verb == Verb::Particle && particle->particle.writes() &&
           particle->particle.value[2] == .4f);
    assert(!action("v2 particle 1 param 2 color 1 1").action);
    assert(!action("v2 particle 1 param 2 lifetime inf").action);
    assert(!action("v2 particle 1 add custom").action);
    assert(!action("v2 particle 1 remove 0").action);
    assert(!action("v2 particle 1 connect 2 -1").action);
    assert(action("v2 particle 1 add terrain 2").action->particle.to == 2);
    assert(!action("v2 particle 1 link 1").action->particle.writes());
    assert(!action("v2 particle 1 param 2 lifetime").action->particle.writes());
}

void workspaceProtocol(const auto& action, const std::string& guid) {
    const auto panel = action("v2 panel 1 channels hide").action;
    assert(panel && panel->verb == Verb::Panel && panel->panelOpen == false &&
           std::string_view(panel->term.data()) == "channels");
    assert(!action("v2 panel 1 tools").action->panelOpen);
    const auto detach = action("v2 panel 1 viewport detach").action;
    assert(detach && detach->separateWindow == true && !detach->panelOpen);
    const auto dock = action("v2 panel 1 particles dock").action;
    assert(dock && dock->separateWindow == false && !dock->panelOpen);
    assert(!action("v2 panel 1 viewport detach extra").action);
    assert(!action("v2 panel 1 tools toggle").action && !action("v2 panel 1 ../x").action);
    assert(!action("v2 theme 1").action->theme);
    for (size_t i = 0; i < editor::themeNames.size(); ++i) {
        const auto theme = action("v2 theme 1 " + std::string(editor::themeNames[i])).action;
        assert(theme && theme->verb == Verb::Theme && theme->theme == i);
    }
    assert(!action("v2 theme 1 blue").action && !action("v2 theme 1 graphite 2").action);
    const auto workspace = action("v2 workspace 1 animation").action;
    assert(workspace && workspace->verb == Verb::WorkspaceMode &&
           workspace->workspace == editor::Workspace::Animation);
    assert(!action("v2 workspace 1").action->workspace);
    assert(action("v2 clip 1").action->verb == Verb::Clip);
    assert(action("v2 openprefab 1 " + guid).action->verb == Verb::OpenPrefab);
    assert(!action("v2 openprefab 1 ../bad.tour").action);
    assert(action("v2 clip 1 reload").action->animation == AnimationOp::Reload);
    assert(!action("v2 clip 1 reload path.anim").action);
    assert(!action("v2 machine 1 reload").action);
    assert(action("v2 clip 1 follow 1").action->animation == AnimationOp::Follow);
    assert(action("v2 clip 1 follow 0").action->cursor == 0);
    assert(!action("v2 clip 1 follow 2").action);
    assert(action("v2 clip 1 joint 8").action->cursor == 8);
    assert(!action("v2 clip 1 joint -1").action);
    assert(action("v2 clip 1 seek 1.25").action->animationValue == 1.25);
    assert(action("v2 clip 1 add sound step").action->animation == AnimationOp::EditTag);
    assert(action("v2 clip 1 set 3 effect dust").action->edit == CueEdit::Set);
    assert(action("v2 clip 1 remove 8").action->edit == CueEdit::Remove);
    assert(action("v2 clip 1 save").action->animation == AnimationOp::SaveTags);
    assert(action("v2 clip 1 discard").action->animation == AnimationOp::DiscardTags);
    assert(!action("v2 clip 1 set 2 body dust").action);
    assert(!action("v2 clip 1 remove -1").action);
    assert(action("v2 orient 1 prefab top").action->cameraCommand ==
           editor::orientation::Command::Top);
    assert(action("v2 orient 1 particles").action->cameraTarget ==
           editor::orientation::Target::Particles);
    assert(!action("v2 orient 1 scene unknown").action);
    assert(!action("v2 orient 1 other right").action);
    editor::orientation::Lens lens{};
    using Angle = editor::orientation::Command;
    lens.distance = 10;
    lens.apply(Angle::Top);
    lens.apply(Angle::Ortho);
    assert(lens.ortho && std::abs(lens.halfHeight - 4.1421356f) < 1e-4f && lens.elevation > 1.57f);
    lens.halfHeight *= 2;
    lens.apply(Angle::Ortho);
    lens.apply(Angle::Toggle);
    assert(!lens.ortho && std::abs(lens.distance - 20) < 1e-4f);
    assert(action("v2 clip 1 fit").action->animation == AnimationOp::Fit);
    assert(action("v2 clip 1 prevkey").action->animation == AnimationOp::PreviousKey);
    assert(action("v2 clip 1 nextkey").action->animation == AnimationOp::NextKey);
    assert(action("v2 clip 1 track 42").action->cursor == 42);
    auto interval = action("v2 clip 1 range 0.125 1.25").action;
    assert(interval && interval->animation == AnimationOp::Range &&
           interval->animationValue == .125 && interval->rangeEnd == 1.25);
    assert(action("v2 clip 1 cue 2").action->cursor == 2);
    assert(action("v2 machine 1 state airborne").action->animation == AnimationOp::AddState);
    assert(action("v2 machine 1 param jump trigger").action->animation == AnimationOp::AddParam);
    assert(action("v2 machine 1 move airborne -10 150").action->points[0] == -10.f);
    assert(!action("v2 machine 1 move airborne 0 100001").action);
    assert(!action("v2 machine 1 param jump banana").action);
    assert(!action("v2 machine 1 state *").action);
    assert(action("v2 machine 1 connect * airborne jump").action->animation ==
           AnimationOp::Connect);
    assert(action("v2 machine 1 connect idle run speed > 1.5").action->animationValue == 1.5);
    assert(action("v2 machine 1 connect idle run speed").action);
    assert(!action("v2 machine 1 connect idle run speed >").action);
    assert(!action("v2 machine 1 connect idle * speed").action);
    assert(!action("v2 machine 1 connect idle run speed ?? 1").action);
    assert(action("v2 machine 1 set start 1").action->verb == Verb::Machine);
    auto refresh = action("v2 machine 1 refresh").action;
    assert(refresh && refresh->animation == AnimationOp::RefreshTakes);
    auto move = action("v2 machine 1 priority 3 0").action;
    assert(move && move->animation == AnimationOp::Priority && move->cursor == 3 &&
           !move->priority);
    assert(action("v2 machine 1 transition 2").action->animation == AnimationOp::Transition);
    auto take = action("v2 machine 1 take " + guid + " 1").action;
    assert(take && take->animation == AnimationOp::Take && take->motionGuid.data() == guid &&
           take->cursor == 1);
    auto motion = action("v2 machine 1 bind idle " + guid + " 2 once 1.25").action;
    assert(motion && motion->motionGuid.data() == guid && motion->cursor == 2 && !motion->loop &&
           motion->animationValue == 1.25);
    for (auto invalid : {"clip 1 cue -1",
                         "clip 1 track -1",
                         "clip 1 range -1 3",
                         "clip 1 range 1 1",
                         "clip 1 range 3 2",
                         "clip 1 range 0 nan",
                         "clip 1 range 1 inf",
                         "clip 1 seek nan",
                         "clip 1 next 1",
                         "clip 1 seek inf",
                         "clip 1 loop 2",
                         "clip 1 rate 0",
                         "machine 1 set go -inf",
                         "machine 1 set ../go 1",
                         "machine 1 transition -1",
                         "machine 1 refresh file",
                         "machine 1 priority -1 0",
                         "machine 1 priority 0 -1",
                         "machine 1 priority 0 4294967295",
                         "machine 1 take ../anim 0",
                         "machine 1 take aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa -1",
                         "machine 1 bind walk ../anim 0 loop 1",
                         "machine 1 bind idle aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa 0 hold 1",
                         "machine 1 save",
                         "clip 1 select 4294967295"})
        assert(!action(std::string("v2 ") + invalid).action);
    assert(!action("v2 workspace 1 unknown").action);
    assert(!action("v2 openasset 1 ../test.anim").action);
    assert(action("v2 openasset 1 " + guid).action->verb == Verb::OpenAsset);
    const auto resolved = action("v2 resolve 1 " + guid).action;
    assert(resolved && resolved->verb == Verb::AssetId && resolved->term.data() == guid);
    const auto term = action("v2 asset 1 2 text Foret%20%C3%A9%25").action;
    assert(term && term->verb == Verb::Asset && term->cursor == 2 &&
           std::string_view(term->term.data()) == "Foret \xC3\xA9%");
    assert(std::string_view(action("v2 asset 1 0 %20").action->term.data()) == "%20");
    assert(!action("v2 asset 1 0 text " + std::string(65, 'x')).action);
    assert(action("v2 asset 1 123 snow").action->cursor == 123);
    std::string trail = "v2 paint 2 line path";
    for (size_t i = 0; i < maxContacts; ++i)
        trail += " -401.125,-8791.25,0.875";
    assert(action(trail).action->contactCount == maxContacts);
    assert(!action(trail + " 0,9,1").action);
    assert(!action(trail.substr(0, trail.size() - 5) + "1.01").action);
    for (auto invalid : {"v2 view 1 foo",
                         "v2 undo 1 all",
                         "v2 brush 7 radius",
                         "v2 brush 7 radius 40001",
                         "v2 brush 7 radius 0",
                         "v2 brush 7 layer mix",
                         "v2 pacing 7 mailbox",
                         "v2 pacing 7 mailbox 0 1",
                         "v2 pacing 7 fast 60",
                         "v2 pacing 7 fifo -1",
                         "v2 pacing 7 relaxed 60.5",
                         "v2 pacing 7 immediate 1001",
                         "v2 pacing 7 fifo 4294967296",
                         "v2 frame 1 terrain 1 0",
                         "v2 frame 1 camera 0 0 0 0 0 0",
                         "v2 frame 1 5",
                         "v2 bounds 1 4294967295",
                         "v2 bounds 1 -2",
                         "v2 bounds 1 all 0",
                         "v2 brush 7 gesture",
                         "v2 brush 7 gesture spray",
                         "v2 brush 7 gesture dot extra",
                         "v2 reference 1 0 remove",
                         "v2 reference 1 -1",
                         "v2 reference 1 4294967295",
                         "v2 reference 1 unload",
                         "v2 gizmo 1 mode",
                         "v2 gizmo 1 mode local",
                         "v2 gizmo 1 space bounds",
                         "v2 gizmo 1 pivot move",
                         "v2 gizmo 1 pivot bounds local",
                         "v2 matrix 1 4294967295",
                         "v2 preview 7 matcap green 0 1",
                         "v2 preview 7 matcap silver 0",
                         "v2 preview 7 matcap silver -181 1",
                         "v2 preview 7 matcap silver 0 4.1",
                         "v2 preview 7 matcap silver 0 nan",
                         "v2 preview 7 quality .6 0",
                         "v2 preview 7 quality .5 1.1",
                         "v2 preview 7 grid 1 0 2",
                         "v2 preview 7 grid 1 1 513",
                         "v2 preview 7 grid 1 2 3.5",
                         "v2 preview 7 grid 2 1 100",
                         "v2 map 7 bogus",
                         "v2 map 7 paint clear",
                         "v2 preview 7 overlay -1",
                         "v2 preview 7 overlay 1 0",
                         "v2 brush 7 tip 0",
                         "v2 brush 7 reset_tip 0",
                         "v2 brush 7 depth 0.001 0",
                         "v2 brush 7 depth -1 0",
                         "v2 brush 7 depth 1 5000",
                         "v2 brush 7 depth 4 nan",
                         "v2 brush 7 focus -.96",
                         "v2 brush 7 focus nan",
                         "v2 brush 7 orientation 1 181",
                         "v2 brush 7 orientation 0",
                         "v2 brush 7 orientation 2 0",
                         "v2 brush 7 invert .5",
                         "v2 brush 7 presets -1",
                         "v2 brush 7 presets 4294967296",
                         "v2 brush 7 preset",
                         "v2 brush 7 preset Clay Buildup",
                         "v2 brush 7 preset A%00B",
                         "v2 brush 7 preset A%0aB",
                         "v2 brush 7 preset A%0",
                         "v2 brush 7 preset A%0x",
                         "v2 brush 7 pressure 1",
                         "v2 brush 7 pressure 0 .4",
                         "v2 brush 7 profile 5",
                         "v2 brush 7 alpha image",
                         "v2 brush 7 slope 91",
                         "v2 brush 7 slope -1",
                         "v2 brush 7 slope nan",
                         "v2 brush 7 elevation 2 1",
                         "v2 brush 7 elevation off 0",
                         "v2 brush 7 ops",
                         "v2 brush 7 op mix multiply",
                         "v2 brush 7 op ecotope bad/op",
                         "v2 brush 7 op coverage set 1",
                         "v2 brush 7 ops density -1",
                         "v2 brush 7 ops density 4294967296",
                         "v2 brush 7 ops coverage text",
                         "v2 brush 7 test 0",
                         "v2 brush 7 test 0 1 2",
                         "v2 brush 7 test nan 20",
                         "v2 brush 7 filters 10",
                         "v2 brush 7 elevation 5",
                         "v2 brush 7 slope",
                         "v2 brush 7 history 1",
                         "v2 brush 7 inputs 0",
                         "v2 brush 7 pick 1",
                         "v2 brush 7 pick 0 nan",
                         "v2 brush 7 weights 0 0 0",
                         "v2 brush 7 weights 1.1 0 0",
                         "v2 brush 7 weights 0 1",
                         "v2 brush 7 targets 0 0 0",
                         "v2 brush 7 targets 0 -.5",
                         "v2 brush 7 rows",
                         "v2 brush 7 rows 1.5",
                         "v2 brush 7 rows -1",
                         "v2 brush 7 rows 2 3",
                         "v2 brush 7 rows 2 -1 .5",
                         "v2 brush 7 rows 2 1 nan",
                         "v2 brush 7 rows 2 1 1.001",
                         "v2 brush 7 rows 2 1 -.001",
                         "v2 brush 7 layer density 1 2",
                         "v2 brush 7 layer invalid",
                         "v2 brush 7 flow 0",
                         "v2 brush 7 target 1.1",
                         "v2 brush 7 hardness -.1",
                         "v2 brush 7 strength nan",
                         "v2 brush 7 strength 0",
                         "v2 brush 7 strength 65",
                         "v2 brush 7 spacing .04",
                         "v2 brush 7 spacing 2.1",
                         "v2 brush 7 fit .5",
                         "v2 brush 7 current 0",
                         "v2 brush 7 fit 1 1",
                         "v2 region 1 .6 0 .4 .8",
                         "v2 trace 1 0 0 0 0 0 0",
                         "v2 ray 1 .5 nan",
                         "v2 project 1 4 inf 0",
                         "v2 project 1 nan 0 0",
                         "v2 project 1 0 0",
                         "v2 project 1 1 2 3 4",
                         "v2 footprint 1 line 0 0 1",
                         "v2 footprint 1 bad 0 0 1",
                         "v2 footprint 1 dab 0 0",
                         "v2 footprint 1 dab 0 0 nan",
                         "v2 footprint 1 dab inf 0 1",
                         "v2 footprint 1 erase 0 0 1.01",
                         "v2 footprint 1 lower 1 1 -1",
                         "v2 terrain 1 0 inf",
                         "v2 terrain 1 42",
                         "v2 terrain 1 0 0 0",
                         "v2 ecotope 1 -1",
                         "v2 ecotope 1 2.2",
                         "v2 resolve 1 0123456789abcdef0123456789abcdeg",
                         "v2 resolve 1 rock",
                         "v2 asset 2 0 text %2Ffoo",
                         "v2 asset 2 0 text ..%5Cfoo",
                         "v2 asset 2 0 text a%00b",
                         "v2 asset 2 0 text a%b",
                         "v2 asset 2 0 ../foo",
                         "v2 asset 1 -1 x",
                         "v2 paint 2 dab path 0,1,1 2,3,1",
                         "v2 paint 2 line path",
                         "v2 paint 2 erase path 0,0,.4",
                         "v2 paint 2 bogus path 0,0,1 1,1,1",
                         "v2 paint 2 line path 0,0,1 1,1,nan",
                         "v2 paint 2 line path 0,0,1 1,1,-1",
                         "v2 paint 2 line path 0,0,1 1,1,1.1",
                         "v2 paint 2 line path 0,0,1 1,1,",
                         "v2 paint 2 line path 0,0,1 1,1,1,",
                         "v2 paint 2 line path 0,0,1 1,1",
                         "v2 paint 2 line path 0,0,1 ,1,0",
                         "v2 paint 2 line path 0,0,1 1,,0",
                         "v2 paint 2 line path 0,0,1 inf,1,1",
                         "v2 stroke 2 line path .5,.5,0 1,.5,0 .5,.5,0",
                         "v2 stroke 2 line path .5,.5,0 .5,-.001,0",
                         "v2 paint 2 dab 0 1 2 3",
                         "v2 stroke 1 line .4 .2",
                         "v2 paint 2 nothing 0 1 2 3",
                         "v2 offset 1 -1 0",
                         "v2 spin 1 0 0 0 90",
                         "v2 spin 1 0 1 0 inf",
                         "v2 resize 1 0",
                         "v2 resize 1 51",
                         "v2 translate 1 4 0 0 inf",
                         "v2 scale 1 4 1 2 3 4",
                         "v2 rotate 1 1e4 0 0 2"})
        assert(!action(invalid).action);
}

void projections() {
    using Clip = ProjectionInfo::Clip;
    ProjectionInfo p{View::MatCap, 77, Clip::Outside};
    assert(projectPoint(p, {-1, 1, .5, 2}, 1200, 900));
    assert(format(Result{.scene = 3, .data = p}) ==
           "v2 ok scene=3 frame=77 view=matcap clip=inside uv=0.25,0.75 depth=0.25\n");
    // Match the integer divisor used to unproject a fractional dock.
    assert(projectPoint(p, {0, 0, 1, 1}, 1146.625f, 860.5f));
    assert(p.clip == Clip::Inside && p.depth == 1);
    assert(std::abs(p.u * 1146.625f - 573) < .001f && std::abs(p.v * 860.5f - 430) < .001f);
    assert(projectPoint(p, {-1, -1, 0, 1}, 10, 10));
    assert(p.clip == Clip::Inside && p.depth == 0 && p.u == 0 && p.v == 0);
    assert(projectPoint(p, {1. - 1.e-10, 0, 1, 1}, 1080, 810));
    assert(p.clip == Clip::Inside && p.u < 1.f && p.u > .9999f);
    assert(projectPoint(p, {1, 0, 1, 1}, 10, 10) && p.clip == Clip::Outside);
    assert(projectPoint(p, {0, -2, 1, 1}, 10, 10) && p.clip == Clip::Outside);
    assert(projectPoint(p, {0, 0, -1, 1}, 10, 10) && p.clip == Clip::TooFar);
    assert(projectPoint(p, {0, 0, 2, 1}, 10, 10) && p.clip == Clip::TooClose);
    assert(projectPoint(p, {0, 0, 1, 0}, 10, 10) && p.clip == Clip::Behind);
    assert(projectPoint(p, {0, 0, 1, -1}, 10, 10) && p.clip == Clip::Behind);
    assert(format(Result{.scene = 3, .data = p}).ends_with(" clip=behind\n"));
    assert(!projectPoint(p, {NAN, 1, 1, 1}, 10, 10));
    assert(!projectPoint(p, {1, 1, 1, INFINITY}, 10, 10));
    assert(!projectPoint(p, {0, 0, 1, 1}, .75f, 10));
}

void pixels() {
    // Primary view occupies only two texels of a larger shared image.
    constexpr uint8_t row[]{1, 2, 3, 255, 4, 5, 6, 0};
    Action a;
    a.points = {0, 0, 1, 1};
    PixelInfo info{};
    assert(pixelBounds(info, 4, 3, {1, 1, 2, 1}, a));
    assert(info.x == 1 && info.y == 1 && info.width == 2 && info.height == 1);
    assert(summarizePixels(info, row, true));
    assert(info.minimum == Triple({3, 2, 1}) && info.maximum == Triple({6, 5, 4}) &&
           info.mean == Triple({4.5f, 3.5f, 2.5f}));
    const auto hash = info.rgbHash;
    assert(hash == 5501774630629123582ull);
    constexpr uint8_t rgba[]{3, 2, 1, 0, 6, 5, 4, 255};
    assert(summarizePixels(info, rgba, false) && info.rgbHash == hash);
    constexpr uint8_t reversed[]{6, 5, 4, 255, 3, 2, 1, 0};
    assert(summarizePixels(info, reversed, false) && info.rgbHash != hash);
    assert(info.mean == Triple({4.5f, 3.5f, 2.5f}));
    assert(!summarizePixels(info, std::span(row).first(7), false));
    a.points = {.5f, 0, 1, 1};
    assert(pixelBounds(info, 4, 3, {1, 1, 2, 1}, a));
    assert(info.x == 2 && info.y == 1 && info.width == 1);
    assert(!summarizePixels(info, row, false));
    assert(summarizePixels(info, std::span(row).last(4), false));
    assert(info.mean == Triple({4, 5, 6}));
    assert(!pixelBounds(info, 4, 3, {4, 0, 2, 1}, a));

    // Round outwards inside the viewport, never into an adjacent one.
    a.points = {0, 0, 1, 1};
    assert(pixelBounds(info, 9, 8, {.25f, 1.5f, 7.5f, 7}, a));
    assert(info.x == 1 && info.y == 2 && info.width == 6 && info.height == 6);
    assert(!pixelBounds(info, 9, 8, {0, 0, NAN, 7}, a));
    assert(!pixelBounds(info, 9, 8, {0, 1.5f, 2, .5f}, a));
    a.points = {.99999f, .99999f, 1, 1};
    assert(pixelBounds(info, 8192, 8192, {0, 0, 8192, 8192}, a));
    assert(info.x == 8191 && info.y == 8191 && info.width == 1 && info.height == 1);
    assert(pixelBounds(info, 1147, 860, {0, 0, 1147, 860}, a));
    assert(info.x == 1146 && info.y == 859 && info.width == 1 && info.height == 1);
    info.frame = UINT64_MAX;
    info.view = View::Meshlets;
    info.profile = "editing";
    info.scale = .75f;
    info.terrain = "coverage";
    info.rgbHash = UINT64_MAX;
    info.mean.fill(1.2345678e-7f);
    info.minimum.fill(128);
    info.maximum.fill(255);
    const auto reply = format(Result{.scene = UINT64_MAX, .data = info});
    assert(reply.ends_with(" fnv=ffffffffffffffff\n"));
    assert(reply.find(" profile=editing scale=0.75 origin=1146,859 size=1x1 ") !=
           std::string::npos);
    assert(reply.size() <= maxReply);
}
void queries() {
    Result r{.scene = UINT64_MAX};
    r.data = MemoryInfo{
        true, false, 3221225472ULL, 2, 3, 17179869184ULL, 5, 6, 0, 0, 10, 11, 12, 13, 14, 15};
    assert(format(r).ends_with(
        " profile=editor geometry=3221225472 textures=2 working_set=3 capacity=17179869184"
        " budget=5 usage=6 streaming=0 resident=0 full=0\n"));
    auto& uploads = std::get<MemoryInfo>(r.data);
    uploads.uploadsOnly = true;
    assert(
        format(r).ends_with(" upload_frame=10 upload_compact=11"
                            " upload_large=12 upload_retiring=13 bulk_initial=14 bulk_limit=15\n"));
    uploads.frameRings = uploads.compactRings = uploads.largeRings = UINT64_MAX;
    uploads.retiringRings = uploads.bulkInitial = uploads.bulkLimit = UINT64_MAX;
    assert(format(r).size() <= maxReply);
    r.data = GpuInfo{123, 126, View::MatCap, "editing", .75f, 3.125f, 5};
    assert(format(r).ends_with(
        " frame=123 read_at=126 view=matcap profile=editing scale=0.75 ms=3.125 passes=5\n"));
    auto& elapsed = r.data.emplace<LightingInfo>();
    elapsed.op = Lighting::Paths;
    assert(format(r).ends_with(" frame=0 paths=unavailable\n"));
    elapsed.frame = UINT64_MAX;
    elapsed.paths.placement(true, true, true, false);
    elapsed.paths.placement(true, true, false, true);
    elapsed.paths.placement(true, false, true, true);
    elapsed.paths.placement(false, false, true, false);
    elapsed.paths.placement(false, false, false, false);
    elapsed.paths.scatter.add(false, 4);
    assert(
        format(r).ends_with(" trees_mesh=2 trees_indexed=1 cards_mesh=0 cards_indexed=2"
                            " opaque_mesh=1 opaque_indexed=1 scatter_mesh=0 scatter_vertex=4\n"));
    assert(format(r).size() <= 256);
    elapsed.frame = 0;
    elapsed.op = Lighting::Performance;
    assert(format(r).ends_with(" enabled=0 frame=0 samples=0 gpu=unavailable\n"));
    elapsed.passTiming = true;
    assert(format(r).ends_with(" samples=0 pass=unavailable\n"));
    elapsed.samples = 90;
    elapsed.detailed = true;
    elapsed.frame = 210;
    elapsed.gpuMedian = .125;
    elapsed.gpuP95 = 1.5;
    assert(format(r).ends_with(" enabled=1 frame=210 samples=90 pass_p50=0.125 pass_p95=1.5\n"));
    auto& pass = r.data.emplace<GpuPassInfo>();
    pass.frame = UINT64_MAX;
    pass.index = UINT32_MAX;
    pass.ms = .125f;
    std::copy_n("A B%\n", 5, pass.name.begin());
    assert(format(r).ends_with(" ms=0.125 name=A%20B%25%0A truncated=0\n"));
    pass.name.fill('=');
    pass.name.back() = 0;
    assert(format(r).size() <= maxReply && format(r).ends_with(" truncated=1\n"));
    r.data = std::monostate{};
    assert(format(r).find(" changed=") == std::string::npos);
    r.changed = 0;
    assert(format(r).ends_with(" changed=0\n"));
    r.changed.reset();
    Triple extreme{-1.23456785e-37f, -1.23456785e-37f, -1.23456785e-37f};
    r.data = MatrixInfo{UINT32_MAX - 1, extreme, extreme, extreme, extreme};
    assert(format(r).size() <= maxReply && format(r).find(" o=") != std::string::npos);
    auto& gizmo = r.data.emplace<GizmoInfo>();
    assert(format(r).ends_with(" primary=none center=none\n"));
    gizmo.primary = 42;
    gizmo.localAxes = true;
    gizmo.mode = "scale";
    assert(format(r).find("mode=scale space=world axes=local") != std::string::npos);
    auto& screen = r.data.emplace<ScreenInfo>();
    screen.view = View::Unlit;
    screen.frame = UINT64_MAX;
    screen.clip = "far";
    assert(format(r).ends_with(" view=unlit scope=selection source=bounds clip=far\n"));
    screen.node = UINT32_MAX - 1;
    screen.clip = "partial";
    screen.mesh = true;
    screen.rect = std::array{0.f, .25f, 1.f, .75f};
    assert(format(r).ends_with(" source=mesh clip=partial rect=0,0.25,1,0.75\n") &&
           format(r).size() <= maxReply);
    r.data = GroundInfo{42, {editor::GroundAnchor::Base}, {1, 2, 3}, 2.5f, 8, {0, 1, 0}};
    assert(format(r).ends_with(
        " node=42 anchor=base point=1,2,3 height=2.5 gap=-0.5 span=8 normal=0,1,0 surface=bed\n"));
    std::get<GroundInfo>(r.data).options.rawField = true;
    assert(format(r).ends_with(" surface=field\n"));
    r.data = GroundInfo{UINT32_MAX - 1,
                        {editor::GroundAnchor::Contact, true},
                        {1.e25f, -1.e25f, -1.e30f},
                        1.e26f,
                        3.e26f,
                        {-.7f, .5f, -.5f}};
    assert(format(r).size() <= maxReply);
    assert(format(r).find(" anchor=contact ") != std::string::npos);
    r.data = BoundsInfo{4, false, {-1, -2, -3}, {2, 3, 4}};
    assert(format(r).ends_with(" scope=4 min=-1,-2,-3 max=2,3,4\n"));
    r.data = FrameInfo{{3, 4, 5}, 12, 3, 42, true};
    assert(
        format(r).ends_with(" target=3,4,5 distance=12 far=42 projection=ortho half_height=3\n"));
    r.tool = Tool::Channels;
    auto& label = r.data.emplace<PresetInfo>();
    label.next = label.total = UINT32_MAX;
    label.name.fill('%');
    label.name.back() = 0;
    assert(format(r).ends_with(" truncated=1\n") && format(r).size() <= maxReply);
    r.tool = Tool::Sculpt;
    r.data = TipInfo{"raise", 2, 1, true, false, true, false, false, .05f, 0, 0};
    assert(format(r).ends_with(" tool=sculpt op=raise profile=plateau alpha=square "
                               "pressure_strength=1 pressure_radius=0 follow=1 invert=0 "
                               "texture=0 focus=0.05 angle=0 depth=0 imbed=0 gesture=freehand\n") &&
           format(r).size() <= maxReply);
    r.tool = Tool::Other;
    r.data = BrushInfo{3, 14, .125f, .5f, 10, .0625f, true, false};
    assert(format(r).ends_with(" radius=3 effective=14 strength=0.125 spacing=0.5 pitch=10 "
                               "quantum=0.0625 fit=1 limited=0 onion=1\n"));
    r.data = ChannelInfo{Channel::Density, 320, 1, .5f, .25f, 2, 512, 0, "paint"};
    assert(format(r).ends_with(" tool=channels layer=density mode=paint radius=320 flow=1 "
                               "hardness=0.5 spacing=0.25 pitch=2 max_radius=512 target=0\n"));
    r.data = ChannelInfo{Channel::Ecotope, 10, 1, .5f, .25f, 2, 512, {}, "paint", 1, 4, .75f};
    assert(format(r).ends_with(" row=1 second=4 blend=0.75\n"));
    r.data = ChannelInputs{{.5f, 0, 1}, {1, 0, 0}, .25f, .75f, {2, 1, 0, 4}, {127, 0, 1, 8}};
    assert(format(r).ends_with(
        " weights=0.5,0,1 targets=0.25,0.75 foundation=1,0,0 sampled=2:127,0:1,4:8\n"));
    r.data = ChannelHistory{3, 5, 12000, 18000, 6000, 128, 134217728};
    assert(format(r).ends_with(" undo=3 redo=5 undo_bytes=12000 redo_bytes=18000 "
                               "restore_bytes=6000 max_strokes=128 budget_bytes=134217728\n"));
    auto& operation = r.data.emplace<ChannelOperation>();
    operation.channel = Channel::Ecotope;
    operation.total = 3;
    operation.next = 2;
    operation.active = true;
    std::copy_n("remove", 6, operation.key.begin());
    std::copy_n("Remove selected rows", 20, operation.label.begin());
    assert(format(r).ends_with(" channel=ecotope key=remove active=1 total=3 next=2 "
                               "label=Remove%20selected%20rows truncated=0\n"));
    operation.next = operation.total = UINT32_MAX;
    std::fill_n(operation.key.begin(), 64, 'x');
    std::fill_n(operation.label.begin(), 64, ' ');
    assert(format(r).size() <= maxReply && format(r).ends_with(" truncated=1\n"));
    r.data = ChannelFootprint{40000,
                              66049,
                              9,
                              66049,
                              66049,
                              66049,
                              33025,
                              33024,
                              {255, 255, 255, 255},
                              {31, 30, 29, 28},
                              {100, 100, 50, 5}};
    assert(format(r).size() <= maxReply);
    assert(format(r).ends_with(
        " holes=33025 filled=33024 rgba=255,255,255,255 mix=31:100,30:100,29:50,28:5\n"));
    r.data = ChannelTest{-2.5f, 4, 17, 33.5f, false, true};
    assert(format(r).ends_with(
        " cell_x=-2.5 cell_z=4 height=17 degrees=33.5 height_blocked=0 slope_blocked=1\n"));
    r.data = ChannelFilters{true, false, -512, 900, 60, -512, 4608};
    assert(
        format(r).ends_with(" height=1 low=-512 high=900 slope=0 degrees=60 base=-512 top=4608\n"));
    r.data = ChannelHistory{128, 0, SIZE_MAX, SIZE_MAX, SIZE_MAX, 128, 134217728};
    assert(format(r).size() <= maxReply);
    r.data = GraphInfo{UINT64_MAX,
                       UINT32_MAX,
                       UINT32_MAX,
                       "placement.layer",
                       "domain,density,protos,xform,spacing",
                       "none"};
    assert(format(r).size() <= maxReply);
    assert(format(r).ends_with(
        " type=placement.layer inputs=domain,density,protos,xform,spacing outputs=none\n"));
    r.data = PrototypeInfo{PrototypeRequest{7, 3, 2}, 3, .25f, 1.2f, true};
    assert(format(r).ends_with(" graph=7 node=3 rows=3 row=2 weight=0.25 radius=1.2 changed=1\n"));
    r.data = SourceInfo{Source{7, 3, SourceKind::Scene}, true, true};
    assert(format(r).ends_with(" graph=7 node=3 source=scene available=1 changed=1\n"));
    r.data = SourceInfo{Source{7, 3, SourceKind::Group, 0}};
    assert(format(r).ends_with(" graph=7 node=3 source=group group=0 available=0 changed=0\n"));
    r.data = KnobInfo{Knob{7, 3}, "minScale,maxScale", {}};
    assert(format(r).ends_with(" graph=7 node=3 knobs=minScale,maxScale\n"));
    r.data = KnobInfo{Knob{7, 3, {"scale"}, 1}, "", "float", {.99f}, .01f, 0, 2, true};
    assert(format(r).ends_with(
        " graph=7 node=3 name=scale type=float value=0.99 step=0.01 min=0 max=2 changed=1\n"));
    r.data = KnobInfo{Knob{UINT64_MAX, UINT32_MAX, {"origin"}, 3}, "", "vec3", {-1e30f, 0, 5}, .5f};
    assert(format(r).size() <= maxReply);
    assert(format(r).ends_with(" type=vec3 value=-1e+30,0,5 step=0.5 changed=0\n"));
    r.data = WireInfo{Wire{7, 3, 2, {"density"}, {"out"}, true}, true};
    assert(format(r).ends_with(" graph=7 to=3 input=density changed=1 from=2 output=out\n"));
    r.data = WireInfo{Wire{7, 3, 0, {"density"}}};
    assert(format(r).ends_with(" graph=7 to=3 input=density changed=0 from=none\n"));
    r.data = PinInfo{};
    assert(format(r).ends_with(" state=none\n"));
    const std::array<uint32_t, 4> key{0, 42, 0xfedcba98, 1};
    r.data = PinInfo{key};
    assert(format(r).ends_with(" state=missing stable=000000000000002afedcba9800000001\n"));
    r.data = PinInfo{key, 7, 4, 10, {1, 2, 3}};
    assert(format(r).ends_with(" state=ready stable=000000000000002afedcba9800000001"
                               " index=7 prototype=4 candidate=10 position=1,2,3\n"));
    r.data = PinInfo{key, INT32_MAX, UINT32_MAX, UINT32_MAX, extreme};
    assert(format(r).size() <= maxReply);
    r.data = PinValue{key, 1, 3, 5, .25f};
    assert(format(r).ends_with(" slot=1 total=3 node=5 value=0.25\n"));
    r.data = NearbyInfo{};
    assert(format(r).ends_with(" count=0 limited=0 nearest=none\n"));
    r.data = NearbyInfo{9, 60, 7, 311, true, {0, 1, -2}, {0, 42, 0xfedcba98, 1}};
    assert(
        format(r).ends_with(" count=9 limited=1 nearest=60 stable=000000000000002afedcba9800000001"
                            " prototype=7 candidate=311 position=0,1,-2\n"));
    r.data = NearbyInfo{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, true, extreme, {}};
    assert(format(r).size() <= maxReply);
    {
        const auto saved = r.scene;
        r.scene = UINT64_MAX;
        auto& tree = r.data.emplace<CanopyInfo>();
        tree.tileX = tree.tileZ = INT32_MIN;
        tree.cell = 36863;
        tree.x = tree.z = extreme[0];
        tree.density = tree.threshold = tree.draw = -extreme[0];
        assert(format(r).size() <= maxReply && format(r).ends_with(" accepted=0 reason=density\n"));
        tree.accepted = true;
        tree.species = 7;
        tree.scale = .72345678f;
        assert(format(r).size() <= maxReply && format(r).find(" species=7 ") != std::string::npos);
        tree.standOnly = true;
        tree.standIndex = 1023;
        tree.speciesCount = 8;
        assert(format(r).ends_with(" tickets=uniform\n"));
        tree.stand = UINT32_MAX;
        assert(format(r).size() <= maxReply &&
               format(r).ends_with(" tint=255 tickets=7,7,7,7,7,7,7,7\n"));
        r.scene = saved;
    }
    r.data = ScatterInfo{-1, 0, .75f, 19, 4096, false};
    assert(format(r).ends_with(" tile=-1,0 preview=ready mask=0.75 accepted=19 candidates=4096\n"));
    r.data = ScatterInfo{-1, 0, .375f, 0, 0, true};
    assert(format(r).ends_with(" tile=-1,0 preview=outside mask=0.375\n"));
    r.data = ScatterInfo{-1, 0, 0, 0, 0, false};
    assert(format(r).ends_with(" tile=-1,0 preview=empty mask=0 accepted=0 candidates=0\n"));
    r.data = PacingInfo{1, 0, 90, false, true};
    assert(format(r).size() <= maxReply);
    assert(format(r).ends_with(" requested=mailbox active=fifo limit=90 benchmark=0 pending=1\n"));
    r.data = PacingInfo{0, 4};
    assert(format(r) == "v2 error invalid_mode\n");
    auto& maps = r.data.emplace<TextureInfo>();
    maps.frame = UINT64_MAX;
    maps.node = UINT32_MAX - 1;
    maps.material = UINT32_MAX - 1;
    maps.mode = TextureInfo::Mode::Streaming;
    maps.maps[0] = {TextureInfo::Map::State::Tracked, 10, 4, 12};
    maps.maps[1].state = TextureInfo::Map::State::Unmapped;
    maps.maps[5].state = TextureInfo::Map::State::Untracked;
    assert(format(r).ends_with(" mode=streaming base=10/4/12 mr=unmapped normal=none ao=none "
                               "emissive=none cavity=untracked\n"));
    maps.maps.fill({TextureInfo::Map::State::Tracked, 31, 31, 32});
    assert(format(r).size() <= maxReply);
    auto& node = r.data.emplace<NodeInfo>();
    std::copy_n(":A B", 4, node.name.data());
    std::copy_n("Pinned cubemap probe", 20, node.type.data());
    assert(
        format(r).ends_with(" node=0 parent=none mesh=0 visible=0 selected=0 ref=none"
                            " guid=none name=:A%20B type=Pinned%20cubemap%20probe truncated=0\n"));
    node.node = node.parent = node.reference = UINT32_MAX - 1;
    std::fill_n(node.guid.data(), 32, 'f');
    std::fill_n(node.name.data(), 100, '\n');
    const auto detail = format(r);
    assert(detail.size() <= maxReply && detail.find('\n') == detail.size() - 1);
    assert(detail.find(" name=%0A") != std::string::npos && detail.ends_with(" truncated=1\n"));
    auto& asset = r.data.emplace<AssetInfo>();
    asset.next = INT64_MAX;
    std::fill_n(asset.guid.data(), 32, 'a');
    std::fill_n(asset.kind.data(), 24, 'x');
    std::fill_n(asset.name.data(), 100, '\n');
    const auto line = format(r);
    assert(line.size() <= maxReply && line.find('\n') == line.size() - 1);
    assert(line.find("name=%0A") != std::string::npos && line.ends_with(" truncated=1\n"));
    auto& box = r.data.emplace<NodePage>();
    box.view = View::Unlit;
    assert(format(r).ends_with(" view=unlit total=0 next=0 nodes=none\n"));
    box.total = 3;
    box.next = 2;
    box.count = 2;
    box.nodes = {31, 8};
    assert(format(r).ends_with(" total=3 next=2 nodes=31,8\n"));
    box.view = View::Cascades;
    box.nodes.fill(UINT32_MAX - 1);
    box.count = box.nodes.size();
    box.total = box.next = UINT32_MAX;
    assert(format(r).size() <= maxReply);
    box.view.reset();
    box.order = UINT64_MAX;
    r.primary = UINT32_MAX - 1;
    assert(format(r).find(" primary=4294967294 order=18446744073709551615 ") != std::string::npos);
    assert(format(r).size() <= maxReply);
    box.order.reset();
    assert(format(r).find(" primary=4294967294 total=") != std::string::npos);
    box.parent = UINT32_MAX - 1;
    assert(format(r).find(" parent=4294967294 count=12 next=") != std::string::npos);
    assert(format(r).size() <= maxReply);
    box.parent = 0;
    box.count = box.next = 0;
    assert(format(r).ends_with(" parent=0 count=0 next=0 nodes=none\n"));
    r.data = MarkerInfo{View::Unlit, 6000, 3960, true, 123};
    assert(format(r).ends_with(" view=unlit accepted=6000 shown=3960 limited=1 order=123\n"));
    auto& region = r.data.emplace<RegionInfo>();
    region.view = View::Cascades;
    region.samples.fill({Surface::Bounds, UINT32_MAX - 1});
    assert(format(r).size() <= maxReply);
    {
        Result opt;
        opt.scene = UINT64_MAX;
        auto& info = opt.data.emplace<PreviewInfo>();
        info.mapLayer = "cloud_convection";
        info.finish = Finish::Terracotta;
        assert(format(opt).size() <= maxReply);
        info.passes = true;
        assert(format(opt).size() <= maxReply && format(opt).find(" aa=0") != std::string::npos);
    }
    r.data = PreviewInfo{.75f, false, true, Finish::Terracotta, -35, 2.25f, true, .5f, 64};
    assert(
        format(r).ends_with(" scale=0.75 detail=0 overlay=1 finish=terracotta angle=-35 relief=2.25"
                            " grid_visible=1 grid_cell=0.5 grid_extent=64\n"));
    {
        Result status;
        status.scene = UINT64_MAX;
        auto& info = status.data.emplace<LevelInfo>();
        info.workspaces = info.pages = info.pending = info.conflicts = info.notices = info.leases =
            SIZE_MAX;
        info.x = info.z = INT64_MIN;
        info.snapshot = info.notice = info.fence = info.head = INT64_MAX;
        info.outcome = "disconnected";
        std::fill_n(info.workspace.begin(), 32, 'a');
        std::fill_n(info.attempt.begin(), 32, 'b');
        info.linked = info.shelfCount = info.shelfSize = SIZE_MAX;
        std::fill_n(info.shelfOwner.begin(), 32, 'd');
        std::fill_n(info.shelfAttempt.begin(), 32, 'e');
        std::fill_n(info.recipient.begin(), 32, 'f');
        info.generation = info.review = INT64_MAX;
        info.beforeCount = info.afterCount = SIZE_MAX;
        info.position.fill(-(std::numeric_limits<double>::max)());
        std::fill_n(info.node.begin(), 32, 'd');
        for (auto detail : {LevelOp::Status,
                            LevelOp::Selection,
                            LevelOp::Service,
                            LevelOp::Placement,
                            LevelOp::Shelf,
                            LevelOp::GroupAt,
                            LevelOp::ShelfAt}) {
            info.detail = detail;
            assert(format(status).size() <= maxReply);
        }
        info.detail = LevelOp::GroupAt;
        info.review = 12;
        info.x = -1;
        info.z = 3;
        info.snapshot = 5;
        info.generation = 4;
        info.beforeCount = 10;
        info.afterCount = 0;
        info.dirty = true;
        assert(format(status).ends_with(
            " review=12 x=-1 z=3 snapshot=5 generation=4 before=10 after=0 changed=1\n"));
    }
    r.data = RaySceneInfo{10, 5, 6, 43, true, false, true};
    assert(format(r).ends_with(" frame=10 supported=1 omm_supported=0 ready=1 world_rev=5 "
                               "texture_rev=6 binding_rev=43\n"));
    r.data = RaySceneInfo{UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, true, true, true};
    assert(format(r).size() <= maxReply);
    auto& v = r.data.emplace<RenderInfo>();
    v.view = View::Meshlets;
    v.frame = UINT64_MAX;
    v.width = v.height = 16384;
    assert(format(r).ends_with(" profile=helper scale=1 target=16384x16384 enabled=none\n"));
    v.profile = "editing";
    v.scale = .75f;
    v.terrain = "coverage";
    v.placement = v.detail = true;
    assert(format(r).ends_with(
        " profile=editing scale=0.75 target=16384x16384 enabled=detail,placement\n"));
    v.shadows = v.motion = v.bloom = v.blur = v.dof = v.ssr = v.fog = v.particles = true;
    assert(format(r).size() <= maxReply);
    auto& footprint = r.data.emplace<FootprintInfo>();
    assert(format(r).ends_with(
        " radius=0 predicted=0 raised=0 lowered=0 peak_up=0 peak_down=0 bounds=none\n"));
    footprint = {12, 3, 5, .25f, .5f, {-415, -8801, -401, -8791}};
    assert(format(r).ends_with(" radius=12 predicted=8 raised=3 lowered=5 peak_up=0.25 "
                               "peak_down=0.5 bounds=-415,-8801,-401,-8791\n"));
    footprint = {255.12345f,
                 65536,
                 65536,
                 1.23456789e-8f,
                 1.23456789e8f,
                 {-1.23456789e19f, -1.23456789e-19f, -1.23456789e9f, -1.23456789e-20f}};
    assert(format(r).size() <= maxReply);
    auto& t = r.data.emplace<TerrainInfo>();
    assert(format(r).ends_with(" rows=0 mix=none\n"));
    t.index = {0, 4, 0, 5};
    t.weight = {0, 25, 0, 75};
    assert(format(r).ends_with(" mix=4:25,5:75\n"));
    t.height = -123.125f;
    t.normal = {0, 1, 0};
    t.spacing = .5f;
    t.mask = {12, 88, 123, 255};
    t.packed = {11, 77, 123, 255};
    t.index = {4, 0, 3, 5};
    t.weight = {125, 68, 42, 20};
    t.rows = 6;
    t.document = true;
    assert(format(r).ends_with(
        " height=-123.125 normal=0,1,0 spacing=0.5 source=document"
        " rgba=12,88,123,255 packed=11,77,123,255 rows=6 mix=4:125,0:68,3:42,5:20\n"));
    t.height = -1.2345678e30f;
    t.normal.fill(-1.2345678e-30f);
    t.index.fill(31);
    t.packed.fill(255);
    t.mask.fill(255);
    assert(format(r).size() <= maxReply);
    auto& take = r.data.emplace<TakeInfo>();
    take.index = take.count = take.cues = take.tracks = UINT32_MAX;
    take.duration = take.fps = 1.234567890123456e100;
    std::fill_n(take.name.data(), 120, '\n');
    const auto encoded = format(r);
    assert(encoded.size() <= maxReply && encoded.find(" name=%0A") != std::string::npos &&
           encoded.ends_with(" truncated=1\n"));
    auto& e = r.data.emplace<EcotopeInfo>();
    std::fill_n(e.name.data(), 100, ' ');
    assert(format(r).size() <= maxReply && format(r).ends_with(" truncated=1\n"));
    r.data = RayInfo{};
    assert(format(r).ends_with(" hit=miss\n"));
    r.data = TransformInfo{3, {1, 2, 3}, {.5f, -3, 90}, {1, 1, 1}};
    assert(format(r).ends_with(" node=3 t=1,2,3 r=0.5,-3,90 s=1,1,1\n"));
}

bool feed(Client& c, Bridge& b, std::string_view bytes, Time now = start) {
    assert(c.input.size() - c.used >= bytes.size());
    if (!bytes.empty())
        std::memcpy(c.input.data() + c.used, bytes.data(), bytes.size());
    c.used += bytes.size();
    c.activity = now;
    unsigned budget = 8;
    return c.parse(b, key, now, budget);
}
void framing() {
    Bridge bridge;
    bridge.publish({true, 2}, {}, start);
    constexpr std::string_view transcript = "v1 ping\r\nv1 editor.status\n\nv1 ping\n";
    for (size_t i = 0; i <= transcript.size(); ++i) {
        Client c;
        assert(feed(c, bridge, transcript.substr(0, i), start + 8ms));
        assert(feed(c, bridge, transcript.substr(i), start + 8ms));
        std::string replies;
        while (c.offset < c.end) {
            replies += c.output[c.offset];
            c.sent(1, start + 9ms);
        }
        assert(replies == "v1 ok pong\nv1 ok sample=1 age_ms=8 tour_dirty=1 selected_nodes=2\nv1 "
                          "error bad_request\nv1 ok pong\n");
    }
    Client c;
    assert(feed(c, bridge, "v1 " + std::string(124, 'x') + "\r\n"));
    assert(feed(c, bridge, std::string(128, 'a')));
    assert(!feed(c, bridge, "x"));

    // A long preset name must survive receive fragmentation and still
    // require authentication. Do not expand any other brush command.
    std::string preset = "v2 brush 3 preset ";
    for (int i = 0; i < 127; ++i)
        preset += "%25";
    c = {};
    assert(!feed(c, bridge, preset));
    c = {};
    assert(feed(c, bridge, "v2 auth " + key + "\n" + preset.substr(0, 129)));
    assert(feed(c, bridge, preset.substr(129) + "\n"));
    const auto selected = bridge.take(start);
    assert(selected && selected->setting == BrushSetting::Preset &&
           selected->presetName.data() == std::string(127, '%'));
    bridge.publish({}, Result{}, start);
    assert(feed(c, bridge, {}) && !c.ticket);
    assert(!feed(c, bridge, "v2 brush 3 profile " + std::string(128, 'a')));

    std::string term = "v2 asset 3 0 text ";
    for (int i = 0; i < 64; ++i)
        term += "%25";
    c = {};
    assert(!feed(c, bridge, term));
    c = {};
    assert(feed(c, bridge, "v2 auth " + key + "\n" + term + "\n"));
    const auto search = bridge.take(start);
    assert(search && search->verb == Verb::Asset && search->term.data() == std::string(64, '%'));
    bridge.publish({}, Result{}, start);
    assert(feed(c, bridge, {}) && !c.ticket);
    // A partial line must wait for more data instead of busy polling.
    std::string path = "v2 stroke 3 line path";
    for (size_t i = 0; i < maxContacts; ++i)
        path += " 0.123456,0.654321,0.75";
    c = {};
    assert(!feed(c, bridge, path));
    c = {};
    assert(feed(c, bridge, "v2 auth " + key + "\n" + path.substr(0, 130)));
    assert(!c.ready() && c.canRead() && !c.ticket);
    assert(feed(c, bridge, path.substr(130) + "\r\nv1 ping\n"));
    assert(c.ticket);
    auto stroke = bridge.take(start);
    assert(stroke && stroke->contactCount == maxContacts &&
           stroke->contacts.back().pressure == .75f);
    bridge.publish({}, Result{}, start);
    assert(feed(c, bridge, {}) && !c.ticket);
    assert(std::string_view(c.output.data(), c.end).ends_with("v1 ok pong\n"));
    assert(!feed(c, bridge, "v2 asset " + std::string(maxLine, 'x')));

    c = {};
    assert(feed(c, bridge, "v2 auth " + key + "\n"));
    std::string full = "v2 paint 3 line path ";
    full.resize(maxBrushLine, '1');
    assert(feed(c, bridge, full) && !c.ready() && c.canRead());
    assert(feed(c, bridge, "\n") && !c.ticket);
    assert(feed(c, bridge, full));
    assert(!feed(c, bridge, "x"));
    c = {};
    assert(feed(c, bridge, "v2 auth " + key + "\nv2 auth wrong\n"));
    assert(!feed(c, bridge, path));
    c = {};
    assert(feed(c, bridge, "v1 pi"));
    assert(!c.expired(start + 4999ms) && c.expired(start + 5s));
    c = {};
    assert(!c.expired(start + 29999ms) && c.expired(start + 30s));
    assert(feed(c, bridge, "v1 ping\n"));
    assert(c.expired(start + 5s));
    c.sent(2, start + 4s);
    assert(!c.expired(start + 6s));
    c = {};
    for (int i = 0; i < 76; ++i)
        assert(feed(c, bridge, "v1 editor.status\n"));
    assert(!c.canRead());
    c.sent(712, start + 1s);
    assert(c.canRead());
    assert(feed(c, bridge, "v1 ping\n"));
    while (c.ready())
        assert(feed(c, bridge, ""));
    assert(c.end <= c.output.size());
    assert(std::string_view(c.output.data(), c.end).ends_with("v1 ok pong\n"));
}

void actions() {
    Bridge b;
    Client c;
    assert(feed(c, b, "v2 auth " + key + "\nv2 select 5 8\nv1 ping\n"));
    assert(c.ticket && !b.submit({}, start));
    assert(b.take(start + 1ms)->node == 8);
    assert(!b.take(start + 2ms));
    b.publish({false, 1}, Result{.scene = 5, .primary = 8, .selected = 1}, start + 3ms);
    assert(feed(c, b, {}, start + 4ms));
    std::string_view out(c.output.data(), c.end);
    assert(out.starts_with("v2 ok authenticated\nv2 ok scene=5 selected_nodes=1 primary=8 ") &&
           out.ends_with("v1 ok pong\n"));
    auto id = b.submit({}, start);
    b.cancel(id);
    assert(!b.take(start));
    id = b.submit({}, start);
    assert(!b.take(start + 5s) && std::string_view(b.receive(id, start + 5s)->error) == "timeout");
    id = b.submit({}, start);
    assert(b.take(start));
    b.cancel(id);
    assert(!b.submit({}, start));
    b.publish({}, Result{}, start);
    assert(b.submit({}, start));

    Bridge shared;
    std::atomic<bool> done = false;
    std::thread reader([&] {
        while (!done) {
            const auto s = shared.read();
            assert(s.status.tourDirty == bool(s.status.selected % 2));
        }
    });
    for (size_t i = 1; i < 20000; ++i)
        shared.publish({bool(i % 2), i}, {}, start);
    done = true;
    reader.join();
}

void workSessions() {
    std::set<std::string> seen;
    assert(sessionName(0) == "none");
    for (uint64_t session = 1; session <= givenNames.size(); ++session) {
        const auto label = sessionName(session);
        assert(label == sessionName(session) && label.ends_with(" Bot"));
        const auto sep = label.find('_');
        assert(sep != label.npos && label.size() == sep + 9);
        assert(label.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyz", sep + 1) == sep + 5);
        assert(seen.insert(label.substr(0, sep)).second);
    }
    assert(seen.contains("Raul") && seen.contains("Anne") && seen.contains("Paul"));
    const auto firstName = sessionName(1);
    const auto again = sessionName(givenNames.size() + 1);
    assert(firstName.substr(0, firstName.find('_')) == again.substr(0, again.find('_')) &&
           firstName != again);
    // Keep two clients open while the other sockets churn past a full rotation.
    const std::array<uint64_t, 4> connected{1, 2, 0, 0};
    assert(nextNamedSession(givenNames.size(), connected) == givenNames.size() + 3);
    assert(nextNamedSession(givenNames.size(), {}) == givenNames.size() + 1);
    assert(nextNamedSession(0, {}) == 1);

    Bridge b;
    auto acquire = [&](uint64_t who, Time now, bool busy = false) {
        Action job;
        job.verb = Verb::Start;
        job.mode = WorkMode::Active;
        job.session = who;
        auto id = b.submit(job, now);
        assert(id && b.take(now));
        b.publish({}, busy ? Result{"busy"} : Result{}, now);
        assert(b.receive(id, now));
        assert(b.owner() == (busy ? 0 : who));
    };
    acquire(1, start, true);
    acquire(2, start);
    Action held;
    held.mode = WorkMode::Active;
    held.session = 2;
    held.verb = Verb::Clear;
    auto id = b.submit(held, start + 14s);
    assert(!b.take(start + 15s) && !b.owner());
    assert(std::string_view(b.receive(id, start + 15s)->error) == "work_lost");
    acquire(2, start + 16s);
    id = b.submit(held, start + 17s);
    assert(b.take(start + 17s));
    b.disconnect(2, id);
    b.publish({}, Result{}, start + 18s);
    assert(!b.owner());
    acquire(3, start + 19s);
    b.disconnect(2, 0);
    assert(b.owner() == 3);
    b.disconnect(3, 0);
    assert(!b.owner());

    bool auth = true;
    auto parse = [&](std::string_view s) { return decode(s, {}, start, key, auth).action; };
    const auto guid = std::string(32, 'a');
    const auto anim = "v2 anim 1 " + guid + " 0 ";
    auto add = parse(anim + "add 123 0.75 effect ice%20step");
    assert(add && add->edit == CueEdit::Add && add->version == 123 &&
           std::string_view(add->tag.data()) == "ice step");
    for (auto invalid :
         {"cue -1", "set 0 1 nan sound whoosh", "add 1 1 sound %00", "remove -2 1", "remove 0"})
        assert(!parse(anim + invalid));
    assert(parse(anim + "add 1 1 sound %F0%9F%8E%B5"));
    for (auto invalid :
         {"%FF", "%80", "%C0%81", "%E0%81%81", "%ED%A0%80", "%F0%90%80", "%F4%90%80%80"})
        assert(!parse(anim + "add 1 1 sound " + invalid));
    Result cueResult;
    auto& output = cueResult.data.emplace<CueInfo>();
    const std::string tag = std::string(131, 'A') + "\xc3\xa9";
    std::copy(tag.begin(), tag.end(), output.tag.begin());
    assert(format(cueResult).ends_with("tag=" + std::string(131, 'A') + " truncated=1\n"));
    assert(!parse("v2 start 3 preview") && !parse("v2 end 2") && !parse("v2 changes 1 -2"));
    Client bg;
    bg.mode = WorkMode::Background;
    bg.session = 5;
    bg.project = 1;
    assert(!bg.prepare(*add, 3) && add->session == 5 && add->project == 1);
    for (auto cmd : {"v2 select 1 2",
                     "v2 workspace 1 graph",
                     "v2 theme 1 light",
                     "v2 undo 1",
                     "v2 clear 1",
                     "v2 clip 1"}) {
        auto a = parse(cmd);
        assert(a && std::string_view(bg.prepare(*a, 3)) == "background_only");
    }
    // A long parse can finish in the same frame as a different client's
    // foreground edit. Never swap replies, even after a disconnect.
    Bridge concurrent;
    const auto t = concurrent.submit(*add, start);
    Action ui;
    ui.verb = Verb::Select;
    const auto foreground = concurrent.submit(ui, start);
    assert(t && foreground && t != foreground && !concurrent.submit(*add, start));
    assert(concurrent.take(start)->verb == Verb::AnimationAsset);
    assert(concurrent.clipCurrent() && concurrent.take(start)->verb == Verb::Select);
    concurrent.publish({}, Result{.scene = 99}, start + 1s, Result{.scene = 1});
    assert(concurrent.receive(foreground, start + 1s)->scene == 99);
    assert(concurrent.receive(t, start + 1s)->scene == 1 && !concurrent.clipCurrent());
    auto disconnected = concurrent.submit(*add, start);
    assert(concurrent.take(start) && concurrent.clipCurrent());
    concurrent.disconnect(5, disconnected);
    assert(!concurrent.clipCurrent() && !concurrent.submit(*add, start));
    const auto next = concurrent.submit(ui, start);
    assert(next && concurrent.take(start));
    concurrent.publish({}, Result{.scene = 7}, start, Result{"cancelled"});
    assert(concurrent.receive(next, start)->scene == 7 && concurrent.submit(*add, start));
    editor::AssetUpdates updates;
    using Kind = editor::AssetUpdates::Kind;
    assert(!updates.after(0).reset && !updates.after(0).guid[0]);
    using Source = editor::AssetUpdates::Source;
    updates.publish(guid, Kind::Graph, Source::Editor);
    for (int i = 1; i < 128; ++i)
        updates.publish(guid, Kind::Animation, Source::Background);
    auto first = updates.after(0);
    assert(first.next == 1 && first.latest == 128 && std::string_view(first.kind) == "graph");
    updates.publish(guid, Kind::Animation, Source::Background, 8, 41);
    assert(updates.newest(0).session == 41 && updates.newest(1).session == 0);
    Result change{};
    change.data = updates.newest(0);
    auto name = sessionName(41);
    name.replace(name.find(' '), 1, "%20");
    assert(format(change).find(" name=" + name) != std::string::npos);
    assert(format(change).size() <= maxReply);
    assert(updates.after(0).reset && updates.after(0).next == 129 && updates.after(130).reset);
    assert(updates.after(1).next == 2 && !updates.after(1).reset);
    assert(!updates.publish(guid, Kind::Animation, Source::Watcher, 8) && updates.cursor() == 129);
    assert(updates.publish(guid, Kind::Animation, Source::Watcher, 9) &&
           updates.publish(guid, Kind::Animation, Source::Watcher, 8) && updates.cursor() == 131);
    assert(updates.size() == 128 && updates.newest(0).next == 131 &&
           updates.newest(127).next == 4 && !updates.newest(128).guid[0]);
    assert(updates.after(128).next == 129 &&
           std::string_view(updates.after(128).source) == "background");
}

void lifetime() {
    Config config;
    assert(config.parsePort("0"));
    Endpoint a, b;
    std::string error;
    assert(a.start(config, error) && b.start(config, error) && a.port() != b.port());
    Config fixed;
    fixed.port = a.port();
    Endpoint conflict;
    assert(!conflict.start(fixed, error) && !error.empty());
    b.stop();
    a.stop();
    assert(conflict.start(fixed, error));
    conflict.stop();
#ifdef _WIN32
    DWORD before = 0, after = 0;
    assert(GetProcessHandleCount(GetCurrentProcess(), &before));
#endif
    for (int i = 0; i < 10; ++i) {
        assert(a.start(config, error));
        a.stop();
        a.stop();
    }
#ifdef _WIN32
    assert(GetProcessHandleCount(GetCurrentProcess(), &after) && after <= before + 1);
#endif
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--serve") {
        Config config;
        assert(config.parsePort("0") && config.setToken(key));
        Endpoint server;
        std::string error, line;
        if (!server.start(config, error)) {
            std::cerr << error << std::endl;
            return 1;
        }
        std::cout << server.port() << std::endl;
        while (std::getline(std::cin, line) && line != "stop") {
            if (line == "publish")
                server.publish({true, 2});
            if (line == "step" || line == "interrupt") {
                if (auto action = server.take(line == "interrupt")) {
                    Result result{.scene = 7, .primary = action->node, .selected = 1};
                    if (action->verb == Verb::Start || action->verb == Verb::End)
                        result.data =
                            WorkInfo{action->verb == Verb::Start ? action->mode : WorkMode::None,
                                     action->session,
                                     2,
                                     0};
                    if (action->verb == Verb::AnimationAsset)
                        server.publish({false, 1}, {}, result);
                    else
                        server.publish({false, 1}, result);
                }
            }
            std::cout << "ok" << std::endl;
        }
        assert(!server.failed());
        server.stop();
        return 0;
    }
    protocol();
    queries();
    projections();
    pixels();
    framing();
    actions();
    workSessions();
    lifetime();
    std::cout << "PASS TCP codec, framing, sample coherence, actions, lifecycle\n";
}
