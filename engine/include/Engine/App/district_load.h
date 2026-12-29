// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Asset/cluster_serializer.h>
#include <optional>

namespace tour {

// A batch has no GPU owner. The first carries a CPU-only page, further
// batches carry only decoded KTX images. Either can be discarded off-thread.
// Upload state and the page's GPU lifetime never travel back to a worker.
struct DistrictBatch;
struct DistrictUpload;
struct DistrictDelete {
    void operator()(DistrictBatch*) const;
    void operator()(DistrictUpload*) const;
};
using DistrictBatchPtr = std::unique_ptr<DistrictBatch, DistrictDelete>;
using DistrictUploadPtr = std::unique_ptr<DistrictUpload, DistrictDelete>;

// Byte provider only. A dependency can never register an image or invoke
// a GPU upload from a decoder. Missing dependencies leave empty slots.
using DistrictTextureReader =
    std::function<std::optional<std::vector<uint8_t>>(const std::string&)>;
DistrictBatchPtr DecodeDistrict(const PakBackend& backend,
                                uint32_t index,
                                bool streaming,
                                bool fullCutouts,
                                const DistrictTextureReader& readTexture,
                                DistrictBatchPtr continuation);
enum class DistrictProgress { Pending, DecodeMore, Complete };
// The remaining byte allowance is shared across all districts this frame.
// An indivisible oversize image can run alone at the start of a frame.
DistrictProgress SubmitDistrict(smvk::ResourceManager& ctx,
                                TextureStreamer* textures,
                                DistrictBatch& batch,
                                DistrictUploadPtr& upload,
                                size_t& remaining,
                                size_t limit,
                                std::unique_ptr<WorldPage>& completed);

} // namespace tour
