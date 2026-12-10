// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <new>
#if defined(XBGTASIX_SHADER_BRIDGE)
#include "descriptor_table_scratch.h"
#endif

namespace xbgtasix::d3d12::detail {

struct CommandAllocatorProxy;

struct CommandAllocatorVtable {
    HRESULT (WINAPI* query_interface)(CommandAllocatorProxy*, REFIID, void**);
    ULONG (WINAPI* add_ref)(CommandAllocatorProxy*);
    ULONG (WINAPI* release)(CommandAllocatorProxy*);
    HRESULT (WINAPI* get_private_data)(CommandAllocatorProxy*, REFGUID, UINT*, void*);
    HRESULT (WINAPI* set_private_data)(CommandAllocatorProxy*, REFGUID, UINT, const void*);
    HRESULT (WINAPI* set_private_data_interface)(CommandAllocatorProxy*, REFGUID, const IUnknown*);
    HRESULT (WINAPI* set_name)(CommandAllocatorProxy*, LPCWSTR);
    HRESULT (WINAPI* get_device)(CommandAllocatorProxy*, REFIID, void**);
    HRESULT (WINAPI* reset)(CommandAllocatorProxy*);
    void (WINAPI* set_allocation_callback)(CommandAllocatorProxy*, const void*, void*);
};
static_assert(offsetof(CommandAllocatorVtable, set_allocation_callback) == 9 * sizeof(void*));

struct CommandAllocatorProxy {
    const CommandAllocatorVtable* vtable;
    ID3D12CommandAllocator* native;
    IUnknown* owner;
    std::atomic<ULONG> refs{1};
#if defined(XBGTASIX_SHADER_BRIDGE)
    TableScratch table_scratch;
#endif

    static bool supports(REFIID iid) {
        return iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12Object) ||
            iid == __uuidof(ID3D12DeviceChild) || iid == __uuidof(ID3D12Pageable) ||
            iid == __uuidof(ID3D12CommandAllocator);
    }

    static HRESULT WINAPI query_interface(CommandAllocatorProxy* self, REFIID iid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!supports(iid)) return E_NOINTERFACE;
        add_ref(self);
        *out = self;
        return S_OK;
    }
    static ULONG WINAPI add_ref(CommandAllocatorProxy* self) { return ++self->refs; }
    static ULONG WINAPI release(CommandAllocatorProxy* self) {
        const ULONG remaining = --self->refs;
        if (remaining == 0) {
            self->native->Release();
            self->owner->Release();
            delete self;
        }
        return remaining;
    }
    static HRESULT WINAPI get_private_data(CommandAllocatorProxy* self, REFGUID key, UINT* size, void* data) {
        return self->native->GetPrivateData(key, size, data);
    }
    static HRESULT WINAPI set_private_data(CommandAllocatorProxy* self, REFGUID key, UINT size, const void* data) {
        return self->native->SetPrivateData(key, size, data);
    }
    static HRESULT WINAPI set_private_data_interface(CommandAllocatorProxy* self, REFGUID key, const IUnknown* data) {
        return self->native->SetPrivateDataInterface(key, data);
    }
    static HRESULT WINAPI set_name(CommandAllocatorProxy* self, LPCWSTR name) {
        return self->native->SetName(name);
    }
    static HRESULT WINAPI get_device(CommandAllocatorProxy* self, REFIID iid, void** out) {
        return self->owner->QueryInterface(iid, out);
    }
    static HRESULT WINAPI reset(CommandAllocatorProxy* self) {
        const HRESULT hr = self->native->Reset();
#if defined(XBGTASIX_SHADER_BRIDGE)
        if (SUCCEEDED(hr)) self->table_scratch.reset();
#endif
        return hr;
    }

    // Native recording uses the desktop driver's command memory. The Xbox
    // callback supplies memory only when the console's own allocator asks.
    static void WINAPI set_allocation_callback(CommandAllocatorProxy*, const void*, void*) {}
};

inline constexpr CommandAllocatorVtable kCommandAllocatorVtable{
    CommandAllocatorProxy::query_interface, CommandAllocatorProxy::add_ref, CommandAllocatorProxy::release,
    CommandAllocatorProxy::get_private_data, CommandAllocatorProxy::set_private_data,
    CommandAllocatorProxy::set_private_data_interface, CommandAllocatorProxy::set_name,
    CommandAllocatorProxy::get_device, CommandAllocatorProxy::reset,
    CommandAllocatorProxy::set_allocation_callback,
};

inline CommandAllocatorProxy* command_allocator_proxy(ID3D12CommandAllocator* allocator) {
    const CommandAllocatorVtable* vtable = nullptr;
    if (allocator) std::memcpy(&vtable, allocator, sizeof(vtable));
    return vtable == &kCommandAllocatorVtable ? reinterpret_cast<CommandAllocatorProxy*>(allocator) : nullptr;
}

inline ID3D12CommandAllocator* unwrap_command_allocator(ID3D12CommandAllocator* allocator) {
    const auto* proxy = command_allocator_proxy(allocator);
    return proxy ? proxy->native : allocator;
}

}  // namespace xbgtasix::d3d12::detail
