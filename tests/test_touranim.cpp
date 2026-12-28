// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// touranim_tests: the .tourAnim ASCII loader + the spline sampler + the
// ::tour::WorldPage pose driver (SampleAnimation: track writes -> local compose ->
// global walk -> palette), headless (no GPU, nothing constructs a
// ResourceManager). Run via CTest.
//
// Hand-rolled runner (no test framework dependency): each check prints
// PASS/FAIL, the process exits nonzero on any failure.

#include "../editor/src/editor_animation.h"
#include "../editor/src/editor_animation_cues.h"
#include "../editor/src/editor_cue_edits.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _MSC_VER
#include <crtdbg.h>
#endif

#include <Engine/App/world_page.h>
#include <Engine/Asset/touranim.h>
#include <Engine/Scene/scene.h>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    ++g_checks;
    if (cond) {
        std::cout << "PASS " << name << "\n";
    } else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

bool Near(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

// ---------------------------------------------------------------------------
// Text loader: the grammar in touranim.h's header comment (clips, tracks,
// keys; rotate = unit quat xyzw, translate/scale = 3 floats).
// ---------------------------------------------------------------------------
void TestClipInspector() {
    namespace fs = std::filesystem;
    const auto temp =
        fs::temp_directory_path() /
        ("tour-cue-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(temp)) {
        Check(false, "cue.save.fixture");
        return;
    }
    const auto path = temp / "actor.anim";
    const std::string first = R"(clip -name "walk" -duration 1 -fps 30;
cue 0 sound "keep";
track -joint 1 -name "foot" -attr translate -interp linear;
  0.000000001  1 2 3;
)";
    const std::string tail =
        "// precision from DCC\ntrack -joint 2 -attr scale -interp step;\n 0.000000001 1 1 1;\n";
    const auto source =
        first + "clip -name \"walk\" -duration 2 -fps 30;\ncue 0 sound \"old\";\n" + tail;
    const std::string windows =
        "clip -name \"walk\" -duration 2 -fps 30;\r\ncue 1 sound \"step\";\r\n";
    Check(editor::CueTag(tour::CueKind::Sound, "step") == "st_step" &&
              editor::CueTag(tour::CueKind::Sound, " st_step ") == "st_step" &&
              editor::CueTag(tour::CueKind::Effect, "st_step") == "et_step" &&
              editor::CueTag(tour::CueKind::Sound, "st_").empty(),
          "cue.tag.names");
    editor::CueChanges edits;
    const editor::CueChanges::Cues step{{.2, tour::CueKind::Sound, "st_step"}};
    edits.update(0, {}, step);
    edits.update(1, step, {});
    Check(edits.takes.size() == 2 && edits.takes.at(0).changed(step.front()),
          "cue.draft.two-takes");
    edits.update(0, step, {});
    Check(!edits.takes.contains(0) && edits.takes.contains(1), "cue.draft.net-zero");
    Check(editor::ReplaceClipCues(windows, 0, {{1, tour::CueKind::Sound, "step"}}) == windows,
          "cue.save.keepCRLF");
    const std::string noFinalNewline = "clip -name \"idle\" -duration 1 -fps 30;";
    Check(editor::ReplaceClipCues(noFinalNewline, 0, {}) == noFinalNewline,
          "cue.save.noFinalNewline");
    std::ofstream(path, std::ios::binary) << source;
    const std::vector<tour::AnimationCue> tags = {{.5, tour::CueKind::Sound, "left \"boot\""},
                                                  {.5, tour::CueKind::Effect, "dust // cloud"}};
    {
        editor::StagedClipCues staged;
        Check(staged.stage(path, "staged").empty(), "cue.stage");
        editor::StagedClipCues competing;
        Check(!competing.stage(path, "clobber").empty(), "cue.stage.exclusive");
        std::string replacement = source;
        replacement[replacement.find("old")] = 'n';
        std::ofstream(path, std::ios::binary) << replacement;
        std::string actual;
        Check(!staged.commit(path, source).empty() && editor::ReadCueSource(path, actual) &&
                  actual == replacement,
              "cue.stage.external");
    }
    Check(!fs::exists(path.string() + ".cues.tmp"), "cue.stage.discarded");
    std::ofstream(path, std::ios::binary) << source;
    Check(editor::SaveClipCues(path, source, 1, tags).empty(), "cue.save.duplicateName");
    std::string bytes;
    Check(editor::ReadCueSource(path, bytes) && bytes.starts_with(first) && bytes.ends_with(tail),
          "cue.save.precision.unrelated");
    tour::AnimDoc parsed;
    std::string error;
    Check(tour::LoadTourAnim(path.string(), parsed, error) && parsed.clips.size() == 2 &&
              parsed.clips[1].cues.size() == 2 && parsed.clips[1].cues[0].tag == tags[0].tag &&
              parsed.clips[1].cues[1].tag == tags[1].tag,
          "cue.save.ties.escape");
    std::string after;
    Check(!editor::SaveClipCues(path, source, 1, {}).empty() &&
              editor::ReadCueSource(path, after) && after == bytes,
          "cue.save.stale");
    Check(editor::SaveClipCues(path, bytes, 1, {}).empty() && editor::ReadCueSource(path, after) &&
              after.find("dust") == std::string::npos && after.starts_with(first),
          "cue.save.delete");
    fs::remove(path);
    fs::remove(temp);

    tour::Clip clip;
    clip.duration = 2;
    clip.fps = 30;
    editor::ClipTimeline clock;
    clock.seek(clip, .5);
    clock.step(clip, true);
    Check(std::abs(clock.time - 16. / 30.) < 1.e-10, "clip.next");
    clock.step(clip, false);
    Check(clock.time == .5 && !clock.playing, "clip.previous");
    clock.speed = 2;
    clock.play(clip);
    clock.advance(clip, 1.);
    Check(clock.time == .5 && clock.playing, "clip.loop");
    clock.loop = false;
    clock.advance(clip, 1.);
    Check(clock.time == 2 && !clock.playing, "clip.oneShot");
    clock.play(clip);
    Check(clock.time == 0 && clock.playing, "clip.restart");
}

