// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Asset/ktx_write.h>

#include <ktx.h>
#include <new>

namespace tour {
bool WriteKtx2Blob(ktxTexture2& texture, std::vector<uint8_t>& bytes, std::string* err) {
    // Prebuilt libktx may use a different CRT heap than a Debug editor.
    // Write directly to the vector so the same allocator owns every byte.
    bytes.clear();
    constexpr size_t headerBudget = 4096;
    try {
        if (texture.dataSize <= bytes.max_size() - headerBudget)
            bytes.reserve(texture.dataSize + headerBudget);
    } catch (const std::bad_alloc&) {
        if (err)
            *err = "Cannot allocate KTX2 output";
        return false;
    }
    ktxStream stream{};
    stream.type = eStreamTypeCustom;
    stream.data.custom_ptr.address = &bytes;
    stream.write = [](ktxStream* dst, const void* src, ktx_size_t size, ktx_size_t count) {
        auto& out = *static_cast<std::vector<uint8_t>*>(dst->data.custom_ptr.address);
        if (!size || !count)
            return KTX_SUCCESS;
        if (count > (out.max_size() - out.size()) / size)
            return KTX_OUT_OF_MEMORY;
        const auto* begin = static_cast<const uint8_t*>(src);
        try {
            out.insert(out.end(), begin, begin + size * count);
        } catch (...) {
            return KTX_OUT_OF_MEMORY;
        }
        return KTX_SUCCESS;
    };
    const auto rc = ktxTexture_WriteToStream(ktxTexture(&texture), &stream);
    if (rc == KTX_SUCCESS && !bytes.empty())
        return true;
    bytes.clear();
    if (err)
        *err = rc == KTX_SUCCESS ? "Empty KTX2 output" : ktxErrorString(rc);
    return false;
}
} // namespace tour
