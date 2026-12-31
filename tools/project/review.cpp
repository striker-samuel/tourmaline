// SPDX-License-Identifier: MIT
#include "review.h"
#define STB_IMAGE_IMPLEMENTATION
#include "../../external/stb/stb_image.h"
#include <Engine/Asset/candidate_notes.h>
#include <iostream>
#include <pak_tool.h>
#include <project_pipeline/project.h>
#include <project_pipeline/review.h>

int BuildReview(const std::string& directory,
                const std::string& scene,
                const std::string& notes,
                const std::string& output) try {
    namespace fs = std::filesystem;
    std::string error;
    // Match the canonical scene and notes even for an 8.3 or symlinked root.
    auto project = smvk::project::Project::Open(fs::canonical(directory).generic_string(), error);
    if (!project.Valid())
        throw std::runtime_error(error);
    const fs::path root(project.root);
    const auto source = fs::canonical(root / scene);
    const auto noteFile = fs::canonical(root / notes);
    if (project.RelativeTo(source.generic_string()).empty() || source.extension() != ".tour" ||
        noteFile != fs::path(source.string() + ".notes"))
        throw std::runtime_error("Expected a project scene and its saved .tour.notes file");

    // A fixed sibling of build/ prevents accidentally publishing a review over a release.
    const auto folder = root / "review-candidates";
    const auto target = (root / output).lexically_normal();
    if (target.parent_path() != folder || target.extension() != ".pak" || fs::exists(target) ||
        fs::is_symlink(folder))
        throw std::runtime_error("Choose a new review-candidates/<name>.pak outside the release");
    tour::notes::List expected;
    paktool::PakArgs args;
    if (!smvk::project::ReadReviewNotes(noteFile, expected, args.candidateNotes))
        throw std::runtime_error("Empty or invalid review notes");
    fs::create_directories(folder);
    if (fs::canonical(folder).parent_path() != root ||
        (fs::exists(root / "build") && fs::equivalent(folder, root / "build")))
        throw std::runtime_error("Review directory must be isolated from the release");
    const auto staging = folder / (target.filename().string() + ".staging");
    if (!fs::create_directory(staging))
        throw std::runtime_error("Cannot reserve review destination");
    try {
        args.contentDir = project.ContentRoot();
        args.tour = source.generic_string();
        args.outPak = (staging / target.filename()).generic_string();
        args.verify = true;
        // Package the saved scene directly. No lighting bake, release manifest or catalog writes.
        if (paktool::Run(args) != 0)
            throw std::runtime_error("Could not package existing scene artifacts");
        auto reader = tour::PakReader::OpenFile(args.outPak, error);
        tour::notes::List actual;
        if (!reader || !tour::notes::readCandidateNotes(*reader, actual) || actual != expected)
            throw std::runtime_error("Review note verification failed: " + error);
        reader.reset();
        fs::create_hard_link(args.outPak, target);
    } catch (...) {
        std::error_code ec;
        fs::remove_all(staging, ec);
        throw;
    }
    std::error_code ec;
    fs::remove_all(staging, ec);
    std::cout << "Review " << target << " (" << expected.size() << " notes)\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "Review failed: " << e.what() << '\n';
    return 1;
}
