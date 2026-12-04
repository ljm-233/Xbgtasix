// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <windows.h>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <new>

namespace xbgtasix::d3d12::detail {

struct FenceProxy;

struct FenceVtable {
    HRESULT (WINAPI* query_interface)(FenceProxy*, REFIID, void**);
    ULONG (WINAPI* add_ref)(FenceProxy*);
    ULONG (WINAPI* release)(FenceProxy*);
    HRESULT (WINAPI* get_private_data)(FenceProxy*, REFGUID, UINT*, void*);
    HRESULT (WINAPI* set_private_data)(FenceProxy*, REFGUID, UINT, const void*);
    HRESULT (WINAPI* set_private_data_interface)(FenceProxy*, REFGUID, const IUnknown*);
    HRESULT (WINAPI* set_name)(FenceProxy*, LPCWSTR);
    HRESULT (WINAPI* get_device)(FenceProxy*, REFIID, void**);
    UINT64 (WINAPI* get_completed_value)(FenceProxy*);
    HRESULT (WINAPI* set_event_on_completion)(FenceProxy*, UINT64, HANDLE);
    HRESULT (WINAPI* signal)(FenceProxy*, UINT64);
    D3D12_FENCE_FLAGS (WINAPI* get_creation_flags)(FenceProxy*);
    D3D12_GPU_VIRTUAL_ADDRESS (WINAPI* get_gpu_address_x)(FenceProxy*);
};
static_assert(offsetof(FenceVtable, get_gpu_address_x) == 12 * sizeof(void*));

struct FenceProxy {
    const FenceVtable* vtable;
    ID3D12Fence* pc;
    IUnknown* xbox_device;
    D3D12_FENCE_FLAGS flags;
    std::atomic<ULONG> refs{1};
    alignas(8) volatile LONG64 completed = 0;
    LONG64 published = 0;
    std::mutex completion_mutex;
    HANDLE stop = nullptr;
    HANDLE worker = nullptr;

    ~FenceProxy() {
        if (worker) {
            SetEvent(stop);
            WaitForSingleObject(worker, INFINITE);
            CloseHandle(worker);
        }
        if (stop) CloseHandle(stop);
        pc->Release();
        xbox_device->Release();
    }

    static HRESULT WINAPI query_interface(FenceProxy* self, REFIID iid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D12Object) &&
            iid != __uuidof(ID3D12DeviceChild) && iid != __uuidof(ID3D12Pageable) &&
            iid != __uuidof(ID3D12Fence) && iid != __uuidof(ID3D12Fence1)) return E_NOINTERFACE;
        add_ref(self);
        *out = self;
        return S_OK;
    }

    static ULONG WINAPI add_ref(FenceProxy* self) {
        return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    static ULONG WINAPI release(FenceProxy* self) {
        const ULONG refs = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (refs == 0) delete self;
        return refs;
    }

    static HRESULT WINAPI get_private_data(FenceProxy* self, REFGUID key, UINT* size, void* data) {
        return self->pc->GetPrivateData(key, size, data);
    }

    static HRESULT WINAPI set_private_data(FenceProxy* self, REFGUID key, UINT size, const void* data) {
        return self->pc->SetPrivateData(key, size, data);
    }

    static HRESULT WINAPI set_private_data_interface(FenceProxy* self, REFGUID key, const IUnknown* object) {
        return self->pc->SetPrivateDataInterface(key, object);
    }

    static HRESULT WINAPI set_name(FenceProxy* self, LPCWSTR name) {
        return self->pc->SetName(name);
    }

    static HRESULT WINAPI get_device(FenceProxy* self, REFIID iid, void** out) {
        return self->xbox_device->QueryInterface(iid, out);
    }

    static UINT64 WINAPI get_completed_value(FenceProxy* self) {
        return self->pc->GetCompletedValue();
    }

    static HRESULT WINAPI set_event_on_completion(FenceProxy* self, UINT64 value, HANDLE event) {
        return self->pc->SetEventOnCompletion(value, event);
    }

    static HRESULT WINAPI signal(FenceProxy* self, UINT64 value) {
        std::lock_guard lock(self->completion_mutex);
        const HRESULT hr = self->pc->Signal(value);
        if (SUCCEEDED(hr) && self->worker) self->publish_completed_value();
        return hr;
    }

    static D3D12_FENCE_FLAGS WINAPI get_creation_flags(FenceProxy* self) {
        return self->flags;
    }

    void publish_completed_value() {
        const auto value = std::bit_cast<LONG64>(pc->GetCompletedValue());
        if (value == published) return;
        published = value;
        InterlockedExchange64(&completed, value);
        using Wake = void (NTAPI*)(void*);
        static const auto wake = reinterpret_cast<Wake>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlWakeAddressAll"));
        if (wake) wake(const_cast<LONG64*>(&completed));
    }

    static DWORD WINAPI refresh_completed_value(void* context) {
        auto* self = static_cast<FenceProxy*>(context);
        while (WaitForSingleObject(self->stop, 1) == WAIT_TIMEOUT) {
            std::lock_guard lock(self->completion_mutex);
            self->publish_completed_value();
        }
        return 0;
    }

    // The title dereferences this address and polls it outside COM. Only
    // publish values read back from the native fence, including on CPU Signal.
    // Refresh lazily for exported addresses so an outstanding native event
    // cannot retain a handle past the lifetime of a fence released early.
    static D3D12_GPU_VIRTUAL_ADDRESS WINAPI get_gpu_address_x(FenceProxy* self) {
        std::lock_guard lock(self->completion_mutex);
        self->publish_completed_value();
        if (!self->worker) {
            if (!self->stop) self->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!self->stop) return 0;
            self->worker = CreateThread(nullptr, 0, refresh_completed_value, self, 0, nullptr);
            if (!self->worker) return 0;
        }
        return reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(&self->completed);
    }
};
static_assert(offsetof(FenceProxy, vtable) == 0);

inline constexpr FenceVtable kFenceVtable{
    FenceProxy::query_interface, FenceProxy::add_ref, FenceProxy::release,
    FenceProxy::get_private_data, FenceProxy::set_private_data, FenceProxy::set_private_data_interface,
    FenceProxy::set_name, FenceProxy::get_device, FenceProxy::get_completed_value,
    FenceProxy::set_event_on_completion, FenceProxy::signal, FenceProxy::get_creation_flags,
    FenceProxy::get_gpu_address_x,
};

inline FenceProxy* wrap_fence(ID3D12Fence* pc, IUnknown* xbox_device, D3D12_FENCE_FLAGS flags) {
    auto* proxy = new (std::nothrow) FenceProxy{&kFenceVtable, pc, xbox_device, flags};
    if (proxy) xbox_device->AddRef();
    else pc->Release();
    return proxy;
}

inline FenceProxy* as_fence_proxy(IUnknown* object) {
    if (!object) return nullptr;
    const FenceVtable* vtable = nullptr;
    std::memcpy(&vtable, object, sizeof(vtable));
    return vtable == &kFenceVtable ? reinterpret_cast<FenceProxy*>(object) : nullptr;
}

inline ID3D12Fence* unwrap_fence(ID3D12Fence* fence) {
    if (auto* proxy = as_fence_proxy(fence)) return proxy->pc;
    return fence;
}

}  // namespace xbgtasix::d3d12::detail
