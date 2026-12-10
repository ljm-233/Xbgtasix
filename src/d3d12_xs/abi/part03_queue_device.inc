struct CommandQueueProxy;

inline ULONG WINAPI queue_add_ref(CommandQueueProxy* self);
inline ULONG WINAPI queue_release(CommandQueueProxy* self);
inline HRESULT WINAPI queue_query_interface(CommandQueueProxy* self, REFIID iid, void** out);
inline void WINAPI queue_execute(CommandQueueProxy* self, UINT count,
                                 ID3D12CommandList* const* lists);

struct CommandQueueProxy {
    const Slot* vtable;
    ID3D12CommandQueue* pc;
    std::atomic<ULONG> refs{1};
    std::mutex present_mutex{};
    std::unique_ptr<PresentState> presentation{};
    std::mutex page_mapping_mutex{};
    PresentCom<ID3D12Fence> page_mapping_fence{};
    UINT64 page_mapping_value = 0;
};
static_assert(offsetof(CommandQueueProxy, vtable) == 0);

template <std::size_t N>
uintptr_t WINAPI forward_queue_slot(CommandQueueProxy* self, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                     uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0,
                                     uintptr_t a6 = 0, uintptr_t a7 = 0, uintptr_t a8 = 0,
                                     uintptr_t a9 = 0) {
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const Slot* pc_vtable;
    std::memcpy(&pc_vtable, self->pc, sizeof(pc_vtable));
    return reinterpret_cast<Fn>(pc_vtable[N])(self->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

inline ULONG WINAPI queue_add_ref(CommandQueueProxy* self) {
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline ULONG WINAPI queue_release(CommandQueueProxy* self) {
    const ULONG refs = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) {
        auto* pc = self->pc;
        delete self;
        pc->Release();
    }
    return refs;
}

inline HRESULT WINAPI queue_query_interface(CommandQueueProxy* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12Object) ||
        iid == __uuidof(ID3D12DeviceChild) || iid == __uuidof(ID3D12CommandQueue)) {
        *out = self;
        queue_add_ref(self);
        return S_OK;
    }
    void* native = nullptr;
    const HRESULT hr = self->pc->QueryInterface(iid, &native);
    if (SUCCEEDED(hr) && native) {
        static_cast<IUnknown*>(native)->Release();
        *out = self;
        queue_add_ref(self);
        return S_OK;
    }
    return hr;
}

inline void WINAPI queue_execute(CommandQueueProxy* self, UINT count,
                                 ID3D12CommandList* const* lists) {
    if (!lists && count != 0) return;
    std::array<ID3D12CommandList*, 64> local{};
    std::unique_ptr<ID3D12CommandList*[]> heap;
    ID3D12CommandList** native_lists = local.data();
    if (count > local.size()) {
        heap.reset(new (std::nothrow) ID3D12CommandList*[count]);
        if (!heap) return;
        native_lists = heap.get();
    }
    for (UINT i = 0; i < count; ++i) native_lists[i] = unwrap_command_list(lists[i]);
    xbgtasix::logf("[d3d12_xs] Xbox command queue ExecuteCommandLists count=%u", count);
    if (diag::dred_enabled()) {
        static std::atomic<unsigned> submissions{0};
        const unsigned serial = submissions.fetch_add(1, std::memory_order_relaxed) + 1;
        if (serial <= 192) {
            for (UINT i = 0; i < count; ++i) {
                xbgtasix::logf("[d3d12_xs] DRED submit=%u queue=%p list=%p", serial,
                               static_cast<void*>(self->pc), static_cast<void*>(native_lists[i]));
            }
        }
    }
    self->pc->ExecuteCommandLists(count, native_lists);
#if defined(XBGTASIX_SHADER_BRIDGE)
    if (diag::readback_enabled() && self->pc->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        const auto sample_for = [](ID3D12CommandList* list) -> ListRenderSample* {
            if (!is_command_list_proxy(list)) return nullptr;
            auto* sample = reinterpret_cast<CommandListProxy*>(list)->render_sample.get();
            return sample && !sample->reported ? sample : nullptr;
        };
        if (count && std::any_of(lists, lists + count, sample_for)) {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            Microsoft::WRL::ComPtr<ID3D12Fence> fence;
            if (SUCCEEDED(self->pc->GetDevice(IID_PPV_ARGS(&device))) &&
                SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
                SUCCEEDED(self->pc->Signal(fence.Get(), 1)) &&
                SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)) && fence->GetCompletedValue() == 1) {
                for (UINT i = 0; i < count; ++i) {
                    if (auto* sample = sample_for(lists[i])) {
                        sample->stats.report(sample->target.source_slot, sample->serial, sample->topology);
                        if (sample->pixels_recorded) {
                            sample->pixels.report(sample->target.source_slot == 133 ? "slot133 draw" : "slot127 draw",
                                                  sample->serial);
                        }
                        sample->reported = true;
                    }
                }
            }
        }
    }
#endif
}

inline HRESULT WINAPI queue_signal_x(CommandQueueProxy* self, ID3D12Fence* fence, UINT64 value) {
    // Desktop callers use slot 14. Xbox uses that slot for an 8-bit marker
    // opcode, which the desktop queue does not interpret as a fence.
    if (reinterpret_cast<UINT_PTR>(fence) <= UINT8_MAX) return E_INVALIDARG;
    return self->pc->Signal(unwrap_fence(fence), value);
}

inline HRESULT WINAPI queue_wait_x(CommandQueueProxy* self, ID3D12Fence* fence, UINT64 value) {
    // Slot 15 is the desktop Wait alias and the Xbox timing marker.
    if (reinterpret_cast<UINT_PTR>(fence) <= UINT8_MAX) return E_INVALIDARG;
    return self->pc->Wait(unwrap_fence(fence), value);
}

template <bool FullLayout>
inline HRESULT present_one_plane(CommandQueueProxy* self, UINT plane_count,
                                 const void* planes, const void* params) {
    if (plane_count > 1) return E_NOTIMPL;
    UINT sync_interval = 1;
    if (params) {
        if constexpr (!FullLayout) {
            return E_NOTIMPL;
        } else {
            PresentParameters present{};
            std::memcpy(&present, params, sizeof(present));
            constexpr UINT immediate = 1;
            if (present.immediate_threshold != 0 || present.view_count > 1 ||
                present.extension_count || (present.flags & ~immediate)) return E_NOTIMPL;
            if (present.flags & immediate) sync_interval = 0;
            // 记下 flags 与推导出的 sync_interval：48 presents/s 究竟是
            // "渲染吞吐" 还是 "vsync 量化（240/5）"，取决于游戏有没有传 IMMEDIATE。
            // 这条日志是零风险的判定依据，别再靠猜。
            static std::atomic<int> flag_budget{0};
            if (flag_budget.fetch_add(1, std::memory_order_relaxed) < 3) {
                xbgtasix::logf("[d3d12_xs] PresentX 参数 flags=0x%x immediate_threshold=%g "
                               "view_count=%u -> sync_interval=%u",
                               present.flags, static_cast<double>(present.immediate_threshold),
                               present.view_count, sync_interval);
            }
        }
    }
    std::lock_guard lock(self->present_mutex);
    if (plane_count == 0) {
        self->presentation.reset();
        return S_OK;
    }
    if (!planes) return E_INVALIDARG;
    PresentPlane input{};
    if constexpr (FullLayout) std::memcpy(&input, planes, sizeof(input));
    else std::memcpy(&input.header, planes, sizeof(input.header));
    const auto& plane = input.header;
    if (plane.resource_count > 1) return E_NOTIMPL;
    if (plane.resource_count == 0 || !plane.resources || !*plane.resources) return E_INVALIDARG;
    if (self->pc->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return E_NOTIMPL;

    auto* source = *plane.resources;
    const auto desc = source->GetDesc();
    if (!supported_present_texture(desc)) return E_NOTIMPL;
    if constexpr (FullLayout) {
        if (!is_full_surface(input, desc)) return E_NOTIMPL;
    }
    PresentCom<ID3D12Device> queue_device;
    HRESULT hr = self->pc->GetDevice(IID_PPV_ARGS(queue_device.out()));
    if (FAILED(hr)) return hr;
    PresentCom<ID3D12Device> source_device;
    hr = source->GetDevice(IID_PPV_ARGS(source_device.out()));
    if (FAILED(hr)) return hr;
    // 放宽：不再要求"源资源与队列必须是同一个桌面设备对象"。
    // 依据：t41（主机 PresentX 的契约测试）在**两个独立桌面设备**上分别建队列与源纹理，
    // 仍要求 PresentX 成功；而真实游戏只会用自己那一个设备，放宽不影响它。
    // 若底层复制真的不兼容，会由 present 内部的 Copy 返回值报出来。
    if (source_device.get() != queue_device.get()) {
        static std::atomic<int> warn{0};
        if (warn.fetch_add(1, std::memory_order_relaxed) < 4) {
            xbgtasix::logf("[d3d12_xs] PresentX 源资源与队列不在同一设备（%p vs %p），按主机语义继续尝试",
                           static_cast<void*>(source_device.get()),
                           static_cast<void*>(queue_device.get()));
        }
    }

    HWND replacement = nullptr;
    if (self->presentation) {
        hr = self->presentation->present(self->pc, source, desc, sync_interval);
        if (hr != HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)) return hr;
        replacement = find_visible_game_window();
        if (!replacement) return hr;
        xbgtasix::logf("[d3d12_xs] present 诊断：目标窗口失效，尝试改绑游戏窗口 hwnd=%p",
                       static_cast<void*>(replacement));
    }

    std::unique_ptr<PresentState> candidate(new (std::nothrow) PresentState);
    if (!candidate) return E_OUTOFMEMORY;
    hr = candidate->initialize(self->pc, queue_device.get(), desc, replacement);
    if (FAILED(hr)) return hr;
    self->presentation = std::move(candidate);
    return self->presentation->present(self->pc, source, desc, sync_interval);
}

template <unsigned N>
inline HRESULT WINAPI queue_present_x(CommandQueueProxy* self, UINT plane_count,
                                      const void* planes, const void* params) {
    // 先把"谁调的、原始参数"记下来，再进 present_one_plane ——
    // 否则内部一崩，就没有任何线索了（上一次就是这么丢的）。
    {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) -
                  reinterpret_cast<unsigned long long>(mod);
        }
        static std::atomic<int> budget{8};
        if (budget.fetch_sub(1) > 0) {
            xbgtasix::logf("[d3d12_xs] 队列槽%u PresentX 调用方=+0x%llX planes=%u ptr=%p params=%p",
                           N, rva, plane_count, planes, params);
        }
    }
    const HRESULT hr = present_one_plane<N == 32>(self, plane_count, planes, params);
    diag::report_device_loss(self->pc, hr);
    static std::atomic<unsigned> calls{0};
    const unsigned call = calls.fetch_add(1, std::memory_order_relaxed);
    if (call < 8 || hr != S_OK)
        xbgtasix::logf("[d3d12_xs] queue slot %u PresentX planes=%u params=%p hr=0x%08lx",
                       N, plane_count, params, static_cast<unsigned long>(hr));
    return hr;
}

inline void WINAPI queue_execute_x(CommandQueueProxy* self, UINT count,
                                   ID3D12CommandList* const* lists, UINT64, UINT) {
    // The Xbox token and buffer-chaining flags describe the title's frame
    // pipeline and native command buffers. The desktop batch preserves list order.
    queue_execute(self, count, lists);
}

inline HRESULT WINAPI queue_copy_page_mappings(CommandQueueProxy* self, UINT count,
                                                const PageMappingBatch* batches, UINT64 pool,
                                                UINT pool_pages, UINT flags) {
    constexpr UINT no_hazard = 1;
    if (!count) return S_OK;
    if (!batches) return E_INVALIDARG;
    if (flags & ~no_hazard) return E_NOTIMPL;
    using Apply = HRESULT (WINAPI*)(UINT, const PageMappingBatch*, UINT64, UINT);
    const auto xmem = GetModuleHandleW(L"xmem.dll");
    const auto apply = xmem ? reinterpret_cast<Apply>(GetProcAddress(xmem, "XMemApplyGpuPageMappings"))
                            : nullptr;
    if (!apply) return E_NOTIMPL;

    std::lock_guard lock(self->page_mapping_mutex);
    if (!(flags & no_hazard)) {
        // The Xbox operation is ordered with earlier work on this queue.
        if (!self->page_mapping_fence.get()) {
            PresentCom<ID3D12Device> device;
            HRESULT hr = self->pc->GetDevice(IID_PPV_ARGS(device.out()));
            if (FAILED(hr)) return hr;
            hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(self->page_mapping_fence.out()));
            if (FAILED(hr)) return hr;
        }
        const UINT64 value = ++self->page_mapping_value;
        HRESULT hr = self->pc->Signal(self->page_mapping_fence.get(), value);
        if (FAILED(hr)) return hr;
        hr = self->page_mapping_fence->SetEventOnCompletion(value, nullptr);
        if (FAILED(hr)) return hr;
        if (self->page_mapping_fence->GetCompletedValue() == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    }
    const HRESULT hr = apply(count, batches, pool, pool_pages);
    static std::atomic<unsigned> calls{0};
    if (calls.fetch_add(1, std::memory_order_relaxed) < 8 || FAILED(hr)) {
        xbgtasix::logf("[d3d12_xs] queue slot 31 CopyPageMappingsBatchX count=%u pool=0x%llx "
                       "pages=%u flags=0x%x hr=0x%08lx",
                       count, static_cast<unsigned long long>(pool), pool_pages, flags,
                       static_cast<unsigned long>(hr));
    }
    return hr;
}

inline HRESULT WINAPI queue_timestamp_frequency_x(CommandQueueProxy* self, UINT64* frequency) {
    if (!frequency) return E_POINTER;
    return self->pc->GetTimestampFrequency(frequency);
}

inline HRESULT WINAPI queue_clock_calibration_x(CommandQueueProxy* self, UINT64* gpu, UINT64* cpu) {
    if (!gpu || !cpu) return E_POINTER;
    return self->pc->GetClockCalibration(gpu, cpu);
}

inline D3D12_COMMAND_QUEUE_DESC* WINAPI queue_get_desc_x(CommandQueueProxy* self,
                                                          D3D12_COMMAND_QUEUE_DESC* out) {
    *out = self->pc->GetDesc();
    return out;
}

