// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "Probe.h"
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <cstring>
#include <iostream>
#include <string_view>
#include "Generate.h"
#include "Vertex.h"
#include "Pixel.h"

namespace {
using Microsoft::WRL::ComPtr;
using namespace smvk::dx12;
constexpr UINT Size = 64;
constexpr auto Format = DXGI_FORMAT_R8G8B8A8_UNORM;
static_assert(sizeof(D3D12_DRAW_ARGUMENTS) == 16);
using Resources = std::array<ComPtr<ID3D12Resource>, Count>;

void Check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        std::cerr << operation << " failed, HRESULT 0x" << std::hex
                  << static_cast<unsigned long>(hr) << std::dec << '\n';
        throw std::runtime_error("D3D12 operation failed");
    }
}

D3D12_RESOURCE_STATES Native(State state) {
    switch (state) {
    case State::GenericRead: return D3D12_RESOURCE_STATE_GENERIC_READ;
    case State::Unordered: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    case State::Indirect: return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    case State::Render: return D3D12_RESOURCE_STATE_RENDER_TARGET;
    case State::CopySource: return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case State::CopyDest: return D3D12_RESOURCE_STATE_COPY_DEST;
    }
    throw std::invalid_argument("unsupported state");
}

void Allocate(ID3D12Device* device, Resources& resources, Resource id,
              D3D12_HEAP_TYPE type, UINT64 bytes, const void* data = nullptr) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (id == Arguments)
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (id == Target) {
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Format = Format;
        desc.Width = desc.Height = Size;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    auto& buffer = resources[id];
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
          Native(Initial[id]), nullptr, IID_PPV_ARGS(&buffer)), "CreateCommittedResource");
    if (data) {
        D3D12_RANGE noRead{};
        void* mapped = nullptr;
        Check(buffer->Map(0, &noRead, &mapped), "Map upload");
        std::memcpy(mapped, data, static_cast<size_t>(bytes));
        buffer->Unmap(0, nullptr);
    }
}

ComPtr<ID3D12DescriptorHeap> Heap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type,
                                 UINT count, D3D12_DESCRIPTOR_HEAP_FLAGS flags) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, flags, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    Check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
    return heap;
}

void BindViews(ID3D12Device* device, const Resources& resources, ID3D12DescriptorHeap* heap) {
    auto handle = heap->GetCPUDescriptorHandleForHeapStart();
    const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    auto input = [&](ID3D12Resource* buffer, UINT bytes) {
        srv.Buffer.NumElements = bytes / 4;
        device->CreateShaderResourceView(buffer, &srv, handle);
        handle.ptr += stride;
    };
    input(nullptr, 4);
    input(resources[FrameData].Get(), sizeof(Frame));
    input(resources[MaterialData].Get(), sizeof(Material));

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    uav.Buffer.NumElements = ArgumentBytes / 4;
    device->CreateUnorderedAccessView(nullptr, nullptr, &uav, handle);
    handle.ptr += stride;
    device->CreateUnorderedAccessView(resources[Arguments].Get(), nullptr, &uav, handle);
}

ComPtr<ID3D12RootSignature> Root(ID3D12Device* device) {
    D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, SrvCount, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UavCount, 0, 0, SrvCount}};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, sizeof(Push) / 4};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {2, ranges};
    D3D12_ROOT_SIGNATURE_DESC desc{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, errors;
    auto hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (errors)
        std::cerr.write(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
    Check(hr, "Serialize root signature");
    ComPtr<ID3D12RootSignature> root;
    Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                     IID_PPV_ARGS(&root)), "CreateRootSignature");
    return root;
}

ComPtr<ID3D12PipelineState> Graphics(ID3D12Device* device, ID3D12RootSignature* root) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.VS = {dxilVertex, sizeof(dxilVertex)};
    desc.PS = {dxilPixel, sizeof(dxilPixel)};
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    auto& blend = desc.BlendState.RenderTarget[0];
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = Format;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> result;
    Check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&result)), "Graphics PSO");
    return result;
}

void Submit(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list) {
    ComPtr<ID3D12Fence> fence;
    Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
    Check(list->Close(), "Close");
    ID3D12CommandList* lists[]{list};
    queue->ExecuteCommandLists(1, lists);
    Check(queue->Signal(fence.Get(), 1), "Signal");
    // A null event blocks this one-shot process until completion.
    Check(fence->SetEventOnCompletion(1, nullptr), "Wait for readback");
    Check(device->GetDeviceRemovedReason(), "Device status");
}

void Verify(ID3D12Resource* buffer, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout,
            UINT64 bytes) {
    void* mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    Check(buffer->Map(0, &range, &mapped), "Map readback");
    auto* pixels = static_cast<const uint8_t*>(mapped) + layout.Offset;
    auto* center = pixels + (Size / 2) * layout.Footprint.RowPitch + (Size / 2) * 4;
    bool ok = pixels[0] == 0 && pixels[1] == 0 && pixels[2] == 0 && pixels[3] == 255 &&
              center[0] == 64 && (center[1] == 127 || center[1] == 128) &&
              center[2] == 255 && center[3] == 255;
    std::cout << "Center RGB " << +center[0] << ' ' << +center[1] << ' ' << +center[2] << '\n';
    D3D12_RANGE noWrites{};
    buffer->Unmap(0, &noWrites);
    if (!ok)
        throw std::runtime_error("indirect triangle or clear pixel mismatch");
}

