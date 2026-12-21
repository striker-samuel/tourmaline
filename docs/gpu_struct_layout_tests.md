# C++ / HLSL GPU struct ABI tests

Run the headless layout contract test:

    python tools/check_gpu_struct_layout.py --cxx c++ --dxc dxc --spirv-dis spirv-dis

The test is registered as gpu_struct_layout_tests in CTest when Python 3,
DXC and spirv-dis (SPIRV-Tools) are available. No graphics device is needed.

## Annotations

Place GPU_STRUCT_NAME(GpuSceneMesh) immediately before the C++ struct
declaration and include Engine/Renderer/gpu_struct_name.h. The macro is
empty and does not change layout. The C++ type may have another name.

In HLSL, place // GPU_STRUCT_NAME(GpuSceneMesh) immediately before
the corresponding struct GpuSceneMesh declaration.

Each shader identifier must occur exactly once in each language.
Unpaired structs are failures rather than silently skipped.

For a GPU Scene record use `GPU_TABLE_PAYLOAD(GpuSceneMesh)` on
the C++ payload in place of `GPU_STRUCT_NAME`. Mark the HLSL payload
with `// GPU_STRUCT_NAME(GpuSceneMesh)` and declare the identity row
as `typedef gpu::Row<GpuSceneMesh> GpuSceneMeshRow;` in the same file.
Use the payload name plus `Row` for the alias. Declare one field per line.
The checker probes each specialization independently and selects the
structured buffer element from DXC's reflected types. It instantiates
the owning namespace's `Table<Mesh, 1>::Entry` and probes the `value`
and `identity` offsets and the complete row stride. The flight count
does not affect the entry type.

## Validation

The script compiles a generated C++20 executable to read sizeof and
offsetof for annotated fields. For every HLSL type, DXC compiles a
compute probe containing RWStructuredBuffer<T> into SPIR-V with
-fvk-use-dx-layout. SPIRV-Tools disassembly supplies member offsets
and the structured buffer's ArrayStride.

It compares member names, member byte offsets and struct size/stride.
Nested type layout changes that alter offsets or stride are detected.
Missing or ambiguous reflection also fails the test.

## Limitations

Supports simple POD-like structs and one field declaration per line.
No C++ inheritance, unions, bitfields or multiple fields per declaration.
The test does not compare scalar signedness, exact field types or matrix
major order when those changes preserve offsets and stride.
The checker covers the eight GPU Scene table entries and their payloads.

To extend coverage, annotate further pairs and add their header paths
to the checker defaults (or supply --cpp and --hlsl).
