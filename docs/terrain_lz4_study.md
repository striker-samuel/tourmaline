# Terrain streaming with byte shuffling and LZ4

An external Tourmaline landscape application packed the same eight maps in **2.46 GiB** after byte shuffling and LZ4, down from a **6.86 GiB** uncompressed runtime footprint. Ordinary block LZ4 on the same input would occupy **5.23 GiB**. These measurements justify a prototype for structured geometry in the engine cooker. General assets need separate measurements.

The experiment ran in a native landscape element using Tourmaline WorldPartition, the engine upload path and Vulkan. It used a separate application file format. This document changes neither SMPA nor the engine defaults. It does not claim that existing cooked games will see these ratios.

## Separate deduplication from compression

The two regional bakes each contain a continuous mesh for offline editing and a paged copy for runtime. The export only needs the original 4,116-byte scene header and the pages for those maps. Omitting redundant geometry saves **3.38 GiB** before applying any codec. The six smaller maps use their contiguous meshes at runtime. Authoring caches, source rasters, captures and photo references are excluded.

The sizes below are MiB. The comparison keeps the same logical payloads and page boundaries. Plain LZ4 compresses interleaved records directly, keeping raw bytes on expansion. The filtered variant groups bytes by lane first. Both include block metadata. The total includes unchanged runtime binaries and shared assets.

| Payload | Raw runtime | Plain LZ4 | Shuffle + LZ4 |
| --- | ---: | ---: | ---: |
| Six local meshes and two regional headers | 2,138.53 | 1,732.80 | 703.19 |
| 107.52 km region, 1,024 pages | 1,954.55 | 1,615.64 | 754.82 |
| 300 km region, 1,024 pages | 1,521.13 | 1,054.64 | 330.26 |
| RGBA mip chains, including common textures | 1,371.32 | 908.49 | 694.04 |
| All runtime files | 7,024.36 | 5,350.41 | 2,521.15 |

The two page sets have different mixes of vertices, vegetation and indices. The smaller region contains about 38 million trees. The larger one contains about 139 thousand. Repeated high bytes in grid indices compress especially well. Lossless shuffling does little for high-entropy bytes. The sample uses RGBA8 textures, so it says little about BCn, KTX2 or already encoded media.

## Encoding and paging

1. Preserve the logical mesh layout, original offsets and triangle order. Partition at each stream page or upload boundary. Contiguous assets use blocks of at most 12 MiB. The regional reader caps decoded blocks at 32 MiB.
2. Within each block, interpret vertex and tree records as 16 bytes each. Concatenate all byte-zero values, then byte-one values, and so on. The index tail uses a separate four-byte stride. RGBA pixels also use stride four. This is a byte transpose with no floating-point arithmetic, quantization or cross-page state.
3. Compress the transformed block with ordinary LZ4. If the result would grow, store the **original interleaved bytes**. Record logical length, stored length, vertex/instance split and CRC-32 of the stored bytes. Protect the header and directory separately and validate every extent against the physical file.
4. Fetch one page by offset. Check bounds and CRC before decode. Require the exact output length from the safe LZ4 decoder. Interleave into upload order with an SSE2 path and scalar tail. The same inverse handles synchronous demand reads and predicted loads.
5. The initial visible set uses up to six independent CPU readers in batches of 24 pages. During normal travel two CPU jobs can read and decode upcoming pages. The owner thread alone uploads geometry and reuses GPU slots after in-flight work retires. Large jumps skip prediction.

The before/after comparison includes this startup scheduling change. It cannot isolate decoder speed from parallel I/O. Decoded GPU capacity, resident textures and GPU uploads remain unchanged. Disk savings alone do not lower VRAM usage. A production scheduler should bound work by decoded bytes, including worker scratch and outstanding pages.

## Camera replay

Windows Release, RTX 5070 Ti, Ryzen 9 7900X, shared Vulkan pipeline cache enabled, uncapped Immediate presentation at native 2560 × 1440. Each variant used the same executable and shaders. Each route ran three pairs in raw/compressed, compressed/raw, raw/compressed order. Each launch had ten warmup frames and 1,024 measured frames. Flight advanced 60 m/s on a 125 Hz simulated clock. Walking followed the mesh at 1.8 m eye height and 1.7 m/s. Thirty launches produced 30,720 measured frames. Storage and driver caches were not purged.

Values in each cell are raw / compressed milliseconds. The first pair column reports the first measured run mean. The repeat columns show the other two means. The p95 and first draw columns are medians across launches. First draw includes first-frame work and excludes process startup. It falls outside the timed interval.

| Route | First | Repeat 1 | Repeat 2 | Median mean | p95 | First draw |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Local river valley | 7.787 / 8.283 | 8.038 / 7.937 | 7.927 / 7.889 | 7.927 / 7.937 | 8.534 / 8.473 | 22.58 / 21.46 |
| Regional low flight | 5.502 / 5.498 | 5.487 / 5.524 | 5.474 / 5.512 | 5.487 / 5.512 | 6.047 / 6.079 | 166.02 / 106.52 |
| Regional walk | 5.434 / 5.457 | 5.501 / 5.484 | 5.572 / 5.540 | 5.501 / 5.484 | 5.932 / 5.995 | 158.30 / 100.55 |
| Regional high flight | 4.981 / 4.764 | 4.710 / 4.867 | 4.759 / 4.699 | 4.759 / 4.764 | 5.259 / 5.245 | 184.59 / 132.03 |
| Desert flight | 3.175 / 3.147 | 3.235 / 3.167 | 3.151 / 3.231 | 3.175 / 3.168 | 3.564 / 3.636 | 57.54 / 44.75 |