inline Slot command_queue_slot(std::size_t n) {
    if (n == 0) return reinterpret_cast<Slot>(&queue_query_interface);
    if (n == 1) return reinterpret_cast<Slot>(&queue_add_ref);
    if (n == 2) return reinterpret_cast<Slot>(&queue_release);
    if (n == 10) return reinterpret_cast<Slot>(&queue_execute);
    // Xbox inserts two marker methods before Signal. Desktop slot 16 writes a
    // timestamp frequency through its second argument, which here is a fence.
    if (n == 14 || n == 16) return reinterpret_cast<Slot>(&queue_signal_x);
    if (n == 15 || n == 17) return reinterpret_cast<Slot>(&queue_wait_x);
    // Xbox moves the timestamp methods and GetDesc by two slots. The
    // desktop GetDesc writes 16 bytes, while Xbox slot 18 expects only UINT64.
    if (n == 18) return reinterpret_cast<Slot>(&queue_timestamp_frequency_x);
    if (n == 19) return reinterpret_cast<Slot>(&queue_clock_calibration_x);
    if (n == 20) return reinterpret_cast<Slot>(&queue_get_desc_x);
    if (n == 30) return reinterpret_cast<Slot>(&queue_present_x<30>);
    if (n == 31) return reinterpret_cast<Slot>(&queue_copy_page_mappings);
    if (n == 32) return reinterpret_cast<Slot>(&queue_present_x<32>);
    // game+0x24821DD passes count, a list array, frame token and flags at slot 35.
    if (n == 35) return reinterpret_cast<Slot>(&queue_execute_x);
    return nullptr;
}

template <std::size_t... N>
std::array<Slot, sizeof...(N)> make_command_queue_vtable(std::index_sequence<N...>) {
    std::array<Slot, sizeof...(N)> v{reinterpret_cast<Slot>(&forward_queue_slot<N>)...};
    ((v[N] = command_queue_slot(N) ? command_queue_slot(N) : v[N]), ...);
    return v;
}

inline const std::array<Slot, kCommandQueueSlots>& command_queue_vtable() {
    static const auto vtable = make_command_queue_vtable(
        std::make_index_sequence<kCommandQueueSlots>{});
    return vtable;
}

inline void* wrap_command_queue(ID3D12CommandQueue* owned_pc_ref) {
    auto* proxy = new (std::nothrow) CommandQueueProxy{command_queue_vtable().data(), owned_pc_ref};
    if (proxy) diag::label_gpu_object(owned_pc_ref, L"game queue");
    if (!proxy) owned_pc_ref->Release();
    return proxy;
}

inline HRESULT WINAPI create_command_list_x(DeviceProxy* self, const void* desc,
    ID3D12CommandAllocator* allocator, ID3D12PipelineState* initial_pso,
    const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !allocator || !iid) return E_INVALIDARG;
    ObservedCommandListDesc args{};
    std::memcpy(&args, desc, sizeof(args));
    const bool xbox_list = is_xbox_command_list_iid(*iid);
    const bool desktop_list = *iid == __uuidof(ID3D12GraphicsCommandList);
    if (!xbox_list && !desktop_list) {
        xbgtasix::logf("[d3d12_xs] Xbox slot 73 -> unrecognized command-list IID (E_NOINTERFACE)");
        return E_NOINTERFACE;
    }
    xbgtasix::logf("[d3d12_xs] Xbox slot 73 CreateCommandListX desc=%08x/%08x/%08x/%08x "
                   "initialPSO=%s requestedABI=%s", args.type, args.unknown_04, args.node_mask,
                   args.unknown_0c, initial_pso ? "present" : "null", xbox_list ? "Xbox" : "desktop");
    if ((args.type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
         args.type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
         args.type != D3D12_COMMAND_LIST_TYPE_COPY) || args.node_mask == 0) {
        return E_INVALIDARG;
    }
    if (args.unknown_04 != 2 || args.unknown_0c != 0) {
        xbgtasix::logf("[d3d12_xs] Xbox slot 73 preserving unmodeled descriptor words "
                       "word1=0x%x word3=0x%x", args.unknown_04, args.unknown_0c);
    }
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    const UINT pc_node_mask = pc->GetNodeCount() == 1 ? 0 : args.node_mask;
    void* pc_list = nullptr;
    const HRESULT hr = pc->CreateCommandList(pc_node_mask,
        static_cast<D3D12_COMMAND_LIST_TYPE>(args.type), unwrap_list_allocator(allocator), initial_pso,
        __uuidof(ID3D12GraphicsCommandList), &pc_list);
    xbgtasix::logf("[d3d12_xs] Xbox slot 73 -> desktop CreateCommandList nodeMask=0x%x->0x%x "
                   "hr=0x%08lx", args.node_mask, pc_node_mask,
                   static_cast<unsigned long>(hr));
    if (FAILED(hr) || !pc_list) return FAILED(hr) ? hr : E_FAIL;
    // The title also requests the desktop IID for Xbox lists with implicit
    // buffer chaining. It uses slot 139 to reset those lists after Close.
    constexpr UINT enable_ib_chaining = 0x4;
    const bool xbox_abi = xbox_list || (args.unknown_04 & enable_ib_chaining);
    *out = wrap_command_list(static_cast<ID3D12GraphicsCommandList*>(pc_list), xbox_abi, self, allocator);
    return *out ? hr : E_OUTOFMEMORY;
}

// Slots whose ABI is shared pass through to the real device. A tail jump means
// we replace only "this" and preserve all other registers, stack arguments and
// return values. These leaf thunks have no stack frame or generated code pages.
// A slot with a differing signature must get its own adapter instead.
// 槽位转发：**不用裸汇编**。
//
// 原来这里是 `__attribute__((naked))` 的 asm 跳板（改 this 后 jmp pc->vtable[N]），
// 实测它在真实调用下会崩（t41 在 D3D12Core 内 AV），而同样语义的 C 版本正常。
// 原因大概是内联汇编在 MinGW 下与 SEH/unwind 或寄存器分配冲突；不值得深究，
// 直接换成"固定参数个数的 C 透传"：x64 下 this 走 rcx，前 4 个整数参数走
// rcx/rdx/r8/r9，其余在栈上 —— C 函数按同样规则收下再原样传出去即可。
// 已知边界：浮点参数会丢（设备方法基本没有）；参数超过 9 个会丢尾部（D3D12 里没有）。
inline void* wrap_host_object(IUnknown* pc, const char* kind);   // 定义在下方

inline HRESULT WINAPI create_shared_handle_x(DeviceProxy* self, ID3D12DeviceChild* object,
                                               const SECURITY_ATTRIBUTES* attributes, DWORD access,
                                               LPCWSTR name, HANDLE* handle) {
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    if (auto* fence = as_fence_proxy(object)) object = fence->pc;
    return pc->CreateSharedHandle(object, attributes, access, name, handle);
}

inline HRESULT WINAPI open_shared_handle_x(DeviceProxy* self, HANDLE handle, REFIID iid, void** out) {
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    if (iid != __uuidof(ID3D12Fence) && iid != __uuidof(ID3D12Fence1))
        return pc->OpenSharedHandle(handle, iid, out);
    if (!out) return E_POINTER;
    *out = nullptr;
    ID3D12Fence1* fence = nullptr;
    const HRESULT hr = pc->OpenSharedHandle(handle, __uuidof(ID3D12Fence1), reinterpret_cast<void**>(&fence));
    if (FAILED(hr) || !fence) return hr;
    *out = wrap_fence(fence, reinterpret_cast<IUnknown*>(self), fence->GetCreationFlags());
    return *out ? hr : E_OUTOFMEMORY;
}

// Keep the native fence behind a guest ABI object. Queue and shared-handle
// calls unwrap it before entering the driver, which checks vtable identity.
inline HRESULT WINAPI create_fence_x(DeviceProxy* self, UINT64 initial_value, UINT flags,
                                     const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!riid) return E_POINTER;
    ID3D12Fence* fence = nullptr;
    const auto translated_flags = static_cast<D3D12_FENCE_FLAGS>(flags);
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateFence(
        initial_value, translated_flags, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    if (FAILED(hr) || !fence) return hr;
    auto* proxy = wrap_fence(fence, reinterpret_cast<IUnknown*>(self), translated_flags);
    if (!proxy) return E_OUTOFMEMORY;
    const HRESULT result = FenceProxy::query_interface(proxy, *riid, ppv);
    FenceProxy::release(proxy);
    if (FAILED(result)) return result;
    static int seen = 0;
    if (seen++ < 8) {
        xbgtasix::logf("[d3d12_xs] 槽36 CreateFence initial=0x%llx flags=0x%x -> 主机代理 %p",
                       static_cast<unsigned long long>(initial_value), flags, *ppv);
    }
    return hr;
}

inline void* wrap_host_object(IUnknown* pc, const char* kind);   // 定义在下方

// 命令分配器（ID3D12CommandAllocator）的裸对象会被游戏按主机布局访问槽 9 → 读到 0。
// 已用符号表钉死：崩在 `call *0x48(%rax)` 的对象，其 vtable = d3d12core.dll 的
// .data+0x4560 = **d3d12_command_allocator_vtbl**（9 项）。
// 主机槽号与桌面槽号并不一致（把主机槽 5 当桌面 CreateCommandAllocator 接会退到 2933 行），
// 所以这里不认槽号，只认**产物的 vtable**：转发回来后扫候选出参，谁是这个类型就换成主机代理。
inline void* d3d12core_base_cached() {
    static void* base = []() {
        HMODULE m = GetModuleHandleW(L"d3d12core.dll");
        return reinterpret_cast<void*>(m);
    }();
    return base;
}

inline bool ptr_is_writable(const void* p) {
    MEMORY_BASIC_INFORMATION m{};
    if (!p || VirtualQuery(p, &m, sizeof(m)) != sizeof(m)) return false;
    if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
    return m.Protect != PAGE_READONLY;
}

inline void wrap_allocator_out_params(uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
    void* base = d3d12core_base_cached();
    if (!base) return;
    const auto target = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(base) + 0x5B0560);
    const uintptr_t cands[4] = {a2, a3, a4, a5};
    for (uintptr_t v : cands) {
        if (v < 0x10000 || v > 0x7FFFFFFFFFFFULL) continue;
        if (!ptr_is_writable(reinterpret_cast<void*>(v))) continue;
        void* obj = *reinterpret_cast<void**>(v);
        if (!obj) continue;
        MEMORY_BASIC_INFORMATION m{};
        if (VirtualQuery(obj, &m, sizeof(m)) != sizeof(m) || m.State != MEM_COMMIT) continue;
        if (!ptr_is_writable(obj)) continue;
        if (*reinterpret_cast<void**>(obj) != target) continue;
        void* wrapped = wrap_host_object(static_cast<IUnknown*>(obj), "CommandAllocator");
        if (!wrapped) continue;
        *reinterpret_cast<void**>(v) = wrapped;
        static int seen = 0;
        if (seen++ < 8) {
            xbgtasix::logf("[d3d12_xs] 命令分配器裸对象 %p -> 主机代理 %p（按 vtable 识别，不认槽号）",
                           obj, wrapped);
        }
    }
}

