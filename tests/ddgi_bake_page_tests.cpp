// SPDX-License-Identifier: MIT
// CPU-only round-trip + validation contract for the DDGI baked-page payload
// (ddgi_bake_page.h): the immutable, world-space, versioned on-disk form the
// interactive bake persists and the non-RT / far-cascade reader reloads.
#include <Engine/Rendergraph/ddgi_bake_page.h>
#include <Engine/Rendergraph/ddgi_types.h>
#include <cassert>
#include <cstring>
#include <vector>

using namespace smvk::ddgi;

int main() {
    // A 2x2x2 page (8 probes).
    constexpr uint32_t probes = 8;
    const size_t irrBytes = probes * kIrrStride * sizeof(Irradiance);
    const size_t distBytes = probes * kDistanceBins * sizeof(DistanceMoments);
    const size_t offBytes = probes * 4 * sizeof(float);

    // Fill each section with a deterministic, probe-dependent pattern so the
    // round-trip proves bytes are preserved verbatim (no re-layout).
    std::vector<uint8_t> irr(irrBytes), dist(distBytes), off(offBytes);
    for (size_t i = 0; i < irrBytes; ++i)
        irr[i] = static_cast<uint8_t>((i * 131 + 7) & 0xff);
    for (size_t i = 0; i < distBytes; ++i)
        dist[i] = static_cast<uint8_t>((i * 17 + 3) & 0xff);
    for (size_t i = 0; i < offBytes; ++i)
        off[i] = static_cast<uint8_t>((i * 29 + 11) & 0xff);

    BakePageHeader h{};
    h.keyX = 2;
    h.keyY = -1;
    h.keyZ = 5;
    h.origin[0] = 32.0f;
    h.origin[1] = -2.0f;
    h.origin[2] = 80.0f;
    h.spacing = 2.0f;
    h.dims[0] = 2;
    h.dims[1] = 2;
    h.dims[2] = 2;
    h.probeCount = probes;
    h.revision = 42;
    h.sceneHash = BakePageHash64("abc123");
    h.envHash = BakePageHash64("sun:0.9:sky:0.5");
    h.lightsHash = BakePageHash64("lights:static");
    h.irradianceBytes = irrBytes;
    h.distanceBytes = distBytes;
    h.offsetBytes = offBytes;

    // Pack.
    std::vector<uint8_t> blob;
    assert(PackBakePage(h, irr.data(), dist.data(), off.data(), blob));
    assert(blob.size() == sizeof(BakePageHeader) + irrBytes + distBytes + offBytes);

    // Unpack + compare.
    BakePageHeader out{};
    const uint8_t* oIr = nullptr;
    const uint8_t* oDist = nullptr;
    const uint8_t* oOff = nullptr;
    assert(UnpackBakePage(blob.data(), blob.size(), out, oIr, oDist, oOff));
    assert(std::memcmp(&h, &out, sizeof(BakePageHeader)) == 0);
    assert(std::memcmp(oIr, irr.data(), irrBytes) == 0);
    assert(std::memcmp(oDist, dist.data(), distBytes) == 0);
    assert(std::memcmp(oOff, off.data(), offBytes) == 0);

    // Validation failures.
    BakePageHeader bad = h;
    bad.magic = 0xDEADBEEF;
    std::vector<uint8_t> b2;
    assert(!PackBakePage(bad, irr.data(), dist.data(), off.data(), b2));

    BakePageHeader badProbes = h;
    badProbes.probeCount = 9; // != 2*2*2
    assert(!PackBakePage(badProbes, irr.data(), dist.data(), off.data(), b2));

    // A null section with a nonzero byte count is a caller bug, not a miss.
    assert(!PackBakePage(h, nullptr, dist.data(), off.data(), b2));

    // Truncated blob fails unpack.
    assert(!UnpackBakePage(blob.data(), blob.size() - 1, out, oIr, oDist, oOff));

    // A mismatched probeCount fails unpack even with the right magic.
    uint8_t tampered[sizeof(BakePageHeader)];
    std::memcpy(tampered, &h, sizeof(BakePageHeader));
    auto* th = reinterpret_cast<BakePageHeader*>(tampered);
    th->probeCount = 9;
    std::vector<uint8_t> tamperedBlob(sizeof(BakePageHeader) + irrBytes + distBytes + offBytes);
    std::memcpy(tamperedBlob.data(), tampered, sizeof(BakePageHeader));
    std::memcpy(tamperedBlob.data() + sizeof(BakePageHeader), irr.data(), irrBytes);
    std::memcpy(tamperedBlob.data() + sizeof(BakePageHeader) + irrBytes, dist.data(), distBytes);
    std::memcpy(
        tamperedBlob.data() + sizeof(BakePageHeader) + irrBytes + distBytes, off.data(), offBytes);
    assert(!UnpackBakePage(tamperedBlob.data(), tamperedBlob.size(), out, oIr, oDist, oOff));

    return 0;
}
