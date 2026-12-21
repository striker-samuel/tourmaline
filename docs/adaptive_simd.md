# Adaptive CPU SIMD and GPU wave operations

The CPU and GPU choose widths independently. The public CPU entry points
take ordinary spans. Shader inputs remain the [existing tables](hlsl_gpu_tables.md).
Changing an execution width leaves the stored records, task history,
indirect commands and push constants unchanged.

## CPU programming model

Include [Engine/Utils/simd.h](../engine/include/Engine/Utils/simd.h).
`tour::simd::NativeWidth()` returns the selected number of 32-bit lanes.

| Backend | Lanes | Flag selection |
| --- | ---: | --- |
| Portable | 1 | Scalar condition |
| x64 SSE2 | 4 | Extract a bit mask and enumerate selected indices |
| x64 AVX2 | 8 | Load precomputed offsets and add a base index |
| x64 AVX-512 | 16 | Store selected indices with native compression |

Detection runs once. The dispatcher checks the operating system's register
support as well as processor features. On MSVC the checks cover the feature
sets the [architecture compiler switches](https://learn.microsoft.com/en-us/cpp/build/reference/arch-x64)
can enable. [CMake](../cmake/SimdKernels.cmake) applies wide instruction
flags only to their implementation files and excludes them from unity and
precompiled-header builds. Other targets use the portable implementation.
Selection favors the widest supported implementation. A timing advantage
for any particular input still needs measurement.

`SelectIndices(flags, required, out)` implements the subset test
`(flags[i] & required) == required`. The result is a stable ascending list.
`World::ItemIndicesFor` uses it when creating a cached flag list. The
existing contiguous flag column lets this step process one item per lane
without repacking the scene.

`Dot3(a, b, out)` computes one dot product per object from two `Columns3`
views. Each view holds spans for x, y and z. Supply equal lengths and a
disjoint output. The function returns false on a length mismatch, leaving
the output unchanged. Both operations accept unaligned starts and require
no readable or writable padding.

### Add a kernel

Use `ForEachNativeBlock` to specialize a complete loop once for the current
width. This example assumes equally sized spans.

```cpp
tour::simd::ForEachNativeBlock(
    x.size(),
    [&](auto width, size_t i) {
        constexpr size_t N = decltype(width)::value;
        for (size_t j = 0; j < N; ++j)
            sum[i + j] = x[i + j] + y[i + j];
    },
    [&](size_t i) { sum[i] = x[i] + y[i]; });
```

`ForEachBlock<N>` also accepts explicit widths, including non-powers of two.
The callback gets full blocks only. The tail runs once per remaining record.
A block size alone cannot guarantee native instructions. For an intrinsic
kernel follow [kernels.h](../engine/src/Utils/simd/kernels.h), add a typed
operation to each backend and expose it through the dispatch table.
Keep native registers local to each compiled backend.

## HLSL programming model

Include [gpu_simd.hlsli](../engine/shaders/gpu_simd.hlsli).
A `SpanSum<T>` carries an exclusive prefix and a total.

| Operation | Domain | Ordering |
| --- | --- | --- |
| `WaveScan(amount)` | Participating lanes of one wave | Physical lane order, variable contribution |
| `WaveSelect(keep)` | Participating lanes of one wave | Physical lane order, zero or one contribution |
| `UnorderedGroupSelect(local, keep)` | One workgroup | Each nonempty wave reserves a contiguous range in shared memory. Waves can arrive in any order. |
| `GroupBallot32<N>(local, keep)` | Exactly N workgroup threads, 1 through 32 | Bit i belongs to logical thread i |
| `MaskSelect32(bits, local)` | One 32-bit logical mask | Population count below local and total population |

All workgroup operations take a unique linear local index. Every thread
must reach them through uniform control flow, including padding lanes.
Use a barrier before reusing shared scratch. Use the unordered operation
for independent leaf queue entries only. Task and motion history retain
the logical 32-bit cluster mask. A single aligned wave uses a native ballot.
Split or permuted lanes combine logical bits in shared memory.

### Stable workgroup bins

For ordered output, define the workgroup size and bin count once before
including [gpu_simd_bins.hlsli](../engine/shaders/gpu_simd_bins.hlsli).
Here the group contains 256 threads and every valid key is below four.

```hlsl
#define GPU_SIMD_GROUP_SIZE 256u
#define GPU_SIMD_BIN_COUNT 4u
#include "gpu_simd_bins.hlsli"

// Inside mainCS, with local from SV_GroupIndex.
gpu::BuildBins(local, valid ? key : 0xffffffffu);
if (valid) {
    uint rank = gpu::BinRank(local, key);
    // Write to exclusiveBlockBase[key] + rank.
}
```

`BinCount(key)` gives the matching workgroup total. Count and scatter must
use the same validity predicate. The PSO and transparency passes use
logical 32-thread words for stable ranks. Storage is
`4 * bins * ceil(threads / 32)` bytes. For 256 threads this costs 32 bytes
for one bin, 128 bytes for four bins and 4096 bytes for 128 bins.

The [Vulkan subgroup guide](https://docs.vulkan.org/guide/latest/subgroups.html)
explains partial subgroups. The shader verifies contiguous, aligned
ownership before assigning a wave complete words. It uses each relevant
word of the [HLSL ballot](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/waveballot).
A single matching thread publishes each occupied word. Smaller, incomplete
or reordered waves use shared atomic OR on unique logical bits. Counting
earlier words and lower bits gives the same order in both paths.

## Verification

```powershell
cmake -S tests/simd -B out/simd -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out/simd --parallel 1
ctest --test-dir out/simd -V
python tools/check_hlsl_gpu_tables.py
```

The standalone test needs only a C++20 compiler and Ninja. It checks every
supported backend, all 65,536 selection masks for a 16-item input, tails,
unaligned data and output guards. It compiles the shader's
[pure mask arithmetic](../engine/shaders/gpu_simd_mask.hlsli) directly in
C++ and models aligned and permuted waves of 4, 8, 16, 32, 64 and 128 lanes.
The Python test uses DXC and SPIRV-Tools. Neither executes a GPU workload.
Hardware tests still need to verify synchronization, temporal replay,
transparent ordering and frame costs on the target GPUs.

## Design references and follow-ups

[StreamHPC's SIMD article](https://streamhpc.com/blog/2026-10-28/making-simd-code-scale-to-any-vector-width/)
motivated the use of one object per lane, separate component columns and
block output. Keep the existing double-precision conservative frustum
checks until an alternative passes boundary, invalid-input and
large-coordinate tests. Measure data conversion alongside any culling work.

[DevSH's Nabla overview](https://www.devsh.eu/nabla) and
[project guide](https://github.com/Devsh-Graphics-Programming/Nabla)
describe shared C++ and HLSL logic, reusable generic algorithms, and
SPIR-V introspection. These are design references. This implementation
is independent and introduces no Nabla dependency.

Suggested follow-ups in priority order

1. **Reflect complete pass interfaces.** Check nested buffer strides, lengths,
   descriptor access and push offsets against the declared host contract in CI.
2. **Test one more operation in both languages.** Share the pure classification
   predicate for indexed draw counts and scatter, then compare GPU output
   with a CPU oracle on tail groups.
3. **Record capabilities with captures.** Include selected CPU lanes, reported
   subgroup limits and supported operations so a failure can be reproduced
   on a second machine.