void TestAnimationCues() {
    const std::string source = R"(clip -name "run" -duration 1 -fps 30;
cue 1 sound "end";
cue 0 sound "start";
cue 0.5 effect "dust // left";
cue 0.5 sound "step";
cue 0.3 unknown "bad";
cue -1 effect "bad";
cue 1.1 sound "late";
cue 0 sound " ";
track -joint 1 -attr translate -interp linear;
  0.000000001  1 2 3;
clip -name "idle" -duration 1 -fps 30;
)";
    tour::AnimDoc doc;
    std::string err;
    std::vector<std::string> warnings;
    Check(tour::LoadTourAnimText(source, doc, err, &warnings), "cue.load");
    Check(warnings.size() == 4, "cue.invalid");
    if (doc.clips.size() != 2 || doc.clips[0].cues.size() != 4) {
        Check(false, "cue.count");
        return;
    }
    const auto& cues = doc.clips[0].cues;
    Check(doc.clips[1].cues.empty() && doc.clips[0].tracks.size() == 1, "cue.scope");
    Check(cues[1].tag == "dust // left" && cues[1].kind == tour::CueKind::Effect &&
              cues[2].tag == "step",
          "cue.stable");
    std::ostringstream saved;
    saved << "clip -name \"run\" -duration 1;\n";
    tour::WriteAnimationCues(saved, cues);
    tour::AnimDoc again;
    Check(tour::LoadTourAnimText(saved.str(), again, err) && again.clips[0].cues.size() == 4 &&
              again.clips[0].cues[1].tag == cues[1].tag,
          "cue.roundtrip");
    std::vector<tour::AnimationCue> hits;
    tour::CollectAnimationCues(cues, 1, 0, 0, true, true, hits);
    Check(hits.empty(), "cue.stationary");
    tour::CollectAnimationCues(cues, 1, 0, 0.5, true, true, hits);
    Check(hits.size() == 3 && hits[0].tag == "start", "cue.first");
    hits.clear();
    tour::CollectAnimationCues(cues, 1, 0.5, 0.5, true, false, hits);
    Check(hits.size() == 2 && hits[0].tag == "end" && hits[1].tag == "start", "cue.wrap");
    hits.clear();
    tour::CollectAnimationCues(cues, 1, 0.5, 3, false, false, hits);
    Check(hits.size() == 1 && hits[0].tag == "end", "cue.one-shot");
    hits.clear();
    tour::CollectAnimationCues(cues, 1, 0, 2.25, true, true, hits);
    Check(hits.size() == 9, "cue.multi-wrap");
    hits.clear();
    tour::CollectAnimationCues(cues, 1, 0, 1e20, true, true, hits);
    Check(hits.size() == 256, "cue.bounded");
}

