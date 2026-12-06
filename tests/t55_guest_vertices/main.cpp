// SPDX-License-Identifier: GPL-3.0-or-later
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>

#include "d3d12_xs/device_abi.h"

namespace abi = xbgtasix::d3d12::detail;
using Microsoft::WRL::ComPtr;

namespace {
constexpr char shader[] = R"(
struct Vertex { float2 position : POSITION; float4 color : COLOR; };
struct Pixel { float4 position : SV_Position; float4 color : COLOR; };
Pixel vs(Vertex v) { Pixel p; p.position = float4(v.position, 0, 1); p.color = v.color; return p; }
ByteAddressBuffer guestColor : register(t0);
Pixel srv_vs(uint id : SV_VertexID) {
    float2 vertices[3] = {float2(-1,-1),float2(-1,3),float2(3,-1)};
    Pixel p; p.position = float4(vertices[id], 0, 1); p.color = asfloat(guestColor.Load4(0)); return p;
}
float4 ps(Pixel p) : SV_Target { return p.color; }
)";

int fail(const char* step, HRESULT hr = E_FAIL) {
    std::printf("[t55] FAIL %s (hr=0x%08lx)\n", step, static_cast<unsigned long>(hr));
    return 1;
}

bool compile(const char* entry, const char* profile, ID3DBlob** out) {
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, entry,
                                  profile, D3DCOMPILE_ENABLE_STRICTNESS, 0, out, &errors);
    if (FAILED(hr) && errors) std::fputs(static_cast<const char*>(errors->GetBufferPointer()), stderr);
    return SUCCEEDED(hr);
}

struct Vertex {
    float x, y;
    float color[4];
};

#if defined(XBGTASIX_SHADER_BRIDGE)
HRESULT make_stream_pso(abi::DeviceProxy& device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& graphics,
                        ID3D12PipelineState** out) {
    using namespace abi;
    struct Stream {
        StreamSubobject<ID3D12RootSignature*> root;
        StreamSubobject<D3D12_SHADER_BYTECODE> vs, ps;
        StreamSubobject<D3D12_BLEND_DESC> blend;
        StreamSubobject<D3D12_RASTERIZER_DESC> raster;
        StreamSubobject<D3D12_DEPTH_STENCIL_DESC> depth;
        StreamSubobject<D3D12_INPUT_LAYOUT_DESC> input;
        StreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
        StreamSubobject<D3D12_RT_FORMAT_ARRAY> formats;
        StreamSubobject<DXGI_SAMPLE_DESC> sample;
    } stream{
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, graphics.pRootSignature},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, graphics.VS},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, graphics.PS},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, graphics.BlendState},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, graphics.RasterizerState},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, graphics.DepthStencilState},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, graphics.InputLayout},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, graphics.PrimitiveTopologyType},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, {{graphics.RTVFormats[0]}, 1}},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, graphics.SampleDesc},
    };
    const auto create = reinterpret_cast<decltype(&create_pipeline_stream_x)>(device_slot<86>());
    const GUID iid = __uuidof(ID3D12PipelineState);
    const D3D12_PIPELINE_STATE_STREAM_DESC truncated{sizeof(stream) - 1, &stream};
    void* rejected = reinterpret_cast<void*>(1);
    if (create(&device, &truncated, &iid, &rejected) != E_INVALIDARG || rejected)
        return E_UNEXPECTED;
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
    return create(&device, &desc, &iid, reinterpret_cast<void**>(out));
}
#endif
}  // namespace

