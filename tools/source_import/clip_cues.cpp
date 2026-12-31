// SPDX-License-Identifier: MIT
#include <Engine/Asset/clip_cues.h>
#include <Engine/Asset/touranim.h>
#include <charconv>
#include <iostream>

namespace {
template <class T> T number(std::string_view token) {
    T value{};
    auto end = token.data() + token.size();
    auto result = std::from_chars(token.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::runtime_error("Invalid number");
    return value;
}

// A token for optimistic editing. StagedClipCues rechecks every byte at commit.
std::string revision(const std::string& bytes) {
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : bytes)
        hash = (hash ^ c) * 1099511628211ull;
    return std::to_string(hash);
}
} // namespace

int main(int argc, char** argv) try {
    const std::string_view op = argc > 1 ? argv[1] : "";
    if (!((op == "list" && argc == 4) || (op == "add" && argc == 8) ||
          (op == "replace" && argc == 9) || (op == "remove" && argc == 6))) {
        std::cerr << "ClipCues list FILE TAKE\n"
                     "ClipCues add FILE TAKE REV TIME sound|effect TAG\n"
                     "ClipCues replace FILE TAKE REV INDEX TIME sound|effect TAG\n"
                     "ClipCues remove FILE TAKE REV INDEX\n"
                     "Indices are zero based. Use the revision returned by list.\n";
        return 64;
    }
    const std::filesystem::path path(argv[2]);
    auto extension = path.extension().string();
    for (char& c : extension)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    std::string bytes, error;
    if ((extension != ".anim" && extension != ".touranim") ||
        !tour::ReadCueSource(path, bytes))
        throw std::runtime_error("Expected a readable .anim or .touranim");
    const auto index = number<size_t>(argv[3]);
    tour::AnimDoc doc;
    std::vector<std::string> warnings;
    if (!tour::LoadTourAnimText(bytes, doc, error, &warnings))
        throw std::runtime_error(error);
    if (index >= doc.clips.size())
        throw std::runtime_error("Take index out of range");
    auto& clip = doc.clips[index];
    auto& cues = clip.cues;
    for (const auto& warning : warnings) {
        std::cerr << warning << '\n';
        if (op != "list" && warning.find("cue") != std::string::npos)
            throw std::runtime_error("Refusing to discard invalid cues");
    }
    if (op != "list") {
        if (revision(bytes) != argv[4])
            throw std::runtime_error("Stale revision. List cues again");
        const auto i = op == "add" ? cues.size() : number<size_t>(argv[5]);
        if (op != "add" && i >= cues.size())
            throw std::runtime_error("Cue index out of range");
        if (op == "remove") {
            cues.erase(cues.begin() + i);
        } else {
            const std::string_view kind = argv[argc - 2];
            if (kind != "sound" && kind != "effect")
                throw std::runtime_error("Expected sound or effect");
            tour::AnimationCue cue{number<double>(argv[argc - 3]),
                                   kind == "sound" ? tour::CueKind::Sound : tour::CueKind::Effect,
                                   argv[argc - 1]};
            if (!cue.Valid(clip.duration))
                throw std::runtime_error("Invalid tag or time outside clip duration");
            if (op == "add")
                cues.push_back(cue);
            else
                cues[i] = cue;
            std::stable_sort(cues.begin(), cues.end(),
                             [](const auto& a, const auto& b) { return a.time < b.time; });
        }
        std::string saved;
        error = tour::SaveClipCues(path, bytes, index, cues, &saved);
        if (!error.empty())
            throw std::runtime_error(error);
        bytes.swap(saved);
    }
    std::cout << "revision " << revision(bytes) << '\n';
    tour::WriteAnimationCues(std::cout, cues);
    return 0;
} catch (const std::exception& e) {
    std::cerr << "ClipCues: " << e.what() << '\n';
    return 1;
}