void TestKeyFields() {
    const std::string text = "clip -name \"keys\" -duration 2;\n"
                             "track -joint 1 -attr translate;\n"
                             "+0.0\t+1.25e+1 -2e-2 .5; // mixed notation\n"
                             "0.1 1-2 3;\n"
                             "0.2 nan 0 0;\n"
                             "0.3 1e350 0 0;\n"
                             "0.4 1 2 3 4 extra;\n"
                             "0.5 +-1 2 3;\n"
                             "1 0 0 0 +1 ;\r\n"
                             "1.000000001 2 3 4;\n";
    tour::AnimDoc doc;
    std::string error;
    std::vector<std::string> warnings;
    Check(tour::LoadTourAnimText(text, doc, error, &warnings) && warnings.size() == 5,
          "anim.keys.malformed");
    if (doc.clips.empty() || doc.clips[0].tracks.empty()) {
        Check(false, "anim.keys.track");
        return;
    }
    const auto& keys = doc.clips[0].tracks[0].keys;
    Check(keys.size() == 3 && keys[0].v == glm::vec4(12.5f, -.02f, .5f, 1) && keys[1].v.w == 1 &&
              keys[2].t == 1.000000001,
          "anim.keys.precision");
}

void TestLoadText() {
    const std::string text = "// .tourAnim 1 - unit test\n"
                             "source -p \"test.gltf\";\n"
                             "clip -name \"spin\" -duration 2.0 -fps 30;\n"
                             "track -joint 1 -name \"arm\" -attr rotate -interp linear;\n"
                             "  0.0000  0.0000 0.0000 0.0000 1.0000;\n"
                             "  1.0000  0.0000 0.0000 0.707107 0.707107;\n"
                             "  2.0000  0.0000 0.0000 1.000000 0.000000;\n"
                             "track -joint 1 -attr translate -interp linear;\n"
                             "  0.0000  1.000 0.000 0.000;\n"
                             "  2.0000  3.000 0.000 0.000;\n"
                             "track -joint 2 -attr scale -interp step;\n"
                             "  0.0000  1.000 1.000 1.000;\n"
                             "  2.0000  2.000 2.000 2.000;\n";
    tour::AnimDoc doc;
    std::string err;
    std::vector<std::string> warns;
    Check(tour::LoadTourAnimText(text, doc, err, &warns), "anim.load.ok");
    Check(err.empty(), "anim.load.noerr");
    Check(doc.source == "test.gltf", "anim.load.source");
    Check(doc.clips.size() == 1, "anim.load.clipcount");
    if (doc.clips.size() == 1) {
        const tour::Clip& c = doc.clips.front();
        Check(c.name == "spin", "anim.load.clipname");
        Check(Near(float(c.duration), 2.0f), "anim.load.duration");
        Check(c.tracks.size() == 3, "anim.load.trackcount");
        if (c.tracks.size() == 3) {
            Check(c.tracks[0].keys.size() == 3, "anim.load.rotkeys");
            Check(c.tracks[0].channel == tour::Channel::Rotate, "anim.load.rotchan");
            Check(c.tracks[0].spline == tour::Spline::Linear, "anim.load.rotinterp");
            // The quat xyzw contract: the first key (0,0,0,1) parses as
            // v.x=0, v.y=0, v.z=0, v.w=1 (identity).
            Check(Near(c.tracks[0].keys[0].v.x, 0.0f) && Near(c.tracks[0].keys[0].v.y, 0.0f) &&
                      Near(c.tracks[0].keys[0].v.z, 0.0f) && Near(c.tracks[0].keys[0].v.w, 1.0f),
                  "anim.load.quatxyzw");
            Check(c.tracks[1].channel == tour::Channel::Translate, "anim.load.trchan");
            Check(c.tracks[2].spline == tour::Spline::Step, "anim.load.stepinterp");
        }
    }
    Check(warns.empty(), "anim.load.nowarns");
    for (const std::string& w : warns)
        std::cerr << "[touranim-tests] warn: " << w << "\n";
}

