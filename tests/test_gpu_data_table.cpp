// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/RHI/descriptor_table_rhi.h>
#include <Engine/RHI/indexed_raw_table.h>
#include <Engine/Renderer/gpu_scene_pages.h>
#include <Engine/Renderer/light_gpu_records.h>
#include <Engine/Renderer/material_gpu_records.h>
#include <Engine/Renderer/probe_gpu_records.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

namespace {
namespace tbl = smvk::table;
namespace scene = tour::gpu_scene;

int checks = 0;
int failures = 0;
void Check(bool ok, const char* message) {
    ++checks;
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", message);
    }
}

struct Small {
    uint32_t id = 0;
    uint32_t slot = 0;
};
struct NonTrivial {
    ~NonTrivial() {}
    uint32_t value;
};
using Packed = tbl::Table<Small, 2, tbl::Layout::Packed>;
using Indexed = tbl::Table<Small, 2, tbl::Layout::Indexed>;
using Meshes = scene::Table<scene::Mesh, 2>;
static_assert(tbl::GpuRecord<Small> && !tbl::GpuRecord<uint8_t>);
static_assert(!tbl::GpuRecord<NonTrivial> && !tbl::GpuRecord<void*>);
static_assert(!tbl::GpuRecord<const Small>);
static_assert(std::is_same_v<Packed, tbl::RawTable<Small, 2>>);
static_assert(std::is_same_v<Indexed, tbl::IndexedRawTable<Small, 2>>);
static_assert(std::is_same_v<Meshes::Entry, scene::Row<scene::Mesh>>);
static_assert(!std::is_same_v<tour::Lights::Id, tour::Probes::Id>);
static_assert(tour::Materials::Format == tbl::Layout::Indexed);
static_assert(tour::Materials::DataLayout::Stride == 128);
static_assert(Packed::DataLayout::Stride == 8 && Indexed::DataLayout::Stride == 8);
static_assert(Meshes::DataLayout::Stride == 32 && Meshes::Flights == 2);
static_assert(tbl::PageLayout<Packed::Entry>::RowsPerPage == 8192);
static_assert(tbl::PageLayout<Meshes::Entry>::RowsPerPage == 2048);
static_assert(std::is_same_v<scene::TablePageLayout<scene::Mesh>, tbl::PageLayout<Meshes::Entry>>);

void CheckRanges() {
    using Data = tbl::GpuData<Small>;
    using Slice = tbl::FrameSlice<Small, 4, 2>;
    static_assert(Slice::BytesPerFlight == 32 && Slice::Offset(1) == 32);
    size_t bytes = 0;
    Check(Data::Bytes(3, bytes) && bytes == 24, "packed byte count");
    Check(!Data::Bytes(Data::MaxRows + 1, bytes), "byte size overflow");
    Check(!tbl::PageLayout<Small>::Bytes(UINT32_MAX, bytes), "rounded row overflow");

    const Small data[] = {{1, 2}, {3, 4}};
    int writes = 0;
    const auto write = [&](size_t offset, const Small* rows, size_t count) {
        ++writes;
        return offset == 48 && rows == data && count == 16;
    };
    Check(Slice::Write(1, 2, data, 2, write), "probe tail at exact flight end");
    Check(Slice::Write(0, 4, nullptr, 0, write), "empty boundary succeeds");
    Check(!Slice::Write(2, 0, data, 1, write), "invalid flight");
    Check(!Slice::Write(0, 3, data, 2, write), "cross-flight write");
    Check(!Slice::Write(1, 0, nullptr, 1, write), "null nonempty source");
    Check(!Slice::Write(0, SIZE_MAX, data, 1, write), "row offset overflow");
    Check(!Slice::Write(0, 1, data, SIZE_MAX, write), "row count overflow");
    Check(!Data::Write(SIZE_MAX, 0, data, 1, write), "capacity overflow");
    Check(writes == 1, "invalid and empty ranges never invoke the writer");
}

