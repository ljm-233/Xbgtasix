// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <atomic>
#include <cwchar>
#include <iterator>

#include "xbgtasix/trace.h"

namespace xbgtasix::d3d12::diag {

inline bool dred_enabled() {
    static const bool enabled = [] {
        char value[8]{};
        return GetEnvironmentVariableA("XBGTASIX_DRED", value, sizeof(value)) > 0 && value[0] == '1';
    }();
    return enabled;
}

inline void configure_dred(HMODULE d3d12) {
    if (!dred_enabled()) return;
    using GetInterface = HRESULT (WINAPI*)(REFIID, void**);
    const auto get = reinterpret_cast<GetInterface>(GetProcAddress(d3d12, "D3D12GetDebugInterface"));
    if (!get) return;
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
    const HRESULT hr = get(IID_PPV_ARGS(&settings));
    if (SUCCEEDED(hr)) {
        settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    }
    logf("[d3d12_xs] DRED configure hr=0x%08lx", static_cast<ULONG>(hr));
}

inline void label_gpu_object(ID3D12Object* object, const wchar_t* type) {
    if (!dred_enabled() || !object) return;
    wchar_t name[96]{};
    std::swprintf(name, std::size(name), L"xbgtasix %ls %p", type, static_cast<void*>(object));
    object->SetName(name);
}

inline void report_device_loss(ID3D12CommandQueue* queue, HRESULT call) {
    if (!dred_enabled() || (call != DXGI_ERROR_DEVICE_REMOVED && call != DXGI_ERROR_DEVICE_HUNG &&
                           call != DXGI_ERROR_DEVICE_RESET)) return;
    static std::atomic<bool> reported{false};
    if (reported.exchange(true)) return;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))) return;
    logf("[d3d12_xs] DRED present hr=0x%08lx device reason=0x%08lx",
         static_cast<ULONG>(call), static_cast<ULONG>(device->GetDeviceRemovedReason()));
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    if (FAILED(device.As(&dred))) return;
    D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault)))
        logf("[d3d12_xs] DRED GPU page fault VA=0x%llx", static_cast<unsigned long long>(fault.PageFaultVA));
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
    if (FAILED(dred->GetAutoBreadcrumbsOutput(&crumbs))) return;
    unsigned written = 0;
    for (auto* n = crumbs.pHeadAutoBreadcrumbNode; n && written < 20; n = n->pNext) {
        const UINT completed = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
        if (completed >= n->BreadcrumbCount) continue;
        const int next = n->pCommandHistory ? static_cast<int>(n->pCommandHistory[completed]) : -1;
        logf("[d3d12_xs] DRED list=%p queue=%p name=%ls completed=%u/%u next=%d",
             static_cast<void*>(n->pCommandList), static_cast<void*>(n->pCommandQueue),
             n->pCommandListDebugNameW ? n->pCommandListDebugNameW : L"",
             completed, n->BreadcrumbCount, next);
        ++written;
    }
}

}  // namespace xbgtasix::d3d12::diag