// ---------------------------------------------------------------------------
// Sampler: clamps, linear/nlerp, step.
// ---------------------------------------------------------------------------
void TestBlendShapes() {
    using namespace tour;
    const std::string text = R"ANIM(
clip -name "face" -duration 0.5 -fps 30;
track -joint 1 -attr translate -interp linear;
  0 1 2 3;
blendshape -node 12 -target 0 -name "jaw open" -interp linear;
  0 -0.5;
  2 1.5;
blendshape -node 12 -target 2 -interp cubicspline;
  0 0 0 2;
  2 0 0 0;
blendshape -node 15 -target 0 -interp step;
  0 0.2;
  2 0.8;
blendshape -node 12 -interp linear;
  0 100;
track -joint 2 -attr scale -interp step;
  0 1 1 1;
)ANIM";
    AnimDoc doc;
    std::string err;
    std::vector<std::string> warnings;
    Check(LoadTourAnimText(text, doc, err, &warnings), "anim.morph.load");
    if (doc.clips.empty())
        return;
    const auto& clip = doc.clips.front();
    Check(clip.tracks.size() == 2, "anim.morph.separate");
    Check(clip.blendShapes.size() == 3, "anim.morph.count");
    Check(clip.duration == 2.0, "anim.morph.duration");
    Check(!warnings.empty(), "anim.morph.invalid");
    if (clip.blendShapes.size() != 3)
        return;
    Check(clip.blendShapes[0].name == "jaw open", "anim.morph.name");
    Check(Near(SampleBlendShape(clip.blendShapes[0], -1), -0.5f), "anim.morph.clamp");
    Check(Near(SampleBlendShape(clip.blendShapes[2], 1), 0.2f), "anim.morph.step");
    float palette[] = {0, 0.7f, 0};
    Check(SampleBlendShapePalette(clip, 12, 1, palette), "anim.morph.palette");
    Check(Near(palette[0], 0.5f) && Near(palette[1], 0.7f) && Near(palette[2], 0.5f),
          "anim.morph.values");
    float small[] = {0.25f};
    Check(!SampleBlendShapePalette(clip, 12, 1, small) && Near(small[0], 0.25f),
          "anim.morph.atomic");
    std::ostringstream out;
    out << "clip -name \"face\" -duration 2;\n";
    WriteBlendShapeTracks(out, clip);
    AnimDoc roundtrip;
    Check(LoadTourAnimText(out.str(), roundtrip, err), "anim.morph.roundtrip");
    if (!roundtrip.clips.empty() && roundtrip.clips[0].blendShapes.size() == 3)
        Check(Near(SampleBlendShape(roundtrip.clips[0].blendShapes[1], 1), 0.5f),
              "anim.morph.cubic.roundtrip");
    else
        Check(false, "anim.morph.cubic.roundtrip");
}

