// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// .tourAnim runtime: the ASCII clip loader + the spline sampler + the
// skin palette build (the header - Engine/Asset/touranim.h - carries
// the full format contract; the .anim WRITER lives in
// source_import/asset_export.cpp, which hand-rolls the documented format
// for the derivation).

#include <Engine/Asset/touranim.h>

#include <Engine/Scene/scene.h>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string_view>

namespace tour {

namespace {

// A single imported take can have tens of thousands of key rows. Consume
// the numeric fields directly without constructing a locale stream per key.
class KeyFields {
  public:
    explicit KeyFields(std::string_view row) : cursor(row.data()), end(cursor + row.size()) {}
    bool done() {
        while (cursor != end && (*cursor == ' ' || *cursor == '\t' || *cursor == '\r'))
            ++cursor;
        return cursor == end;
    }
    template <typename T> bool read(T& out) {
        if (done())
            return false;
        // A leading plus is legal in the authored format, but from_chars
        // only accepts a plus on the exponent.
        if (*cursor == '+' && (++cursor == end || *cursor == '-'))
            return false;
        const auto result = std::from_chars(cursor, end, out);
        if (result.ec != std::errc{} || !std::isfinite(out))
            return false;
        cursor = result.ptr;
        return cursor == end || *cursor == ' ' || *cursor == '\t' || *cursor == '\r';
    }