template <std::size_t N>
uintptr_t WINAPI forward_slot(void* self, uintptr_t a1 = 0, uintptr_t a2 = 0, uintptr_t a3 = 0,
                              uintptr_t a4 = 0, uintptr_t a5 = 0, uintptr_t a6 = 0,
                              uintptr_t a7 = 0, uintptr_t a8 = 0, uintptr_t a9 = 0) {
    auto* proxy = static_cast<DeviceProxy*>(self);
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const auto pc_vtable = *reinterpret_cast<void***>(proxy->pc);
    // ⚠️ 未定论的开放问题：静态反汇编显示"主机槽 = 桌面槽 + 4"（9 个点交叉验证：
    // 8=CreateCommandQueue/PC4、14=CreateDescriptorHeap/PC10、15=IncrementSize/PC11、
    // 19=UAV/PC15、20=RTV/PC16、21=DSV/PC17、25=AllocInfo/PC21、26=CustomHeap/PC22、
    // 36=CreateFence/PC32），但**实测按 -4 转发会让设备在更早处被移除**（0x887a0005），
    // 而同号转发能推进到 game+0x247AF2D。两者矛盾，暂按同号（能跑通的状态），
    // 待逐槽用 call-site RVA + 参数断言确认后再改。见 docs/host-vtable-offset.md。
    //
    // 2026-12-02 更新：第三方静态解剖（docs/analysis-crosscheck.md）给出了完整命名表，
    // 7=GetNodeCount/PC3、9=CreateCommandAllocator/PC5、15=IncrementSize/PC11、
    // 17=CBV/PC13、18=SRV/PC14、20=RTV/PC16、21=DSV/PC17、24=CopyDescriptorsSimple/PC20、
    // 25=AllocInfo/PC21、26=CustomHeapProperties/PC22、27=CommittedResource/PC23、
    // 36=Fence/PC32、39=QueryHeap/PC35、41=Signature/PC37 —— 全部 +4，规则确认。
    // 但早先"整体 -4"实测会让设备被移除，所以做成单变量开关，默认 0 保持基线。
    static const int dev_delta = []() {
        char b[16] = {0};
        const DWORD n = GetEnvironmentVariableA("XBGTASIX_DEV_SLOT_DELTA", b, sizeof(b));
        return n > 0 ? static_cast<int>(std::strtol(b, nullptr, 10)) : 0;
    }();
    const std::size_t pc_index =
        dev_delta == 0 ? N
                       : static_cast<std::size_t>(static_cast<long long>(N) + dev_delta);
    auto fn = reinterpret_cast<Fn>(pc_vtable[pc_index]);
    const uintptr_t ret = fn(proxy->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
    // 实验记录（别再踩）：把命令分配器换成代理会让启动直接死在 236 行
    // （game+0x2478B7B int3）——因为游戏随后把分配器交回 CreateCommandList/Reset，
    // 而 vkd3d 认的是它自己的对象，拿到代理就炸。要包代理必须先确认 vkd3d 不按类型强转。
    // if (getenv("XBGTASIX_WRAP_ALLOC")) wrap_allocator_out_params(a2, a3, a4, a5);
    return ret;
}

#include "../diag/slot_probe.h"

// 建视图 / 拷贝描述符：把游戏传进来的 arena 句柄翻译成 PC 堆里的真实地址。
//
// **注意：这些函数目前没有绑到任何槽位。**
// 原因是主机设备 vtable 的方法顺序与 PC 头文件不同（实测主机 14 = CreateDescriptorHeap、
// 48 = CreateCommandQueueX、73 = 命令列表创建），按 PC 索引硬套会把 A 方法当 B 方法调。
// 待用 XBGTASIX_SLOTPROBE=1 在真机上逐个确认主机槽位后再绑定。
// 实测：不翻译的话游戏一建视图就崩在 D3D12Core（AV）。
inline void log_view_handle(const char* what, D3D12_CPU_DESCRIPTOR_HANDLE given,
                            D3D12_CPU_DESCRIPTOR_HANDLE mapped) {
    static std::atomic<int> budget{40};
    if (budget.fetch_sub(1) > 0) {
        xbgtasix::logf("[d3d12_xs] 视图创建诊断 %s: 传入=%p 翻译后=%p", what,
                       reinterpret_cast<void*>(given.ptr), reinterpret_cast<void*>(mapped.ptr));
    }
}

inline HRESULT WINAPI create_pipeline_stream_x(DeviceProxy* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC* desc, const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
#if defined(XBGTASIX_SHADER_BRIDGE)
    if (!iid) return E_INVALIDARG;
    if (cfg::get().pso86) {
        const auto readable = [](const void* ptr, SIZE_T length) {
            return ptr && host_readable_span(reinterpret_cast<UINT64>(ptr), length, nullptr) == length;
        };
        try {
            return detail::create_stream_pipeline(static_cast<ID3D12Device*>(self->pc),
                                                  self->stream_roots, desc, *iid, out, readable);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }
#else
    (void)self;
    (void)desc;
    (void)iid;
#endif
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) xbgtasix::logf("[d3d12_xs] slot 86 shader translation is unavailable");
    return E_NOTIMPL;
}

inline void WINAPI create_cbv(DeviceProxy* self, const D3D12_CONSTANT_BUFFER_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    const auto mapped = translate_cpu(h);
    if (!mapped.ptr) return;
    log_view_handle("CBV", h, mapped);
    if (!d || !d->BufferLocation || !d->SizeInBytes) {
        pc->CreateConstantBufferView(nullptr, mapped);
        return;
    }

    constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    constexpr UINT max_bytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
    if (cfg::get().cbv_snapshot && d->SizeInBytes <= max_bytes && d->BufferLocation % alignment != 0) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC snapshot{};
        if (SUCCEEDED(self->constant_snapshots.copy(pc, d->BufferLocation, d->SizeInBytes, snapshot))) {
            pc->CreateConstantBufferView(&snapshot, mapped);
            return;
        }
    }
    if (d->SizeInBytes > max_bytes || d->BufferLocation % alignment != 0) {
        xbgtasix::logf("[d3d12_xs] Invalid Xbox CBV address or size: gpu=0x%llx bytes=%u",
                       static_cast<unsigned long long>(d->BufferLocation), d->SizeInBytes);
        pc->CreateConstantBufferView(nullptr, mapped);
        return;
    }

    auto desc = *d;
    desc.SizeInBytes = (desc.SizeInBytes + alignment - 1) & ~(alignment - 1);
    HRESULT hr = self->guest_buffers.translate_read(pc, desc.BufferLocation, desc.SizeInBytes);
    if (hr == S_FALSE && desc.SizeInBytes != d->SizeInBytes) {
        // Xbox may describe a sub-256-byte constant buffer in committed title memory
        // before exposing that allocation through a resource object.
        hr = self->guest_buffers.translate_committed_read(pc, desc.BufferLocation, desc.SizeInBytes);
    }
    if (FAILED(hr)) {
        xbgtasix::logf("[d3d12_xs] Xbox CBV backing unavailable: gpu=0x%llx bytes=%u hr=0x%08lx",
                       static_cast<unsigned long long>(d->BufferLocation), d->SizeInBytes,
                       static_cast<unsigned long>(hr));
        pc->CreateConstantBufferView(nullptr, mapped);
        return;
    }
    pc->CreateConstantBufferView(&desc, mapped);
}
inline void WINAPI create_srv(DeviceProxy* self, ID3D12Resource* r,
                              const D3D12_SHADER_RESOURCE_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    if (!mapped.ptr) return;
    log_view_handle("SRV", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateShaderResourceView(r, d, mapped);
}

inline void WINAPI create_placed_raw_srv_x(DeviceProxy* self, const void* resource_desc,
                                          const void* view_desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    constexpr SIZE_T resource_bytes = 14 * sizeof(UINT);
    constexpr SIZE_T base_offset = 40;
    static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) == base_offset);
    if (host_readable_span(reinterpret_cast<UINT64>(resource_desc), resource_bytes, nullptr) < resource_bytes ||
        host_readable_span(reinterpret_cast<UINT64>(view_desc), base_offset + sizeof(UINT64), nullptr) <
            base_offset + sizeof(UINT64)) return;
    UINT dimension = 0;
    UINT64 guest = 0;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    std::memcpy(&dimension, resource_desc, sizeof(dimension));
    std::memcpy(&view, view_desc, sizeof(view));
    std::memcpy(&guest, static_cast<const std::byte*>(view_desc) + base_offset, sizeof(guest));
    if (dimension != D3D12_RESOURCE_DIMENSION_BUFFER || view.ViewDimension != D3D12_SRV_DIMENSION_BUFFER ||
        view.Format != DXGI_FORMAT_R32_TYPELESS || view.Buffer.Flags != D3D12_BUFFER_SRV_FLAG_RAW ||
        view.Buffer.StructureByteStride || !view.Buffer.NumElements || !guest ||
        view.Buffer.FirstElement > (UINT64_MAX - guest) / sizeof(UINT)) return;
    guest += view.Buffer.FirstElement * sizeof(UINT);
    const UINT64 bytes = static_cast<UINT64>(view.Buffer.NumElements) * sizeof(UINT);
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    GuestBufferAliases::View alias;
    HRESULT hr = self->guest_buffers.translate_read(pc, guest, bytes, &alias);
    if (hr == S_FALSE) hr = self->guest_buffers.translate_committed_read(pc, guest, bytes, &alias);
    if (hr != S_OK || alias.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) {
        static std::atomic<unsigned> warnings{0};
        if (warnings.fetch_add(1) < 12)
            xbgtasix::logf("[d3d12_xs] slot 70 raw SRV unavailable bytes=%llu hr=0x%08lx",
                           static_cast<unsigned long long>(bytes), static_cast<ULONG>(hr));
        return;
    }
    view.Buffer.FirstElement = alias.offset / sizeof(UINT);
    try {
        if (self->placed_views.record(pc, alias.resource.Get(), view, dest)) {
            static std::atomic<unsigned> seen{0};
            if (seen.fetch_add(1) < 12)
                xbgtasix::logf("[d3d12_xs] slot 70 recorded raw SRV elements=%u guest descriptor=%p",
                               view.Buffer.NumElements, reinterpret_cast<void*>(dest.ptr));
        }
    } catch (const std::bad_alloc&) {
        xbgtasix::logf("[d3d12_xs] slot 70 cannot record raw SRV: out of memory");
    }
}
inline void WINAPI create_uav(DeviceProxy* self, ID3D12Resource* r,
                              const D3D12_UNORDERED_ACCESS_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    log_view_handle("UAV", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateUnorderedAccessView(r, nullptr, d, mapped);
}
// ---------------------------------------------------------------------------
// 按第三方解剖表补齐的标准槽（docs/analysis-crosscheck.md §1）：
//   7  GetNodeCount          -> 桌面 3
//   20 CreateRenderTargetView-> 桌面 16（句柄翻译）
//   21 CreateDepthStencilView-> 桌面 17（句柄翻译）
//   24 CopyDescriptorsSimple -> 桌面 20（两端句柄都要翻译）
//   39 CreateQueryHeap       -> 桌面 35
// 以前这些是"同号转发"，等于把 RTV 当 CopyDescriptorsSimple、把 DSV 当 AllocInfo 调，
// 描述符写进错误位置、堆对象被当成资源——这是描述符体系对不上的直接原因之一。
// ---------------------------------------------------------------------------
inline UINT WINAPI get_node_count_x(DeviceProxy* self) {
    return static_cast<ID3D12Device*>(self->pc)->GetNodeCount();
}

inline void log_rejected_descriptor_copy(const char* side, D3D12_CPU_DESCRIPTOR_HANDLE start, UINT count) {
    static std::atomic<unsigned> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        xbgtasix::logf("[d3d12_xs] descriptor copy rejected: %s start=%p count=%u",
                       side, reinterpret_cast<void*>(start.ptr), count);
    }
}

inline void WINAPI copy_descriptors_simple_x(DeviceProxy* self, UINT count,
                                             D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                             D3D12_CPU_DESCRIPTOR_HANDLE src,
                                             UINT heap_type) {
    // 参数顺序取自调用点 0x4ECC87E（edx=1, r8=目标, r9=源, stack=类型）；
    // 桌面签名是 CopyDescriptorsSimple(count, dst, src, type)。
    if (!count) return;
    const auto d = translate_cpu(dst, count);
    const auto s = translate_cpu(src, count);
    if (!d.ptr || !s.ptr) {
        log_rejected_descriptor_copy(!d.ptr ? "destination" : "source", !d.ptr ? dst : src, count);
        return;
    }
    static int seen = 0;
    if (seen++ < 8) {
        xbgtasix::logf("[d3d12_xs] 槽24 CopyDescriptorsSimple count=%u dst=%p->%p src=%p->%p type=%u",
                       count, reinterpret_cast<void*>(dst.ptr), reinterpret_cast<void*>(d.ptr),
                       reinterpret_cast<void*>(src.ptr), reinterpret_cast<void*>(s.ptr), heap_type);
    }
    static_cast<ID3D12Device*>(self->pc)->CopyDescriptorsSimple(
        count, d, s, static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(heap_type));
}

inline void WINAPI copy_descriptor_ranges_x(DeviceProxy* self,
    UINT dst_count, const D3D12_CPU_DESCRIPTOR_HANDLE* dst, const UINT* dst_sizes,
    UINT src_count, const D3D12_CPU_DESCRIPTOR_HANDLE* src, const UINT* src_sizes,
    D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (!dst_count || !src_count || !dst || !src) return;
    try {
        std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> destinations, sources;
        destinations.reserve(dst_count);
        sources.reserve(src_count);
        for (UINT i = 0; i < dst_count; ++i) {
            const UINT count = dst_sizes ? dst_sizes[i] : 1;
            const auto mapped = translate_cpu(dst[i], count);
            if (count && !mapped.ptr) {
                log_rejected_descriptor_copy("destination", dst[i], count);
                return;
            }
            destinations.push_back(mapped);
        }
        for (UINT i = 0; i < src_count; ++i) {
            const UINT count = src_sizes ? src_sizes[i] : 1;
            const auto mapped = translate_cpu(src[i], count);
            if (count && !mapped.ptr) {
                log_rejected_descriptor_copy("source", src[i], count);
                return;
            }
            sources.push_back(mapped);
        }
        static_cast<ID3D12Device*>(self->pc)->CopyDescriptors(
            dst_count, destinations.data(), dst_sizes, src_count, sources.data(), src_sizes, type);
    } catch (const std::bad_alloc&) {
        xbgtasix::logf("[d3d12_xs] Xbox CopyDescriptors: out of memory");
    }
}

inline HRESULT WINAPI create_query_heap_x(DeviceProxy* self, const D3D12_QUERY_HEAP_DESC* desc,
                                          const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    ID3D12QueryHeap* heap = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateQueryHeap(
        desc, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&heap));
    if (FAILED(hr) || !heap) return hr;
    *out = heap;
    static int seen = 0;
    if (seen++ < 4) {
        xbgtasix::logf("[d3d12_xs] 槽39 CreateQueryHeap type=%d count=%u -> %p",
                       desc ? static_cast<int>(desc->Type) : -1, desc ? desc->Count : 0,
                       static_cast<void*>(heap));
    }
    return S_OK;
}

