// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/pak.h>
#include <Engine/Asset/world_notes.h>

namespace tour::notes {
// Empty payload is the release path. Never discover a source file from
// the tour name here: identical scene inputs also feed public builds.
inline bool addCandidateNotes(PakWriter& writer, const std::string& payload) {
    if (payload.empty())
        return true;
    if (payload.size() > maxBytes)
        return false;
    std::istringstream input(payload);
    List parsed;
    return parse(input, parsed) && !parsed.empty() &&
           writer.AddBlob(PakAssetKind::CandidateNotes, candidatePath,
                          std::vector<uint8_t>(payload.begin(), payload.end()));
}

inline bool readCandidateNotes(const PakReader& reader, List& notes) {
    notes.clear();
    const auto* entry = reader.Find(PakAssetKind::CandidateNotes, candidatePath);
    if (!entry)
        return true;
    const auto bytes = reader.Payload(*entry);
    if (bytes.empty() || bytes.size() > maxBytes)
        return false;
    std::istringstream input(
        std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    return parse(input, notes) && !notes.empty();
}
} // namespace tour::notes
