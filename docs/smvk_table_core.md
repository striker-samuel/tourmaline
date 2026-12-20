# Shared GPU table core

The [typed GPU record and table proposal](gpu_data_tables.md) describes the
implemented interface, migration and verification. The storage and journal
live in `Engine/RHI/table.h`. `gpu_data.h` defines the record requirements,
fixed frame slices and page rounding. `table_mirror.h` owns the per-flight
buffers and publication state shared by GPU Scene and descriptors.

`Table<T, N>` defaults to shader-visible identity. `RawTable<T, N>` selects
`Layout::Packed` and `IndexedRawTable<T, N>` selects `Layout::Indexed`.
The material producer still resolves authored values and bindless indices
in the renderer. The RHI owns upload mechanics and retirement.
