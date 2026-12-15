// SPDX-License-Identifier: MIT
// Offline rate/distortion experiment. No Tourmaline pak or runtime changes.
#include <DirectXTex.h>
#include <gacl/gacl.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
constexpr float kTargetReduction = 0.25f;
constexpr double kMinPsnr = 40.0;
constexpr size_t kMaxDimension = 4096;
struct alignas(64) RgbaBlock { uint8_t bytes[64]; };
static_assert(sizeof(RgbaBlock) == 64);

void Check(HRESULT hr, const char* message) {
    if (FAILED(hr))
        throw std::runtime_error(message);
}

size_t BlockBytes(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        return 8;
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return 16;
    default:
        throw std::runtime_error("Expected BC1, BC3 or BC7 color data.");
    }
}

size_t StoredBytes(const void* data, size_t size) {
    std::vector<uint8_t> dest(size);
    size_t written = 0;
    const HRESULT hr = GACL_Compression_CompressBuffer(
        dest.data(), size, &written, data, nullptr);
    if (hr == S_FALSE)
        return size; // raw fallback, as specified by GACL
    if (hr != S_OK || written == 0 || written > size)
        throw std::runtime_error("GACL compression failed.");
    return written;
}

struct Result {
    std::vector<uint64_t> candidate;
    size_t rawBytes = 0;
    size_t baselineBytes = 0;
    size_t candidateBytes = 0;
    double psnr = std::numeric_limits<double>::infinity();
    bool alphaEqual = true;
    bool accepted = false;
};

Result Condition(const DirectX::Image& input) {
    const size_t blockBytes = BlockBytes(input.format);
    if (!input.pixels || input.width == 0 || input.height == 0 ||
        input.width > kMaxDimension || input.height > kMaxDimension)
        throw std::runtime_error("Expected a nonempty texture up to 4096x4096.");
    const size_t bw = (input.width + 3) / 4;
    const size_t bh = (input.height + 3) / 4;
    const size_t count = bw * bh;
    if (input.rowPitch != bw * blockBytes || input.slicePitch != count * blockBytes)
        throw std::runtime_error("Expected tightly packed BC blocks.");

    Result result;
    result.rawBytes = input.slicePitch;
    result.candidate.resize(result.rawBytes / sizeof(uint64_t));
    std::memcpy(result.candidate.data(), input.pixels, result.rawBytes);
    result.baselineBytes = StoredBytes(input.pixels, result.rawBytes);
    result.candidateBytes = result.baselineBytes;
    // Tiny mip tails are not worth invoking the clustering algorithm.
    if (count < 16)
        return result;

    const DXGI_FORMAT rgbaFormat = DirectX::IsSRGB(input.format)
        ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    DirectX::ScratchImage original;
    Check(DirectX::Decompress(input, rgbaFormat, original), "BC decode failed.");
    const DirectX::Image& before = *original.GetImage(0, 0, 0);
    std::vector<RgbaBlock> grouped(count);
    GACL_RDO_R8G8B8A8LinearToBlockGrouped(
        reinterpret_cast<uint8_t*>(grouped.data()), before.pixels, before.rowPitch,
        before.width, before.height);
    GACL_RDO_BlockLevelEntropyReduce(
        static_cast<uint32_t>(count), result.candidate.data(),
        static_cast<uint32_t>(blockBytes), grouped.data(), kTargetReduction);

    DirectX::Image changed = input;
    changed.pixels = reinterpret_cast<uint8_t*>(result.candidate.data());
    DirectX::ScratchImage decoded;
    Check(DirectX::Decompress(changed, rgbaFormat, decoded), "Conditioned BC decode failed.");
    const DirectX::Image& after = *decoded.GetImage(0, 0, 0);
    double sum = 0;
    for (size_t y = 0; y < before.height; ++y) {
        const auto* a = before.pixels + y * before.rowPitch;
        const auto* b = after.pixels + y * after.rowPitch;
        for (size_t x = 0; x < before.width; ++x) {
            for (size_t c = 0; c < 3; ++c) {
                const double delta = double(a[x * 4 + c]) - double(b[x * 4 + c]);
                sum += delta * delta;
            }
            result.alphaEqual = result.alphaEqual && a[x * 4 + 3] == b[x * 4 + 3];
        }
    }
    const double mse = sum / (double(before.width) * before.height * 3);
    if (mse != 0)
        result.psnr = 10 * std::log10(255.0 * 255.0 / mse);
    result.candidateBytes = StoredBytes(result.candidate.data(), result.rawBytes);
    result.accepted = result.alphaEqual && result.psnr >= kMinPsnr &&
                      result.candidateBytes < result.baselineBytes;
    return result;
}