void Run(bool warp, bool debug) {
    if (debug) {
        ComPtr<ID3D12Debug> layer;
        Check(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)), "Enable Graphics Tools");
        layer->EnableDebugLayer();
    }
    ComPtr<IDXGIFactory4> factory;
    Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
    ComPtr<IDXGIAdapter> adapter;
    if (warp)
        Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
    ComPtr<ID3D12Device> device;
    Check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)),
          "CreateDevice");
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_0};
    Check(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model)),
          "Shader model query");
    if (model.HighestShaderModel < D3D_SHADER_MODEL_6_0)
        throw std::runtime_error("Shader Model 6.0 required");

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    Check(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
    Check(device->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(&allocator)), "Allocator");
    Check(device->CreateCommandList(0, queueDesc.Type, allocator.Get(), nullptr,
                                    IID_PPV_ARGS(&list)), "Command list");

    Resources resources;
    const Material material{};
    Allocate(device.Get(), resources, FrameData, D3D12_HEAP_TYPE_UPLOAD, sizeof(Scene), &Scene);
    Allocate(device.Get(), resources, MaterialData, D3D12_HEAP_TYPE_UPLOAD, sizeof(material), &material);
    Allocate(device.Get(), resources, Arguments, D3D12_HEAP_TYPE_DEFAULT, ArgumentBytes);
    Allocate(device.Get(), resources, Target, D3D12_HEAP_TYPE_DEFAULT, 0);
    const auto texture = resources[Target]->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&texture, 0, 1, 0, &layout, nullptr, nullptr, &bytes);
    Allocate(device.Get(), resources, Readback, D3D12_HEAP_TYPE_READBACK, bytes);

    auto views = Heap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                      SrvCount + UavCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE);
    BindViews(device.Get(), resources, views.Get());
    auto targets = Heap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1,
                        D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
    auto rtv = targets->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(resources[Target].Get(), nullptr, rtv);

    auto root = Root(device.Get());
    auto graphics = Graphics(device.Get(), root.Get());
    D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
    cs.pRootSignature = root.Get();
    cs.CS = {dxilGenerate, sizeof(dxilGenerate)};
    ComPtr<ID3D12PipelineState> compute;
    Check(device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&compute)), "Compute PSO");
    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC draw{sizeof(D3D12_DRAW_ARGUMENTS), 1, &arg, 0};
    ComPtr<ID3D12CommandSignature> signature;
    Check(device->CreateCommandSignature(&draw, nullptr, IID_PPV_ARGS(&signature)), "Draw signature");

    ID3D12DescriptorHeap* heaps[]{views.Get()};
    list->SetDescriptorHeaps(1, heaps);
    const auto table = views->GetGPUDescriptorHandleForHeapStart();
    auto barrier = [&](uint32_t id, State before, State after) {
        D3D12_RESOURCE_BARRIER b{};
        if (before == after) {
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = resources.at(id).Get();
        } else {
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {resources.at(id).Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            Native(before), Native(after)};
        }
        list->ResourceBarrier(1, &b);
    };
    auto record = [&](uint32_t pass) {
        switch (pass) {
        case Generate:
            list->SetPipelineState(compute.Get());
            list->SetComputeRootSignature(root.Get());
            list->SetComputeRoot32BitConstants(0, sizeof(Push) / 4, &Constants, 0);
            list->SetComputeRootDescriptorTable(1, table);
            list->Dispatch(1, 1, 1);
            break;
        case Draw: {
            list->SetPipelineState(graphics.Get());
            list->SetGraphicsRootSignature(root.Get());
            list->SetGraphicsRoot32BitConstants(0, sizeof(Push) / 4, &Constants, 0);
            list->SetGraphicsRootDescriptorTable(1, table);
            const D3D12_VIEWPORT viewport{0, 0, Size, Size, 0, 1};
            const D3D12_RECT rect{0, 0, Size, Size};
            list->RSSetViewports(1, &viewport);
            list->RSSetScissorRects(1, &rect);
            list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            const float black[]{0, 0, 0, 1};
            list->ClearRenderTargetView(rtv, black, 0, nullptr);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->ExecuteIndirect(signature.Get(), 1, resources[Arguments].Get(),
                                  Constants.arguments.offset, nullptr, 0);
            break;
        }
        case Copy: {
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = resources[Target].Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.pResource = resources[Readback].Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = layout;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            break;
        }
        default: throw std::logic_error("unexpected probe pass");
        }
    };
    Execute(CompileProbe(), Initial, barrier, record);
    Submit(device.Get(), queue.Get(), list.Get());
    Verify(resources[Readback].Get(), layout, bytes);
    if (debug) {
        ComPtr<ID3D12InfoQueue> info;
        Check(device.As(&info), "Info queue");
        if (info->GetNumStoredMessages()) {
            for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
                SIZE_T size = 0;
                Check(info->GetMessage(i, nullptr, &size), "Message length");
                std::vector<unsigned char> storage(size);
                auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
                Check(info->GetMessage(i, message, &size), "Message");
                std::cerr << message->pDescription << '\n';
                if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
                    throw std::runtime_error("debug layer reported an error");
            }
        }
    }
}
} // namespace

int main(int argc, char** argv) try {
    bool warp = false, debug = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view flag(argv[i]);
        if (flag == "--warp") warp = true;
        else if (flag == "--debug") debug = true;
        else throw std::invalid_argument("Usage: Dx12Probe [--warp] [--debug]");
    }
    Run(warp, debug);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