  private:
    const char* cursor;
    const char* end;
};

bool ParseOnOff(const std::string& s) {
    return s == "1" || s == "on" || s == "true";
}

// Quat helpers on the KEY layout: v = (x, y, z, w) - the .tourAnim
// rotate channel stores UNIT QUATERNIONS xyzw.
glm::vec4 QuatNormalize(glm::vec4 q) {
    const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return l > 1e-12f ? q / l : glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
}

glm::vec4 QuatNlerp(glm::vec4 a, glm::vec4 b, float t) {
    // Shortest path: flip b when it disagrees with a (the loader already
    // sign-fixed neighbors, so this only guards hand-tuned files).
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f)
        b = -b;
    glm::vec4 r = glm::mix(a, b, t);
    return QuatNormalize(r);
}

glm::vec4 CatmullRom4(const glm::vec4& p0,
                      const glm::vec4& p1,
                      const glm::vec4& p2,
                      const glm::vec4& p3,
                      float t) {
    // Uniform Catmull-Rom (componentwise; rotate keys renormalize
    // after - the header contract: fine at 30Hz authoring rates).
    const float t2 = t * t;
    const float t3 = t2 * t;
    return 0.5f * (2.0f * p1 + (-p0 + p2) * t + (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
                   (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3);
}

} // namespace

glm::vec4 SampleTrack(const Track& track, double t) {
    const std::vector<AnimKey>& keys = track.keys;
    if (keys.empty())
        return glm::vec4(0.0f);
    if (keys.size() == 1 || t <= keys.front().t)
        return keys.front().v;
    if (t >= keys.back().t)
        return keys.back().v;
    // Binary search the span [i, i+1] with t inside.
    size_t lo = 0, hi = keys.size() - 1;
    while (hi - lo > 1) {
        const size_t mid = (lo + hi) / 2;
        if (keys[mid].t <= t)
            lo = mid;
        else
            hi = mid;
    }
    const AnimKey& k0 = keys[lo];
    const AnimKey& k1 = keys[hi];
    const float span = float(k1.t - k0.t);
    const float f = span > 1e-12f ? float(t - k0.t) / span : 0.0f;
    switch (track.spline) {
    case Spline::Step:
        return k0.v;
    case Spline::CatmullRom: {
        // First/last duplicated at the ends (the uniform CR contract).
        const AnimKey& km1 = lo > 0 ? keys[lo - 1] : k0;
        const AnimKey& k2 = hi + 1 < keys.size() ? keys[hi + 1] : k1;
        glm::vec4 v = CatmullRom4(km1.v, k0.v, k1.v, k2.v, f);
        if (track.channel == Channel::Rotate)
            v = QuatNormalize(v);
        return v;
    }
    case Spline::Linear:
    default:
        if (track.channel == Channel::Rotate)
            return QuatNlerp(k0.v, k1.v, f);
        return glm::mix(k0.v, k1.v, f);
    }
}

float SampleBlendShape(const BlendShapeTrack& track, double t) {
    const auto& keys = track.keys;
    if (keys.empty())
        return 0.0f;
    if (!std::isfinite(t) || t <= keys.front().t)
        return keys.front().weight;
    if (t >= keys.back().t)
        return keys.back().weight;
    const auto upper =
        std::upper_bound(keys.begin(), keys.end(), t, [](double time, const BlendShapeKey& key) {
            return time < key.t;
        });
    const size_t i = size_t(upper - keys.begin() - 1);
    const auto& a = keys[i];
    const auto& b = keys[i + 1];
    const double dt = b.t - a.t;
    const float u = float((t - a.t) / dt);
    switch (track.spline) {
    case BlendShapeSpline::Step:
        return a.weight;
    case BlendShapeSpline::CatmullRom: {
        const float p = i > 0 ? keys[i - 1].weight : a.weight;
        const float q = i + 2 < keys.size() ? keys[i + 2].weight : b.weight;
        return CatmullRom4(glm::vec4(p), glm::vec4(a.weight), glm::vec4(b.weight), glm::vec4(q), u)
            .x;
    }
    case BlendShapeSpline::CubicSpline: {
        const double u2 = double(u) * u;
        const double u3 = u2 * u;
        return float((2 * u3 - 3 * u2 + 1) * a.weight + (u3 - 2 * u2 + u) * dt * a.outTangent +
                     (-2 * u3 + 3 * u2) * b.weight + (u3 - u2) * dt * b.inTangent);
    }
    case BlendShapeSpline::Linear:
    default:
        return glm::mix(a.weight, b.weight, u);
    }
}

bool SampleBlendShapePalette(const Clip& clip, uint32_t node, double t, std::span<float> weights) {
    if (!std::isfinite(t))
        return false;
    for (const auto& track : clip.blendShapes)
        if (track.node == node && !track.keys.empty() &&
            (track.target >= weights.size() || !std::isfinite(SampleBlendShape(track, t))))
            return false;
    for (const auto& track : clip.blendShapes)
        if (track.node == node && !track.keys.empty())
            weights[track.target] = SampleBlendShape(track, t);
    return true;
}

void WriteBlendShapeTracks(std::ostream& out, const Clip& clip) {
    const auto precision = out.precision();
    out << std::setprecision(std::numeric_limits<double>::max_digits10);
    for (const auto& track : clip.blendShapes) {
        const char* interp = track.spline == BlendShapeSpline::Step          ? "step"
                             : track.spline == BlendShapeSpline::CatmullRom  ? "catmullrom"
                             : track.spline == BlendShapeSpline::CubicSpline ? "cubicspline"
                                                                             : "linear";
        out << "blendshape -node " << track.node << " -target " << track.target;
        if (!track.name.empty())
            out << " -name " << std::quoted(track.name);
        out << " -interp " << interp << ";\n";
        for (const auto& key : track.keys) {
            out << "  " << key.t << " " << key.weight;
            if (track.spline == BlendShapeSpline::CubicSpline)
                out << " " << key.inTangent << " " << key.outTangent;
            out << ";\n";
        }
    }
    out.precision(precision);
}

void BuildSkinPaletteInto(const ::tour::TransformHierarchy& scene,
                          const Skeleton& skeleton,
                          std::span<glm::mat4> palette) {
    assert(palette.size() >= skeleton.Count());
    std::fill(palette.begin(), palette.end(), glm::mat4(1.0f));
    for (uint32_t i = 0; i < skeleton.Count(); ++i) {
        const uint32_t node = skeleton.joints[i];
        if (node < scene.globalTransform.size())
            palette[i] = scene.globalTransform[node] * skeleton.inverseBind[i];
    }
}

void BuildSkinPalette(const ::tour::TransformHierarchy& scene,
                      const Skeleton& skeleton,
                      std::span<glm::mat4> palette) {
    BuildSkinPaletteInto(scene, skeleton, palette);
}

void BuildSkinPalette(const ::tour::TransformHierarchy& scene,
                      const Skeleton& skeleton,
                      std::vector<glm::mat4>& palette) {
    palette.resize(skeleton.Count());
    BuildSkinPaletteInto(scene, skeleton, palette);
}

// ---------------------------------------------------------------------------
// .tourAnim ASCII (Maya .ma flavor): see the header's grammar comment.
// ---------------------------------------------------------------------------

bool SaveTourAnim(const std::string& path, const AnimDoc& doc, std::string& err) {
    std::ostringstream o;
    o << std::setprecision(std::numeric_limits<double>::max_digits10);
    o << "// .tourAnim " << kTourAnimVersion << " - " << doc.source << "\n";
    o << "source -p \"" << doc.source << "\";\n";
    for (const Clip& clip : doc.clips) {
        o << "clip -name \"" << clip.name << "\" -duration " << clip.duration << " -fps "
          << clip.fps << ";\n";
        for (const auto& cue : clip.cues) {
            if (!cue.Valid(clip.duration)) {
                err = "invalid cue in clip " + clip.name;
                return false;
            }
        }
        WriteAnimationCues(o, clip.cues);
        for (const Track& t : clip.tracks) {
            const char* attr = (t.channel == Channel::Rotate)  ? "rotate"
                               : (t.channel == Channel::Scale) ? "scale"
                                                               : "translate";
            const char* interp = (t.spline == Spline::Step)         ? "step"
                                 : (t.spline == Spline::CatmullRom) ? "catmullrom"
                                                                    : "linear";
            o << "track -joint " << t.joint;
            if (!t.name.empty())
                o << " -name \"" << t.name << "\"";
            o << " -attr " << attr << " -interp " << interp << ";\n";
            for (const AnimKey& k : t.keys) {
                o << "  " << k.t << "  " << k.v.x << " " << k.v.y << " " << k.v.z << " " << k.v.w
                  << ";\n";
            }
        }
        WriteBlendShapeTracks(o, clip);
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        err = "cannot open for write: " + path;
        return false;
    }
    const std::string s = o.str();
    f.write(s.data(), std::streamsize(s.size()));
    return bool(f);
}

bool LoadTourAnim(const std::string& path,
                  AnimDoc& doc,
                  std::string& err,
                  std::vector<std::string>* warnings) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        err = "cannot open: " + path;
        return false;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    return LoadTourAnimText(ss.str(), doc, err, warnings);
}

bool LoadTourAnimText(const std::string& text,
                      AnimDoc& doc,
                      std::string& err,
                      std::vector<std::string>* warnings) {
    auto warn = [&](const std::string& m) {
        if (warnings)
            warnings->push_back(m);
    };
    std::istringstream in(text);
    std::string line;
    doc = AnimDoc{};
    Clip* clip = nullptr;
    Track* track = nullptr;
    BlendShapeTrack* blend = nullptr;
    uint32_t lineNo = 0;
    while (std::getline(in, line)) {
        ++lineNo;
        // Strip comments ("//" to EOL) + trim.
        size_t at = std::string::npos;
        bool quoted = false;
        for (size_t i = 0; i < line.size(); ++i) {
            if (quoted && line[i] == '\\' && i + 1 < line.size()) {
                ++i;
                continue;
            }
            if (line[i] == '"')
                quoted = !quoted;
            if (!quoted && line[i] == '/' && i + 1 < line.size() && line[i + 1] == '/') {
                at = i;
                break;
            }
        }
        if (at != std::string::npos)
            line.resize(at);
        size_t b = line.find_first_not_of(" \t\r\n");
        if (b == std::string::npos)
            continue;
        const size_t e = line.find_last_not_of(" \t\r\n");
        line.resize(e + 1);
        line.erase(0, b);
        if (line.empty())
            continue;
        // Verb lines end with ';' (the grammar): strip the terminator so
        // the LAST flag's STRING value doesn't carry it into the token
        // compare (observed: -interp "linear;" -> "unknown -interp"
        // warn-and-fallback, silently retyping step tracks to linear -
        // numeric tokens are unaffected: istream extraction stops at
        // the ';' anyway).
        if (line.back() == ';')
            line.pop_back();

        // source -p "<path>";
        if (line.rfind("source", 0) == 0) {
            const size_t q0 = line.find('"');
            const size_t q1 = q0 == std::string::npos ? std::string::npos : line.find('"', q0 + 1);
            if (q0 != std::string::npos && q1 != std::string::npos)
                doc.source = line.substr(q0 + 1, q1 - q0 - 1);
            track = nullptr;
            blend = nullptr;
            continue;
        }
        // clip -name "<name>" -duration <d> -fps <f>;
        if (line.rfind("clip", 0) == 0) {
            doc.clips.emplace_back();
            clip = &doc.clips.back();
            track = nullptr;
            blend = nullptr;
            std::istringstream ls(line);
            std::string verb, kv, val;
            while (ls >> kv) {
                if (kv == "-name") {
                    // Quoted string that may contain spaces: read up to
                    // the CLOSING quote only - never getline to EOL (that
                    // eats every later flag on the line: the knight's
                    // "clip -name ... -duration ... -fps ..." parsed as
                    // name-only clips with duration 0, papered over by
                    // the end-of-load duration clamp; the same bug on
                    // track lines silently retyped every -attr rotate
                    // track to translate).
                    std::string name;
                    std::getline(ls, name, '"'); // to the opening quote
                    std::getline(ls, name, '"'); // the name
                    clip->name = name;
                } else if (kv == "-duration")
                    ls >> clip->duration;
                else if (kv == "-fps")
                    ls >> clip->fps;
            }
            if (!(clip->duration > 0.0))
                warn("clip '" + clip->name + "': non-positive duration");
            continue;
        }
        if (line == "cue" || line.rfind("cue ", 0) == 0 || line.rfind("cue\t", 0) == 0) {
            AnimationCue cue;
            if (clip && ParseAnimationCue(line, cue))
                clip->cues.push_back(std::move(cue));
            else
                warn("invalid cue at line " + std::to_string(lineNo));
            continue;
        }
        // Independent scalar track: never let morph keys enter a joint track.
        if (line.rfind("blendshape", 0) == 0) {
            track = nullptr;
            blend = nullptr;
            BlendShapeTrack candidate{};
            std::istringstream ls(line);
            std::string verb, flag, value;
            ls >> verb;
            bool valid = clip && verb == "blendshape";
            bool haveNode = false, haveTarget = false;
            while (valid && ls >> flag) {
                if (flag == "-node" || flag == "-target") {
                    uint64_t id = 0;
                    if (!(ls >> id) || id >= std::numeric_limits<uint32_t>::max()) {
                        valid = false;
                        break;
                    }
                    if (flag == "-node") {
                        candidate.node = uint32_t(id);
                        haveNode = true;
                    } else {
                        candidate.target = uint32_t(id);
                        haveTarget = true;
                    }
                } else if (flag == "-name") {
                    valid = bool(ls >> std::quoted(candidate.name));
                } else if (flag == "-interp") {
                    if (!(ls >> value)) {
                        valid = false;
                        break;
                    }
                    if (value == "step")
                        candidate.spline = BlendShapeSpline::Step;
                    else if (value == "linear")
                        candidate.spline = BlendShapeSpline::Linear;
                    else if (value == "catmullrom")
                        candidate.spline = BlendShapeSpline::CatmullRom;
                    else if (value == "cubicspline")
                        candidate.spline = BlendShapeSpline::CubicSpline;
                    else
                        valid = false;
                } else {
                    valid = false;
                }
            }
            if (!valid || !haveNode || !haveTarget) {
                warn("malformed blendshape track at line " + std::to_string(lineNo));
                continue;
            }
            clip->blendShapes.push_back(std::move(candidate));
            blend = &clip->blendShapes.back();
            continue;
        }
        // track -joint <id> [-name "<n>"] -attr <a> -interp <i>;
        if (line.rfind("track", 0) == 0) {
            blend = nullptr;
            if (!clip) {
                warn("track before any clip (skipped)");
                continue;
            }
            clip->tracks.emplace_back();
            track = &clip->tracks.back();
            std::istringstream ls(line);
            std::string kv, val;
            while (ls >> kv) {
                if (kv == "-joint")
                    ls >> track->joint;
                else if (kv == "-name") {
                    // Same quoted-read rule as the clip line: stop at the
                    // closing quote so -attr/-interp still parse.
                    std::string name;
                    std::getline(ls, name, '"'); // to the opening quote
                    std::getline(ls, name, '"'); // the name
                    track->name = name;
                } else if (kv == "-attr") {
                    ls >> val;
                    if (val == "rotate")
                        track->channel = Channel::Rotate;
                    else if (val == "scale")
                        track->channel = Channel::Scale;
                    else if (val == "translate")
                        track->channel = Channel::Translate;
                    else
                        warn("unknown -attr '" + val +
                             "' (warn-and-skip"
                             " - track dropped)");
                } else if (kv == "-interp") {
                    ls >> val;
                    if (val == "step")
                        track->spline = Spline::Step;
                    else if (val == "linear")
                        track->spline = Spline::Linear;
                    else if (val == "catmullrom")
                        track->spline = Spline::CatmullRom;
                    else
                        warn("unknown -interp '" + val + "' (linear)");
                }
            }
            continue;
        }
        if (blend) {
            KeyFields fields(line);
            BlendShapeKey key{};
            bool valid = fields.read(key.t) && fields.read(key.weight);
            if (valid && blend->spline == BlendShapeSpline::CubicSpline)
                valid = fields.read(key.inTangent) && fields.read(key.outTangent);
            if (!valid || !fields.done() || key.t < 0 ||
                (!blend->keys.empty() && key.t <= blend->keys.back().t)) {
                warn("malformed or non-ascending blendshape key at line " + std::to_string(lineNo));
                continue;
            }
            blend->keys.push_back(key);
            continue;
        }
        // AnimKey line: "t v0 v1 v2 [v3];" - 4 values for rotate (unit quat
        // xyzw), 3 for translate/scale.
        if (track) {
            KeyFields fields(line);
            double t = 0.0;
            glm::vec4 v(0.0f, 0.0f, 0.0f, 1.0f);
            if (!fields.read(t) || !fields.read(v.x) || !fields.read(v.y) || !fields.read(v.z) ||
                (!fields.done() && !fields.read(v.w)) || !fields.done()) {
                warn("malformed key line " + std::to_string(lineNo) + " (skipped): " + line);
                continue;
            }
            AnimKey k{};
            k.t = t;
            k.v = v;
            if (track->channel == Channel::Rotate) {
                k.v = QuatNormalize(k.v);
                // Sign-fix to the predecessor: shortest-path nlerp (the
                // header contract; duplicate-t keys drop with a warn).
                if (!track->keys.empty() && glm::dot(glm::vec4(track->keys.back().v), k.v) < 0.0f)
                    k.v = -k.v;
            }
            if (!track->keys.empty() && !(t > track->keys.back().t)) {
                warn("non-ascending key time (dropped): " + std::to_string(t));
                continue;
            }
            track->keys.push_back(k);
            continue;
        }
        warn("unrecognized line (skipped): " + line);
    }
    // Clip duration sanity: longer than the last key time warns + clamps.
    for (Clip& c : doc.clips) {
        double last = 0.0;
        for (const Track& t : c.tracks)
            if (!t.keys.empty())
                last = std::max(last, t.keys.back().t);
        for (const auto& t : c.blendShapes)
            if (!t.keys.empty())
                last = std::max(last, t.keys.back().t);
        if (c.duration < last) {
            warn("clip '" + c.name + "': duration " + std::to_string(c.duration) +
                 " shorter than last key " + std::to_string(last) + " (clamped)");
            c.duration = last;
        }
        if (std::erase_if(c.cues, [&](const AnimationCue& cue) { return !cue.Valid(c.duration); }))
            warn("clip '" + c.name + "': cue outside clip duration (skipped)");
        std::stable_sort(c.cues.begin(), c.cues.end(), [](const auto& a, const auto& b) {
            return a.time < b.time;
        });
    }
    if (doc.clips.empty()) {
        err = "no clips parsed";
        return false;
    }
    return true;
}

} // namespace tour
