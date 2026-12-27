# A D3D12 backend for Tourmaline

Draft for discussion. The first milestone is an offscreen compute-to-draw test
in `app/dx12`. It uses the engine's static graph compiler and a private shader
ABI. The viewer, shader package and Vulkan implementation stay unchanged.

## Run the experiment

From a Windows x64 developer prompt with a recent Windows SDK, Ninja, CMake
and DXC available, run the following commands. The standalone build needs
only this checkout and those tools. CMake also searches external/dxc/bin/x64
and the Vulkan SDK Bin directory for dxc.exe. Keep dxcompiler.dll and dxil.dll
with the compiler.

```powershell
cmake -S app/dx12 -B out/build/dx12-probe -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out/build/dx12-probe
ctest --test-dir out/build/dx12-probe --output-on-failure
out/build/dx12-probe/Dx12Probe.exe --warp --debug
out/build/dx12-probe/Dx12Probe.exe
```

CTest runs the CPU contracts and the WARP software adapter test on Windows.
Other platforms build and run only the CPU contracts. The last two commands
exercise the optional Graphics Tools debug layer and the default hardware
adapter respectively. Both GPU paths require Shader Model 6.0. No window
opens. The process returns failure on an incorrect pixel, device failure
or debug-layer error. Expect center RGB near (64, 128, 255) and a black,
opaque corner. The CTest timeout bounds a stalled WARP submission.

For an existing top-level build, configure with
`-DTOURMALINE_DX12_PROBE=ON` and build Dx12ProbeTests and, on Windows,
Dx12Probe. The parent project still requires Vulkan. This switch is separate
from TOURMALINE_DX12 in CompileShaders.cmake. The probe embeds its three DXIL
entry points and does not change the engine shader allowlist.

## What this tests

| Pass | Declared reads | Declared writes | Required ordering |
| --- | --- | --- | --- |
| Generate | Frame, material | Draw arguments | Dispatch on the direct queue |
| Draw | Frame, material, indirect arguments | RGBA8 target | UAV to indirect argument |
| Copy | RGBA8 target | Readback buffer | Render target to copy source |

Both shader stages follow a frame reference to a material in another raw
buffer. Compute reads the vertex count and writes D3D12_DRAW_ARGUMENTS at
byte 16. The pixel shader reads the color. Both inputs have nonzero offsets.
The command signature draws one triangle without a vertex buffer. A fence
protects readback and all resources live through completion. The copy uses
the device's footprint and row pitch.

The graph explicitly declares the material even though the shaders find it
through another buffer. A descriptor index conveys no scheduling information.
The executor consumes Plan::beforePass in compile order, handles imports,
and emits a UAV barrier between consecutive UAV groups. It rejects additional
sections and compute queues. Its private layout tokens and whole-resource
barriers cover only this experiment. Existing Vulkan masks cannot be fed
directly into this lowering.

## Proposed binding contract

Keep four 8-byte slots per pass. On Vulkan a slot can hold a device address.
On D3D12 the low word selects a descriptor relative to a typed table and
the high word is a byte offset. Slot zero is reserved in each descriptor
table. The access type chooses SRV or UAV. The same numeric index can name
different resources in different tables. Never serialize these transient
references into a pak or reinterpret a Vulkan address as a descriptor.

Two uint4 values consume eight root DWORDs. One combined SRV/UAV descriptor
table consumes one more. The probe uses dedicated small tables. For a real
pass allocate raw buffer ranges in a separate register space from the
existing common.hlsli image arrays and keep samplers on their own heap.
Pin slots until all referencing submissions retire. A buffer used for both
reading and writing needs an explicit access policy and matching graph use.

CheckedRef checks the CPU-provided range, alignment and table bounds.
The probe trusts its fixed records. Dynamic records need per-allocation
bounds checks, stale slot detection and a policy for buffers over 4 GiB.
A production binding layer must also track the backing resource separately
from the packed GPU value.

## Next review decisions and acceptance gates

1. **Validate the ABI.** Run WARP with the debug layer and repeat on hardware.
   Generate typed accessors from layout metadata. Compare nested reads,
   stores, atomics, matrix strides and padding with Vulkan using identical
   fixtures. Exercise a real forward lighting material before extending the
   DXIL allowlist. Preserve native BDA on Vulkan.
2. **Integrate the RHI.** Move validated code into a private D3D12 target.
   Select backend sources explicitly in engine/CMakeLists.txt, remove the
   forced backend assignment and scope Vulkan dependencies to its consumers.
   Keep the public smvk handles. Add SDL HWND presentation, resize, per-flight
   allocators, descriptor retirement and device removal reporting.
3. **Port one scene path.** Define shared access intents for the compiler,
   compile DXIL variants with matching reflection and package them by backend.
   Validate a depth pass and an indexed indirect opaque draw from a cooked
   scene. Compare images and draw counts against Vulkan.
4. **Expand scheduling only after correctness.** Add subresources, imported
   final states, alias handoffs, queue fences and transient heaps. Validate
   repeated resize and slot reuse under GPU load before enabling async compute.

The immediate decision is whether to standardize the two-word reference and
generated loads before migrating the renderer. The probe does not establish
performance parity, scene compatibility or support for the existing .Get()
shader syntax.
