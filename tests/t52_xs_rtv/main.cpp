// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise Xbox slot 52 with synthetic resources, independently of a built shim DLL.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <memory>

#include "d3d12_xs/device_abi.h"

namespace {
using Microsoft::WRL::ComPtr;
namespace abi = xbgtasix::d3d12::detail;

int report(const char* what, HRESULT hr, int code = 1) {
    std::printf("[t52] %s %s (hr=0x%08lx)\n", code == 2 ? "SKIP" : "FAIL", what,
                static_cast<unsigned long>(hr));
    return code;
}

int run() {
    // Gate the real GPU call on the actual production table and the typed handler.
    // A regression to same-number forwarding would hit desktop BeginQuery. Stop
    // before any driver calls in that case, even when there is no graphics device.
    const auto& slots = abi::command_list_vtable();
    const auto clear = reinterpret_cast<abi::Slot>(&abi::list_clear_rtv);
    if (slots[52] != clear) {
        std::printf("[t52] FAIL Xbox slot 52 -> %s (expected typed ClearRenderTargetView)\n",
                    slots[52] == reinterpret_cast<abi::Slot>(&abi::forward_list_slot<52>)
                        ? "same-number forward (desktop BeginQuery)" : "unknown handler");
        return 1;
    }
    if (abi::command_list_vtable(false)[48] != clear)
        return report("desktop slot 48 must still select the typed RTV clear", E_FAIL);
    std::puts("[t52] Xbox slot 52 selects the typed RTV clear");

    ComPtr<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return report("DXGI factory unavailable", hr, 2);
    ComPtr<IDXGIAdapter> warp;
    hr = factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));
    if (FAILED(hr)) return report("WARP unavailable", hr, 2);
    ComPtr<ID3D12Device> dev;
    hr = D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    if (FAILED(hr)) return report("D3D12 device unavailable", hr, 2);

    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qdesc{};
    hr = dev->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) return report("CreateCommandQueue", hr);
    ComPtr<ID3D12CommandAllocator> allocator;
    hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    if (FAILED(hr)) return report("CreateCommandAllocator", hr);
    ComPtr<ID3D12GraphicsCommandList> list;
    hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                IID_PPV_ARGS(&list));
    if (FAILED(hr)) return report("CreateCommandList", hr);

    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = tex.Height = tex.DepthOrArraySize = tex.MipLevels = tex.SampleDesc.Count = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    props.CreationNodeMask = props.VisibleNodeMask = 1;
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
    ComPtr<ID3D12GraphicsCommandList7> list7;
    const bool enhanced = SUCCEEDED(dev->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS12, &options, sizeof(options))) &&
        options.EnhancedBarriersSupported && SUCCEEDED(list.As(&list7));
    ComPtr<ID3D12Resource> target;
    hr = dev->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &tex,
        enhanced ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_RENDER_TARGET,
        nullptr, IID_PPV_ARGS(&target));
    if (FAILED(hr)) return report("CreateCommittedResource(render target)", hr);
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    if (FAILED(hr)) return report("CreateDescriptorHeap(RTV)", hr);
    const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(target.Get(), nullptr, rtv);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    UINT64 bytes = 0;
    dev->GetCopyableFootprints(&tex, 0, 1, 0, &dst.PlacedFootprint, nullptr, nullptr, &bytes);
    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Width = bytes;
    buf.Height = buf.DepthOrArraySize = buf.MipLevels = buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    props.Type = D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> readback;
    hr = dev->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &buf,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
    if (FAILED(hr)) return report("CreateCommittedResource(readback)", hr);
    dst.pResource = readback.Get();

    ComPtr<ID3D12Fence> fence;
    hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) return report("CreateFence", hr);
    std::unique_ptr<void, decltype(&CloseHandle)> done(
        CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    if (!done) return report("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));

    constexpr FLOAT black[]{0, 0, 0, 1}, magenta[]{1, 0, 1, 1};
    list->AddRef();
    ComPtr<ID3D12GraphicsCommandList> xbox;
    xbox.Attach(static_cast<ID3D12GraphicsCommandList*>(abi::wrap_command_list(list.Get())));
    if (!xbox) return report("wrap Xbox command list", E_OUTOFMEMORY);
    if (enhanced) {
        constexpr auto xbox_present = static_cast<D3D12_BARRIER_LAYOUT>(31);
        const D3D12_TEXTURE_BARRIER enter{
            D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_SYNC_RENDER_TARGET,
            D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_ACCESS_RENDER_TARGET,
            xbox_present, D3D12_BARRIER_LAYOUT_RENDER_TARGET, target.Get(),
            {D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, 0, 0, 0, 0, 0},
            D3D12_TEXTURE_BARRIER_FLAG_NONE,
        };
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_TEXTURE;
        group.NumBarriers = 1;
        group.pTextureBarriers = &enter;
        reinterpret_cast<decltype(&abi::list_barrier7)>(slots[146])(
            reinterpret_cast<abi::CommandListProxy*>(xbox.Get()), 1, &group);
    }
    list->ClearRenderTargetView(rtv, black, 0, nullptr);  // A dropped Xbox clear must fail.
    reinterpret_cast<decltype(&abi::list_clear_rtv)>(slots[52])(
        reinterpret_cast<abi::CommandListProxy*>(xbox.Get()), rtv, magenta, 0, nullptr);

    if (enhanced) {
        const D3D12_TEXTURE_BARRIER copy{
            D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_SYNC_COPY,
            D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_ACCESS_COPY_SOURCE,
            D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_LAYOUT_COPY_SOURCE, target.Get(),
            {D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, 0, 0, 0, 0, 0},
            D3D12_TEXTURE_BARRIER_FLAG_NONE,
        };
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_TEXTURE;
        group.NumBarriers = 1;
        group.pTextureBarriers = &copy;
        list7->Barrier(1, &group);
    } else {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {target.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
    }
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = target.Get();
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    hr = list->Close();
    if (FAILED(hr)) return report("Close", hr);
    ID3D12CommandList* const lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    hr = queue->Signal(fence.Get(), 1);
    if (FAILED(hr)) return report("Signal", hr);
    hr = fence->SetEventOnCompletion(1, done.get());
    if (FAILED(hr)) return report("SetEventOnCompletion", hr);
    const DWORD wait = WaitForSingleObject(done.get(), 10000);
    if (wait != WAIT_OBJECT_0)
        return report("wait for readback", HRESULT_FROM_WIN32(wait == WAIT_FAILED ? GetLastError() : wait));
    if (fence->GetCompletedValue() == UINT64_MAX) return report("device removed", dev->GetDeviceRemovedReason());

    constexpr unsigned char expected[]{255, 0, 255, 255};
    constexpr D3D12_RANGE range{0, sizeof(expected)}, no_write{0, 0};
    void* data = nullptr;
    hr = readback->Map(0, &range, &data);
    if (FAILED(hr) || !data) return report("Map(readback)", FAILED(hr) ? hr : E_POINTER);
    const auto* p = static_cast<const unsigned char*>(data);
    const bool ok = std::memcmp(p, expected, sizeof(expected)) == 0;
    std::printf("[t52] %s slot 52 RGBA8=(%u,%u,%u,%u) expected=(255,0,255,255)\n",
                ok ? "PASS" : "FAIL", p[0], p[1], p[2], p[3]);
    readback->Unmap(0, &no_write);
    return ok ? 0 : 1;
}
}  // namespace

int main() { return run(); }