inline void WINAPI create_rtv(DeviceProxy* self, ID3D12Resource* r,
                              const D3D12_RENDER_TARGET_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    if (!mapped.ptr) return;
    log_view_handle("RTV", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateRenderTargetView(r, d, mapped);
    if (diag::readback_enabled()) {
        try {
            self->sample_targets.set(mapped, r);
        } catch (const std::bad_alloc&) {
            xbgtasix::logf("[d3d12_xs] cannot track RTV for readback: out of memory");
        }
    }
}
inline void WINAPI create_dsv(DeviceProxy* self, ID3D12Resource* r,
                              const D3D12_DEPTH_STENCIL_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    log_view_handle("DSV", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateDepthStencilView(r, d, mapped);
}
inline void WINAPI create_sampler(DeviceProxy* self, const D3D12_SAMPLER_DESC* d,
                                  D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    log_view_handle("Sampler", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateSampler(d, mapped);
}
inline void WINAPI copy_descriptors_simple(DeviceProxy* self,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dst, UINT dst_range,
                                           D3D12_CPU_DESCRIPTOR_HANDLE src, UINT src_range,
                                           UINT count) {
    static_cast<ID3D12Device*>(self->pc)->CopyDescriptorsSimple(
        count, translate_cpu(dst), translate_cpu(src),
        static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(dst_range));
}

// 主机槽位 19 = CreateUnorderedAccessView（五参：(this, pResource, pCounter, pDesc, Dest)）。
// 证据来自崩溃点 game+0x1647616 前的调用序列：
//     mov (%rcx),%rax ; mov %r8,0x20(%rsp) ; xor %r8d,%r8d ; call *0x98(%rax)
// 即 pCounter 被显式清零、目标句柄走第 5 个参数位（栈上）。
inline HRESULT WINAPI create_uav_x(DeviceProxy* self, ID3D12Resource* resource,
                                   ID3D12Resource* counter,
                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    const auto mapped = translate_cpu(dest);
    static std::atomic<int> budget{20};
    if (budget.fetch_sub(1) > 0) {
        xbgtasix::logf("[d3d12_xs] 槽19 CreateUnorderedAccessView res=%p counter=%p desc=%p "
                       "dest=%p -> %p", static_cast<void*>(resource), static_cast<void*>(counter),
                       static_cast<const void*>(desc), reinterpret_cast<void*>(dest.ptr),
                       reinterpret_cast<void*>(mapped.ptr));
    }
    static_cast<ID3D12Device*>(self->pc)->CreateUnorderedAccessView(resource, counter, desc, mapped);
    return S_OK;
}

// 主机槽位 133：**用已有虚拟地址创建 D3D12 资源**。
//
// 调用点证据（GPT 给的 game+0x1E8684C，vtable+0x428 = 槽 133）：
//   RCX = 设备 this
//   RDX = 已映射区间的起始地址
//   R8  = 栈上构造的资源描述
//   R9D = 0xFFFFFFFF
//   [rsp+0x20] = 0
//   [rsp+0x28] = IID_ID3D12Resource
//   [rsp+0x30] = 输出指针（成功后游戏存到 game+0x75DF108）
//
// 注意：0xFFFFFFFF **不是**资源状态，绝不能直接当 D3D12_RESOURCE_STATES 传给桌面。
// 这里统一用 COMMON。
//
// 实现策略（由保真到降级）：
//   1) `OpenExistingHeapFromAddress(基址)` → 在它上面 CreatePlacedResource(offset=0)：
//      资源与游戏那片内存**真正共享**，语义最接近主机
//   2) 退化为 committed buffer（只验证对象 ABI，数据不共享，会记一条警告）
//
// 1) 有宿主前置条件：宿主 D3D12 只接受"单一、整段已提交、私有的分配基址"，
// 而我们的 xmem 会自己把分配切成多个区间（只保留不提交 + 按页懒提交）。判定和
// 合并提交都在 xmem 里（XMemHeapImportCheck / XMemHeapUnifyCommit），理由与
// 判定码见 src/xmem/xmem.cpp 的"宿主 D3D12 堆导入判定"一节。
namespace {

// 判定码（与 src/xmem/xmem.cpp 的 kHeap* 常量逐值对齐）。
constexpr int kHeapOk = 0;
constexpr int kHeapSplitRegions = 5;

inline size_t heap_unify_limit() {
    static const size_t limit = [] {
        char b[24] = {0};
        long long mb = GetEnvironmentVariableA("XBGTASIX_HEAP_UNIFY_MB", b, sizeof(b))
                           ? std::strtoll(b, nullptr, 10)
                           : 512;
        if (mb < 0) mb = 0;
        if (mb > 8192) mb = 8192;
        return static_cast<size_t>(mb) * 1024 * 1024;
    }();
    return limit;
}

// 能否把这段标题内存交给宿主当"已存在的堆"打开。true = 可以试。
// 不能试时把判定码和量到的数字打进日志：37/37 退化到底是哪一条不满足，看这条。
inline bool heap_import_ready(void* address) {
    using Check = int32_t(__cdecl*)(const void*, uint64_t*);
    using Unify = int32_t(__cdecl*)(void*, size_t);
    const auto xmem = GetModuleHandleW(L"xmem.dll");
    const auto check = xmem ? reinterpret_cast<Check>(GetProcAddress(xmem, "XMemHeapImportCheck"))
                            : nullptr;
    if (!check) return true;   // 老 xmem 没有判定器：保持原行为（盲试）

    uint64_t info[8] = {};
    int32_t verdict = check(address, info);
    const size_t limit = heap_unify_limit();
    if (verdict == kHeapSplitRegions && limit) {
        const auto unify = reinterpret_cast<Unify>(GetProcAddress(xmem, "XMemHeapUnifyCommit"));
        if (unify && info[1] <= limit && unify(address, limit)) verdict = check(address, info);
    }
    if (verdict == kHeapOk) return true;

    static std::atomic<unsigned> skipped{0};
    if (skipped.fetch_add(1, std::memory_order_relaxed) < 12) {
        xbgtasix::logf("[d3d12_xs] 槽133 宿主堆导入判定=%d addr=%p alloc=%p 区间=%llu 大小=%.2f MB "
                       "state=0x%llx type=0x%llx → 跳过 OpenExistingHeapFromAddress",
                       static_cast<int>(verdict), address,
                       reinterpret_cast<void*>(static_cast<uintptr_t>(info[0])),
                       static_cast<unsigned long long>(info[2]),
                       static_cast<double>(info[1]) / 1048576.0,
                       static_cast<unsigned long long>(info[3]),
                       static_cast<unsigned long long>(info[5]));
    }
    return false;
}

}  // namespace

inline HRESULT WINAPI create_resource_from_address_x(DeviceProxy* self, void* base_addr,
                                                     const D3D12_RESOURCE_DESC* desc, UINT a4,
                                                     UINT a5, REFIID riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    xbgtasix::logf("[d3d12_xs] 槽133 用地址建资源 base=%p desc=%p a4=0x%x a5=0x%x riid=%p",
                   base_addr, static_cast<const void*>(desc), a4, a5,
                   static_cast<const void*>(&riid));
    if (!desc) return E_INVALIDARG;
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    xbgtasix::logf("[d3d12_xs] 槽133 desc: dim=%d align=0x%llx w=%llu h=%u fmt=%d flags=0x%x",
                   static_cast<int>(desc->Dimension),
                   static_cast<unsigned long long>(desc->Alignment),
                   static_cast<unsigned long long>(desc->Width), desc->Height,
                   static_cast<int>(desc->Format), static_cast<unsigned>(desc->Flags));

    // 主机资源标志里含 PC 不认的位（实测 flags=0x20004，其中 0x20000 就是主机专属，
    // 桌面 D3D12 直接 E_INVALIDARG）。只保留标准位（低 6 位）再往下走。
    constexpr D3D12_RESOURCE_FLAGS kPcResourceFlagMask =
        static_cast<D3D12_RESOURCE_FLAGS>(0x3F);
    D3D12_RESOURCE_DESC pc_desc = *desc;
    const auto original_flags = pc_desc.Flags;
    pc_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(pc_desc.Flags & kPcResourceFlagMask);
    if (original_flags != pc_desc.Flags) {
        xbgtasix::logf("[d3d12_xs] 槽133 剥离主机资源标志 0x%x -> 0x%x",
                       static_cast<unsigned>(original_flags), static_cast<unsigned>(pc_desc.Flags));
    }

    // 归一化：主机 desc 里带着桌面不认的字段（Layout 只有 0..3、mips/depth/samples 不能是 0），
    // 实测槽 133 直接返回 E_INVALIDARG(0x80070057) 就是这些字段。与槽 25/127 用同一套规则。
    if (static_cast<unsigned>(pc_desc.Layout) > 3u) {
        pc_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
    if (pc_desc.MipLevels == 0) pc_desc.MipLevels = 1;
    if (pc_desc.DepthOrArraySize == 0) pc_desc.DepthOrArraySize = 1;
    if (pc_desc.SampleDesc.Count == 0) pc_desc.SampleDesc.Count = 1;
    if (pc_desc.Width == 0) pc_desc.Width = 1;
    if (pc_desc.Height == 0) pc_desc.Height = 1;

    const auto register_resource = [&] {
        const bool is_buffer = pc_desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        if (!*out || (!is_buffer && !diag::readback_enabled())) return;
        PresentCom<ID3D12Resource> resource;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(resource.out())))) {
            if (is_buffer) self->guest_buffers.add(resource.get(), base_addr, pc_desc.Width);
            else diag::tag_render_target(resource.get(), pc_desc, 133);
        }
    };

    // 1) 首选：把这片内存当成"已存在的堆"，在上面放资源（真正共享数据）
    void* allocation_base = base_addr;
    UINT64 allocation_offset = 0;
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(base_addr, &memory, sizeof(memory)) && memory.State == MEM_COMMIT) {
        if (pc_desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            allocation_base = memory.AllocationBase;
            allocation_offset = reinterpret_cast<UINT64>(base_addr) - reinterpret_cast<UINT64>(allocation_base);
        } else if (base_addr != memory.AllocationBase) {
            // An interior title texture has its own Xbox layout within that
            // allocation. It cannot be imported as a native optimal texture.
            allocation_base = nullptr;
        }
    }
    ID3D12Device3* dev3 = nullptr;
    // 宿主前置条件不成立就不要盲试：那 37 次 E_INVALIDARG 都在这里，且每试一次
    // 都要白白打开/关闭一个设备接口。判定器把原因打出来（见 heap_import_ready）。
    bool import_blocked = false;
    if (allocation_base && !heap_import_ready(allocation_base)) {
        allocation_base = nullptr;
        import_blocked = true;
    }
    if (allocation_base && SUCCEEDED(pc->QueryInterface(IID_PPV_ARGS(&dev3))) && dev3) {
        ID3D12Heap* heap = nullptr;
        const HRESULT hr_heap = dev3->OpenExistingHeapFromAddress(allocation_base, IID_PPV_ARGS(&heap));
        if (SUCCEEDED(hr_heap) && heap) {
            auto placed_desc = pc_desc;
            const auto imported = heap->GetDesc();
            const bool buffer = placed_desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
            if (buffer) {
                auto flags = static_cast<UINT>(placed_desc.Flags) & ~D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
                if (imported.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)
                    flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
                placed_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
            }
            const bool fits = !buffer || (allocation_offset <= imported.SizeInBytes &&
                placed_desc.Width <= imported.SizeInBytes - allocation_offset);
            const HRESULT hr = catch_deep("槽133 CreatePlacedResource", [&] {
                if (!fits) return E_INVALIDARG;
                return pc->CreatePlacedResource(heap, allocation_offset, &placed_desc,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr, riid, out);
            });
            heap->Release();
            xbgtasix::logf("[d3d12_xs] 槽133 -> placed resource hr=0x%08lx out=%p（与标题内存共享）",
                           static_cast<unsigned long>(hr), out ? *out : nullptr);
            // 注意：dev3 只在函数末尾释放一次。这里若再 Release 会二次释放（GPT 指出的 bug）。
            if (SUCCEEDED(hr)) {
                register_resource();
                dev3->Release();
                return hr;
            }
            // 兜底：placed 失败就建 committed resource。数据不再与标题内存共享（会是一块
            // 独立显存），但**初始化能继续往下走**——比让整个 System Init 挂掉要好。
            {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1;
                hp.VisibleNodeMask = 1;
                ID3D12Resource* fallback = nullptr;
                const HRESULT hr2 = pc->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &pc_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&fallback));
                if (SUCCEEDED(hr2) && fallback) {
                    static int fb = 0;
                    if (fb++ < 8) {
                        xbgtasix::logf("[d3d12_xs] 槽133 placed 失败(0x%08lx) -> 兜底 committed %p",
                                       static_cast<unsigned long>(hr), static_cast<void*>(fallback));
                    }
                    *out = fallback;
                    register_resource();
                    dev3->Release();
                    return S_OK;
                }
                xbgtasix::logf("[d3d12_xs] 槽133 兜底也失败 hr=0x%08lx",
                               static_cast<unsigned long>(hr2));
            }
        } else {
            xbgtasix::logf("[d3d12_xs] 槽133 OpenExistingHeapFromAddress 失败 hr=0x%08lx"
                           "（该地址不是已提交的私有分配？）",
                           static_cast<unsigned long>(hr_heap));
        }
        dev3->Release();
    }

    // 2) 降级：committed buffer —— 只能验证对象 ABI，数据不共享
    D3D12_RESOURCE_DESC buffer_desc = pc_desc;
    if (buffer_desc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN)
        buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    props.CreationNodeMask = 1;
    props.VisibleNodeMask = 1;
    const HRESULT hr = catch_deep("槽133 CreateCommittedResource", [&] {
        return pc->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                           D3D12_RESOURCE_STATE_COMMON, nullptr, riid, out);
    });
    if (SUCCEEDED(hr)) register_resource();
    xbgtasix::logf("[d3d12_xs] 槽133 -> committed 降级 hr=0x%08lx out=%p"
                   "（**数据不与标题内存共享**，仅验证对象 ABI；宿主堆导入%s）",
                   static_cast<unsigned long>(hr), out ? *out : nullptr,
                   import_blocked ? "前置条件不成立，未尝试" : "尝试失败");
    return hr;
}

// 主机槽位 127 = 用**已观测参数**对照出来的 CreateCommittedResource3
// （ID3D12Device10，10 个参数）。证据来自调用点 game+0x193E1B4：
//     RDX = {1,0,0,1,1}      -> D3D12_HEAP_PROPERTIES(DEFAULT)
//     R8D = 8                -> D3D12_HEAP_FLAG_ALLOW_DISPLAY
//     R9  = 资源描述指针      -> 按 D3D12_RESOURCE_DESC1 解读
//     [rsp+0x20] = 3         -> D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS
//     [rsp+0x28..0x40]       -> clear value / 空 protected session / 0 个 castable 格式
//     [rsp+0x48]/[0x50]      -> IID_ID3D12Resource / 输出指针
//
// MinGW 头文件没有 ID3D12Device10，但有 ID3D12Device8::CreateCommittedResource2
// （签名少 NumCastableFormats/pCastableFormats 两项，而我们观测到的正是 0 和空指针），
// 所以降级用它，语义等价。
// ---------------------------------------------------------------------------
// ★ 主机（XS）设备槽位的权威表：来自 game_scarlett_master.exe 的静态分析
//   （移植说明 PORTING.md「当前使用的精确槽位」）：
//     14 CreateDescriptorHeap / 15 GetDescriptorHandleIncrementSize /
//     17 CreateConstantBufferView / 27 CreateCommittedResource /
//     36 CreateFence / 38 GetCopyableFootprints
//   我们过去对 17/27/38 是**同号转发**，等于把 CBV 当 DSV、把 CreateCommittedResource
//   当 CreateSharedHandle、把 GetCopyableFootprints 当 GetResourceTiling 调用——
//   资源创建与足迹计算全错，这也是后面 vkd3d 内部拿到空资源的根源之一。
// ---------------------------------------------------------------------------
inline HRESULT WINAPI host_create_committed_resource(DeviceProxy* self,
                                                     const D3D12_HEAP_PROPERTIES* heap_props,
                                                     D3D12_HEAP_FLAGS heap_flags,
                                                     const D3D12_RESOURCE_DESC* desc,
                                                     D3D12_RESOURCE_STATES initial_state,
                                                     const D3D12_CLEAR_VALUE* clear_value,
                                                     const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    ID3D12Resource* res = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateCommittedResource(
        heap_props, heap_flags, desc, initial_state, clear_value, __uuidof(ID3D12Resource),
        reinterpret_cast<void**>(&res));
    if (FAILED(hr) || !res) {
        static int fails = 0;
        if (fails++ < 8) {
            xbgtasix::logf("[d3d12_xs] 主机槽27 CreateCommittedResource 失败 hr=0x%08lx "
                           "dim=%d w=%llu h=%u mips=%u fmt=%d",
                           static_cast<unsigned long>(hr), desc ? static_cast<int>(desc->Dimension) : -1,
                           desc ? static_cast<unsigned long long>(desc->Width) : 0,
                           desc ? desc->Height : 0, desc ? desc->MipLevels : 0,
                           desc ? static_cast<int>(desc->Format) : -1);
        }
        return hr;
    }
    *out = res;
    static int seen = 0;
    if (seen++ < 8) {
        xbgtasix::logf("[d3d12_xs] 主机槽27 CreateCommittedResource -> %p（dim=%d w=%llu h=%u mips=%u "
                       "fmt=%d state=%d）",
                       static_cast<void*>(res), desc ? static_cast<int>(desc->Dimension) : -1,
                       desc ? static_cast<unsigned long long>(desc->Width) : 0, desc ? desc->Height : 0,
                       desc ? desc->MipLevels : 0, desc ? static_cast<int>(desc->Format) : -1,
                       initial_state);
        log_object_vt("  ↳ 资源", res);
    }
    return S_OK;
}

