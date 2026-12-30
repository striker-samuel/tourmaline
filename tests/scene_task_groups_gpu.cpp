// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Read back the real task producer before graphics. Indirect arguments alone
// cannot detect stale ranks, duplicate spans or holes on block boundaries.
#include <Engine/RHI/swapchain.h>
#include <Engine/Renderer/gpu_scene_task_mesh.h>
#include <Engine/Renderer/gpu_scene_task_mesh_runtime.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Utils/shader_library.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace {
using namespace smvk;
using namespace tour::gpu_scene;

void Require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}

struct Kernels {
    std::array<Holder<ShaderModuleHandle>, 5> modules;
    std::array<ShaderProgram, 5> programs{};
    explicit Kernels(ResourceManager& ctx) {
        const char* paths[] = {
            "content/shaders/gpu_scene_task_group_count.cs.hlsl.spv",
            "content/shaders/gpu_scene_task_group_scatter.cs.hlsl.spv",
            "content/shaders/gpu_scene_task_dispatch.cs.hlsl.spv",
            "content/shaders/gpu_scene_task_group_append.cs.hlsl.spv",
            "content/shaders/gpu_scene_task_group_clear.cs.hlsl.spv",
        };
        for (size_t i = 0; i < modules.size(); ++i) {
            modules[i] = ctx.CreateShaderModule(tour::Read(paths[i]), paths[i]);
            Require(!modules[i].empty(), paths[i]);
            Shader shader{
                .module = modules[i], .entryPoint = "mainCS", .stage = ShaderStage::Compute};
            programs[i] = {.shaders = {shader}, .shaderCount = 1};
        }
    }
};

struct Frame {
    TaskMeshDispatchPlan plan{};
    Kernels* kernels = nullptr;
    bool append = false;
};
void Record(CommandBuffer& cmd, const FrameContext& fc, const PassData& pass) {
    const auto& f = fc.rg->FrameData().Get<Frame>(pass.frameSlot);
    auto& p = f.kernels->programs;
    f.plan.RecordGroups(cmd, {p[0], p[1], p[2], &p[3], &p[4]}, f.append, [](CommandBuffer& c) {
        c.EmitComputeMemoryBarrier(false);
    });
}

struct Work {
    uint32_t identity[4]{};
    uint32_t detail[4]{};
};
struct Mesh {
    uint32_t first, count;
};
struct Geometry {
    uint32_t indices, first, vertex, flags;
};
static_assert(sizeof(Work) == 32 && sizeof(Mesh) == 8 && sizeof(Geometry) == 16);
struct Case {
    uint32_t capacity, live;
    bool append = false;
    bool rejectRows = false;
    bool rejectCapacity = false;
};