static int run(bool root_srv) {
    ComPtr<ID3D12Device> native;
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&native));
    D3D12_FEATURE_DATA_EXISTING_HEAPS existing{};
    if (FAILED(hr) || FAILED(native->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS,
        &existing, sizeof(existing))) || !existing.Supported) {
        std::puts("[t55] SKIP version of D3D12 or adapter cannot import host memory");
        return 2;
    }

    const auto free_pages = [](void* p) { VirtualFree(p, 0, MEM_RELEASE); };
    std::unique_ptr<void, decltype(free_pages)> pages(
        VirtualAlloc(nullptr, 0x200000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), free_pages);
    if (!pages) return fail("allocate guest vertex memory", HRESULT_FROM_WIN32(GetLastError()));
    abi::DeviceProxy device{};
    device.pc = native.Get();
    D3D12_RESOURCE_DESC logical{};
    logical.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    logical.Width = 0x400000;
    logical.Height = logical.DepthOrArraySize = logical.MipLevels = logical.SampleDesc.Count = 1;
    logical.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    logical.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> guest;
    hr = abi::create_resource_from_address_x(&device, pages.get(), &logical, UINT32_MAX, 0,
                                              IID_PPV_ARGS(&guest));
    if (FAILED(hr) || !guest) return fail("Xbox slot 133 logical buffer", hr);

    ComPtr<ID3DBlob> vs, ps, signature;
    if (!compile(root_srv ? "srv_vs" : "vs", "vs_5_0", &vs) ||
        !compile("ps", "ps_5_0", &ps))
        return fail("compile test shaders");
    D3D12_ROOT_PARAMETER srv{};
    srv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    srv.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    if (root_srv) {
        rs.NumParameters = 1;
        rs.pParameters = &srv;
    } else {
        rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    }
    hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr);
    if (FAILED(hr)) return fail("serialize root signature", hr);
    ComPtr<ID3D12RootSignature> root;
    hr = native->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
                                     IID_PPV_ARGS(&root));
    if (FAILED(hr)) return fail("create root signature", hr);
    constexpr D3D12_INPUT_ELEMENT_DESC input[]{
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root.Get();
    pso_desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pso_desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    if (!root_srv) pso_desc.InputLayout = {input, 2};
    pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.DepthStencilState.DepthEnable = FALSE;
    pso_desc.DepthStencilState.StencilEnable = FALSE;
    pso_desc.SampleMask = UINT32_MAX;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = pso_desc.SampleDesc.Count = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D12PipelineState> pso;
#if defined(XBGTASIX_SHADER_BRIDGE)
    hr = make_stream_pso(device, pso_desc, &pso);
    if (FAILED(hr) || !pso) return fail("Xbox slot 86 native pipeline stream", hr);
#else
    hr = native->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) return fail("create graphics pipeline", hr);