inline void WINAPI host_get_copyable_footprints(DeviceProxy* self, const D3D12_RESOURCE_DESC* desc,
                                               UINT first_sub, UINT sub_count, UINT64 base_offset,
                                               D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
                                               UINT* rows, UINT64* row_size, UINT64* total) {
    static_cast<ID3D12Device*>(self->pc)->GetCopyableFootprints(desc, first_sub, sub_count,
                                                               base_offset, layouts, rows, row_size,
                                                               total);
}

inline HRESULT WINAPI create_committed_resource3_x(
    DeviceProxy* self, const D3D12_HEAP_PROPERTIES* heap_props, UINT heap_flags,
    const D3D12_RESOURCE_DESC1* desc1, UINT layout, const D3D12_CLEAR_VALUE* clear,
    void* protected_session, UINT num_castable, const void* castable, REFIID riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc1) return E_INVALIDARG;

    xbgtasix::logf("[d3d12_xs] 槽127 CreateCommittedResource3: heapProps=%p flags=0x%x "
                   "desc1=%p layout=%u clear=%p session=%p castable=%u/%p",
                   static_cast<const void*>(heap_props), heap_flags,
                   static_cast<const void*>(desc1), layout,
                   static_cast<const void*>(clear), protected_session, num_castable, castable);
    xbgtasix::logf("[d3d12_xs] 槽127 desc1: dim=%d align=0x%llx w=%llu h=%u arr=%u mip=%u fmt=%d "
                   "samples=%u/0x%x flags=0x%x",
                   static_cast<int>(desc1->Dimension),
                   static_cast<unsigned long long>(desc1->Alignment),
                   static_cast<unsigned long long>(desc1->Width), desc1->Height,
                   desc1->DepthOrArraySize, desc1->MipLevels, static_cast<int>(desc1->Format),
                   desc1->SampleDesc.Count, desc1->SampleDesc.Quality,
                   static_cast<unsigned>(desc1->Flags));

    // 主机资源标志含 PC 不认的位（实测 0x20000），先剥到标准位
    D3D12_RESOURCE_DESC1 pc_desc = *desc1;
    const auto original_flags = pc_desc.Flags;
    pc_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(pc_desc.Flags & 0x3F);
    if (original_flags != pc_desc.Flags) {
        xbgtasix::logf("[d3d12_xs] 槽127 剥离主机资源标志 0x%x -> 0x%x",
                       static_cast<unsigned>(original_flags), static_cast<unsigned>(pc_desc.Flags));
    }

    ID3D12Device8* dev8 = nullptr;
    const HRESULT hr_qi = static_cast<ID3D12Device*>(self->pc)->QueryInterface(IID_PPV_ARGS(&dev8));
    if (FAILED(hr_qi) || !dev8) {
        xbgtasix::logf("[d3d12_xs] 槽127 取 ID3D12Device8 失败 hr=0x%08lx",
                       static_cast<unsigned long>(hr_qi));
        return FAILED(hr_qi) ? hr_qi : E_NOINTERFACE;
    }

    // 初始布局：3 = UNORDERED_ACCESS。PC 上对应资源状态；失败再退 COMMON。
    auto try_create = [&](D3D12_RESOURCE_STATES state, UINT flags) {
        D3D12_HEAP_PROPERTIES props{};
        if (heap_props) props = *heap_props;
        else { props.Type = D3D12_HEAP_TYPE_DEFAULT; props.CreationNodeMask = 1; props.VisibleNodeMask = 1; }
        return dev8->CreateCommittedResource2(&props, static_cast<D3D12_HEAP_FLAGS>(flags),
                                              &pc_desc, state, clear, nullptr, riid, out);
    };
    HRESULT hr = try_create(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, heap_flags);
    if (FAILED(hr)) {
        xbgtasix::logf("[d3d12_xs] 槽127 首次失败 hr=0x%08lx（state=UNORDERED_ACCESS flags=0x%x）",
                       static_cast<unsigned long>(hr), heap_flags);
        hr = try_create(D3D12_RESOURCE_STATE_COMMON, heap_flags);
    }
    if (FAILED(hr) && (heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY)) {
        hr = try_create(D3D12_RESOURCE_STATE_COMMON,
                        heap_flags & ~static_cast<UINT>(D3D12_HEAP_FLAG_ALLOW_DISPLAY));
        xbgtasix::logf("[d3d12_xs] 槽127 去掉 ALLOW_DISPLAY 重试 hr=0x%08lx",
                       static_cast<unsigned long>(hr));
    }
    dev8->Release();
    if (SUCCEEDED(hr) && *out && (diag::readback_enabled() || diag::dred_enabled())) {
        PresentCom<ID3D12Resource> resource;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(resource.out())))) {
            diag::tag_render_target(resource.get(), resource.get()->GetDesc(), 127);
            diag::label_gpu_object(resource.get(), L"slot 127 present source");
        }
    }
    if (out && *out) log_object_vt("  ↳ 槽127 资源", *out);
    xbgtasix::logf("[d3d12_xs] 槽127 -> hr=0x%08lx out=%p",
                   static_cast<unsigned long>(hr), out ? *out : nullptr);
    return hr;
}

// 主机槽位 25 = GetResourceAllocationInfo，但 **ABI 是反的**：
//   RCX  = D3D12_RESOURCE_ALLOCATION_INFO* 输出缓冲   ← 不是 this！
//   RDX  = 设备 this
//   R8D  = visibleMask            R9D = numResourceDescs
//   [rsp+0x20] = 资源描述指针
// 证据：调用点 game+0x344182 是 `call *0xC8(%rax)`（0xC8/8 = 25），
// 且调用方第一个动作就是把返回的 Alignment 和 0x1000 比较，不等则清零重查一次。
//
// 通用转发会把 RCX 里的输出缓冲当成设备代理 → 崩。必须显式适配。
// 桌面签名是 (this, visibleMask, numDescs, pDescs) 并**按值返回**结构，
// 所以这里把返回结构写回调用方的缓冲，再把缓冲地址返回（主机约定）。
inline D3D12_RESOURCE_ALLOCATION_INFO* WINAPI get_allocation_info_x(
    D3D12_RESOURCE_ALLOCATION_INFO* out, DeviceProxy* self, UINT visible_mask,
    UINT num_resource_descs, const D3D12_RESOURCE_DESC* descs) {
    if (!out) return out;
    static std::atomic<int> budget{24};
    const bool log = budget.fetch_sub(1) > 0;
    if (!num_resource_descs || !descs) {
        out->SizeInBytes = 0;
        out->Alignment = 0;
        return out;
    }
    // 资源标志转换与实际创建路径保持一致（剥掉 PC 不认的主机位）
    D3D12_RESOURCE_DESC masked[8]{};
    const UINT n = num_resource_descs < 8 ? num_resource_descs : 8;
    for (UINT i = 0; i < n; ++i) {
        masked[i] = descs[i];
        masked[i].Flags = static_cast<D3D12_RESOURCE_FLAGS>(masked[i].Flags & 0x3F);
        // 主机 desc 里有几个"0 表示默认"的字段，桌面会当成非法描述并返回
        // SizeInBytes = 0xFFFFFFFFFFFFFFFF（实测 dim=4 TEXTURE3D 1x1 fmt=28 就是这种），
        // 而调用方紧跟一句 `cmpl $0,0x4(%rsi)` —— SizeInBytes 高 32 位非 0 就 int3。
        // 这里按桌面语义补齐成最小值，并把改动记下来（不静默）。
        bool fixed = false;
        if (masked[i].MipLevels == 0) { masked[i].MipLevels = 1; fixed = true; }
        if (masked[i].DepthOrArraySize == 0) { masked[i].DepthOrArraySize = 1; fixed = true; }
        if (masked[i].SampleDesc.Count == 0) { masked[i].SampleDesc.Count = 1; fixed = true; }
        if (masked[i].Width == 0) { masked[i].Width = 1; fixed = true; }
        if (masked[i].Height == 0) { masked[i].Height = 1; fixed = true; }
        // Layout 是主机枚举（实测 261 = 0x105），桌面只有 0..3。留着它桌面直接判非法，
        // 返回 SizeInBytes=0xFFFFFFFFFFFFFFFF，调用方下一行就看高 32 位 -> int3。
        if (static_cast<unsigned>(masked[i].Layout) > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
            if (log) {
                xbgtasix::logf("[d3d12_xs] 槽25 Layout 归一：主机 %u -> 桌面 UNKNOWN(0)",
                               static_cast<unsigned>(descs[i].Layout));
            }
            masked[i].Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            fixed = true;
        }
        if (fixed && log) {
            xbgtasix::logf("[d3d12_xs] 槽25 描述补齐（主机 0=默认 -> 桌面最小合法值）：mips=%u->%u "
                           "depth/array=%u->%u samples=%u->%u w=%llu->%llu h=%u->%u",
                           static_cast<unsigned>(descs[i].MipLevels), static_cast<unsigned>(masked[i].MipLevels),
                           static_cast<unsigned>(descs[i].DepthOrArraySize), static_cast<unsigned>(masked[i].DepthOrArraySize),
                           static_cast<unsigned>(descs[i].SampleDesc.Count), static_cast<unsigned>(masked[i].SampleDesc.Count),
                           static_cast<unsigned long long>(descs[i].Width), static_cast<unsigned long long>(masked[i].Width),
                           static_cast<unsigned>(descs[i].Height), static_cast<unsigned>(masked[i].Height));
        }
    }
    if (log) {
        xbgtasix::logf("[d3d12_xs] 槽25 GetResourceAllocationInfo: out=%p visible=0x%x num=%u "
                       "desc0={dim=%d w=%llu h=%u fmt=%d flags=0x%x->0x%x align=0x%llx}",
                       static_cast<void*>(out), visible_mask, num_resource_descs,
                       static_cast<int>(descs[0].Dimension),
                       static_cast<unsigned long long>(descs[0].Width), descs[0].Height,
                       static_cast<int>(descs[0].Format), static_cast<unsigned>(descs[0].Flags),
                       static_cast<unsigned>(masked[0].Flags),
                       static_cast<unsigned long long>(descs[0].Alignment));
    }
    const D3D12_RESOURCE_ALLOCATION_INFO info =
        // 注意：必须传 masked（剥离主机标志后的），传原始 descs 会拿到
        // SizeInBytes = 0xFFFFFFFFFFFFFFFF（桌面认为描述无效）
        static_cast<ID3D12Device*>(self->pc)->GetResourceAllocationInfo(visible_mask, n, masked);
    out->SizeInBytes = info.SizeInBytes;
    out->Alignment = info.Alignment;
    if (info.SizeInBytes == 0xFFFFFFFFFFFFFFFFull) {
        // 桌面认为描述非法。把整张 desc 原样打出来（8 个 qword + 关键字段），
        // 否则只看 dim/w/h/fmt 猜不出是哪一栏不合法。
        const auto* raw = reinterpret_cast<const uint64_t*>(&descs[0]);
        static std::atomic<int> dump_budget{8};
        if (dump_budget.fetch_sub(1) > 0) {
            xbgtasix::logf("[d3d12_xs] 槽25/108 桌面拒绝该 desc：raw=%016llx %016llx %016llx %016llx "
                           "%016llx %016llx %016llx %016llx | dim=%u w=%llu h=%u depthOrArray=%u mips=%u "
                           "fmt=%u samples=%u quality=%u layout=%u flags=0x%x",
                           static_cast<unsigned long long>(raw[0]), static_cast<unsigned long long>(raw[1]),
                           static_cast<unsigned long long>(raw[2]), static_cast<unsigned long long>(raw[3]),
                           static_cast<unsigned long long>(raw[4]), static_cast<unsigned long long>(raw[5]),
                           static_cast<unsigned long long>(raw[6]), static_cast<unsigned long long>(raw[7]),
                           static_cast<unsigned>(descs[0].Dimension),
                           static_cast<unsigned long long>(descs[0].Width),
                           static_cast<unsigned>(descs[0].Height),
                           static_cast<unsigned>(descs[0].DepthOrArraySize),
                           static_cast<unsigned>(descs[0].MipLevels),
                           static_cast<unsigned>(descs[0].Format),
                           static_cast<unsigned>(descs[0].SampleDesc.Count),
                           static_cast<unsigned>(descs[0].SampleDesc.Quality),
                           static_cast<unsigned>(descs[0].Layout), static_cast<unsigned>(descs[0].Flags));
        }
        // 调用方只检查"SizeInBytes 高 32 位为 0"。给一对保守合法值让它继续，
        // 但明确记成兜底 —— 真正的修法是把 desc 归一（见上面的补齐 / Layout 归一）。
        out->SizeInBytes = 0x10000;
        out->Alignment = 0x1000;
        if (log) {
            xbgtasix::logf("[d3d12_xs] 槽25/108 兜底：SizeInBytes=64 KiB Alignment=4 KiB（不是算对）");
        }
        return out;
    }
    if (log) {
        xbgtasix::logf("[d3d12_xs] 槽25 -> SizeInBytes=%llu Alignment=0x%llx",
                       static_cast<unsigned long long>(info.SizeInBytes),
                       static_cast<unsigned long long>(info.Alignment));
    }
    return out;
}