void RunCase(ResourceManager& rm,
             RenderGraph& rg,
             Swapchain& swap,
             Kernels& kernels,
             const Case& c) {
    // Includes an empty mesh, bad cluster bounds, a discarded geometry
    // and an invalid alias. The last row is valid even in a one-lane tail.
    const std::array<Mesh, 8> meshes{
        {{7, 1}, {8, 32}, {40, 33}, {73, 1025}, {0, 0}, {2045, 5}, {1, 1}, {0, 1}}};
    const std::array<uint32_t, 8> aliases{1, 1, 1, 1, 1, 1, 0, 2};
    const std::array<Geometry, 2> geometry{{{}, {3, 0, 0, 0}}};
    std::vector<Work> work(c.capacity);
    std::vector<MeshletRange> ranges(c.capacity);
    std::vector<uint32_t> classes(c.capacity);
    for (uint32_t i = 0; i < c.capacity; ++i) {
        // Keep the 4096-block case sparse, with nonzero totals in every
        // scan chunk, so the test stays within the CI staging budget.
        const bool edge = i + 1 == c.live || i % 256 == 0 || i % 256 == 255;
        const uint32_t mesh = edge ? 3 : (i / 5) % 9;
        const bool present = edge || (i % 13 != 0 && (c.capacity < 100000 || i % 31 == 0));
        const uint32_t cls = edge ? (i / 256 + 1) % 4 : i % 5;
        auto& row = work[i];
        row.identity[1] = present ? 1u : 0u;
        row.identity[2] = mesh;
        row.detail[2] = classes[i] = cls;
        if (c.live <= c.capacity && i < c.live && present && mesh < 4)
            ranges[i] = {meshes[mesh].first, meshes[mesh].count, false};
    }
    TaskMeshletPlan oracle;
    Require(TaskMeshletPlan::Build(ranges, classes, TaskMeshRuntime::MaxTaskGroups, oracle),
            "CPU task plan");
    std::vector<TaskMeshGpuGroup> expected;
    for (const auto& groups : oracle.classes)
        for (const auto& g : groups)
            expected.push_back({g.workSlot, g.firstCluster, g.clusterCount, g.rasterClass});

    rg.NewFrame();
    std::vector<Holder<BufferHandle>> inputs;
    const auto upload = [&](const auto& values) {
        const size_t bytes = values.size() * sizeof(values[0]);
        auto& buffer =
            inputs.emplace_back(rm.CreateBuffer(bytes, BufferType_Storage, "task test inputs"));
        Require(!buffer.empty(), "input buffer");
        rm.UploadDataToBuffer(
            buffer, values.data(), bytes, PipelineStageBit_Compute, AccessFlags::ShaderRead);
        return rm.GetBufferDeviceAddress(buffer);
    };
    TaskMeshInputs in{};
    in.work = upload(work);
    in.meshes = upload(meshes);
    in.aliases = upload(aliases);
    in.geometry = upload(geometry);
    in.sceneOffsets = upload(std::array<uint32_t, 2>{0, c.live});
    in.sceneCandidateCount = 1;
    in.workCapacity = c.capacity;
    in.meshCount = in.aliasCount = uint32_t(meshes.size());
    in.geometryCount = uint32_t(geometry.size());
    in.clusterCount = 2048;
    in.worstMeshlets = 1025;
    in.totalGroups = std::max<size_t>(1, expected.size()) - uint32_t(c.rejectCapacity);
    // Graphics inputs are required by Prepare but never dereferenced here.
    in.clusters = in.instances = in.cullView = in.rasterView = in.indices = in.positions =
        in.shading = in.work;
    in.instanceCount = in.vertexCapacity = in.indexWordCapacity = 1;
    TaskMeshRuntime runtime;
    TaskMeshDispatchPlan plan;
    Require(runtime.Prepare(rm, rg, 0, in, plan), "prepare GPU task plan");
    constexpr uint32_t width = 17;
    plan.indirect.maxX = width;
    plan.indirect.maxY = c.rejectRows ? 1u : 65535u;
    auto& pass = rg.AddComputePass("TaskGroupParity");
    BufferSyncRequest output{};
    output.barrierMasks.accessMask = AccessFlags::ShaderRead | AccessFlags::ShaderWrite;
    output.barrierMasks.stageMask = PipelineStageBit_Compute;
    pass.AddBufferHint(plan.groupLogical, output);
    pass.AddBufferHint(plan.offsetLogical, output);
    pass.AddBufferHint(plan.indirectLogical, output);
    rg.PassFrameData<Frame>(pass) = {plan, &kernels, c.append};
    pass.SetRecordFn(&Record);
    rm.UpdateDescriptors();
    auto fb = swap.AcquireFramebuffer();
    FrameContext fc{};
    fc.rg = &rg;
    rg.Execute(fb, &fc);
    swap.EndAndPresentFramebuffer(fb);
    rm.FlushUploads();
    rm.WaitForUploads();
    std::array<TaskMeshIndirectCommand, kTaskRasterClasses> commands{};
    std::array<TaskMeshClassRange, kTaskRasterClasses> windows{};
    const bool rejected = c.rejectRows || c.rejectCapacity;
    std::vector<TaskMeshGpuGroup> found(rejected ? 0 : expected.size());
    const auto& flight = runtime.flights[0];
    std::vector<BufferDownload> reads{{flight.indirect, commands.data(), sizeof(commands)},
                                      {flight.offsets, windows.data(), sizeof(windows)}};
    if (!found.empty())
        reads.push_back({flight.groups, found.data(), found.size() * sizeof(found[0])});
    const bool downloaded = rm.DownloadDataFromBuffers(reads);
    runtime.Destroy(rg);
    Require(downloaded, "download GPU task tables");
    uint32_t first = 0;
    for (size_t cls = 0; cls < commands.size(); ++cls) {
        const auto& cmd = commands[cls];
        const uint32_t count =
            rejected ? 0u : uint32_t(c.append ? expected.size() : oracle.classes[cls].size());
        Require(windows[cls].first == first && windows[cls].count == count, "class range");
        Require(cmd.groupCountX == std::min(count, width) &&
                    cmd.groupCountY == (count + width - 1) / width && cmd.groupCountZ == 1,
                "indirect task grid");
        if (!c.append)
            first += count;
    }
    if (rejected)
        return;
    if (c.append) {
        auto less = [](const TaskMeshGpuGroup& a, const TaskMeshGpuGroup& b) {
            return std::tie(a.rasterClass, a.workSlot, a.firstCluster) <
                   std::tie(b.rasterClass, b.workSlot, b.firstCluster);
        };
        std::sort(found.begin(), found.end(), less);
    }
    for (size_t i = 0; i < found.size(); ++i) {
        const auto& a = found[i];
        const auto& b = expected[i];
        Require(a.workSlot == b.workSlot && a.firstCluster == b.firstCluster &&
                    a.clusterCount == b.clusterCount && a.rasterClass == b.rasterClass,
                "task group content or order");
    }
}
} // namespace

bool TestSceneTaskGroups(smvk::ResourceManager& rm, smvk::RenderGraph& rg, smvk::Swapchain& swap) {
    if (!smvk::SupportsMeshShaders()) {
        std::fprintf(stderr, "[task-gpu] mesh shaders unavailable, skipping producer\n");
        return true;
    }
    constexpr Case cases[] = {
        {1, 1},
        {256, 0},
        {257, 257},
        {768, 513},
        {257, 258},
        {65537, 65537},
        {1048576, 1048576},
        {1024, 995, true},
        {1, 1, true},
        {257, 0, true},
        {1, 1, false, true},
        {257, 257, false, false, true},
        {257, 257, true, false, true},
    };
    Case active{};
    try {
        Kernels kernels(rm);
        for (const Case& c : cases) {
            active = c;
            RunCase(rm, rg, swap, kernels, c);
        }
        std::fprintf(stderr, "[task-gpu] %zu task group cases passed\n", std::size(cases));
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr,
                     "[task-gpu] capacity=%u live=%u append=%d: %s\n",
                     active.capacity,
                     active.live,
                     int(active.append),
                     e.what());
        return false;
    }
}
