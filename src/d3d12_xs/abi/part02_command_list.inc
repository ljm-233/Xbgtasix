
// The Xbox list shares the initial COM slots with desktop D3D12 and has its
// own slot order for some recording commands and console extensions.
// The game reaches slots 131/132 immediately after creation; those methods are
// state/setup hooks on the console and have no desktop equivalent. They are
// deliberately harmless no-ops until their state semantics are established.
struct CommandListProxy;
inline ID3D12CommandAllocator* unwrap_list_allocator(ID3D12CommandAllocator* allocator);

struct ObservedCommandListDesc {
    UINT type;
    UINT unknown_04;
    UINT node_mask;
    UINT unknown_0c;
};
static_assert(sizeof(ObservedCommandListDesc) == 16);

inline bool is_xbox_command_list_iid(REFIID iid) {
    return iid == kObservedXboxCommandListIid || iid == kObservedXboxCommandList5Iid;
}

inline ULONG WINAPI list_add_ref(CommandListProxy* self);
inline ULONG WINAPI list_release(CommandListProxy* self);
inline HRESULT WINAPI list_query_interface(CommandListProxy* self, REFIID iid, void** out);
inline HRESULT WINAPI list_close(CommandListProxy* self);
inline HRESULT WINAPI list_reset(CommandListProxy* self, ID3D12CommandAllocator* allocator,
                                 ID3D12PipelineState* initial_pso);
inline void WINAPI list_slot_131(CommandListProxy* self, UINT reg, UINT value, UINT flags,
                                 UINT64 address);
inline void WINAPI list_slot_132(CommandListProxy* self, UINT value, UINT flags, UINT unused,
                                 UINT64 address);

// 命令列表的槽位转发：**不用裸汇编**。
// 设备侧同样的写法被证明在 MinGW 下不可靠（t41 崩在 D3D12Core），
// 这里也换成 C 透传。实测崩溃点 d3d12_xs+0x23EB4 就落在这类跳板里
// （forward_list_this<189>）。
// 边界：浮点参数会丢（命令列表方法没有）；超过 9 个参数丢尾部（D3D12 命令列表最多 8 个）。
// PC 的 ID3D12GraphicsCommandList7 只有约 70 个方法；主机的命令列表 vtable 到 600+。
// 把主机高位槽（>= 80）按同号转发 = 读越界后跳到垃圾地址（实测崩在 forward_list_slot<189>）。
// 未建模的高位槽一律记一次并返回 S_OK（命令列表扩展方法多为 void 语义，返回 S_OK 最安全）。
inline void logf_slot_once(std::size_t n, const char* what);
inline bool slot_probe_on();

template <std::size_t N>
HRESULT WINAPI list_extension_stub(void* self, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                   uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0) {
    // 主机命令列表的真实方法落在高位槽（实测 131/132/139 都被调用过），
    // 而桌面同号槽不存在 → 现在一律 S_OK 空操作，于是 vkd3d 那边的列表状态永远是空的，
    // 后面它自己再被调用就拿着空状态崩。
    // 要重建这张表，就得先把"槽号 + 调用方 RVA + 参数"采全：每个槽前 3 次都记。
    static std::atomic<unsigned> per_slot[512] = {};
    const unsigned idx = static_cast<unsigned>(N < 512 ? N : 511);
    const unsigned count = per_slot[idx].fetch_add(1, std::memory_order_relaxed);
    if (count < 3) {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) - reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] 命令列表高位槽 %zu（第 %u 次）调用方=+0x%llX "
                       "a1=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx a5=0x%llx -> S_OK(空操作)",
                       N, count + 1, rva, static_cast<unsigned long long>(a1),
                       static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
                       static_cast<unsigned long long>(a4), static_cast<unsigned long long>(a5));
    }
    return S_OK;
}

#include "../diag/list_ring.h"