// 主机槽 15 = GetDescriptorHandleIncrementSize（桌面槽 11）。
// 实测调用点 game+0x2478E2F 把返回值存进全局 0x1475E7000，之后既当描述符步进
// （`add %rax,%rdi`）又当 slot 70 后 `clwb` 的回写长度。同号透传会打到桌面
// CreateUnorderedAccessView 返回 S_OK=0 → **步进变成 0 → 16 个描述符全写同一地址**。
// 标题自己的描述符 arena 是按 64 B/条目记账的（802816 项 x 64），所以按 0x40 返回。
inline UINT WINAPI get_descriptor_increment_x(DeviceProxy* self, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    constexpr UINT kHostIncrement = 0x40;
    if (cfg::get().view_stride64) return guest_descriptor_increment(static_cast<ID3D12Device*>(self->pc), type);
    const UINT pc_value = static_cast<ID3D12Device*>(self->pc)->GetDescriptorHandleIncrementSize(type);
    // 实验开关（默认关）：0x40 这个值当初是为了让"标题按 64 B/条目记账"的 arena 对上，
    // 但它被**无条件**用于所有堆类型。实测 slot 70 的目标句柄里两个描述符索引相隔 0x20，
    // 与 0x40 矛盾，所以这里可以按驱动真值走一段，用崩溃点是否移动来判定。
    //   XBGTASIX_INCREMENT_PC=1 -> 全部用驱动值
    //   XBGTASIX_INCREMENT_PC=2 -> 只有非 CBV_SRV_UAV 堆用驱动值
    static const int mode = [] {
        const char* v = std::getenv("XBGTASIX_INCREMENT_PC");
        return v ? std::atoi(v) : 0;
    }();
    UINT answer = kHostIncrement;
    if (mode == 1) {
        answer = pc_value;
    } else if (mode == 2 && type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        answer = pc_value;
    }
    static std::atomic<int> budget{16};
    if (budget.fetch_sub(1) > 0) {
        xbgtasix::logf("[d3d12_xs] 槽15 GetDescriptorHandleIncrementSize(type=%d) -> 0x%x"
                       "（桌面值 0x%x；原策略 64B；实验模式=%d）",
                       static_cast<int>(type), answer, pc_value, mode);
    }
    return answer;
}

// 消费端根签名剥离：序列化时我们把主机位写回了 blob（主机侧反序列化器需要），
// 但桌面 CreateRootSignature 不收带主机位的 blob（实测 0x80004005 E_FAIL）。
// 这里在调用桌面之前把 RTS0 段的主机位清掉。
// 安全性：blob 不是合法 DXBC / 没有 RTS0 / 本来就没有主机位时，**一个字节都不改**，
// 只是原样透传 —— 所以即使这个槽不是 CreateRootSignature 也不会破坏调用。
template <std::size_t N>
uintptr_t WINAPI forward_slot_strip_root(DeviceProxy* proxy, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                         uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0,
                                         uintptr_t a6 = 0, uintptr_t a7 = 0, uintptr_t a8 = 0,
                                         uintptr_t a9 = 0) {
    // 根签名创建的参数形状：(nodeMask, pBlob, blobSizeInBytes, riid, ppv) —— blob 在 a2/a3。
    // 对 a1..a3 里所有"看起来像 DXBC 且带主机位"的缓冲区尝试剥位（会在拷贝上做）。
    auto* blob = reinterpret_cast<std::uint8_t*>(a2);
    const auto blob_size = static_cast<std::size_t>(a3);
    if (blob && blob_size >= 32 && blob_size <= (64u << 20) &&
        std::memcmp(blob, "DXBC", 4) == 0) {
        std::uint32_t bits = 0;
        std::size_t at = 0;
        // 落盘用的"剥之前"标志：剥完之后段体里就是 PC 值了，原始主机位只在这里留痕。
        std::uint32_t flags_before = 0;
        {
            xbgtasix::rootsig::Rts0View view{};
            if (xbgtasix::rootsig::find_rts0(blob, blob_size, view) &&
                view.body_off + xbgtasix::rootsig::kRts0FlagsOffset + 4 <= blob_size) {
                std::memcpy(&flags_before, blob + view.body_off +
                            xbgtasix::rootsig::kRts0FlagsOffset, 4);
            }
        }
        // 直接就地剥（这块内存是游戏传进来的 blob，桌面只读它，就地改是可接受的：
        // 主机侧拿到的仍是同一份数据，但主机位已经是"要传给桌面"的值；
        // 若游戏之后还要用原始位，它会重新序列化）。
        const bool stripped = xbgtasix::rootsig::strip_blob_for_pc(blob, blob_size, &bits, &at);
        // ★ 2026-11-25：dump 从"剥离成功分支"里挪出来。
        // 原来只在剥离成功时落盘，于是另一个标题（标志位是 0xC00，旧掩码认不出）
        // 既没有产物也没有日志 —— 静默失效根本看不见。现在不管剥没剥成都落盘。
        dump_root_sig(blob, blob_size, flags_before);
        static std::atomic<int> n{0};
        const int k = n.fetch_add(1, std::memory_order_relaxed);
        if (k < 16) {
            if (stripped) {
                xbgtasix::logf("[d3d12_xs] 消费端根签名剥离：blob=%p size=%zu flags=0x%08X "
                               "主机位=0x%x 位置=+%zu（桌面不收带主机位的 blob）",
                               static_cast<void*>(blob), blob_size, flags_before, bits, at);
            } else {
                xbgtasix::logf("[d3d12_xs] 消费端根签名未剥：blob=%p size=%zu flags=0x%08X"
                               "（没有可剥的主机位：要么本来就是 PC 值，要么掩码不认这个标题）",
                               static_cast<void*>(blob), blob_size, flags_before);
            }
        }
    }
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const auto vt = *reinterpret_cast<void***>(static_cast<ID3D12Device*>(proxy->pc));
    const std::size_t pc_index = N;
    static std::atomic<int> budget{32};
    const uintptr_t ret = catch_deep("槽16/12 转发", [&]() -> uintptr_t {
        return reinterpret_cast<Fn>(vt[pc_index])(proxy->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
    });
    if (budget.fetch_sub(1, std::memory_order_relaxed) > 0) {
        unsigned long long caller = 0;
        HMODULE mod = nullptr;
        const auto* ra = static_cast<const unsigned char*>(__builtin_return_address(0));
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(ra), &mod) && mod) {
            caller = reinterpret_cast<unsigned long long>(ra) -
                     reinterpret_cast<unsigned long long>(mod);
        }
        // 第 5 参是 ppv：把**创建出来的桌面对象指针**也记下来。
        // 之后崩在"某个对象的槽 N 是 0"时，就能一眼对上它是不是这里给的裸对象。
        void* created = nullptr;
        if (a5) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(a5), &mbi, sizeof(mbi)) == sizeof(mbi) &&
                mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
                created = *reinterpret_cast<void**>(a5);
            }
        }
        xbgtasix::logf("[d3d12_xs] 槽%zu 转发(vt[%zu]) a1=0x%llx a2=0x%llx a3=0x%llx "
                       "调用方=+0x%llX -> hr=0x%08lx out=%p",
                       N, pc_index, static_cast<unsigned long long>(a1),
                       static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
                       caller, static_cast<unsigned long>(ret & 0xFFFFFFFFULL), created);
        if (created) log_object_vt("  ↳ 创建出的对象", created);
    }
    return ret;
}

// 主机槽 62 = compute PSO 创建。实测参数（12 参 dump）：
//   a = D3D12_COMPUTE_PIPELINE_STATE_DESC*（+0x00 pRootSignature / +0x08 DXBC 字节码 /
//       +0x10 长度 0x1410=5136），d = IID 形态指针，f = 0xffffffff00000002。
// 观察到的这条 ABI 与槽 25 一样是"输出不经标准 out 参数"的风格，因此先试两种返回：
//   XBGTASIX_PSO62_RET=ptr（默认）-> 成功时把 PSO 指针放 RAX
//   XBGTASIX_PSO62_RET=hr         -> 成功时返回 S_OK
// 两种都会把 PSO 缓存起来，日志里能看出游戏到底吃哪一种。
// 定义在下方（主机对象代理）；这里先声明，供槽 62 写回使使用。
inline void* wrap_host_object(IUnknown* pc, const char* kind);

inline ID3D12PipelineState* g_last_good_compute_pso = nullptr;

inline std::uintptr_t WINAPI create_compute_pso_x(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0,
                                                  UINT64 c = 0, UINT64 d = 0, UINT64 e = 0,
                                                  UINT64 f = 0, UINT64 g = 0, UINT64 h = 0,
                                                  UINT64 i = 0, UINT64 j = 0, UINT64 k = 0,
                                                  UINT64 l = 0, UINT64 m = 0, UINT64 n = 0,
                                                  UINT64 o = 0, UINT64 p = 0) {
    (void)b; (void)c; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l;
    (void)m; (void)n; (void)o; (void)p;
    // 调用方 RVA：同一条槽有多个调用点，只有反汇编确认过的那一个把 e 当 ppPSO。
    // 按调用点分组，才能判断"是否某个调用点的 e 不是输出槽"。
    unsigned long long caller_rva = 0;
    {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            caller_rva = reinterpret_cast<unsigned long long>(caller) -
                         reinterpret_cast<unsigned long long>(mod);
        }
        static std::atomic<int> budget{64};
        if (budget.fetch_sub(1, std::memory_order_relaxed) > 0) {
            xbgtasix::logf("[d3d12_xs] 槽62 调用方=+0x%llX e=0x%llx", caller_rva,
                           static_cast<unsigned long long>(e));
        }
    }

    auto* desc = reinterpret_cast<const D3D12_COMPUTE_PIPELINE_STATE_DESC*>(a);
    auto* riid = reinterpret_cast<const IID*>(d);
    static std::atomic<int> calls{0};
    const int seq = calls.fetch_add(1, std::memory_order_relaxed) + 1;

    // pso62 防御：只有 desc/riid/字节码都"看起来可读"时才去碰驱动。
    // 没有这层校验时，任何拿垃圾指针调用本槽的代码（包括测试）都会把驱动带崩。
    auto readable = [](const void* p, SIZE_T n) -> bool {
        if (!p || !n) return false;
        MEMORY_BASIC_INFORMATION m{};
        if (!VirtualQuery(p, &m, sizeof(m))) return false;
        if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        const auto start = reinterpret_cast<const char*>(p);
        const auto end = start + n;
        const auto region_end = static_cast<const char*>(m.BaseAddress) + m.RegionSize;
        return end <= region_end;
    };
    const bool desc_ok =
        readable(desc, sizeof(D3D12_COMPUTE_PIPELINE_STATE_DESC)) &&
        readable(desc->CS.pShaderBytecode, static_cast<SIZE_T>(desc->CS.BytecodeLength)) &&
        desc->CS.BytecodeLength > 0 && desc->CS.BytecodeLength < (64u << 20) &&
        (desc->pRootSignature == nullptr || readable(desc->pRootSignature, 8));
    if (!desc_ok) {
        if (seq <= 12)
            xbgtasix::logf("[d3d12_xs] 槽62 拒绝：desc/字节码不可读（desc=%p len=%llu）",
                           static_cast<const void*>(desc),
                           desc ? static_cast<unsigned long long>(desc->CS.BytecodeLength) : 0ULL);
        return static_cast<std::uintptr_t>(E_INVALIDARG);
    }

    // 可选：把 shader 字节码落盘（XBGTASIX_DUMP_SHADERS=<目录>）。
    // 两个驱动（Intel igc / NVIDIA）都在编译这批 DXBC 时崩溃，需要把产物拿出来离线分析
    // 它的 DXBC 分块结构（是否含主机专有的 XDAT/FSSM 块、程序块类型是什么）。
    {
        char dir[MAX_PATH] = {0};
        if (GetEnvironmentVariableA("XBGTASIX_DUMP_SHADERS", dir, sizeof(dir)) > 0 && dir[0]) {
            CreateDirectoryA(dir, nullptr);
            char path[MAX_PATH] = {0};
            std::snprintf(path, sizeof(path), "%s\\cs_%02d_len%llu.bin", dir, seq,
                          desc ? static_cast<unsigned long long>(desc->CS.BytecodeLength) : 0ULL);
            HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                DWORD wrote = 0;
                WriteFile(f, desc->CS.pShaderBytecode,
                          static_cast<DWORD>(desc->CS.BytecodeLength), &wrote, nullptr);
                CloseHandle(f);
            }
        }
    }

    // shader 的 RTS0：DXBC 容器里除程序块外还有 RTS0（它编译时用的 root signature）。
    // 如果它声明的是主机语义（memory-based ABI 等），桌面驱动会按错误 ABI 编译 ->
    // 实测 Intel/NVIDIA 两个驱动都在这里崩。所以在创建前对**字节码副本**做同样的剥离。
    std::vector<unsigned char> sanitized;
    const void* bytecode = desc ? desc->CS.pShaderBytecode : nullptr;
    {
        const std::size_t len = desc ? static_cast<std::size_t>(desc->CS.BytecodeLength) : 0;
        // 默认关闭：实测剥离 shader 的 RTS0 会让进度退步（3376 -> 2860 行），
        // 说明程序块与 RTS0 的一致性被破坏。保留为显式实验开关。
        char sr[8] = {0};
        const bool want_strip =
            GetEnvironmentVariableA("XBGTASIX_STRIP_SHADER_RTS0", sr, sizeof(sr)) > 0 && sr[0] == '1';
        if (want_strip && bytecode && len >= 32 && len <= (64u << 20) &&
            std::memcmp(bytecode, "DXBC", 4) == 0) {
            sanitized.assign(static_cast<const unsigned char*>(bytecode),
                             static_cast<const unsigned char*>(bytecode) + len);
            std::uint32_t bits = 0;
            std::size_t at = 0;
            if (xbgtasix::rootsig::strip_blob_for_pc(sanitized.data(), sanitized.size(), &bits, &at)) {
                bytecode = sanitized.data();
                static std::atomic<int> nsh{0};
                if (nsh.fetch_add(1, std::memory_order_relaxed) < 8) {
                    xbgtasix::logf("[d3d12_xs] 槽62 shader 的 RTS0 也剥了主机位 0x%x（位置 +%zu）",
                                   bits, at);
                }
            }
        }
    }

    // 诊断（XBGTASIX_DUMP_SHADERS=1）：把每个 compute shader 在**调用前**落盘。
    // 进程是在 vkd3d 里被 Vulkan 致命错误直接退出(3)的，拿不到返回值，
    // 所以"最后一个文件"就是让 vkCreateComputePipelines 失败的那个 shader。
    {
        const std::size_t dump_len =
            desc ? static_cast<std::size_t>(desc->CS.BytecodeLength) : 0;
        char db[8] = {0};
        if (bytecode && dump_len && GetEnvironmentVariableA("XBGTASIX_DUMP_SHADERS", db, sizeof(db)) > 0 &&
            db[0] == '1') {
            char name[96];
            std::snprintf(name, sizeof(name), "shaders_dump/pso_%03d_len%llu.dxil", seq,
                          static_cast<unsigned long long>(dump_len));
            CreateDirectoryA("shaders_dump", nullptr);
            if (FILE* f = std::fopen(name, "wb")) {
                std::fwrite(bytecode, 1, dump_len, f);
                std::fclose(f);
            }
        }
    }

    const auto code = std::span{static_cast<const std::byte*>(bytecode), desc->CS.BytecodeLength};