void TestSampler() {
    using namespace tour;
    Track rot{};
    rot.channel = Channel::Rotate;
    rot.spline = Spline::Linear;
    rot.keys = {{0.0, glm::vec4(0.0f, 0.0f, 0.0f, 1.0f)},
                {1.0, glm::vec4(0.0f, 0.0f, 0.707107f, 0.707107f)}};
    // Clamp before/after.
    const glm::vec4 pre = SampleTrack(rot, -1.0);
    Check(Near(pre.w, 1.0f) && Near(pre.z, 0.0f), "anim.sample.preclamp");
    const glm::vec4 post = SampleTrack(rot, 2.0);
    Check(Near(post.z, 0.707107f) && Near(post.w, 0.707107f), "anim.sample.postclamp");
    // Linear midpoint: nlerp (0,0,0,1) -> (0,0,.7071,.7071) at f=.5 =
    // (0,0,.3827,.9239) = 45 degrees about Z (renormalized mix).
    const glm::vec4 mid = SampleTrack(rot, 0.5);
    Check(Near(mid.z, 0.38268f, 2e-3f) && Near(mid.w, 0.92388f, 2e-3f), "anim.sample.nlerp");
    // Unit length preserved.
    Check(Near(glm::length(mid), 1.0f, 1e-5f), "anim.sample.unit");
    // Shortest-path flip: the 180-degree opposite hemisphere key.
    Track flip{};
    flip.channel = Channel::Rotate;
    flip.spline = Spline::Linear;
    flip.keys = {{0.0, glm::vec4(0.0f, 0.0f, 0.0f, 1.0f)},
                 {1.0, glm::vec4(0.0f, 0.0f, -0.707107f, -0.707107f)}};
    const glm::vec4 fm = SampleTrack(flip, 0.5);
    // Flipped to the same hemisphere as key0: the long way never shows.
    Check(Near(fm.z, 0.38268f, 2e-3f) && Near(fm.w, 0.92388f, 2e-3f), "anim.sample.shortestpath");
    // Translate linear + step hold.
    Track tr{};
    tr.channel = Channel::Translate;
    tr.spline = Spline::Linear;
    tr.keys = {{0.0, glm::vec4(1.0f, 0.0f, 0.0f, 1.0f)}, {2.0, glm::vec4(3.0f, 0.0f, 0.0f, 1.0f)}};
    const glm::vec4 tv = SampleTrack(tr, 1.0);
    Check(Near(tv.x, 2.0f), "anim.sample.linear");
    Track st{};
    st.channel = Channel::Scale;
    st.spline = Spline::Step;
    st.keys = {{0.0, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f)}, {2.0, glm::vec4(2.0f, 2.0f, 2.0f, 1.0f)}};
    const glm::vec4 sv = SampleTrack(st, 1.999);
    Check(Near(sv.x, 1.0f), "anim.sample.step");
    // Catmull-Rom: symmetric mid of a symmetric arc hits the middle key.
    Track cr{};
    cr.channel = Channel::Translate;
    cr.spline = Spline::CatmullRom;
    cr.keys = {{0.0, glm::vec4(0.0f, 0.0f, 0.0f, 1.0f)},
               {1.0, glm::vec4(1.0f, 0.0f, 0.0f, 1.0f)},
               {2.0, glm::vec4(2.0f, 0.0f, 0.0f, 1.0f)},
               {3.0, glm::vec4(3.0f, 0.0f, 0.0f, 1.0f)}};
    const glm::vec4 cv = SampleTrack(cr, 1.0);
    Check(Near(cv.x, 1.0f), "anim.sample.catmullrom");
    // Empty track: the documented zero default.
    Track empty{};
    const glm::vec4 ev = SampleTrack(empty, 1.0);
    Check(Near(ev.x, 0.0f) && Near(ev.w, 0.0f), "anim.sample.empty");
}