Median run means changed by −0.31% to +0.45%. The largest p95 increase was 0.072 ms. These are small observed differences on one workstation, with too few runs for a formal equivalence claim. The 52.11 ms compressed local valley frame and 71.41 ms raw walking frame remain in the measurements. The local valley already had all geometry loaded during travel. The evidence cannot attribute those stalls to the codec.

Full export verification decoded and compared every runtime payload byte against the authoring input. All 2,048 regional pages matched. Four of five midpoint renders were pixel-identical. Eleven of 3,686,400 pixels differed on the walk, with mean absolute RGB error below 0.000006 on a 0–255 scale. Independent launches can resolve overlapping GPU-generated grass fragments differently. The byte comparison is the stronger test for losslessness.

## Force page turnover separately

A second replay crossed 93.8% of each map axis in a 512-pose figure eight. These are large jumps that bypass ordinary prediction. The 4K run used 2880 × 1620 internal rendering at 0.75 scale, 3840 × 2160 output, linear + detail resolve and strict FIFO. Each column pairs raw with compressed. The two launches reversed order on the repeat.

| Region | Page loads / retirements | Stored bytes served per path | First mean (ms) | Repeat mean (ms) |
| --- | ---: | ---: | ---: | ---: |
| 107.52 km | 1,449 / 1,289 | 2,861,951,984 / 1,098,576,112 | 16.7140 / 16.7144 | 16.7132 / 16.7136 |
| 300 km | 711 / 679 | 1,094,132,240 / 235,387,812 | 16.6825 / 16.7136 | 16.7145 / 16.7143 |

All eight traversals reported zero missing pages. The byte counts sum payloads of committed loads, including warmup and repeats. They exclude directory I/O and speculative reads and say nothing about OS cache hits. FIFO constrains throughput. Use the uncapped tests for frame-cost comparisons.

## Applying the result to SMPA

- The engine already has a [block codec](../engine/include/Engine/Asset/compression.h), [writer and reader](../engine/src/Asset/pak.cpp) and [async pager](../engine/include/Engine/Asset/pak_pager.h). The writer can select LZ4 for later blobs and keep individual entries uncompressed. The current LZ4 flag means a little-endian 64-bit decoded length followed by a normal LZ4 block. It carries no inverse transform metadata.
- Prototype shuffling in one **typed geometry payload** with explicit format identification, lengths, strides and section boundaries. Keep the existing LZ4 contract intact. A shuffled payload needs its own declared layout and an inverse at the consuming layer. An older reader must reject it before any upload. Follow the [container version and recook policy](pak_vnext.md) if a change reaches the container. Avoid silently reinterpreting a flag, nesting compression or applying shuffling to arbitrary serialized data.
- Keep one independently verifiable range per residency unit. Preserve stable slots, content identity, range checks and the CRC over stored bytes. Revalidate decoded limits and lengths before allocating. Account for the decoded size in the pager budget and include scratch in peak memory measurements.
- Preserve the direct upload path for contiguous borrowed spans. A range inside compressed bytes cannot be treated as an ordinary vertex offset. Promotion by page must validate offsets against the decoded span and pin its owner through upload. Keep uncompressed access for paths that require direct addressing.
- Compare three outputs from identical source bytes and page boundaries. Measure uncompressed, ordinary LZ4 and lane-shuffled LZ4 separately. Log compressed bytes, actual device reads, CPU decode and transpose time, queue delay, demand misses, first draw, first useful frame, p95/p99 and peak memory. Include slow storage, constrained CPUs, already compressed textures, rapid reversals, teleports and fixed high-speed travel.
- Require byte-for-byte reconstruction, unchanged visibility, correct handling of incomplete or corrupt blocks, and no budget overrun before widening the prototype. Include a truncated directory, an invalid split, an inflated decoded size and a checksum failure with valid neighboring pages. Keep the feature selective if the latency or working-set cost outweighs the I/O savings.

## Opt-in R16 page experiment

Use `Pak --terrain DIR --out-pak FILE --compress on --shuffle-height` with
the usual VFS root. The cooker compares ordinary LZ4 and one LZ4 block
of low then high bytes independently for each R16 ground and occlusion
page. It selects the latter only if the entire stored record wins.
Other channels and the maximum-height pyramid keep their existing formats.
The default remains ordinary LZ4.

The experiment stores an unflagged terrain entry with four little-endian
32-bit words (TH16 magic, decoded byte count, plane split, block size)
followed by the block. The stored size must be smaller than the exact
decoded size. An ordinary raw tile is always exactly that size. The
terrain reader checks the outer SMPA CRC and validates the header against
the extent before decompressing. The decoded size limit is 16 MiB. Both
resident and paged reads return interleaved pixels. Older readers cannot
load these experimental packages.

On the same 64 Highlands ground tiles (1024 squared, 134,217,728 raw
bytes), stored payloads totalled 110,415,359 bytes for ordinary LZ4 and
71,286,248 for shuffled LZ4. All 64 decoded byte for byte. The warm
in-memory decode median was 0.21 ms and 0.68 ms per tile respectively
on Windows x64 Release with SSE2 unpacking. This used the best of five
timed decodes per tile after warm-up, alternating order. A separate
5 km district cook with 400 masks, height, occlusion and supporting data
produced 111,721,990, 56,940,918 and 55,612,630 bytes for raw, LZ4 and
selective shuffle. All three passed package verification. These CPU and
storage measurements exclude device I/O, upload queues and frame time.