void CheckPackedRows() {
    Packed table;
    Small data[] = {{11, 0}, {22, 1}, {33, 2}, {44, 3}};
    Packed::Id ids[4]{};
    Check(table.InsertContiguous(data, 4, ids), "packed contiguous insert");
    Check(!table.InsertContiguous(nullptr, 1, ids), "invalid input");
    Check(table.PublishRows(0,
                            true,
                            [&](size_t first, const Small* rows, size_t count) {
                                return !first && rows == table.Data() && count == 4 &&
                                       rows[2].id == 33;
                            }),
          "full snapshot borrows canonical storage");
    Check(table.Update(ids[2], {55, 2}) && table.Erase(ids[1]), "reverse dirty edits");
    Check(table.PublishRows(0,
                            false,
                            [&](size_t first, const Small* rows, size_t count) {
                                return first == 1 && count == 2 && rows == table.Data() + first &&
                                       rows[0].id == 0 && rows[1].id == 55;
                            }),
          "coalesced tombstone and live row with no repacking");
    const auto replacement = table.Insert({66, 1});
    Check(replacement.slot == 1 && !table.Contains(ids[1]), "CPU generation survives reuse");
    Check(table.PendingRows(1) == 4, "other flight remains pending");
    const auto copy = table.Insert(*table.Get(replacement));
    Check(table.Contains(copy) && table.Get(copy)->id == 66, "insertion can copy a borrowed row");
}

void CheckDensePublish() {
    Packed table;
    std::array<Packed::Id, 2048> ids;
    for (auto& id : ids)
        id = table.Insert({});
    auto accept = [](size_t, const Small*, size_t) { return true; };
    Check(table.PublishRows(0, true, accept), "start with a clean first flight");
    for (size_t i = ids.size(); i-- > 0;) {
        if (i % 8 < 3)
            Check(table.Update(ids[i], {42, 0}), "dense reverse update");
    }
    const auto pending = table.PendingRows(0);
    size_t calls = 0;
    Check(!table.PublishRows(0, false, [&](size_t, const Small*, size_t) { return ++calls < 4; }),
          "failed dense partial publication");
    Check(calls == 4 && table.PendingRows(0) == pending, "retry keeps every dirty run");
    calls = 0;
    Check(table.PublishRows(0,
                            false,
                            [&](size_t first, const Small* rows, size_t count) {
                                Check(first == 8 * calls && count == 3 &&
                                          rows == table.Data() + first,
                                      "only the changed rows in ascending order");
                                ++calls;
                                return true;
                            }),
          "dense retry");
    Check(calls == 256 && !table.PendingRows(0) && table.PendingRows(1) == ids.size(),
          "dense flight isolation");
    Check(table.PublishRows(1,
                            false,
                            [&](size_t first, const Small*, size_t count) {
                                return !first && count == ids.size();
                            }),
          "dense final row included");
}

void CheckMirror() {
    using Owner = std::unique_ptr<std::byte[]>;
    tbl::TableMirror<Meshes, Owner> mirror;
    Meshes meshes;
    int creates = 0, writes = 0;
    size_t lastBytes = 0;
    bool reject = false;
    auto create = [&](size_t bytes) -> std::optional<Owner> {
        ++creates;
        return std::make_unique<std::byte[]>(bytes);
    };
    auto write = [&](const Owner& dst, size_t offset, const Meshes::Entry* rows, size_t bytes) {
        ++writes;
        lastBytes = bytes;
        if (reject && writes == 2)
            return false;
        std::memcpy(dst.get() + offset, rows, bytes);
        return true;
    };
    auto publish = [&](uint32_t flight) { return mirror.Publish(meshes, flight, create, write); };
    Check(publish(0) && !mirror.GetBinding(0) && creates == 0, "empty has no BDA");
    Check(!publish(2) && !mirror.GetBinding(2), "invalid mirror flight");
    const auto a = meshes.Insert({1});
    const auto b = meshes.Insert({2});
    const auto c = meshes.Insert({3});
    Check(publish(0) && publish(1) && creates == 2, "independent allocations");
    Check(meshes.Update(a, {7}) && meshes.Erase(c), "two sparse edits");
    writes = 0;
    reject = true;
    Check(!publish(0) && writes == 2 && meshes.PendingRows(0) == 2, "failure retains all runs");
    Check(!mirror.GetBinding(0) && mirror.GetBinding(1), "only failed flight withheld");
    writes = 0;
    reject = false;
    Check(publish(0) && writes == 1 && lastBytes == 3 * sizeof(Meshes::Entry),
          "full retry even after an incremental failure");
    const auto snapshot = mirror.GetBinding(0);
    Check(snapshot && snapshot.rowCount == 3 && snapshot.allocationRevision == 1 &&
              std::memcmp(snapshot.buffer->get(), meshes.Data(), lastBytes) == 0,
          "identity and tombstone bytes match canonical rows");
    Check(meshes.Update(b, {8}) && publish(0) && lastBytes == sizeof(Meshes::Entry),
          "one edit transfers one record");
    writes = 0;
    Check(publish(0) && writes == 0, "unchanged flight has no transfers");
    Check(bool(meshes.Insert({4})) && bool(meshes.Insert({5})), "reuse and grow");
    Check(mirror.GetBinding(meshes, 0).rowCount == 3, "pending growth is not published");
    Check(publish(0) && mirror.GetBinding(0).rowCount == 4, "accepted growth is visible");
    Meshes empty;
    Check(mirror.Publish(empty, 0, create, write) && !mirror.GetBinding(0), "reset clears binding");
    writes = 0;
    Check(publish(0) && writes == 1 && lastBytes == 4 * sizeof(Meshes::Entry),
          "clean source after reset is republished");
}