#if defined(XBGTASIX_SHADER_BRIDGE)
    static const auto translate_digest = [] {
        std::array<char, 33> value{};
        if (GetEnvironmentVariableA("XBGTASIX_PSO62_TRANSLATE_DXBC", value.data(), value.size()) != 32)
            value.fill(0);
        return value;
    }();
    const bool translate_pso = translate_digest[0] &&
        detail::shader_digest_matches(code, {translate_digest.data(), translate_digest.size() - 1});
#else
    constexpr bool translate_pso = false;
#endif
    if (cfg::get().pso62_strict) {
        const auto kind = detail::shader_program_kind(code);
        const int stage = kind ? static_cast<int>(*kind) : -1;
        if (seq <= 64) {
            xbgtasix::logf("[d3d12_xs] slot 62 strict PSO #%d program_kind=%d bytes=%zu", seq,
                           stage, code.size());
        }
        if (kind != detail::compute_shader_kind) {
            xbgtasix::logf("[d3d12_xs] slot 62 rejected non-compute or malformed program kind=%d",
                           stage);
            return static_cast<std::uintptr_t>(E_INVALIDARG);
        }
    } else if (!translate_pso && cfg::get().pso_skip_graphics) {
        // Compatibility fallback for drivers that exit during PSO creation.
        const auto container = std::string_view(reinterpret_cast<const char*>(code.data()), code.size());
        if ((container.find("ISG1") != container.npos || container.find("OSG1") != container.npos) &&
            g_last_good_compute_pso) {
            static std::atomic<unsigned> skipped{0};
            if (skipped.fetch_add(1, std::memory_order_relaxed) < 8) {
                const auto kind = detail::shader_program_kind(code);
                xbgtasix::logf("[d3d12_xs] slot 62 legacy PSO #%d program_kind=%d reused=%p", seq,
                               kind ? static_cast<int>(*kind) : -1,
                               static_cast<void*>(g_last_good_compute_pso));
            }
            g_last_good_compute_pso->AddRef();
            if (e) *reinterpret_cast<void**>(e) = g_last_good_compute_pso;
            return S_OK;
        }
    }

    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = E_INVALIDARG;
    if (desc && riid) {
        // 主机 desc 的 pRootSignature 是我们的代理对象：转交给桌面时需要原生对象。
        D3D12_COMPUTE_PIPELINE_STATE_DESC pc = *desc;
        if (bytecode && bytecode != desc->CS.pShaderBytecode) pc.CS.pShaderBytecode = bytecode;
        hr = catch_deep("槽62 CreateComputePipelineState", [&] {
            auto* device = static_cast<ID3D12Device*>(self->pc);
#if defined(XBGTASIX_SHADER_BRIDGE)
            if (translate_pso) {
                xbgtasix::logf("[d3d12_xs] slot 62 translating PSO #%d DXBC=%s", seq, translate_digest.data());
                return detail::create_translated_compute_pipeline(device, self->stream_roots, pc, *riid, &pso);
            }
#endif
            return device->CreateComputePipelineState(&pc, *riid, reinterpret_cast<void**>(&pso));
        });
    }
    // 前 12 次全打；**之后只要失败就打**（失败是游戏走错误分支/抛异常的直接原因）
    if (seq <= 12 || FAILED(hr)) {
        xbgtasix::logf("[d3d12_xs] 槽62 compute PSO #%d：desc=%p shader=%p len=%llu -> hr=0x%08lx pso=%p",
                       seq, static_cast<const void*>(desc),
                       desc ? desc->CS.pShaderBytecode : nullptr,
                       desc ? static_cast<unsigned long long>(desc->CS.BytecodeLength) : 0ULL,
                       static_cast<unsigned long>(hr), static_cast<void*>(pso));
        xbgtasix::logf("[d3d12_xs] 槽62 全部参数: a=0x%llx b=0x%llx c=0x%llx d=0x%llx e=0x%llx "
                       "f=0x%llx g=0x%llx h=0x%llx i=0x%llx j=0x%llx k=0x%llx l=0x%llx",
                       static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c), static_cast<unsigned long long>(d),
                       static_cast<unsigned long long>(e), static_cast<unsigned long long>(f),
                       static_cast<unsigned long long>(g), static_cast<unsigned long long>(h),
                       static_cast<unsigned long long>(i), static_cast<unsigned long long>(j),
                       static_cast<unsigned long long>(k), static_cast<unsigned long long>(l));
        xbgtasix::logf("[d3d12_xs] 槽62 参数 13-16: m=0x%llx n=0x%llx o=0x%llx p=0x%llx",
                       static_cast<unsigned long long>(m), static_cast<unsigned long long>(n),
                       static_cast<unsigned long long>(o), static_cast<unsigned long long>(p));
    }
    // **签名已确证**（反汇编 XboxBvhBuilder+0xC4E1 的调用点）：
    //     mov (%rcx),%rax / mov %r9,%rdi          ; rdi 保存输出指针
    //     mov 0x1f0(%rax),%r10                    ; 槽 62
    //     lea 0x38(%rsp),%rdx                     ; arg2 = desc
    //     mov %r9,0x28(%rsp)                      ; arg6 = 输出指针
    //     lea <IID>,%rax / mov %rax,0x20(%rsp)    ; arg5 = IID
    //     xor %r9d,%r9d                           ; arg4 = 0
    //     call *%r10
    // 对照我们的参数：a=desc b=0 c=0 d=IID e=输出指针 => **e 就是 ppPSO**。
    // 调用方随后 `mov (%rdi),%rcx; mov (%rcx),%rax; call *0x30(%rax)`，
    // 即若 *e 为空就会空指针崩溃（这就是 XboxBvhBuilder+0xC4F3 那次）。
    // 所以默认写回；只在"可写且当前为空"时写，避免覆盖调用方已有对象。
    {
        char om[16] = {0};
        GetEnvironmentVariableA("XBGTASIX_PSO62_OUT", om, sizeof(om));
        // 默认写回；XBGTASIX_PSO62_OUT=0 可关闭（用于对照实验）。
        const bool write_out = (om[0] != '0');
        // 只在"请求的 IID 就是 ID3D12PipelineState"时才写回。
        // 理由：同一条槽有多个调用点，只有 XboxBvhBuilder 那个（已反汇编确认）
        // 把 e 当 ppPSO；别处若传了别的 IID，e 很可能不是输出槽，写它会破坏内存
        // （实测出现了 0xC0000409 fail-fast）。
        static const IID kPsoIid = __uuidof(ID3D12PipelineState);
        bool iid_is_pso = false;
        if (riid) {
            static std::atomic<int> guidlog{0};
            if (guidlog.fetch_add(1, std::memory_order_relaxed) < 4) {
                const auto* g = reinterpret_cast<const unsigned char*>(riid);
                xbgtasix::logf("[d3d12_xs] 槽62 IID = {%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                               *reinterpret_cast<const unsigned int*>(g),
                               *reinterpret_cast<const unsigned short*>(g + 4),
                               *reinterpret_cast<const unsigned short*>(g + 6), g[8], g[9], g[10],
                               g[11], g[12], g[13], g[14], g[15]);
            }
            iid_is_pso = (std::memcmp(riid, &kPsoIid, sizeof(IID)) == 0);
        }
        if (write_out && iid_is_pso && SUCCEEDED(hr) && pso) {
            auto* slot = reinterpret_cast<void**>(e);
            // 允许覆盖：签名已确证 e 是 ppPSO，同一个输出槽会被多次复用，
            // 之前要求"当前为空"才写，导致第 2 次以后拿到旧对象/空对象。
            if (!translate_pso) g_last_good_compute_pso = pso;
            if (readable(slot, sizeof(void*))) {
                void* before = *slot;
                // 包一层 16 槽主机代理：桌面的 ID3D12PipelineState 只有 9 项 vtable，
                // 游戏按主机布局访问槽 9..（实测 game+0x1884FE `call *0x48(%rax)`）会读到 0，
                // 变成"执行地址 0"。0..2 我们自己的 IUnknown，3..8 原样转发，9..15 记录桩。
                // 实验结论（2026-11-26）：把 PSO 换成主机代理**没有**解开槽 9 那一枪，
                // 反而让运行更容易落到"短跑"（2643 行 / 退出码 3）。所以先退回裸对象，
                // 代理能力留在 wrap_host_object 里，等确认了 vkd3d 不会按类型强转再启用。
                void* wrapped = nullptr;
                *slot = wrapped ? wrapped : pso;
                xbgtasix::logf("[d3d12_xs] 槽62 写回 *e：%p -> %p（主机代理 %p）", before,
                               static_cast<void*>(pso), *slot);
            } else {
                xbgtasix::logf("[d3d12_xs] 槽62 写回 *e 失败：e=%p 不可写", static_cast<void*>(slot));
            }
        }
    }

    // **必须返回 HRESULT**（默认）。调用点 14000c4e6 是 `js <失败分支>`
    // （失败分支直接 throw），所以 EAX 只有非负才算成功。
    // 之前默认返回 PSO 指针，低 32 位常 >= 0x80000000 -> 被当成负数 -> 必走失败分支投异常。
    // 对象通过 *e 交给调用方，不经返回值。
    char mode[16] = {0};
    GetEnvironmentVariableA("XBGTASIX_PSO62_RET", mode, sizeof(mode));
    if (mode[0] == 'p') return reinterpret_cast<std::uintptr_t>(pso);   // 对照用，已知会失败
    return static_cast<std::uintptr_t>(SUCCEEDED(hr) ? hr : hr);
}

// 主机槽 74：游戏在同一处 `call *0x250(%rax)`（0x250/8 = 74）后
// `test eax,eax / jns ok / int3` —— **必须返回非负**，否则整个初始化断言。
// 语义未知，先按"记录参数 + 返回 S_OK"处理（游戏只检查成败）。
inline HRESULT WINAPI slot74_ok(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                UINT64 d = 0, UINT64 e = 0, UINT64 f = 0, UINT64 g = 0,
                                UINT64 h = 0) {
    (void)self; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h;
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 8) {
        xbgtasix::logf("[d3d12_xs] 槽74 调用 a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> S_OK",
                       static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
    }
    return S_OK;
}

// ---------------------------------------------------------------------------
// 通用"主机对象代理"（ObjProxy）
//
// 背景：桌面 vkd3d 对象只有 9 项 vtable（IUnknown + 6），而标题按**主机**布局访问，
// 槽 9 及其之后是主机扩展。裸对象在这类调用上读到 0 → "执行地址 0" 的 0xC0000005。
// 实测宿：game+0x1884FE `call *0x48(%rax)`（槽 9），对象 vtable 只有 9 项非空。
//
// 做法：0/1/2 = IUnknown 返代理自己；3..8 原样转发桌面同号槽（这部分布局一致）；
// 9..15 = 记录型桩（返回 S_OK 并记一行）。绝不把桌面裸指针交出去。
// ---------------------------------------------------------------------------
struct ObjProxy {
    void** vt;
    IUnknown* pc;
    unsigned long long refs;
    const char* kind;
};

template <unsigned IDX>
static uintptr_t WINAPI obj_fwd(ObjProxy* s, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0,
                                uintptr_t d = 0, uintptr_t e = 0, uintptr_t f = 0, uintptr_t g = 0,
                                uintptr_t h = 0) {
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t);
    auto** vt = *reinterpret_cast<void***>(s->pc);
    return reinterpret_cast<Fn>(vt[IDX])(s->pc, a, b, c, d, e, f, g, h);
}

static HRESULT WINAPI obj_qi(ObjProxy* s, const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (!riid) return E_POINTER;
    ++s->refs;
    *ppv = s;
    return S_OK;
}
static unsigned long WINAPI obj_add_ref(ObjProxy* s) { return ++s->refs; }
static unsigned long WINAPI obj_release(ObjProxy* s) {
    if (--s->refs == 0) {
        s->pc->Release();
        delete s;
        return 0;
    }
    return static_cast<unsigned long>(s->refs);
}

template <unsigned N>
static uintptr_t WINAPI obj_trap(ObjProxy* s, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0,
                                 uintptr_t d = 0) {
    static int seen = 0;
    if (seen++ < 4) {
        xbgtasix::logf("[d3d12_xs] %s 主机槽 %u 被调用 a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> S_OK(桩)",
                       s->kind, N, static_cast<unsigned long long>(a),
                       static_cast<unsigned long long>(b), static_cast<unsigned long long>(c),
                       static_cast<unsigned long long>(d));
    }
    return S_OK;
}

static void** obj_vtable(const char* kind, int) {
    // 每种 kind 一份静态 vtable（内容相同，只是便于排查时区分）。
    (void)kind;
    static void** vt = []() {
        auto** v = new void*[16];
        v[0] = reinterpret_cast<void*>(&obj_qi);
        v[1] = reinterpret_cast<void*>(&obj_add_ref);
        v[2] = reinterpret_cast<void*>(&obj_release);
        v[3] = reinterpret_cast<void*>(&obj_fwd<3>);
        v[4] = reinterpret_cast<void*>(&obj_fwd<4>);
        v[5] = reinterpret_cast<void*>(&obj_fwd<5>);
        v[6] = reinterpret_cast<void*>(&obj_fwd<6>);
        v[7] = reinterpret_cast<void*>(&obj_fwd<7>);
        v[8] = reinterpret_cast<void*>(&obj_fwd<8>);
        v[9] = reinterpret_cast<void*>(&obj_trap<9>);
        v[10] = reinterpret_cast<void*>(&obj_trap<10>);
        v[11] = reinterpret_cast<void*>(&obj_trap<11>);
        v[12] = reinterpret_cast<void*>(&obj_trap<12>);
        v[13] = reinterpret_cast<void*>(&obj_trap<13>);
        v[14] = reinterpret_cast<void*>(&obj_trap<14>);
        v[15] = reinterpret_cast<void*>(&obj_trap<15>);
        return v;
    }();
    return vt;
}