template <std::size_t N>
uintptr_t WINAPI forward_list_slot(void* self, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                   uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0,
                                   uintptr_t a6 = 0, uintptr_t a7 = 0, uintptr_t a8 = 0,
                                   uintptr_t a9 = 0) {
    auto* proxy = static_cast<CommandListProxy*>(self);
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    if (slot_probe_on()) {
        // 命令列表这边原来没有探针，"游戏到底用哪些槽"只能靠猜。
        // 打开 XBGTASIX_SLOTPROBE=1 后，每个槽首次进过就记一行。
        logf_slot_once(N, "命令列表");
    }
    // 常驻低噪声记录：每个槽前 2 次调用连同**调用方 RVA**一起记。
    // 目的：vkd3d 内部崩溃时，能对着"崩溃前最后几次转发"判断是谁把坏参数带进去的。
    {
        static std::atomic<unsigned> per_slot[256] = {};
        const unsigned idx = static_cast<unsigned>(N < 256 ? N : 255);
        if (per_slot[idx].fetch_add(1, std::memory_order_relaxed) < 2) {
            const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
            HMODULE mod = nullptr;
            unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
                rva = reinterpret_cast<unsigned long long>(caller) -
                      reinterpret_cast<unsigned long long>(mod);
            }
            xbgtasix::logf("[d3d12_xs] 命令列表转发 槽%zu 调用方=+0x%llX a1=0x%llx a2=0x%llx a3=0x%llx",
                           N, rva, static_cast<unsigned long long>(a1),
                           static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3));
        }
    }
    record_list_slot(proxy, static_cast<unsigned short>(N));
    const auto vt = *reinterpret_cast<void***>(static_cast<ID3D12CommandList*>(proxy->pc));
    // 槽位偏移实验：设备那边有"主机槽 = 桌面槽 + 4"的疑点（见 docs/host-vtable-offset.md），
    // 命令列表也可能不同号。这里用 XBGTASIX_LIST_SLOT_DELTA 做单变量对照，
    // 默认 0（同号转发，当前能跑的状态）。
    static const int delta = []() {
        char b[16] = {0};
        const DWORD n = GetEnvironmentVariableA("XBGTASIX_LIST_SLOT_DELTA", b, sizeof(b));
        return n > 0 ? static_cast<int>(std::strtol(b, nullptr, 10)) : 0;
    }();
    const std::size_t idx = delta == 0 ? N : static_cast<std::size_t>(static_cast<long long>(N) + delta);
    return reinterpret_cast<Fn>(vt[idx])(proxy->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

struct XboxCommandListPrefix {
    const Slot* vtable;
    std::array<UINT64, 2> reserved{};
    UINT* put = nullptr;
    UINT* limit = nullptr;
    UINT* draw_limit = nullptr;
    UINT* api_limit = nullptr;
    UINT* unbiased_limit = nullptr;
    // The title copies 16-byte root-signature state blocks at 0x544 and 0x554.
    // Keep that guest state separate from the native list and proxy reference count.
    std::array<std::byte, 0x564 - 0x40> title_state{};
};
static_assert(offsetof(XboxCommandListPrefix, put) == 0x18);
static_assert(offsetof(XboxCommandListPrefix, api_limit) == 0x30);
static_assert(offsetof(XboxCommandListPrefix, title_state) == 0x40);
static_assert(sizeof(XboxCommandListPrefix) == 0x568);

#if defined(XBGTASIX_SHADER_BRIDGE)
struct ListRootValue {
    enum class Kind { Unset, Constants, Table, Cbv, Srv, Uav };
    Kind kind = Kind::Unset;
    UINT64 handle = 0;
    UINT64 guest_handle = 0;
    UINT64 valid_words = 0;
    std::array<UINT, detail::kMaxRootWords> words{};
};

struct ListRootState {
    ID3D12RootSignature* signature = nullptr;
    bool overridden = false;
    std::array<ListRootValue, detail::kGuestRootSlots> slots{};
};

struct ListStreamState {
    struct Heap {
        UINT64 start = 0;
        UINT count = 0, stride = 0;
        UINT guest_stride = 0;
        ID3D12DescriptorHeap* native = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS index_table = 0;
        UINT64 guest_start = 0;
        std::shared_ptr<TableDescriptorSlots> table_slots;
    };
    std::array<Heap, 2> heaps{};  // CBV/SRV/UAV and sampler, in D3D12 heap type order.
    std::array<ListRootState, 2> roots{};
    Microsoft::WRL::ComPtr<detail::PipelineBindings> binding;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
};

struct ListRenderSample {
    diag::SampleTarget target;
    diag::RgbaReadback pixels;
    diag::DrawStatistics stats;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    UINT64 serial = 0;
    bool pixels_recorded = false;
    bool reported = false;
};
#endif

struct CommandListProxy {
    // This title inlines a put-buffer fast path. Equal cursor and limits select
    // the SDK's out-of-line calls and keep guest packet writes off host memory.
    XboxCommandListPrefix xbox;
    ID3D12GraphicsCommandList* pc;
    std::atomic<ULONG> refs{1};
    DeviceProxy* owner = nullptr;
#if defined(XBGTASIX_SHADER_BRIDGE)
    ListStreamState stream{};
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    diag::SampleTarget bound_target{};
    std::unique_ptr<ListRenderSample> render_sample{};
#endif
};
static_assert(offsetof(CommandListProxy, xbox) == 0);

inline ULONG WINAPI list_add_ref(CommandListProxy* self) {
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline ULONG WINAPI list_release(CommandListProxy* self) {
    const ULONG refs = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) {
        auto* pc = self->pc;
        auto* owner = self->owner;
        delete self;
        pc->Release();
        if (owner) release(owner);
    }
    return refs;
}

inline HRESULT WINAPI list_query_interface(CommandListProxy* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (is_xbox_command_list_iid(iid) || iid == __uuidof(IUnknown) ||
        iid == __uuidof(ID3D12Object) || iid == __uuidof(ID3D12DeviceChild) ||
        iid == __uuidof(ID3D12CommandList) || iid == __uuidof(ID3D12GraphicsCommandList)) {
        *out = self;
        list_add_ref(self);
        return S_OK;
    }
    void* native = nullptr;
    const HRESULT hr = self->pc->QueryInterface(iid, &native);
    if (SUCCEEDED(hr) && native) {
        static_cast<IUnknown*>(native)->Release();
        *out = self;
        list_add_ref(self);
        return S_OK;
    }
    return hr;
}

inline HRESULT WINAPI list_close(CommandListProxy* self) {
    {
        // vkd3d 在 Close 里跑 check_end_of_command_list_cleanup，会把挂起的 clear/copy
        // 真正落到命令流；挂起操作是哪几个槽录进去的，看这个序列最直接。
        static int budget = 40;
        if (budget-- > 0 && list_ring_for(self)->count > 0) {
            const ListSlotRing* r = list_ring_for(self);
            char buf[160] = {0};
            int off = 0;
            for (unsigned i = 0; i < r->count && off < 140; ++i) {
                const unsigned idx = (r->head + 16 - r->count + i) % 16;
                off += std::snprintf(buf + off, sizeof(buf) - off, "%u ", r->slot[idx]);
            }
            xbgtasix::logf("[d3d12_xs] 命令列表 Close 前槽序列: %s", buf);
        }
    }
    xbgtasix::logf("[d3d12_xs] Xbox command list Close");
    return self->pc->Close();
}

inline HRESULT WINAPI list_reset(CommandListProxy* self, ID3D12CommandAllocator* allocator,
                                 ID3D12PipelineState* initial_pso) {
    xbgtasix::logf("[d3d12_xs] Xbox command list Reset allocator=%p pso=%p",
                   static_cast<void*>(allocator), static_cast<void*>(initial_pso));
    const HRESULT hr = self->pc->Reset(unwrap_list_allocator(allocator), initial_pso);
#if defined(XBGTASIX_SHADER_BRIDGE)
    if (SUCCEEDED(hr)) {
        self->stream = {};
        self->allocator = allocator;
        self->stream.binding = detail::pipeline_bindings(initial_pso);
        self->bound_target = {};
        self->render_sample.reset();
    }
#endif
    return hr;
}

inline HRESULT WINAPI list_reset_x(CommandListProxy* self, ID3D12CommandAllocator* allocator,
                                    ID3D12PipelineState* initial_pso, UINT flags) {
    // Desktop reset starts a fresh recording and applies its own synchronization rules.
    if (!allocator || (flags & ~7u)) return E_INVALIDARG;
    return list_reset(self, allocator, initial_pso);
}

inline void WINAPI list_set_descriptor_heaps(CommandListProxy* self, UINT count,
                                              ID3D12DescriptorHeap* const* heaps) {
    // D3D12 can bind at most one heap of each shader-visible heap type.
    std::array<ID3D12DescriptorHeap*, 2> native{};
#if defined(XBGTASIX_SHADER_BRIDGE)
    std::array<const DescriptorHeapProxy*, 2> proxies{};
#endif
    if (count > native.size() || (count != 0 && !heaps)) return;
    UINT bound_count = 0;
    for (UINT i = 0; i < count; ++i) {
        // The Xbox caller may supply a null entry for an absent heap.
        if (!heaps[i]) continue;
        native[bound_count] = unwrap_descriptor_heap(heaps[i]);
#if defined(XBGTASIX_SHADER_BRIDGE)
        proxies[bound_count] = descriptor_heap_proxy(heaps[i]);
#endif
        ++bound_count;
    }
    self->pc->SetDescriptorHeaps(bound_count, native.data());
#if defined(XBGTASIX_SHADER_BRIDGE)
    self->stream.heaps = {};
    if (self->owner) {
        auto* pc = static_cast<ID3D12Device*>(self->owner->pc);
        for (UINT i = 0; i < bound_count; ++i) {
            const auto desc = native[i]->GetDesc();
            if (desc.Type > D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) continue;
            const UINT stride = pc->GetDescriptorHandleIncrementSize(desc.Type);
            const auto* proxy = proxies[i];
            self->stream.heaps[desc.Type] = {
                native[i]->GetGPUDescriptorHandleForHeapStart().ptr,
                proxy ? proxy->guest_count : desc.NumDescriptors, stride,
                proxy ? guest_descriptor_increment(pc, desc.Type) : stride, native[i], 0,
                proxy ? proxy->virtual_cpu_base : 0, proxy ? proxy->table_slots : nullptr
            };
        }
    }
#endif
}

#if !defined(XBGTASIX_SHADER_BRIDGE)
inline void WINAPI list_set_compute_root_signature(CommandListProxy* self, ID3D12RootSignature* root) {
    self->pc->SetComputeRootSignature(root);
}

inline void WINAPI list_set_graphics_root_signature(CommandListProxy* self, ID3D12RootSignature* root) {
    self->pc->SetGraphicsRootSignature(root);
}

inline void WINAPI list_set_compute_root_descriptor_table(CommandListProxy* self, UINT index,
                                                           D3D12_GPU_DESCRIPTOR_HANDLE handle) {
    self->pc->SetComputeRootDescriptorTable(index, {translate_gpu(handle.ptr)});
}

inline void WINAPI list_set_graphics_root_descriptor_table(CommandListProxy* self, UINT index,
                                                            D3D12_GPU_DESCRIPTOR_HANDLE handle) {
    self->pc->SetGraphicsRootDescriptorTable(index, {translate_gpu(handle.ptr)});
}
#endif

inline HRESULT translate_guest_buffer_read(CommandListProxy* self, D3D12_GPU_VIRTUAL_ADDRESS& address,
                                            UINT64 bytes) {
    if (!self->owner) return S_FALSE;
    auto* device = static_cast<ID3D12Device*>(self->owner->pc);
    const auto hr = self->owner->guest_buffers.translate_read(device, address, bytes);
    static std::atomic<unsigned> warnings{0};
    if (FAILED(hr) && warnings.fetch_add(1, std::memory_order_relaxed) < 16) {
        xbgtasix::logf("[d3d12_xs] Xbox buffer address 0x%llx: import failed hr=0x%08lx",
                       static_cast<unsigned long long>(address), static_cast<unsigned long>(hr));
    }
    return hr;
}

#if defined(XBGTASIX_SHADER_BRIDGE)
#include "pipeline_list.inc"
#else
inline void WINAPI list_set_graphics_root_srv(CommandListProxy* self, UINT index,
                                              D3D12_GPU_VIRTUAL_ADDRESS address) {
    const auto guest = address;
    // A root SRV provides an address without a length. Import its allocation
    // and preserve the byte offset for the shader's raw/structured reads.
    if (translate_guest_buffer_read(self, address, 1) == S_OK) {
        static std::atomic<unsigned> traces{0};
        if (traces.fetch_add(1, std::memory_order_relaxed) < 8) {
            xbgtasix::logf("[d3d12_xs] Xbox graphics root SRV index=%u guest=0x%llx -> gpu=0x%llx",
                           index, static_cast<unsigned long long>(guest),
                           static_cast<unsigned long long>(address));
        }
    }
    self->pc->SetGraphicsRootShaderResourceView(index, address);
}
#endif

inline void WINAPI list_set_depth_bounds(CommandListProxy* self, FLOAT min, FLOAT max) {
    ID3D12GraphicsCommandList1* list = nullptr;
    if (SUCCEEDED(self->pc->QueryInterface(IID_PPV_ARGS(&list))) && list) {
        list->OMSetDepthBounds(min, max);
        list->Release();
    } else if (min != 0 || max != 1) {
        xbgtasix::logf("[d3d12_xs] Xbox depth bounds %g..%g unavailable on the desktop list", min, max);
    }
}

inline void WINAPI list_slot_131(CommandListProxy*, UINT reg, UINT value, UINT flags,
                                 UINT64 address) {
    xbgtasix::logf("[d3d12_xs] Xbox command list slot 131 reg=0x%x value=0x%x flags=0x%x "
                   "address=0x%llx (no desktop equivalent)", reg, value, flags,
                   static_cast<unsigned long long>(address));
}

inline void WINAPI list_slot_132(CommandListProxy*, UINT value, UINT flags, UINT unused,
                                 UINT64 address) {
    xbgtasix::logf("[d3d12_xs] Xbox command list slot 132 value=0x%x flags=0x%x unused=0x%x "
                   "address=0x%llx (no desktop equivalent)", value, flags, unused,
                   static_cast<unsigned long long>(address));
}

// ---------------------------------------------------------------------------
// 命令列表上"带描述符句柄"的槽（桌面 46..50）：游戏传的是**主机虚拟句柄**，
// 必须先翻译成真实堆句柄，否则 vkd3d 按自己的堆解析会得到空指针。
// 实测崩点：d3d12_command_list_clear_uav_builtin+0x611 `movb $0x1,0x127(%rbx)`，rbx=0。
// 槽号来自生成的 vkd3d_d3d12.h：46 OMSetRenderTargets / 47 ClearDSV / 48 ClearRTV /
// 49 ClearUAVUint / 50 ClearUAVFloat。
// ---------------------------------------------------------------------------
// 槽 15 = CopyBufferRegion。实测 vkd3d 内部崩在
// `d3d12_command_list_CopyBufferRegion+0x64` 的 `mov 0x1a4(%rsi),%edx`（rsi=1），
// 先把这个调用点的参数与调用方记下来：资源指针是桌面对象还是我们给的代理、
// 偏移/大小的量级对不对，只有打出来才知道。
inline void WINAPI list_copy_buffer_region(CommandListProxy* self, ID3D12Resource* dst,
                                           UINT64 dst_offset, ID3D12Resource* src, UINT64 src_offset,
                                           UINT64 num_bytes) {
    static int seen = 0;
    if (seen++ < 16) {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) - reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] CopyBufferRegion 调用方=+0x%llX dst=%p dstOff=0x%llx src=%p "
                       "srcOff=0x%llx bytes=0x%llx",
                       rva, static_cast<void*>(dst), static_cast<unsigned long long>(dst_offset),
                       static_cast<void*>(src), static_cast<unsigned long long>(src_offset),
                       static_cast<unsigned long long>(num_bytes));
        if (dst) log_object_vt("  ↳ dst 的 vtable", dst);
        if (src) log_object_vt("  ↳ src 的 vtable", src);
    }
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->CopyBufferRegion(dst, dst_offset, src, src_offset, num_bytes);
}