// ---------------------------------------------------------------------------
// ::tour::WorldPage pose driver: SampleAnimation advances the clock, writes the
// joint locals, and the palette moves; no clip = bind-pose identity.
// The regression this pins: the driver once froze at the first-key pose
// (observed in the knight demo - identical output every frame).
// ---------------------------------------------------------------------------
void TestPoseDriver() {
    std::cerr << "[touranim-tests] pose: build cluster\n";
    // A 2-node chain: node0 root (identity) -> node1 arm, bind local =
    // translate(1,0,0). Skeleton: joints {0,1}, identity inverse binds
    // (palette[i] = global[i] at the bind pose).
    auto c = std::make_unique<tour::WorldPage>(nullptr);
    c->SetOfflineMode(true);
    std::cerr << "[touranim-tests] pose: cluster made\n";
    // addNode (never hand-built vectors): it keeps EVERY parallel array
    // sized in lockstep (localTransform + globalTransform + the static/
    // lightmap/visibility caches) - a hand-built scene that forgets one
    // (globalTransform) crashes the first global walk with an OOB write.
    addNode(c->m_hierarchy, -1, 0);
    addNode(c->m_hierarchy, 0, 1);
    c->m_hierarchy.localTransform[1] = glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 0.0f, 0.0f));
    std::cerr << "[touranim-tests] pose: nodes made\n";
    ::tour::markAsChanged(c->m_hierarchy, 0);
    ::tour::recalculateGlobalTransforms(c->m_hierarchy);
    std::cerr << "[touranim-tests] pose: globals ok\n";
    c->skeleton.joints = {0u, 1u};
    c->skeleton.inverseBind.assign(2, glm::mat4(1.0f));
    c->skeleton.root = 0;
    c->hasSkeleton = true;
    std::cerr << "[touranim-tests] pose: scene built\n";
    // Bind pose without a clip: false + identity palette.
    std::vector<glm::mat4> pal;
    Check(!c->SampleAnimation(1.0f / 60.0f, pal), "anim.pose.noclip");
    tour::BuildSkinPalette(c->m_hierarchy, c->skeleton, pal);
    Check(pal.size() == 2 && Near(pal[1][3].x, 1.0f), "anim.pose.bindpose");
    std::cerr << "[touranim-tests] pose: bind pose ok\n";
    // A Z-rotation clip on the arm: identity -> 90deg about Z over 1s.
    tour::Clip clip;
    clip.name = "spin";
    clip.duration = 1.0;
    tour::Track t;
    t.joint = 1;
    t.channel = tour::Channel::Rotate;
    t.spline = tour::Spline::Linear;
    t.keys = {{0.0, glm::vec4(0.0f, 0.0f, 0.0f, 1.0f)},
              {1.0, glm::vec4(0.0f, 0.0f, 0.707107f, 0.707107f)}};
    clip.tracks.push_back(t);
    Check(c->SampleAnimationAt(clip, 1.) && !c->HasAnimClip() &&
              Near(c->m_hierarchy.localTransform[1][0].y, 1.f),
          "anim.absolute.end");
    Check(c->SampleAnimationAt(clip, 0.) && !c->HasAnimClip() &&
              Near(c->m_hierarchy.localTransform[1][0].x, 1.f),
          "anim.absolute.backwards");
    c->SetAnimClip(std::move(clip));
    std::cerr << "[touranim-tests] pose: clip attached\n";
    // Advance to t=0.5 (three 1/60 steps then one 0.45 hop): 45deg about Z.
    c->SampleAnimation(1.0f / 60.0f, pal);
    c->SampleAnimation(1.0f / 60.0f, pal);
    c->SampleAnimation(1.0f / 60.0f, pal);
    c->SampleAnimation(0.45f, pal);
    Check(pal.size() == 2, "anim.pose.sizerot");
    // palette[1] = T(1,0,0) * Rz(45): the local x-axis maps to
    // (cos45, sin45, 0) in the global frame.
    Check(Near(pal[1][0].x, 0.70711f, 2e-3f) && Near(pal[1][0].y, 0.70711f, 2e-3f) &&
              Near(pal[1][0].z, 0.0f),
          "anim.pose.rot45");
    Check(Near(pal[1][3].x, 1.0f), "anim.pose.rot45origin");
    // Advance to the end: 90deg.
    c->SampleAnimation(0.5f, pal);
    Check(Near(pal[1][0].y, 1.0f, 2e-3f), "anim.pose.rot90");
    // Duration wrap: past the end the clock folds back into the clip.
    c->SampleAnimation(0.5f, pal);
    Check(Near(pal[1][0].y, 0.70711f, 2e-3f) && Near(pal[1][0].x, 0.70711f, 2e-3f),
          "anim.pose.wrap");
    // THE FREEZE REGRESSION: successive samples differ.
    std::vector<glm::mat4> a, b;
    c->SampleAnimation(0.25f, a);
    c->SampleAnimation(0.25f, b);
    bool differs = false;
    for (int col = 0; col < 4 && !differs; ++col)
        for (int row = 0; row < 4; ++row)
            if (!Near(a[1][col][row], b[1][col][row], 1e-4f)) {
                differs = true;
                break;
            }
    Check(differs, "anim.pose.advances");
    std::cerr << "[touranim-tests] pose: checks done\n";
}

} // namespace

int main() {
#ifdef _MSC_VER
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_LEAK_CHECK_DF);
#endif
    std::cerr << "[touranim-tests] begin\n";
    TestClipInspector();
    TestAnimationCues();
    TestKeyFields();
    TestLoadText();
    std::cerr << "[touranim-tests] load ok\n";
    TestBlendShapes();
    TestSampler();
    std::cerr << "[touranim-tests] sampler ok\n";
    TestPoseDriver();
    std::cerr << "[touranim-tests] pose ok\n";
    std::cout << g_checks - g_failures << "/" << g_checks << " checks passed\n";
    std::cout << (g_failures == 0 ? "ALL PASSED" : "FAILURES") << "\n";
    return g_failures == 0 ? 0 : 1;
}
