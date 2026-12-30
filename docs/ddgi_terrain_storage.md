# Island lighting storage design

**Proposal.** Today's cooker and runtime use volumetric DDGI pages. The compact
terrain layer below would require a new cook product and shader reader.

## Where the bytes go

Highlands spans 40 km on each axis. A fine page holds 8 × 8 × 8 probes at
2 m intervals and advances by 14 m. A ten-key page occupies 6,373,496
bytes including visibility. On the 4096² source heightfield, a conservative
land test counts 2,077,140 horizontal page columns at sea level 0.

| Uniform volume policy | Pages | Decimal storage |
|---|---:|---:|
| Lowest to highest terrain in each column | 6,169,952 | 39.32 TB |
| Add 24 m below and 64 m above | 19,238,739 | 122.62 TB |

To reproduce, enumerate global 14 m cells intersecting the source. Convert
both ends to texel coordinates using the half-texel offset and include both
bilinear taps, clamped to the source. Skip cells with maximum height below
sea level. Count integer Y pages from floor((max(minimum, sea) − lower) / 14)
through floor((maximum + upper) / 14), inclusive. The count budgets a
solid column even on cliffs. Page compression alone leaves this waste intact.

## Two complementary data sets

1. Keep full 2 m DDGI volumes for buildings, caves, overhangs, dense
   canopy, steep faces and approaches. Retain the directional irradiance,
   visibility moments, validity tests, relocation and all solar keys.
   Extend these volumes into open ground around doors. Author extra volumes
   where a single ground height is ambiguous.
2. Bake one outdoor irradiance sample per 2 m horizontal grid point on
   terrain. Use a separate surface record, keyed by signed world XZ. A
   compact sample cannot describe indoor visibility, stacked rooms or the
   upper canopy. Exclude these receivers from the surface lookup.

Group 8 × 8 columns into a 112 m chunk, using floor division on both axes.
Store 57 × 57 samples including the positive boundary. Compute shared
samples once with globally quantized heights and the same solar schedule.
Neighboring chunks must agree byte for byte. Budget all samples even in
mixed coastal chunks, with invalid land flags over water.

| Plane | Proposed bytes per sample |
|---|---:|
| Shared surface | 16 (16-bit height, oct normal pair, validity and sky visibility, eight horizon angles, two reserved bytes) |
| Per solar key | 16 (RGB9E5 mean, nine signed 8-bit first-order coefficients relative to each channel mean, three reserved bytes) |

Clamp reconstructed irradiance to nonnegative values. Explicitly encode
zero-mean channels. Compare against directional reference renders before
accepting first-order error. Store indirect irradiance only so direct
lighting and sky fallback cannot be counted twice.

The same scan yields 33,349 land chunks. At ten solar keys, the uncompressed
payload estimate is 33,349 × 57² × 176 = **19.07 GB**. This excludes local
volumes, headers, indexing, alternate weather and compression. A second
ten-key weather profile adds 17.34 GB if geometry can be shared. Validate
storage and cook throughput on a coastal district before a production bake.

## Streaming and blending

Use a versioned directory with a terrain and lighting fingerprint, signed
chunk coordinates, solar times, byte ranges, lengths and per-plane CRCs.
Read only the shared plane and two bracketing light keys, 155,952 bytes
per chunk. A 9 × 9 window uses about 12.05 MiB before staging or replacement
buffers. At a solar boundary prefetch only the entering key. Keep the current
pair valid until the new plane is ready. Index local DDGI separately.

Prioritize the current chunk, then predicted movement and visible neighbors.
Cancel stale requests before upload. Publish immutable descriptors per
flight only after all referenced planes are ready. Keep readers pinned
until retirement. Share the existing upload budget with geometry. Account
for overlap during replacement and evict outside a wider retention ring.

Use matching solar keys for both sources. Reject terrain samples across
height or normal discontinuities. Blend using receiver position and valid
local probe weight through a multi-cell apron, with a short residency fade
when new lighting arrives. An indoor receiver must never use outdoor
terrain irradiance through a wall. Keep the prior valid local result during
handoff where possible. If neither source is valid, honor the selected sky
fallback. Expose surface, volumetric, transition and missing coverage
separately in diagnostics.

## Acceptance

- Compare decoded samples with full directional bakes at the station,
  doorway, meadow, coast, cliff and below the canopy. Record error by normal,
  elevation and sun key before deciding whether a richer basis is needed.
- Verify shared samples, negative coordinates, sunrise wrap, stale content,
  cancellation and incomplete chunks. Test cold starts and reversals under
  upload pressure. Measure peak resident bytes, submitted bytes and stalls.
- Replay identical camera input with fixed exposure. Compare lit, indirect
  only and coverage outputs around each publication. Check stable surfaces
  separately from moving leaves, disocclusions and direct shadows.