inline void WINAPI list_om_set_render_targets(CommandListProxy* self, UINT count,
                                              const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                              BOOL single_handle,
                                              const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    D3D12_CPU_DESCRIPTOR_HANDLE local[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    if (count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (count && !rtvs)) return;
    const UINT handle_count = single_handle && count ? 1 : count;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_t{};
    for (UINT i = 0; i < handle_count; ++i) local[i] = translate_cpu(rtvs[i]);
    if (dsv) dsv_t = translate_cpu(*dsv);
#if defined(XBGTASIX_SHADER_BRIDGE)
    if (diag::readback_enabled() && self->owner)
        self->bound_target = count ? self->owner->sample_targets.get(local[0]) : diag::SampleTarget{};
#endif
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->OMSetRenderTargets(count, count ? local : nullptr, single_handle, dsv ? &dsv_t : nullptr);
}

inline void WINAPI list_clear_dsv(CommandListProxy* self, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                                  D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT num_rects,
                                  const D3D12_RECT* rects) {
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->ClearDepthStencilView(translate_cpu(dsv), flags, depth, stencil, num_rects, rects);
}

inline void WINAPI list_clear_rtv(CommandListProxy* self, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                                  const FLOAT color[4], UINT num_rects, const D3D12_RECT* rects) {
    static_cast<ID3D12GraphicsCommandList*>(self->pc)->ClearRenderTargetView(translate_cpu(rtv), color,
                                                                           num_rects, rects);
}

inline void WINAPI list_set_index_buffer(CommandListProxy* self, const D3D12_INDEX_BUFFER_VIEW* view) {
    if (!view) {
        self->pc->IASetIndexBuffer(nullptr);
        return;
    }
    auto native_view = *view;
    translate_guest_buffer_read(self, native_view.BufferLocation, native_view.SizeInBytes);
    self->pc->IASetIndexBuffer(&native_view);
}

inline void WINAPI list_vertex_buffers_or_clear_rtv(CommandListProxy* self, UINT_PTR start_or_rtv,
                                                     UINT_PTR count_or_color, UINT_PTR views_or_count,
                                                     const D3D12_RECT* rects) {
    // Xbox supplies a vertex-buffer count here. Desktop callers still pass an
    // RGBA pointer. Keep both valid forms at their shared slot.
    constexpr UINT limit = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
    if (count_or_color <= limit) {
        if (start_or_rtv <= limit - count_or_color) {
            const auto start = static_cast<UINT>(start_or_rtv);
            const auto count = static_cast<UINT>(count_or_color);
            const auto* views = reinterpret_cast<const D3D12_VERTEX_BUFFER_VIEW*>(views_or_count);
            std::array<D3D12_VERTEX_BUFFER_VIEW, limit> translated{};
            if (self->owner && views && count) {
                std::copy_n(views, count, translated.begin());
                for (UINT i = 0; i < count; ++i) {
                    translate_guest_buffer_read(self, translated[i].BufferLocation, translated[i].SizeInBytes);
                }
                views = translated.data();
            }
            self->pc->IASetVertexBuffers(start, count, views);
        }
        return;
    }
    list_clear_rtv(self, {start_or_rtv}, reinterpret_cast<const FLOAT*>(count_or_color),
                   static_cast<UINT>(views_or_count), rects);
}

inline void WINAPI list_clear_uav_uint(CommandListProxy* self, D3D12_GPU_DESCRIPTOR_HANDLE gpu,
                                       D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource* res,
                                       const UINT values[4], UINT num_rects, const D3D12_RECT* rects) {
    D3D12_GPU_DESCRIPTOR_HANDLE g{};
    g.ptr = translate_gpu(gpu.ptr);
    // 防御：翻译不出真实句柄（游戏给的地址不在我们登记的 arena 里）时**不要**递给 vkd3d——
    // 它会按自己的堆去解析，拿到 null 后在 clear_uav_builtin 里对 0 解引用（当前崩溃点）。
    // 这种情况直接跳过这次 clear（内容本轮不清），并大声记日志，让下一堵墙露出来。
    if (!g.ptr || !cpu.ptr || !res) {
        static int skipped = 0;
        if (skipped++ < 8) {
            xbgtasix::logf("[d3d12_xs] ClearUAVUint 跳过：gpu=0x%llx->0x%llx cpu=%p res=%p（句柄不可翻译）",
                           static_cast<unsigned long long>(gpu.ptr),
                           static_cast<unsigned long long>(g.ptr), reinterpret_cast<void*>(cpu.ptr),
                           static_cast<void*>(res));
        }
        return;
    }
    static int seen = 0;
    if (seen++ < 8) {
        xbgtasix::logf("[d3d12_xs] ClearUAVUint 句柄翻译 gpu=%p->%p cpu=%p->%p", reinterpret_cast<void*>(gpu.ptr),
                       reinterpret_cast<void*>(g.ptr), reinterpret_cast<void*>(cpu.ptr),
                       reinterpret_cast<void*>(translate_cpu(cpu).ptr));
    }
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->ClearUnorderedAccessViewUint(g, translate_cpu(cpu), res, values, num_rects, rects);
}

inline void WINAPI list_clear_uav_float(CommandListProxy* self, D3D12_GPU_DESCRIPTOR_HANDLE gpu,
                                        D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource* res,
                                        const FLOAT values[4], UINT num_rects, const D3D12_RECT* rects) {
    D3D12_GPU_DESCRIPTOR_HANDLE g{};
    g.ptr = translate_gpu(gpu.ptr);
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->ClearUnorderedAccessViewFloat(g, translate_cpu(cpu), res, values, num_rects, rects);
}

// 主机命令列表 146 = **ID3D12GraphicsCommandList7::Barrier（增强 barrier）**。
// 出处：PORTING.md「当前使用的精确槽位」。以前这条落在"高位槽空操作"里，
// 等于把引擎录进去的 global/texture/buffer barrier group 全部丢掉——
// 资源状态永远不转换，之后 clear/copy 就会撞上空句柄。
inline void WINAPI list_barrier7(CommandListProxy* self, UINT group_count,
                                 const D3D12_BARRIER_GROUP* groups) {
    static std::atomic<unsigned> seen{0};
    if (seen.fetch_add(1, std::memory_order_relaxed) < 8) {
        unsigned total = 0;
        if (groups) {
            for (UINT i = 0; i < group_count; ++i) {
                total += groups[i].NumBarriers;
            }
        }
        xbgtasix::logf("[d3d12_xs] 槽146 增强 Barrier 组=%u 条 barrier=%u groups=%p", group_count, total,
                       static_cast<const void*>(groups));
    }
#if defined(__MINGW64_VERSION_MAJOR) || defined(__d3d12_h__)
    if (!group_count || !groups) return;
    PresentCom<ID3D12GraphicsCommandList7> native;
    if (FAILED(self->pc->QueryInterface(IID_PPV_ARGS(native.out())))) return;

    // Xbox uses layout 31 for the back buffer's presentation side of the
    // transition. On desktop that layout is expressed as PRESENT (COMMON).
    constexpr auto xbox_present = static_cast<D3D12_BARRIER_LAYOUT>(31);
    const auto is_present = [=](D3D12_BARRIER_LAYOUT layout, D3D12_BARRIER_SYNC sync,
                               D3D12_BARRIER_ACCESS access) {
        return layout == xbox_present && sync == D3D12_BARRIER_SYNC_NONE &&
               access == D3D12_BARRIER_ACCESS_NO_ACCESS;
    };

    std::vector<D3D12_BARRIER_GROUP> translated;
    std::vector<std::vector<D3D12_TEXTURE_BARRIER>> textures;
    for (UINT i = 0; i < group_count; ++i) {
        const auto& group = groups[i];
        if (group.Type != D3D12_BARRIER_TYPE_TEXTURE || !group.NumBarriers || !group.pTextureBarriers) continue;
        const auto* first = group.pTextureBarriers;
        const auto* last = first + group.NumBarriers;
        const auto has_present = [&](const D3D12_TEXTURE_BARRIER& b) {
            return is_present(b.LayoutBefore, b.SyncBefore, b.AccessBefore) ||
                   is_present(b.LayoutAfter, b.SyncAfter, b.AccessAfter);
        };
        if (std::none_of(first, last, has_present)) continue;
        if (translated.empty()) {
            translated.assign(groups, groups + group_count);
            textures.resize(group_count);
        }
        auto& barriers = textures[i];
        barriers.assign(first, last);
        for (auto& barrier : barriers) {
            if (is_present(barrier.LayoutBefore, barrier.SyncBefore, barrier.AccessBefore))
                barrier.LayoutBefore = D3D12_BARRIER_LAYOUT_PRESENT;
            if (is_present(barrier.LayoutAfter, barrier.SyncAfter, barrier.AccessAfter))
                barrier.LayoutAfter = D3D12_BARRIER_LAYOUT_PRESENT;
        }
        translated[i].pTextureBarriers = barriers.data();
    }
    native.get()->Barrier(group_count, translated.empty() ? groups : translated.data());
#else
    (void)self;
#endif
}

// These Xbox GPU operations still need host implementations. In particular,
// forwarding Xbox Wait64BitValueX (74) to desktop slot 74 invokes an RTAS copy.
template <std::size_t N>
inline void WINAPI list_xbox_only_stub(CommandListProxy*, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                       uintptr_t a3 = 0, uintptr_t a4 = 0) {
    constexpr const char* names[]{
        "FlushPipelineX", "OMSetDepthBoundsX", "Write32BitValueBottomOfPipeX",
        "Write64BitValueBottomOfPipeX", "Wait32BitValueX", "Wait64BitValueX",
        "SetPixelShaderDepthForceZOrderX", "ExecuteIndirectBundleX",
        "SetupOrderedAppendCounterX", "WriteGDSX", "ReadGDSX",
    };
    static_assert(N >= 69 && N <= 79 && N != 70);
    static std::atomic<unsigned> calls{0};
    if (calls.fetch_add(1, std::memory_order_relaxed) < 4) {
        xbgtasix::logf("[d3d12_xs] 槽%zu %s a1=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx -> 拦下不转桌面",
                       N, names[N - 69], static_cast<unsigned long long>(a1),
                       static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
                       static_cast<unsigned long long>(a4));
    }
}

inline Slot command_list_slot(std::size_t n, bool xbox) {
    if (n == 0) return reinterpret_cast<Slot>(&list_query_interface);
    if (n == 1) return reinterpret_cast<Slot>(&list_add_ref);
    if (n == 2) return reinterpret_cast<Slot>(&list_release);
    if (n == 9) return reinterpret_cast<Slot>(&list_close);
    if (n == 10) return reinterpret_cast<Slot>(&list_reset);
    if (n == 15) return reinterpret_cast<Slot>(&list_copy_buffer_region);
#if defined(XBGTASIX_SHADER_BRIDGE)
    if (xbox && n == 11) return reinterpret_cast<Slot>(&list_clear_state_stream);
    if (xbox && n == 12) return reinterpret_cast<Slot>(&list_draw_stream);
    if (xbox && n == 13) return reinterpret_cast<Slot>(&list_draw_indexed_stream);
    if (xbox && n == 14) return reinterpret_cast<Slot>(&list_dispatch_stream);
    if (xbox && n == 20) return reinterpret_cast<Slot>(&list_topology_stream);
    if (xbox && n == 25) return reinterpret_cast<Slot>(&list_set_pipeline_stream);
    if (xbox && n == 37) return reinterpret_cast<Slot>(&list_root_constant<true>);
    if (xbox && n == 38) return reinterpret_cast<Slot>(&list_root_constant<false>);
    if (xbox && n == 39) return reinterpret_cast<Slot>(&list_root_constants<true>);
    if (xbox && n == 40) return reinterpret_cast<Slot>(&list_root_constants<false>);
    if (xbox && n == 41) return reinterpret_cast<Slot>(&list_root_view<true, ListRootValue::Kind::Cbv>);
    if (xbox && n == 42) return reinterpret_cast<Slot>(&list_root_view<false, ListRootValue::Kind::Cbv>);
    if (xbox && n == 43) return reinterpret_cast<Slot>(&list_root_view<true, ListRootValue::Kind::Srv>);
    if (xbox && n == 45) return reinterpret_cast<Slot>(&list_root_view<true, ListRootValue::Kind::Uav>);
    if (xbox && n == 46) return reinterpret_cast<Slot>(&list_root_view<false, ListRootValue::Kind::Uav>);
    if (xbox && n == 51) return reinterpret_cast<Slot>(&list_clear_dsv);
    if (xbox && n == 53) return reinterpret_cast<Slot>(&list_clear_uav_uint);
    if (xbox && n == 54) return reinterpret_cast<Slot>(&list_clear_uav_float);
    if (xbox && n == 61) return reinterpret_cast<Slot>(&list_execute_indirect_stream);
#endif
    if (xbox && n == 44) return reinterpret_cast<Slot>(&list_set_graphics_root_srv);
    if (n == (xbox ? 32 : 28)) return reinterpret_cast<Slot>(&list_set_descriptor_heaps);
    if (n == (xbox ? 33 : 29)) return reinterpret_cast<Slot>(&list_set_compute_root_signature);
    if (n == (xbox ? 34 : 30)) return reinterpret_cast<Slot>(&list_set_graphics_root_signature);
    if (n == (xbox ? 35 : 31)) return reinterpret_cast<Slot>(&list_set_compute_root_descriptor_table);
    if (n == (xbox ? 36 : 32)) return reinterpret_cast<Slot>(&list_set_graphics_root_descriptor_table);
    if (n == 46) return reinterpret_cast<Slot>(&list_om_set_render_targets);
    if (n == 47) return xbox ? reinterpret_cast<Slot>(&list_set_index_buffer)
                            : reinterpret_cast<Slot>(&list_clear_dsv);
    // Xbox slot 52 is ClearRenderTargetView. Desktop slot 52 is BeginQuery.
    if (n == 48) return xbox ? reinterpret_cast<Slot>(&list_vertex_buffers_or_clear_rtv)
                            : reinterpret_cast<Slot>(&list_clear_rtv);
    if (xbox && n == 52) return reinterpret_cast<Slot>(&list_clear_rtv);
    if (n == 49) return reinterpret_cast<Slot>(&list_clear_uav_uint);
    // game+0x333311 binds RTVs in the Xbox ABI; the desktop slot is a UAV clear.
    if (n == 50) return xbox ? reinterpret_cast<Slot>(&list_om_set_render_targets)
                            : reinterpret_cast<Slot>(&list_clear_uav_float);
    if (!xbox) return nullptr;
    if (n == 69) return reinterpret_cast<Slot>(&list_xbox_only_stub<69>);
    // game+0x33390 passes the two bounds in XMM1 and XMM2 to this slot.
    if (n == 70) return reinterpret_cast<Slot>(&list_set_depth_bounds);
    if (n == 71) return reinterpret_cast<Slot>(&list_xbox_only_stub<71>);
    if (n == 72) return reinterpret_cast<Slot>(&list_xbox_only_stub<72>);
    if (n == 73) return reinterpret_cast<Slot>(&list_xbox_only_stub<73>);
    if (n == 74) return reinterpret_cast<Slot>(&list_xbox_only_stub<74>);
    if (n == 75) return reinterpret_cast<Slot>(&list_xbox_only_stub<75>);
    if (n == 76) return reinterpret_cast<Slot>(&list_xbox_only_stub<76>);
    if (n == 77) return reinterpret_cast<Slot>(&list_xbox_only_stub<77>);
    if (n == 78) return reinterpret_cast<Slot>(&list_xbox_only_stub<78>);
    if (n == 79) return reinterpret_cast<Slot>(&list_xbox_only_stub<79>);
    if (n == 139) return reinterpret_cast<Slot>(&list_reset_x);
    if (n == 146) return reinterpret_cast<Slot>(&list_barrier7);
    if (n == 131) return reinterpret_cast<Slot>(&list_slot_131);
    if (n == 132) return reinterpret_cast<Slot>(&list_slot_132);
    return nullptr;
}

template <std::size_t... N>
std::array<Slot, sizeof...(N)> make_command_list_vtable(bool xbox, std::index_sequence<N...>) {
    // 高位槽不转发（PC vtable 没有），低位按 C 透传
    std::array<Slot, sizeof...(N)> v{
        ((N < 80) ? reinterpret_cast<Slot>(&forward_list_slot<N>)
                  : reinterpret_cast<Slot>(&list_extension_stub<N>))...};
    ((v[N] = command_list_slot(N, xbox) ? command_list_slot(N, xbox) : v[N]), ...);
    return v;
}

inline const std::array<Slot, kCommandListSlots>& command_list_vtable(bool xbox = true) {
    static const auto xbox_vtable = make_command_list_vtable(true,
        std::make_index_sequence<kCommandListSlots>{});
    static const auto desktop_vtable = make_command_list_vtable(false,
        std::make_index_sequence<kCommandListSlots>{});
    return xbox ? xbox_vtable : desktop_vtable;
}

inline void* wrap_command_list(ID3D12GraphicsCommandList* owned_pc_ref, bool xbox = true,
                               DeviceProxy* owner = nullptr, ID3D12CommandAllocator* allocator = nullptr) {
    auto* proxy = new (std::nothrow) CommandListProxy{{command_list_vtable(xbox).data()}, owned_pc_ref};
    if (proxy) {
        proxy->owner = owner;
#if defined(XBGTASIX_SHADER_BRIDGE)
        proxy->allocator = allocator;
#else
        (void)allocator;
#endif
        if (owner) add_ref(owner);
        diag::label_gpu_object(owned_pc_ref, L"game list");
    } else {
        owned_pc_ref->Release();
    }
    return proxy;
}

inline bool is_command_list_proxy(ID3D12CommandList* list) {
    if (!list) return false;
    const Slot* vtable = nullptr;
    std::memcpy(&vtable, list, sizeof(vtable));
    return vtable == command_list_vtable(true).data() || vtable == command_list_vtable(false).data();
}

inline ID3D12CommandList* unwrap_command_list(ID3D12CommandList* list) {
    if (!is_command_list_proxy(list)) return list;
    auto* proxy = reinterpret_cast<CommandListProxy*>(list);
    return static_cast<ID3D12CommandList*>(proxy->pc);
}

inline constexpr std::size_t kCommandQueueSlots = 64;