// Compare mixed single/range churn with a deliberately linear first-fit
// oracle. Include runs across words and tree levels, holes, and growth
// after activating the index. Every old handle must stay dead.
void CheckRangeReuse() {
    Packed table;
    std::vector<Packed::Id> handles;
    std::vector<bool> free;
    std::array<Small, 257> values{};
    std::array<Packed::Id, 257> batch{};
    auto insert = [&](size_t count) {
        size_t first = free.size();
        size_t run = 0;
        for (size_t i = 0; i < free.size(); ++i) {
            run = free[i] ? run + 1 : 0;
            if (run == count) {
                first = i + 1 - count;
                break;
            }
        }
        if (count == 1)
            batch[0] = table.Insert(values[0]);
        else
            Check(table.InsertContiguous(values.data(), count, batch.data()), "range admitted");
        if (first == free.size()) {
            handles.resize(first + count);
            free.resize(first + count);
        }
        Check(table.Rows().size() == free.size(), "grow only on fragmentation");
        for (size_t j = 0; j < count; ++j) {
            const size_t slot = first + j;
            const auto prior = handles[slot];
            Check(batch[j].slot == slot && table.Contains(batch[j]), "first fit and adjacency");
            Check(!table.Contains(prior) && batch[j].generation == prior.generation + 1,
                  "retired generations cannot alias a fresh allocation");
            handles[slot] = batch[j];
            free[slot] = false;
        }
    };
    auto release = [&](size_t start, size_t count) {
        for (size_t slot = start; slot < free.size() && slot < start + count; ++slot) {
            if (free[slot])
                continue;
            const auto id = handles[slot];
            Check(table.Erase(id) && !table.Erase(id), "slot enters free pool once");
            free[slot] = true;
        }
    };
    insert(257);
    release(63, 130);
    insert(129);
    insert(1);
    release(0, 257);
    insert(64);
    insert(192);
    insert(1);

    // Take immediately after changing only the last bitmap word. Then
    // change a second word before searching and force a grow with a
    // pending end word. Each operation still follows the first-fit oracle.
    release(250, 6);
    insert(6);
    release(126, 4);
    release(124, 2);
    insert(6);
    insert(257);
    release(255, 259);
    insert(257);
    insert(2);

    std::mt19937 rng(823);
    for (size_t step = 0; step < 3000; ++step) {
        release(rng() % free.size(), 1 + rng() % 192);
        insert(step % 5 == 0 ? 1 : 1 + rng() % 91);
    }
    for (size_t i = 0; i < handles.size(); ++i)
        Check(table.Contains(handles[i]) == !free[i], "surviving handles and holes");
}

void CheckIndexedRows() {
    Indexed table;
    tbl::DescriptorStoragePublisher<Small, 2, tbl::Layout::Indexed> descriptors;
    Check(!descriptors.GetBinding(table, 0), "unpublished indexed descriptor");
    const Small data[] = {{1, 2}, {3, 4}};
    Check(!table.Sync(nullptr, 1) && !table.Sync(data, SIZE_MAX) && table.Size() == 0,
          "invalid sync leaves table unchanged");
    Check(table.Sync(data, 2) && table.Get(1) == table.Data() + 1, "stable contiguous indices");
    const auto revision = table.Revision();
    Check(table.Sync(data, 2) && table.Revision() == revision, "identical sync is clean");
    Check(table.Sync(nullptr, 0) && table.Size() == 2 && table.Get(1)->id == 0,
          "empty sync clears old tail without shifting slots");
}
} // namespace

int main() {
    CheckRanges();
    CheckPackedRows();
    CheckDensePublish();
    CheckMirror();
    CheckRangeReuse();
    CheckIndexedRows();
    std::printf("checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}
