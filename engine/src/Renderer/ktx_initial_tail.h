// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>
#include <ktx.h>
#include <memory>

namespace tour::streaming {
struct DestroyImage {
    void operator()(ktxTexture2* image) const {
        ktxTexture2_Destroy(image);
    }
};
using KtxImage = std::unique_ptr<ktxTexture2, DestroyImage>;

// The editor keeps the complete KTX2 for later demand. Inflate only the
// native 2D Zstd levels needed for its initial upload. libktx owns the
// index, compressed input, and per-level verification. Iterating consumes
// the input stream, so callers reopen the original bytes on any failure.
inline KtxImage ReadInitialTail(ktxTexture2& source, uint32_t first) {
    if (!first || first >= source.numLevels || source.numLevels > 32 ||
        source.supercompressionScheme != KTX_SS_ZSTD || !source.vkFormat ||
        source.numDimensions != 2 || source.isArray || source.isCubemap || source.isVideo ||
        source.numFaces != 1 || source.numLayers != 1 || ktxTexture2_NeedsTranscoding(&source))
        return {};
    ktxTextureCreateInfo ci{};
    ci.vkFormat = source.vkFormat;
    ci.baseWidth = std::max(1u, source.baseWidth >> first);
    ci.baseHeight = std::max(1u, source.baseHeight >> first);
    ci.baseDepth = ci.numLayers = ci.numFaces = 1;
    ci.numDimensions = 2;
    ci.numLevels = source.numLevels - first;
    ktxTexture2* raw = nullptr;
    if (ktxTexture2_Create(&ci, KTX_TEXTURE_CREATE_ALLOC_STORAGE, &raw) != KTX_SUCCESS || !raw)
        return {};
    KtxImage tail(raw);
    if (ktxTexture2_GetTransferFunction_e(raw) != ktxTexture2_GetTransferFunction_e(&source))
        return {};

    struct Copy {
        ktxTexture* dst;
        int first, next;
    } copy{ktxTexture(raw), int(first), int(source.numLevels) - 1};
    // libktx visits the smallest mip first. End iteration via the callback
    // result immediately after copying the last required level. Only accept
    // the stop signal when the entire suffix arrived in order.
    auto level = [](int mip,
                    int face,
                    int w,
                    int h,
                    int depth,
                    ktx_uint64_t bytes,
                    void* pixels,
                    void* context) -> KTX_error_code {
        auto& c = *static_cast<Copy*>(context);
        if (mip != c.next || mip < c.first || face || depth != 1 || !pixels)
            return KTX_FILE_DATA_ERROR;
        const auto dest = uint32_t(mip - c.first);
        if (w != int(std::max(1u, c.dst->baseWidth >> dest)) ||
            h != int(std::max(1u, c.dst->baseHeight >> dest)) ||
            bytes != ktxTexture_GetImageSize(c.dst, dest))
            return KTX_FILE_DATA_ERROR;
        const auto result = ktxTexture_SetImageFromMemory(c.dst,
                                                          dest,
                                                          0,
                                                          0,
                                                          static_cast<const ktx_uint8_t*>(pixels),
                                                          static_cast<ktx_size_t>(bytes));
        if (result != KTX_SUCCESS)
            return result;
        return --c.next < c.first ? KTX_INVALID_OPERATION : KTX_SUCCESS;
    };
    const auto rc = ktxTexture_IterateLoadLevelFaces(ktxTexture(&source), level, &copy);
    if (rc != KTX_INVALID_OPERATION || copy.next != copy.first - 1)
        return {};
    return tail;
}
} // namespace tour::streaming