void Report(const Result& r) {
    std::cout << "raw_bc_bytes=" << r.rawBytes
              << "\nbaseline_stored_bytes=" << r.baselineBytes
              << "\ncandidate_stored_bytes=" << r.candidateBytes
              << "\nselected_stored_bytes=" << (r.accepted ? r.candidateBytes : r.baselineBytes)
              << "\nrgb_psnr_db=" << std::setprecision(8) << r.psnr
              << "\nalpha_equal=" << (r.alphaEqual ? "true" : "false")
              << "\naccepted=" << (r.accepted ? "true" : "false") << '\n';
}

void SelfTest() {
    DirectX::ScratchImage source;
    Check(source.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 1),
          "Fixture allocation failed.");
    const auto& image = *source.GetImage(0, 0, 0);
    for (size_t y = 0; y < image.height; ++y) {
        for (size_t x = 0; x < image.width; ++x) {
            auto* p = image.pixels + y * image.rowPitch + x * 4;
            p[0] = uint8_t(100 + (x / 4) % 8);
            p[1] = uint8_t(120 + (y / 4) % 8);
            p[2] = 128;
            p[3] = 255;
        }
    }
    DirectX::ScratchImage bc;
    Check(DirectX::Compress(image, DXGI_FORMAT_BC1_UNORM,
          DirectX::TEX_COMPRESS_DEFAULT, 0.5f, bc), "Fixture encode failed.");
    const auto& encoded = *bc.GetImage(0, 0, 0);
    const std::vector<uint8_t> original(encoded.pixels, encoded.pixels + encoded.slicePitch);
    const auto first = Condition(encoded);
    const auto second = Condition(encoded);
    if (first.rawBytes != 2048 || first.baselineBytes > first.rawBytes ||
        first.candidateBytes > first.rawBytes ||
        first.candidate != second.candidate || first.accepted != second.accepted ||
        first.baselineBytes != second.baselineBytes || first.candidateBytes != second.candidateBytes ||
        std::memcmp(encoded.pixels, original.data(), original.size()) != 0 ||
        (first.accepted && (!first.alphaEqual || first.psnr < kMinPsnr ||
                            first.candidateBytes >= first.baselineBytes)))
        throw std::runtime_error("Fixture invariants failed.");
    Report(first);
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 2 && std::wstring_view(argv[1]) == L"--self-test") {
            SelfTest();
            return 0;
        }
        if (argc != 3) {
            std::cerr << "Usage: TourGaclProbe <color-single-mip.dds> <new-output.dds>\n"
                         "       TourGaclProbe --self-test\n";
            return 64;
        }
        if (std::filesystem::exists(argv[2]))
            throw std::runtime_error("Output already exists; refusing to overwrite.");
        DirectX::TexMetadata metadata{};
        DirectX::ScratchImage source;
        Check(DirectX::LoadFromDDSFile(argv[1], DirectX::DDS_FLAGS_NONE, &metadata, source),
              "DDS read failed.");
        if (metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D ||
            metadata.IsCubemap() || metadata.arraySize != 1 || metadata.mipLevels != 1 ||
            metadata.depth != 1)
            throw std::runtime_error("Only single-mip, non-array 2D color DDS is supported.");
        const auto& input = *source.GetImage(0, 0, 0);
        auto result = Condition(input);
        DirectX::Image output = input;
        if (result.accepted)
            output.pixels = reinterpret_cast<uint8_t*>(result.candidate.data());
        Check(DirectX::SaveToDDSFile(&output, 1, metadata, DirectX::DDS_FLAGS_FORCE_DX10, argv[2]),
              "DDS write failed.");
        Report(result);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "GACL probe: " << e.what() << '\n';
        return 1;
    }
}