#endif

    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    const D3D12_COMMAND_QUEUE_DESC queue_desc{};
    if (FAILED(native->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
        FAILED(native->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator))))
        return fail("create queue and allocator");
    constexpr UINT xbox_list_desc[]{D3D12_COMMAND_LIST_TYPE_DIRECT, 2, 1, 0};
    ComPtr<ID3D12GraphicsCommandList> xbox;
    hr = abi::create_command_list_x(&device, xbox_list_desc, allocator.Get(), pso.Get(),
        &xbgtasix::d3d12::kObservedXboxCommandListIid, reinterpret_cast<void**>(xbox.GetAddressOf()));
    if (FAILED(hr)) return fail("Xbox slot 73 command list", hr);
    auto* list = static_cast<ID3D12GraphicsCommandList*>(abi::unwrap_command_list(xbox.Get()));

    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = tex.Height = tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    props.CreationNodeMask = props.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> target;
    hr = native->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &tex,
        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target));
    if (FAILED(hr)) return fail("create target", hr);
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1,
                                              D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> rtvs;
    hr = native->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs));
    if (FAILED(hr)) return fail("create RTV heap", hr);
    const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    native->CreateRenderTargetView(target.Get(), nullptr, rtv);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    UINT64 bytes = 0;
    native->GetCopyableFootprints(&tex, 0, 1, 0, &dst.PlacedFootprint, nullptr, nullptr, &bytes);
    auto readback_desc = logical;
    readback_desc.Width = bytes;
    readback_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    props.Type = D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> readback;
    hr = native->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &readback_desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
    if (FAILED(hr)) return fail("create readback", hr);
    dst.pResource = readback.Get();

    const D3D12_VIEWPORT vp{0, 0, 1, 1, 0, 1};
    const D3D12_RECT rect{0, 0, 1, 1};
    const FLOAT black[]{0, 0, 0, 1};
    list->ClearRenderTargetView(rtv, black, 0, nullptr);
    const abi::Slot* slots = nullptr;
    std::memcpy(&slots, xbox.Get(), sizeof(slots));
    constexpr UINT xbox_om_set_render_targets = 50;
    const auto bind_targets = slots[xbox_om_set_render_targets];
    if (bind_targets != reinterpret_cast<abi::Slot>(&abi::list_om_set_render_targets))
        return fail("Xbox slot 50 must bind render targets");
    reinterpret_cast<decltype(&abi::list_om_set_render_targets)>(bind_targets)(
        reinterpret_cast<abi::CommandListProxy*>(xbox.Get()), 1, &rtv, FALSE, nullptr);
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &rect);
    list->SetGraphicsRootSignature(root.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    auto* guest_vertices = static_cast<std::byte*>(pages.get()) + 0x10020;
    auto* guest_indices = guest_vertices + 0x100;
    ComPtr<ID3D12Resource> baseline_srv;
    if (root_srv) {
        auto baseline_desc = readback_desc;
        const float baseline[]{0, 0, 0, 1};
        baseline_desc.Width = sizeof(baseline);
        props.Type = D3D12_HEAP_TYPE_UPLOAD;
        hr = native->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &baseline_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&baseline_srv));
        if (FAILED(hr)) return fail("create baseline SRV", hr);
        void* mapped = nullptr;
        constexpr D3D12_RANGE no_read{0, 0};
        hr = baseline_srv->Map(0, &no_read, &mapped);
        if (FAILED(hr)) return fail("map baseline SRV", hr);
        std::memcpy(mapped, baseline, sizeof(baseline));
        baseline_srv->Unmap(0, nullptr);
        list->SetGraphicsRootShaderResourceView(0, baseline_srv->GetGPUVirtualAddress());
        // A null fourth register bounds the bad IASetVertexBuffers call on
        // old builds. The black baseline remains bound if slot 44 is wrong.
        using BindRoot = void (WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS, const void*);
        reinterpret_cast<BindRoot>(slots[44])(xbox.Get(), 0, reinterpret_cast<UINT64>(guest_vertices), nullptr);
    } else {
        const D3D12_VERTEX_BUFFER_VIEW view{reinterpret_cast<UINT64>(guest_vertices),
                                           3 * sizeof(Vertex), sizeof(Vertex)};
        using Bind = void (WINAPI*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
        reinterpret_cast<Bind>(slots[48])(xbox.Get(), 0, 1, &view);
        constexpr UINT xbox_ia_set_index_buffer = 47;
        const auto bind_indices = slots[xbox_ia_set_index_buffer];
        if (bind_indices == abi::command_list_vtable(false)[xbox_ia_set_index_buffer] ||
            bind_indices == reinterpret_cast<abi::Slot>(&abi::forward_list_slot<xbox_ia_set_index_buffer>))
            return fail("Xbox slot 47 must bind the index buffer");
        auto* proxy = reinterpret_cast<abi::CommandListProxy*>(xbox.Get());
        const D3D12_INDEX_BUFFER_VIEW indices{reinterpret_cast<UINT64>(guest_indices),
                                              3 * sizeof(UINT16), DXGI_FORMAT_R16_UINT};
        using BindIndices = void (WINAPI*)(abi::CommandListProxy*, const D3D12_INDEX_BUFFER_VIEW*);
        const auto set_indices = reinterpret_cast<BindIndices>(bind_indices);
        set_indices(proxy, nullptr);
        set_indices(proxy, &indices);
    }
    if (root_srv) list->DrawInstanced(3, 1, 0, 0);
    else list->DrawIndexedInstanced(3, 1, 0, 0, 0);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {target.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = target.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (FAILED(list->Close())) return fail("close draw list");

    constexpr float color[]{17.0f / 255, 34.0f / 255, 51.0f / 255, 1};
    constexpr Vertex vertices[]{{-1, -1, {color[0], color[1], color[2], color[3]}},
                                {-1, 3, {color[0], color[1], color[2], color[3]}},
                                {3, -1, {color[0], color[1], color[2], color[3]}}};
    if (root_srv) {
        std::memcpy(guest_vertices, color, sizeof(color));
    } else {
        constexpr UINT16 indices[]{2, 0, 1};
        std::memcpy(guest_vertices, vertices, sizeof(vertices));
        std::memcpy(guest_indices, indices, sizeof(indices));
    }
    ID3D12CommandList* lists[]{list};
    queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    std::unique_ptr<void, decltype(&CloseHandle)> done(
        CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    if (!done || FAILED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) ||
        FAILED(queue->Signal(fence.Get(), 1)) || FAILED(fence->SetEventOnCompletion(1, done.get())) ||
        WaitForSingleObject(done.get(), 10000) != WAIT_OBJECT_0 || fence->GetCompletedValue() != 1)
        return fail("complete GPU draw");

    const D3D12_RANGE read_range{0, 4}, no_write{0, 0};
    void* mapped = nullptr;
    hr = readback->Map(0, &read_range, &mapped);
    if (FAILED(hr)) return fail("map target readback", hr);
    std::array<unsigned char, 4> pixel{};
    std::memcpy(pixel.data(), mapped, pixel.size());
    readback->Unmap(0, &no_write);
    const bool pass = pixel == std::array<unsigned char, 4>{17, 34, 51, 255};
    std::printf("[t55] %s late-written guest %s drew RGBA8=(%u,%u,%u,%u), expected=(17,34,51,255)\n",
                pass ? "PASS" : "FAIL", root_srv ? "root SRV" : "vertices and indices",
                pixel[0], pixel[1], pixel[2], pixel[3]);
    return pass ? 0 : 1;
}

int main() {
    const int vertices = run(false);
    return vertices ? vertices : run(true);
}