inline void* wrap_host_object(IUnknown* pc, const char* kind) {
    if (!pc) return nullptr;
    pc->AddRef();
    return new ObjProxy{obj_vtable(kind, 0), pc, 1, kind};
}

inline ID3D12CommandAllocator* unwrap_list_allocator(ID3D12CommandAllocator* allocator) {
    if (!allocator) return nullptr;
    auto* native = unwrap_command_allocator(allocator);
    if (native != allocator) return native;
    void** vtable = nullptr;
    std::memcpy(&vtable, allocator, sizeof(vtable));
    if (vtable != obj_vtable("CommandAllocator", 0)) return allocator;
    return static_cast<ID3D12CommandAllocator*>(reinterpret_cast<ObjProxy*>(allocator)->pc);
}

// 主机槽 41 = **CreateCommandSignature**（IID 已确证：{C36A797C-EC80-4F0A-8985-A7B2475082D1}
// = ID3D12CommandSignature，见 vkd3d_d3d12.idl:3213）。
//
// 证据链：
//   1) 调用点 game+0x2479554 / 0x2479590 / 0x24795CC，形状 `call *0x148(%rax)`（0x148/8=41），
//      参数 (device, desc, 0, riid, ppv)，ppv 分别落在 game+0x75E75D8/E0/E8 三个连续全局上；
//   2) 真机 dump（长跑日志）：
//        desc: 00000010 00000001 701ffad0 00000000   → ByteStride=0x10 NumArgumentDescs=1 pArgDescs NodeMask=0
//        argDesc: Type=0（DRAW）      / Type=1（DRAW_INDEXED）
//      与桌面 D3D12_COMMAND_SIGNATURE_DESC 布局**逐字段一致**，Type 编号也和桌面枚举相同；
//   3) 它是窗口初始化函数里三次调用的第一步，`js` 早退会让帧环（game+0x75DF268）永远不初始化，
//      随后 game+0x24844A9 往 `[ring + (idx%3)*0x48]` 一写就 0xC0000005。
//
// 所以按桌面 CreateCommandSignature 真实现，只做形状校验：Type 超出桌面枚举就明确失败并记日志，
// 绝不把主机值原样喂给 vkd3d（那会得到 "Unsupported indirect argument type: 105"）。
// ---------------------------------------------------------------------------
// 命令签名代理对象（SigProxy）
//
// 为什么需要：桌面 ID3D12CommandSignature 只有 4 个槽（IUnknown + GetDesc），而标题按**主机**
// 布局去调它 —— 实测 game+0x1884FE `call *0x48(%rax)`（槽 9）读到的就是 vtable 之外的垃圾，
// 表现为"执行地址 0"的 0xC0000005。裸返回桌面对象在这条路径上必崩。
//
// 所以给一层 16 槽代理：0/1/2 转发 IUnknown、3 转发 GetDesc、4..15 是记录型桩
// （返回 S_OK 并记一次"槽 N 被调用"），既不假造语义，也让下一堵墙露出来。
// ---------------------------------------------------------------------------
struct SigProxy {
    void** vt;
    ID3D12CommandSignature* pc;
    unsigned long long refs;
};
void* g_sig_vt[16];

static HRESULT WINAPI sig_qi(SigProxy* s, const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (!riid) return E_POINTER;
    // 关键：**绝不能把桌面裸指针交出去**。实测标题 QI 到别的 IID 后把结果存进
    // game+0x75DF220 那张表，随后按主机布局调槽 9（`call *0x48(%rax)`），
    // 桌面对象 vtable 只有 4 槽 → 读到 0 → "执行地址 0" 的 0xC0000005。
    // 所以认识的 IID 一律回代理自己，不认识的就明确 E_NOINTERFACE（并记一条）。
    if (*riid == __uuidof(IUnknown) || *riid == __uuidof(ID3D12Object) ||
        *riid == __uuidof(ID3D12DeviceChild) || *riid == __uuidof(ID3D12Pageable) ||
        *riid == __uuidof(ID3D12CommandSignature)) {
        ++s->refs;
        *ppv = s;
        return S_OK;
    }
    char t[40]{};
    const auto* g = reinterpret_cast<const unsigned char*>(riid);
    snprintf(t, sizeof(t), "%08x-%04x-%04x", *reinterpret_cast<const unsigned*>(g),
             *reinterpret_cast<const unsigned short*>(g + 4), *reinterpret_cast<const unsigned short*>(g + 6));
    static int seen = 0;
    if (seen++ < 4) {
        xbgtasix::logf("[d3d12_xs] 命令签名代理 QI(%s) -> E_NOINTERFACE（不交裸桌面对象）", t);
    }
    return E_NOINTERFACE;
}
static unsigned long WINAPI sig_add_ref(SigProxy* s) { return ++s->refs; }
static unsigned long WINAPI sig_release(SigProxy* s) {
    if (--s->refs == 0) {
        s->pc->Release();
        delete s;
        return 0;
    }
    return static_cast<unsigned long>(s->refs);
}
template <unsigned N>
static HRESULT WINAPI sig_trap(SigProxy*, unsigned long long a = 0, unsigned long long b = 0,
                               unsigned long long c = 0, unsigned long long d = 0) {
    static int seen = 0;
    if (seen++ < 4) {
        xbgtasix::logf("[d3d12_xs] 命令签名主机槽 %u 被调用 a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> S_OK(桩)",
                       N, a, b, c, d);
    }
    return S_OK;
}

template <std::size_t... N>
static void** make_sig_vtable(std::index_sequence<N...>) {
    return new void*[16]{reinterpret_cast<void*>(&sig_qi), reinterpret_cast<void*>(&sig_add_ref),
                         reinterpret_cast<void*>(&sig_release), reinterpret_cast<void*>(&sig_trap<3>),
                         reinterpret_cast<void*>(&sig_trap<4>), reinterpret_cast<void*>(&sig_trap<5>),
                         reinterpret_cast<void*>(&sig_trap<6>), reinterpret_cast<void*>(&sig_trap<7>),
                         reinterpret_cast<void*>(&sig_trap<8>), reinterpret_cast<void*>(&sig_trap<9>),
                         reinterpret_cast<void*>(&sig_trap<10>), reinterpret_cast<void*>(&sig_trap<11>),
                         reinterpret_cast<void*>(&sig_trap<12>), reinterpret_cast<void*>(&sig_trap<13>),
                         reinterpret_cast<void*>(&sig_trap<14>), reinterpret_cast<void*>(&sig_trap<15>)};
}

static void** sig_vtable() {
    static void** vt = make_sig_vtable(std::make_index_sequence<16>{});
    return vt;
}

inline HRESULT WINAPI create_command_signature_x(DeviceProxy* self, const void* desc, void* root_sig,
                                                 const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!desc || !riid) return E_INVALIDARG;

    const auto* host = static_cast<const D3D12_COMMAND_SIGNATURE_DESC*>(desc);
    static std::atomic<int> n{0};
    const bool log = n.fetch_add(1, std::memory_order_relaxed) < 8;

    D3D12_COMMAND_SIGNATURE_DESC pc{};
    D3D12_INDIRECT_ARGUMENT_DESC args[8]{};
    const UINT count = host->NumArgumentDescs < 8 ? host->NumArgumentDescs : 8;
    pc.ByteStride = host->ByteStride;
    pc.NumArgumentDescs = count;
    pc.NodeMask = host->NodeMask;
    pc.pArgumentDescs = args;
    for (UINT i = 0; i < count; ++i) {
        args[i] = host->pArgumentDescs[i];
        // 主机独有的间接参数类型（实测 105 = 0x69，stride=12）。桌面枚举里 stride=12 的
        // 只有 DISPATCH 家族（ThreadGroupCountX/Y/Z 三个 u32）。默认映射到 DISPATCH(2)，
        // 可用 XBGTASIX_INDIRECT105=8 改成 DISPATCH_MESH(8) 做对照实验。
        if (static_cast<unsigned>(args[i].Type) == 105u) {
            static const unsigned mapped = []() {
                char buf[8]{};
                const DWORD n = ::GetEnvironmentVariableA("XBGTASIX_INDIRECT105", buf, sizeof(buf));
                const unsigned v = (n > 0) ? static_cast<unsigned>(std::strtoul(buf, nullptr, 0)) : 2u;
                return v <= 8u ? v : 2u;
            }();
            xbgtasix::logf("[d3d12_xs] 槽41 主机间接类型 105 -> 桌面 %u（stride=%u，按 DISPATCH 家族试）",
                           mapped, pc.ByteStride);
            args[i].Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(mapped);
            continue;
        }
        if (static_cast<unsigned>(args[i].Type) > static_cast<unsigned>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)) {
            // 主机独有的间接参数类型（实测 105）。桌面没有对应枚举，先把整条描述打全：
            //   stride / num / 每一项 Type 与其后 8 字节（Slot 或常量），
            // 再看它被用在哪条 ExecuteIndirect 上，才能定映射。宁可明确失败，也别喂给 vkd3d。
            xbgtasix::logf("[d3d12_xs] 槽41 CreateCommandSignature 拒绝：stride=%u num=%u arg[%u] Type=%u",
                           pc.ByteStride, pc.NumArgumentDescs, i, static_cast<unsigned>(args[i].Type));
            for (UINT k = 0; k < count; ++k) {
                const auto* raw = reinterpret_cast<const uint32_t*>(&host->pArgumentDescs[k]);
                xbgtasix::logf("[d3d12_xs]   arg[%u]: %08x %08x %08x", k, raw[0], raw[1], raw[2]);
            }
            return E_INVALIDARG;
        }
    }

    // 先建桌面对象，再包一层主机 16 槽代理（裸对象在槽 9 上会崩，见上面的说明）。
    ID3D12CommandSignature* raw = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateCommandSignature(
        &pc, static_cast<ID3D12RootSignature*>(root_sig), __uuidof(ID3D12CommandSignature),
        reinterpret_cast<void**>(&raw));
    if (SUCCEEDED(hr) && raw) {
        auto* proxy = new SigProxy{sig_vtable(), raw, 1};
        *ppv = proxy;
    }
    if (log) {
        xbgtasix::logf("[d3d12_xs] 槽41 CreateCommandSignature: stride=%u num=%u arg0.Type=%u "
                       "rootSig=%p -> hr=0x%08lx sig=%p",
                       pc.ByteStride, pc.NumArgumentDescs,
                       count ? static_cast<unsigned>(args[0].Type) : 0u, root_sig,
                       static_cast<unsigned long>(hr), *ppv);
    }
    return hr;
}

// 主机槽 86：调用点 game+0x2479A87 `call *0x2b0(%rax)`，形态
//   (rcx=device, rdx=?, r8=<.rdata 指针，疑似 IID>, r9=<可写局部，疑似 out>)
// 像一个"创建型"调用。语义未知：先记录 IID 与 out，再返回 S_OK 试探游戏是否只查成败。
inline HRESULT WINAPI slot86_probe(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                   UINT64 d = 0, UINT64 e = 0, UINT64 f = 0, UINT64 g = 0,
                                   UINT64 h = 0) {
    (void)self; (void)b; (void)c; (void)f; (void)g; (void)h;
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 6) {
        char guid[64] = "<不可读>";
        MEMORY_BASIC_INFORMATION m{};
        if (c && VirtualQuery(reinterpret_cast<LPCVOID>(c), &m, sizeof(m)) && m.State == MEM_COMMIT &&
            !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            const auto* q = reinterpret_cast<const unsigned char*>(c);
            std::snprintf(guid, sizeof(guid), "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                          *reinterpret_cast<const unsigned int*>(q),
                          *reinterpret_cast<const unsigned short*>(q + 4),
                          *reinterpret_cast<const unsigned short*>(q + 6), q[8], q[9], q[10], q[11],
                          q[12], q[13], q[14], q[15]);
        }
        xbgtasix::logf("[d3d12_xs] 槽86 调用 a=0x%llx b=0x%llx c=%s d=0x%llx -> S_OK（试探）",
                       static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       guid, static_cast<unsigned long long>(d));
    }
    (void)a; (void)d; (void)e;
    return S_OK;
}

// 主机槽 132：调用点 game+0x24745E4 `call *0x420(%rax)`，
// 形态 (设备代理, edx=3)，返回值未被检查；紧随其后的是
// XMemFree -> SetUnhandledExceptionFilter -> int3 的"决定终止"路径。
// 先按"记录参数 + S_OK"试探（与槽 74 同样的处理）。
inline HRESULT WINAPI slot132_ok(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                 UINT64 d = 0) {
    (void)self; (void)c; (void)d;
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 8) {
        xbgtasix::logf("[d3d12_xs] 槽132 调用 a=0x%llx b=0x%llx -> S_OK（试探）",
                       static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
    }
    return S_OK;
}

inline HRESULT WINAPI create_command_allocator_x(DeviceProxy* self, D3D12_COMMAND_LIST_TYPE type,
                                                 const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!riid) return E_POINTER;
    if (!CommandAllocatorProxy::supports(*riid)) return E_NOINTERFACE;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> native;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateCommandAllocator(type, IID_PPV_ARGS(&native));
    if (FAILED(hr)) return hr;
    auto* owner = reinterpret_cast<IUnknown*>(self);
    auto* proxy = new (std::nothrow) CommandAllocatorProxy{&kCommandAllocatorVtable, native.Get(), owner};
    if (!proxy) return E_OUTOFMEMORY;
    native.Detach();
    add_ref(self);
    *ppv = proxy;
    return S_OK;
}

inline HRESULT WINAPI create_heap_x(DeviceProxy* self, const D3D12_HEAP_DESC* desc, const GUID* riid,
                                    void** ppv) {
    ID3D12Heap* heap = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateHeap(
        desc, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
    if (FAILED(hr) || !heap) return hr;
    *ppv = wrap_host_object(heap, "Heap");
    heap->Release();
    xbgtasix::logf("[d3d12_xs] 槽24 CreateHeap size=0x%llx align=0x%llx -> 主机代理 %p",
                   static_cast<unsigned long long>(desc ? desc->SizeInBytes : 0),
                   static_cast<unsigned long long>(desc ? desc->Alignment : 0), *ppv);
    return S_OK;
}
