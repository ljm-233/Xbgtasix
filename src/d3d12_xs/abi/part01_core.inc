
// ID3D12Device11 adds CreateSampler2 to Device10. Spell out the IID because
// some supported MinGW headers stop at ID3D12Device10.
inline constexpr GUID kDevice11 = {0x5405c344, 0xd457, 0x444e,
                                    {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}};
inline constexpr std::size_t kDeviceSlots = 140;
inline constexpr std::size_t kXboxCreateCommandQueueSlot = 8;
inline constexpr std::size_t kCustomHeapPropertiesSlot = 26;
inline constexpr std::size_t kQueueOrOpenHeapSlot = 48;
inline constexpr std::size_t kXboxCreateCommandListSlot = 73;
inline constexpr GUID kObservedXboxCommandListIid = {0xc3827890, 0x4024, 0x474c,
    {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};
inline constexpr GUID kObservedXboxCommandList5Iid = {0x55050859, 0x4024, 0x474c,
    {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};
inline constexpr std::size_t kCommandListSlots = 600;
inline int device_version(REFIID iid) {
    if (iid == __uuidof(ID3D12Device)) return 0;
    if (iid == __uuidof(ID3D12Device1)) return 1;
    if (iid == __uuidof(ID3D12Device2)) return 2;
    if (iid == __uuidof(ID3D12Device3)) return 3;
    if (iid == __uuidof(ID3D12Device4)) return 4;
    if (iid == __uuidof(ID3D12Device5)) return 5;
    if (iid == __uuidof(ID3D12Device6)) return 6;
    if (iid == __uuidof(ID3D12Device7)) return 7;
    if (iid == __uuidof(ID3D12Device8)) return 8;
#ifdef __ID3D12Device9_INTERFACE_DEFINED__
    if (iid == __uuidof(ID3D12Device9)) return 9;
#endif
#ifdef __ID3D12Device10_INTERFACE_DEFINED__
    if (iid == __uuidof(ID3D12Device10)) return 10;
#endif
    if (iid == kDevice11) return 11;
    return -1;
}

namespace detail {

// 把槽 16（CreateRootSignature）收到的 blob 落盘，供 t49_pso_warp 用**游戏自己的**
// 根签名去试编译 shader —— 空根签名必然 E_INVALIDARG，考不出 DXIL 是否合法。
// flags_before_strip：**剥位之前**的 RTS0 段头 flags。
// 落盘内容永远是"即将交给桌面的那一份"（已剥位，桌面才收），
// 原始主机位只留在文件名里 —— 这样"到底剥掉了什么"一眼可见，
// 也不会因为喂给 t49 的 blob 带主机位而被桌面拒绝。
inline void dump_root_sig(const void* blob, std::size_t size, std::uint32_t flags_before_strip) {
    char dir[MAX_PATH] = {0};
    if (GetEnvironmentVariableA("XBGTASIX_DUMP_SHADERS", dir, sizeof(dir)) == 0 || !dir[0]) return;
    if (!blob || size < 32 || size > (1u << 20)) return;
    CreateDirectoryA(dir, nullptr);
    static std::atomic<int> n{0};
    char path[MAX_PATH] = {0};
    std::snprintf(path, sizeof(path), "%s\\rs_%02d_len%zu_flags%08X.bin", dir,
                  n.fetch_add(1, std::memory_order_relaxed) + 1, size, flags_before_strip);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    WriteFile(f, blob, static_cast<DWORD>(size), &wrote, nullptr);
    CloseHandle(f);
}



// 桌面 D3D12 在少数路径上**抛 C++ 异常**而不是返回 HRESULT（实测：
// game+0x1E86853 -> d3d12_xs -> D3D12Core -> ucrtbase -> RaiseException 0xE06D7363）。
// 异常穿透到游戏会直接把它带崩，所以在我们调用驱动的边界上统一收敛成 HRESULT。
template <typename Fn>
inline HRESULT catch_deep(const char* what, Fn&& fn) {
    try {
        return fn();
    } catch (const std::bad_alloc&) {
        xbgtasix::logf("[d3d12_xs] %s 抛 std::bad_alloc -> E_OUTOFMEMORY", what);
        return E_OUTOFMEMORY;
    } catch (const std::exception& e) {
        xbgtasix::logf("[d3d12_xs] %s 抛 std::exception(%s) -> E_FAIL", what, e.what());
        return E_FAIL;
    } catch (...) {
        xbgtasix::logf("[d3d12_xs] %s 抛未知 C++ 异常 -> E_FAIL", what);
        return E_FAIL;
    }
}



inline void* wrap_command_queue(ID3D12CommandQueue* owned_pc_ref);

using Slot = void (WINAPI*)();

struct DeviceProxy {
    const Slot* vtable;
    IUnknown* pc;
    int version;
    std::atomic<ULONG> refs{1};
    FrameEvents frame_events{};
};
static_assert(sizeof(void*) == 8 && offsetof(DeviceProxy, vtable) == 0 &&
              offsetof(DeviceProxy, pc) == 8);

inline ULONG WINAPI add_ref(DeviceProxy* self) {
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline ULONG WINAPI release(DeviceProxy* self) {
    const ULONG refs = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) {
        IUnknown* pc = self->pc;
        delete self;
        pc->Release();
    }
    return refs;
}

inline HRESULT WINAPI query_interface(DeviceProxy* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    const int version = device_version(iid);
    if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D12Object) &&
        (version < 0 || version > self->version)) {
        // Do not expose a raw desktop interface through the Xbox proxy.
        return E_NOINTERFACE;
    }
    *out = self;
    add_ref(self);
    return S_OK;
}

inline D3D12_HEAP_PROPERTIES* WINAPI custom_heap_properties(
    D3D12_HEAP_PROPERTIES* out, DeviceProxy* self, UINT node_mask, D3D12_HEAP_TYPE heap_type) {
    // Measured Xbox entry: RCX is the hidden return buffer, RDX is the device.
    // The desktop virtual method has the same slot but receives those in reverse order.
    using PcCall = D3D12_HEAP_PROPERTIES* (WINAPI*)(IUnknown*, D3D12_HEAP_PROPERTIES*,
                                                   UINT, D3D12_HEAP_TYPE);
    const Slot* pc_vtable;
    std::memcpy(&pc_vtable, self->pc, sizeof(pc_vtable));
    return reinterpret_cast<PcCall>(pc_vtable[kCustomHeapPropertiesSlot])(
        self->pc, out, node_mask, heap_type);
}

inline HRESULT create_wrapped_command_queue(DeviceProxy* self, const void* desc, void** out,
                                            std::size_t slot) {
    auto* pc = static_cast<ID3D12Device*>(self->pc);

    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_INVALIDARG;
    struct QueueDesc {
        INT type;
        INT priority;
        UINT flags;
        UINT node_mask;
    } xbox{};
    static_assert(sizeof(QueueDesc) == 16);
    std::memcpy(&xbox, desc, sizeof(xbox));

    constexpr UINT kDisableTimeout = D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    constexpr UINT kObservedXboxExtraFlag = 0x2;
    UINT flags = xbox.flags;
    if (xbox.type == D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        (flags & ~kDisableTimeout) == kObservedXboxExtraFlag) {
        // No desktop equivalent for the extra flag on this observed compute
        // queue. Preserve the documented timeout bit, if set, and log the change.
        flags &= ~kObservedXboxExtraFlag;
    }
    if ((xbox.type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
         xbox.type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
         xbox.type != D3D12_COMMAND_LIST_TYPE_COPY) || (flags & ~kDisableTimeout)) {
        xbgtasix::logf("[d3d12_xs] slot %zu unsupported queue type=%d flags=0x%x",
                       slot, xbox.type, xbox.flags);
        return E_INVALIDARG;
    }
    const D3D12_COMMAND_QUEUE_DESC translated{
        static_cast<D3D12_COMMAND_LIST_TYPE>(xbox.type), xbox.priority,
        static_cast<D3D12_COMMAND_QUEUE_FLAGS>(flags), xbox.node_mask};
    void* native_queue = nullptr;
    const HRESULT hr = pc->CreateCommandQueue(&translated, __uuidof(ID3D12CommandQueue), &native_queue);
    if (SUCCEEDED(hr) && native_queue) {
        *out = wrap_command_queue(static_cast<ID3D12CommandQueue*>(native_queue));
    }
    xbgtasix::logf("[d3d12_xs] slot %zu -> CreateCommandQueue type=%d priority=%d "
                   "flags=0x%x->0x%x nodeMask=0x%x hr=0x%08lx proxy=%s", slot, xbox.type,
                   xbox.priority, xbox.flags, flags, xbox.node_mask,
                   static_cast<unsigned long>(hr), *out ? "yes" : "no");
    return (*out || FAILED(hr)) ? hr : E_OUTOFMEMORY;
}

// Slot 8 has the same CreateCommandQueue signature on both platforms. The
// title's direct queue needs the proxy for Xbox queue extensions such as PresentX.
inline HRESULT WINAPI create_command_queue_x(DeviceProxy* self, const void* desc,
                                              REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12CommandQueue) && iid != __uuidof(IUnknown) &&
        iid != __uuidof(ID3D12Object) && iid != __uuidof(ID3D12DeviceChild) &&
        iid != __uuidof(ID3D12Pageable)) return E_NOINTERFACE;
    return create_wrapped_command_queue(self, desc, out, kXboxCreateCommandQueueSlot);
}

// Xbox calls slot 48 with the command queue IID. Preserve the desktop slot's
// OpenExistingHeapFromAddress behavior for its existing callers.
inline HRESULT WINAPI queue_or_open_heap(DeviceProxy* self, const void* desc,
                                           REFIID iid, void** out) {
    if (iid == __uuidof(ID3D12CommandQueue))
        return create_wrapped_command_queue(self, desc, out, kQueueOrOpenHeapSlot);
    if (self->version < 3) {
        if (out) *out = nullptr;
        return E_NOINTERFACE;
    }
    return static_cast<ID3D12Device3*>(self->pc)->OpenExistingHeapFromAddress(desc, iid, out);
}

inline HRESULT WINAPI create_descriptor_heap_x(DeviceProxy* self,
    const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out) {
    const HRESULT hr = create_descriptor_heap_proxy(static_cast<ID3D12Device*>(self->pc),
        reinterpret_cast<IUnknown*>(self), desc, iid, out);
    if (desc) {
        xbgtasix::logf("[d3d12_xs] device slot 14 CreateDescriptorHeap type=%u descriptors=%u "
                       "flags=0x%x nodeMask=0x%x hr=0x%08lx", static_cast<unsigned>(desc->Type),
                       desc->NumDescriptors, static_cast<unsigned>(desc->Flags), desc->NodeMask,
                       static_cast<unsigned long>(hr));
    }
    return hr;
}

inline HRESULT WINAPI set_frame_interval_x(DeviceProxy* self, IUnknown* output, UINT interval_us,
                                           UINT periodicity, UINT flags) {
    const HRESULT hr = output || flags != 0 ? E_NOTIMPL : S_OK;
    if (SUCCEEDED(hr)) self->frame_events.set_interval(interval_us);
    xbgtasix::logf("[d3d12_xs] device slot 78 SetFrameIntervalX interval=%u periodicity=%u "
                   "output=%p flags=0x%x hr=0x%08lx",
                   interval_us, periodicity, output, flags, static_cast<unsigned long>(hr));
    return hr;
}

inline HRESULT WINAPI schedule_frame_event_x(DeviceProxy* self, UINT type, UINT offset_us,
                                              const void* block, UINT flags) {
    const HRESULT hr = block || flags != 0 ? E_NOTIMPL : self->frame_events.schedule(type, offset_us);
    xbgtasix::logf("[d3d12_xs] device slot 79 ScheduleFrameEventX type=%u offset=%u block=%p "
                   "flags=0x%x hr=0x%08lx", type, offset_us, block, flags,
                   static_cast<unsigned long>(hr));
    return hr;
}

inline HRESULT WINAPI wait_frame_event_x(DeviceProxy* self, UINT type, UINT timeout_ms,
                                          const void* block, UINT flags, UINT64* token) {
    // 实测调用点 game+0x2482448：`call *0x280(%rax)`（槽 80）+ `js -> int3`，
    // 也就是**只检查返回值非负**。带 flags=0x2 / block 的形态以前会返回 E_NOTIMPL，
    // 直接把游戏送进断言。这里改成"永远成功"：本移植的帧事件是本地实现，
    // 等待语义退化为立即返回（记录参数，便于日后补真实等待）。
    const HRESULT hr = (flags == 0 && !block) ? self->frame_events.wait(type, timeout_ms, token) : S_OK;
    const UINT64 issued = SUCCEEDED(hr) && token ? *token : 0;
    xbgtasix::logf("[d3d12_xs] device slot 80 WaitFrameEventX type=%u timeout=%u block=%p "
                   "flags=0x%x token=0x%llx hr=0x%08lx", type, timeout_ms, block, flags,
                   static_cast<unsigned long long>(issued), static_cast<unsigned long>(hr));
    return hr;
}

inline HRESULT WINAPI frame_statistics_x(DeviceProxy*, UINT64 token, UINT type,
                                         UINT* count, void* stats) {
    if (!count) return E_POINTER;
    if (*count != 0 && stats) {
        std::memset(stats, 0, 0x20);
        *static_cast<UINT*>(stats) = type;
    }
    if (*count != 0) *count = 1;
    xbgtasix::logf("[d3d12_xs] device slot 81 GetFrameStatisticsX token=0x%llx type=%u count=%u",
                   static_cast<unsigned long long>(token), type, *count);
    return S_OK;
}

// 主机扩展桩：**必须带槽号**。以前只打参数、不打槽号，排查时根本没法定位是哪个方法
// （实测日志里出现 a=0x18ede4d0000（看着像描述符 arena 地址）b=... c=0xffffffff，
// 却不知道它属于哪个槽）。签名统一按 4 个 u64 收参数 —— 对"不知道签名"的桩这是唯一
// 安全的做法；但**不能**用它替代已知签名的方法（返回值类型不同，见每个已建模槽位）。
//
// ⚠ 谁来实现主机 PSO 创建（60–67 这一段里的 graphics/compute pipeline state）：
//   真实的 `CreateGraphics/ComputePipelineState` 在这一层就是一次**驱动编译**，冷缓存
//   几十秒。必须用 `xbgtasix::host_stall::scope` 把它包起来（见 include/xbgtasix/host_stall.h），
//   否则标题的开机 hang check 会在 30 s 后把进程杀掉（它数的是"主线程没进展的轮数"，
//   而驱动编译在我们线程里，它看不见进展）。参考 Leonida PR #7858 的同一机制。
//   60–67 这一段现在由下方 `host_pso_slot_stub` 接管：**参数 dump 桩**（默认 E_NOTIMPL），
//   唯一真正调用驱动的地方是 env 开关下的可行性实验，那里已经用 host_stall::scope 包好。
// 把"对象 → 它的 vtable 属于哪个模块 + 偏移"打成一行。
// 为什么：对象地址每次跑都变，但 **vtable 偏移是稳定的**。
// 崩溃现场打印 Rcx 的 vtable 之后，只有创建时也记了同一份偏移，才能对上"这是谁给的"。
inline void log_object_vt(const char* tag, void* obj) {
    if (!obj) {
        xbgtasix::logf("[d3d12_xs] %s = null", tag);
        return;
    }
    void* vt = *reinterpret_cast<void**>(obj);
    HMODULE mod = nullptr;
    if (vt && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(vt), &mod) && mod) {
        wchar_t full[MAX_PATH] = {0};
        GetModuleFileNameW(mod, full, MAX_PATH);
        const wchar_t* base = wcsrchr(full, L'\\');
        char name[96] = {0};
        WideCharToMultiByte(CP_UTF8, 0, base ? base + 1 : full, -1, name, sizeof(name), nullptr, nullptr);
        xbgtasix::logf("[d3d12_xs] %s = %p vt=%s+0x%llX", tag, obj, name,
                       static_cast<unsigned long long>(
                           reinterpret_cast<unsigned long long>(vt) -
                           reinterpret_cast<unsigned long long>(mod)));
    } else {
        xbgtasix::logf("[d3d12_xs] %s = %p vt=%p（不在模块内）", tag, obj, vt);
    }
}

// ---------------------------------------------------------------------------
// 主机槽 57 的探针实现（调用频次最高的未建模槽：40 次）
//
// 证据：调用点 game+0x247757E 是 `call *0x1c8(%rax)`（0x1c8/8 = 57），
// 形参 rdx = 描述符结构、r8 = .rdata 里的 GUID 表（首项是 PSO 的 IID
// {765A30F3-...}）、r9 = 输出槽；调用方在一个循环里对每个条目调一次。
// 判定：这是"批量创建/查询管线对象"一类的创建型调用。
//
// 语义还不知道，所以给一个**可用的哑对象**：16 槽 vtable，每槽记一次调用并返回 S_OK。
// 目的不是让它跑通，而是把"拿到非空对象之后游戏会做什么"采下来。
// ---------------------------------------------------------------------------
struct HostExtDummy {
    void** vt;
};
template <unsigned N>
inline uintptr_t WINAPI host_ext_slot(HostExtDummy*, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0,
                                      uintptr_t d = 0) {
    static int seen = 0;
    if (seen++ < 6) {
        xbgtasix::logf("[d3d12_xs] 槽57 哑对象 槽%u 被调用 a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> S_OK",
                       N, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
    }
    return 0;
}
inline void** host_ext_vtable() {
    static void** vt = []() {
        auto** v = new void*[16];
        v[0] = reinterpret_cast<void*>(&host_ext_slot<0>);
        v[1] = reinterpret_cast<void*>(&host_ext_slot<1>);
        v[2] = reinterpret_cast<void*>(&host_ext_slot<2>);
        v[3] = reinterpret_cast<void*>(&host_ext_slot<3>);
        v[4] = reinterpret_cast<void*>(&host_ext_slot<4>);
        v[5] = reinterpret_cast<void*>(&host_ext_slot<5>);
        v[6] = reinterpret_cast<void*>(&host_ext_slot<6>);
        v[7] = reinterpret_cast<void*>(&host_ext_slot<7>);
        v[8] = reinterpret_cast<void*>(&host_ext_slot<8>);
        v[9] = reinterpret_cast<void*>(&host_ext_slot<9>);
        v[10] = reinterpret_cast<void*>(&host_ext_slot<10>);
        v[11] = reinterpret_cast<void*>(&host_ext_slot<11>);
        v[12] = reinterpret_cast<void*>(&host_ext_slot<12>);
        v[13] = reinterpret_cast<void*>(&host_ext_slot<13>);
        v[14] = reinterpret_cast<void*>(&host_ext_slot<14>);
        v[15] = reinterpret_cast<void*>(&host_ext_slot<15>);
        return v;
    }();
    return vt;
}

inline HRESULT WINAPI slot57_probe(DeviceProxy*, uintptr_t a1 = 0, uintptr_t a2 = 0, uintptr_t a3 = 0,
                                   uintptr_t a4 = 0, uintptr_t a5 = 0, uintptr_t a6 = 0,
                                   uintptr_t a7 = 0, uintptr_t a8 = 0) {
    static HostExtDummy dummy{host_ext_vtable()};
    static int seen = 0;
    if (seen++ < 8) {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) - reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] 槽57 探针 调用方=+0x%llX a1=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx "
                       "-> S_OK + 哑对象 %p",
                       rva, a1, a2, a3, a4, static_cast<void*>(&dummy));
    }
    // 输出槽：实测第 3 参（r9）指向可写局部
    if (a3) {
        MEMORY_BASIC_INFORMATION m{};
        if (VirtualQuery(reinterpret_cast<void*>(a3), &m, sizeof(m)) == sizeof(m) &&
            m.State == MEM_COMMIT && (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0 &&
            m.Protect != PAGE_READONLY) {
            *reinterpret_cast<void**>(a3) = &dummy;
        }
    }
    return S_OK;
}

template <std::size_t N>
HRESULT WINAPI device_extension_stub_n(DeviceProxy*, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                       UINT64 d = 0) {
    static std::atomic<int> budget{40};
    if (budget.fetch_sub(1) > 0) {
        // 记调用方返回地址（模块内 RVA）：同一槽位在二进制里有多处调用点，
        // 只有知道是谁调的，才能反汇编出真实签名与语义。
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) -
                  reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] 未建模的主机扩展 slot=%zu 调用方=+0x%llX "
                       "a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> E_NOTIMPL",
                       N, rva, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
        // 光有指针值认不出方法。主机把"结构体 in/out"塞进参数里（实测 slot 70 的两个
        // 参数相隔 0x40），把前 32 B 打出来，才有机会从字段反推它是哪一个方法。
        // 逐个 VirtualQuery，未提交就跳过 —— 绝不为一条日志去读野指针。
        // 0x40 字节（实测 slot 70 的两个结构相隔 0x40，按 64 B 打全），分两行。
        auto dump64 = [&](const char* tag, UINT64 addr) {
            if (addr < 0x10000) return;
            MEMORY_BASIC_INFORMATION m{};
            if (VirtualQuery(reinterpret_cast<const void*>(addr), &m, sizeof(m)) == 0) return;
            if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return;
            const auto* p = reinterpret_cast<const unsigned char*>(addr);
            for (int half = 0; half < 2; ++half) {
                char hex[3 * 32 + 1] = {0};
                for (int i = 0; i < 32; ++i) {
                    snprintf(hex + i * 3, 4, "%02x ", static_cast<unsigned>(p[half * 32 + i]));
                }
                xbgtasix::logf("[d3d12_xs]   slot=%zu %s+0x%02X@%p: %s", N, tag, half * 32,
                               reinterpret_cast<const void*>(addr + half * 32), hex);
            }
        };
        dump64("a", a);
        dump64("b", b);
        dump64("c", c);
    }
    // 诊断开关（默认关）：把未建模槽一律当成功，用来回答"这个槽在不在崩溃路径上"。
    // 只用于实验，**不是**修复手段——项目规则是"明确失败"，不是伪造成功。
    static const bool unimpl_as_ok = [] {
        const char* v = std::getenv("XBGTASIX_UNIMPL_S_OK");
        return v && *v == '1';
    }();
    return unimpl_as_ok ? S_OK : E_NOTIMPL;
}

// ===========================================================================
// 主机 PSO 槽（55 / 60 / 61 / 62 / 66 / 67）：参数 dump 桩 + 预留实验入口
// ===========================================================================
//
// 证据分级（把"参考实现说的"和"本机实测的"分开写，以后不要再混）：
//
//  [参考] 槽位身份：omonkeyz/xbox-emulator（GPL-3.0，与本仓库同许可）
//         `crates/compat/d3d12_xs/device_wrap.rs` 末尾 `vtable()` 的注释：
//           55 = 派生 PSO（base PSO + 状态补丁）
//           60 = Xbox graphics PSO create
//           61 = 扩展采样器创建
//           62 = Xbox compute PSO create
//           66 / 67 = PSO 序列化 / 反序列化（参考实现用自研 TBPS 容器）
//  [实测] 本仓库 build/ 下 **202 个 .log** 里没有任何一次 slot=60/61/62 的调用：
//         未建模槽只出现过 7/8/9/17/18/20/27/36/39/70/127/133。真机最后停在
//         game+0x247AF2D（XboxBvhBuilder 构造后的自身断言），之前最后一条 D3D 调用是
//         槽 19 CreateUnorderedAccessView（build/real-veh.log 末尾）—— 也就是
//         **根本还没走到 PSO 创建这一步**。
//  [实测] 静态侧也给不出正证据：在 120 MB 的无符号标题 EXE 里 `call [reg+0x1e0]`
//         有 185 处、`call [reg+0x1f0]` 有 373 处，但"基址寄存器就是设备指针"这件事
//         无法只靠字节模式证明（同一位移在任何对象上都可能出现）。
//         ⇒ **签名、参数个数、desc 布局全部未实测。**
//
// 所以这一段的实现分级是：
//   55 / 60 / 61 / 62 / 66 / 67：**桩**，返回 E_NOTIMPL，但必须打出足够定位的信息 ——
//       槽号、调用方模块内 RVA、8 个参数、可读指针的前 64 B、以及（60/62）对每个参数
//       做一次"按桌面 desc 布局读是否完全合法"的形状自检：不合法时给出**第一个非法字段
//       在 desc 内的偏移**，这正是下一次真机实验要对照的数据。
//   真正的 desc 翻译/创建**默认不做**：布局未知时按猜想去解引用等于把野指针喂给驱动
//   （实测 slot 70 同号转发直接崩在 D3D12Core）。唯一的例外是 env 开关
//   `XBGTASIX_HOST_PSO_TRANSLATE=1` 下的**图形 PSO 可行性实验**：形状自检通过才用桌面
//   布局原样试建一次，记 HRESULT 后立刻 Release，**不把指针写回游戏的 out 参数**
//   （位置未知），桩的返回值始终是 E_NOTIMPL。
//
// 两个**独立的后续依赖**（拿到槽 60 的参数也不会自动解决）：
//   1) 主机 PSO desc 是否与桌面 D3D12_GRAPHICS_PIPELINE_STATE_DESC 同构；
//   2) 主机着色器字节码格式 —— docs/d3d12xs-evidence.md 记录 shaders.rpf 里扫不到
//      DXBC/DXIL/SHDR/RDEF 魔数；桌面管线只吃 DXIL，格式不对时 desc 再正确也是
//      E_INVALIDARG（见 docs/graphics-pitfalls.md 第 2 条）。
inline constexpr std::size_t kHostDerivedPsoSlot = 55;
inline constexpr std::size_t kHostGraphicsPsoSlot = 60;
inline constexpr std::size_t kHostSamplerXSlot = 61;
inline constexpr std::size_t kHostComputePsoSlot = 62;
inline constexpr std::size_t kHostPsoSerializeSlot = 66;
inline constexpr std::size_t kHostPsoDeserializeSlot = 67;

constexpr bool is_host_pso_slot(std::size_t slot) {
    return slot == kHostDerivedPsoSlot || slot == kHostGraphicsPsoSlot ||
           slot == kHostSamplerXSlot || slot == kHostComputePsoSlot ||
           slot == kHostPsoSerializeSlot || slot == kHostPsoDeserializeSlot;
}

// 只用于日志里的可读标签；括号里的"参考"= 来自参考实现的槽表，**不是**本机实测。
inline const char* host_pso_slot_name(std::size_t slot) {
    switch (slot) {
        case kHostDerivedPsoSlot: return "派生PSO(base+patch, 参考)";
        case kHostGraphicsPsoSlot: return "graphicsPSO(参考)";
        case kHostSamplerXSlot: return "samplerX(参考)";
        case kHostComputePsoSlot: return "computePSO(参考)";
        case kHostPsoSerializeSlot: return "PSO序列化(参考)";
        case kHostPsoDeserializeSlot: return "PSO反序列化(参考)";
        default: return "?";
    }
}

// ---- 只读"这段内存能不能安全读"：绝不为一条日志去碰野指针 ----
// 返回从 addr 起**可连续读**的字节数（want 与当前已提交区域剩余长度的较小值）。
// 未提交页、PAGE_NOACCESS、PAGE_GUARD 一律返回 0。
inline std::size_t host_readable_span(UINT64 addr, std::size_t want,
                                      MEMORY_BASIC_INFORMATION* out) {
    if (addr < 0x10000) return 0;
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &m, sizeof(m)) || m.RegionSize == 0)
        return 0;
    if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
    const UINT64 base = reinterpret_cast<UINT64>(m.BaseAddress);
    const UINT64 avail = static_cast<UINT64>(m.RegionSize) - (addr - base);
    if (out) *out = m;
    return avail < want ? static_cast<std::size_t>(avail) : want;
}

inline bool host_is_module_address(UINT64 addr) {
    if (addr < 0x10000) return false;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(addr)), &mod))
        return false;
    return mod != nullptr;
}

// GUID 的版本位（Data3 的 bits 12..15）与变体位（byte8 高 2 位 = 10）。主机扩展方法
// 经常把 REFIID 直接当参数；先认出"这像不像一个 IID"，日志才读得下去。
// 返回 0 = 不像 GUID；1..8 = 版本号。
inline unsigned host_guid_version(const unsigned char* p16) {
    const unsigned data3 = static_cast<unsigned>(p16[6]) | (static_cast<unsigned>(p16[7]) << 8);
    const unsigned version = (data3 >> 12) & 0xF;
    if (version < 1 || version > 8) return 0;
    if ((p16[8] & 0xC0) != 0x80) return 0;
    return version;
}

// ---- 桌面 desc 的"形状自检" ----
// 这不是在断言"主机 desc 就是桌面布局"，而是把最省事的假设变成一个**可判定**的问题：
// 如果这块内存按桌面 D3D12_GRAPHICS/COMPUTE_PIPELINE_STATE_DESC 读，所有小枚举、布尔、
// 指针都落在合法域里，那么它与桌面布局同构的可能性就很高，值得逐字段比对；否则日志会
// 指出第一个不合法字段的**偏移**，那正是下次真机实验要看的差异位置。
// 注意：形状自检通过 ≠ 能创建成功（还有着色器字节码格式这一关）。
enum class PsoShape : int {
    kPlausible = 0,
    kNotReadable,
    kBadRootSignature,
    kBadShaderBytecode,
    kBadStreamOutput,
    kBadBlend,
    kBadRasterizer,
    kBadDepthStencil,
    kBadInputLayout,
    kBadStripCut,
    kBadTopology,
    kBadRenderTargets,
    kBadRtvFormat,
    kBadDsvFormat,
    kBadSample,
    kBadNodeMask,
    kBadCachedPso,
    kBadFlags,
};

inline const char* pso_shape_name(PsoShape shape) {
    switch (shape) {
        case PsoShape::kPlausible: return "通过";
        case PsoShape::kNotReadable: return "内存不可读";
        case PsoShape::kBadRootSignature: return "根签名指针不像 COM 对象";
        case PsoShape::kBadShaderBytecode: return "着色器字节码指针/长度非法";
        case PsoShape::kBadStreamOutput: return "流输出描述非法";
        case PsoShape::kBadBlend: return "混合状态枚举越界";
        case PsoShape::kBadRasterizer: return "光栅化状态枚举越界";
        case PsoShape::kBadDepthStencil: return "深度/模板状态枚举越界";
        case PsoShape::kBadInputLayout: return "输入布局非法";
        case PsoShape::kBadStripCut: return "IBStripCutValue 越界";
        case PsoShape::kBadTopology: return "PrimitiveTopologyType 越界";
        case PsoShape::kBadRenderTargets: return "NumRenderTargets 越界";
        case PsoShape::kBadRtvFormat: return "RTVFormats 里有非法格式";
        case PsoShape::kBadDsvFormat: return "DSVFormat 非法";
        case PsoShape::kBadSample: return "SampleDesc 非法";
        case PsoShape::kBadNodeMask: return "NodeMask 非法";
        case PsoShape::kBadCachedPso: return "CachedPSO 指针/长度非法";
        case PsoShape::kBadFlags: return "Flags 越界";
    }
    return "?";
}

struct PsoShapeResult {
    PsoShape shape = PsoShape::kPlausible;
    std::size_t offset = 0;  // 第一个可疑字段在 desc 内的偏移
    UINT64 value = 0;        // 该字段的值（或可疑指针）
};

inline PsoShapeResult pso_shape_bad(PsoShape shape, std::size_t offset, UINT64 value) {
    return PsoShapeResult{shape, offset, value};
}

inline PsoShapeResult host_check_bytecode(const D3D12_SHADER_BYTECODE& code,
                                          std::size_t base) {
    constexpr SIZE_T kMaxShaderBytes = 16u << 20;  // 宽松上界：正常 DXIL 远小于 16 MB
    if (!code.pShaderBytecode) {
        if (code.BytecodeLength != 0)
            return pso_shape_bad(PsoShape::kBadShaderBytecode,
                                 base + offsetof(D3D12_SHADER_BYTECODE, pShaderBytecode),
                                 code.BytecodeLength);
        return {};
    }
    if (code.BytecodeLength == 0 || code.BytecodeLength > kMaxShaderBytes)
        return pso_shape_bad(PsoShape::kBadShaderBytecode,
                             base + offsetof(D3D12_SHADER_BYTECODE, BytecodeLength),
                             code.BytecodeLength);
    if (!host_readable_span(reinterpret_cast<UINT64>(code.pShaderBytecode), 4, nullptr))
        return pso_shape_bad(PsoShape::kBadShaderBytecode,
                             base + offsetof(D3D12_SHADER_BYTECODE, pShaderBytecode),
                             reinterpret_cast<UINT64>(code.pShaderBytecode));
    return {};
}

// COM 对象的判据：前 8 B 是模块内地址（vtable 指针）。主机的 root signature 也可能
// 是"句柄"而不是对象指针 —— 那种情况下这里会不合格，正好是我们要在日志里看到的差异。
inline PsoShapeResult host_check_root_signature(ID3D12RootSignature* root, std::size_t base) {
    if (!root) return {};  // 空根签名交给桌面自己回 E_INVALIDARG，不算"形状不合法"
    const UINT64 addr = reinterpret_cast<UINT64>(root);
    if (host_readable_span(addr, 8, nullptr) < 8)
        return pso_shape_bad(PsoShape::kBadRootSignature, base, addr);
    UINT64 vtable_ptr = 0;
    std::memcpy(&vtable_ptr, root, sizeof(vtable_ptr));
    if (!host_is_module_address(vtable_ptr))
        return pso_shape_bad(PsoShape::kBadRootSignature, base, vtable_ptr);
    return {};
}

inline PsoShapeResult host_check_cached_pso(const D3D12_CACHED_PIPELINE_STATE& cached,
                                            std::size_t base) {
    constexpr SIZE_T kMaxCachedBytes = 64u << 20;
    if (!cached.pCachedBlob) {
        if (cached.CachedBlobSizeInBytes != 0)
            return pso_shape_bad(PsoShape::kBadCachedPso,
                                 base + offsetof(D3D12_CACHED_PIPELINE_STATE, pCachedBlob),
                                 cached.CachedBlobSizeInBytes);
        return {};
    }
    if (cached.CachedBlobSizeInBytes == 0 || cached.CachedBlobSizeInBytes > kMaxCachedBytes)
        return pso_shape_bad(
            PsoShape::kBadCachedPso,
            base + offsetof(D3D12_CACHED_PIPELINE_STATE, CachedBlobSizeInBytes),
            cached.CachedBlobSizeInBytes);
    if (!host_readable_span(reinterpret_cast<UINT64>(cached.pCachedBlob),
                            static_cast<std::size_t>(cached.CachedBlobSizeInBytes), nullptr))
        return pso_shape_bad(PsoShape::kBadCachedPso,
                             base + offsetof(D3D12_CACHED_PIPELINE_STATE, pCachedBlob),
                             reinterpret_cast<UINT64>(cached.pCachedBlob));
    return {};
}

// 枚举的合法域直接取自 d3d12.h 的首/末枚举值（不是魔法数字），越小越不容易误判。
// MinGW 的 d3d12.h 里 FILL_MODE 是 2..3、CULL_MODE 是 1..3、COMPARISON_FUNC 是 1..8。
inline PsoShapeResult check_graphics_pso_shape(const void* p) {
    constexpr std::size_t kSize = sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC);
    if (!p || host_readable_span(reinterpret_cast<UINT64>(p), kSize, nullptr) < kSize)
        return pso_shape_bad(PsoShape::kNotReadable, 0, reinterpret_cast<UINT64>(p));
    const auto& d = *static_cast<const D3D12_GRAPHICS_PIPELINE_STATE_DESC*>(p);

    // 1) 根签名
    {
        const auto r = host_check_root_signature(
            d.pRootSignature, offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, pRootSignature));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    // 2) 五个着色器阶段（VS/PS/DS/HS/GS 在结构里是连续数组）
    {
        const std::size_t base = offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, VS);
        const PsoShapeResult stages[] = {
            host_check_bytecode(d.VS, base + 0 * sizeof(D3D12_SHADER_BYTECODE)),
            host_check_bytecode(d.PS, base + 1 * sizeof(D3D12_SHADER_BYTECODE)),
            host_check_bytecode(d.DS, base + 2 * sizeof(D3D12_SHADER_BYTECODE)),
            host_check_bytecode(d.HS, base + 3 * sizeof(D3D12_SHADER_BYTECODE)),
            host_check_bytecode(d.GS, base + 4 * sizeof(D3D12_SHADER_BYTECODE)),
        };
        for (const auto& r : stages)
            if (r.shape != PsoShape::kPlausible) return r;
    }
    // 3) 流输出
    {
        constexpr std::size_t kBase =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, StreamOutput);
        const auto& so = d.StreamOutput;
        if (so.NumEntries > 64)
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, NumEntries),
                                 so.NumEntries);
        if (so.NumEntries && (!so.pSODeclaration ||
                              !host_readable_span(reinterpret_cast<UINT64>(so.pSODeclaration),
                                                  sizeof(D3D12_SO_DECLARATION_ENTRY) *
                                                      static_cast<std::size_t>(so.NumEntries),
                                                  nullptr)))
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, pSODeclaration),
                                 reinterpret_cast<UINT64>(so.pSODeclaration));
        if (so.NumStrides > 64)
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, NumStrides),
                                 so.NumStrides);
        if (so.NumStrides && (!so.pBufferStrides ||
                              !host_readable_span(reinterpret_cast<UINT64>(so.pBufferStrides),
                                                  sizeof(UINT) *
                                                      static_cast<std::size_t>(so.NumStrides),
                                                  nullptr)))
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, pBufferStrides),
                                 reinterpret_cast<UINT64>(so.pBufferStrides));
        if (so.RasterizedStream > 7)  // 宽松上界：D3D12 实际只用到 0..3
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, RasterizedStream),
                                 so.RasterizedStream);
    }
    // 4) 混合状态
    {
        constexpr std::size_t kBlend =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, BlendState);
        constexpr std::size_t kRt = kBlend + offsetof(D3D12_BLEND_DESC, RenderTarget);
        constexpr std::size_t kRtStride = sizeof(D3D12_RENDER_TARGET_BLEND_DESC);
        if (d.BlendState.AlphaToCoverageEnable > 1)
            return pso_shape_bad(PsoShape::kBadBlend,
                                 kBlend + offsetof(D3D12_BLEND_DESC, AlphaToCoverageEnable),
                                 d.BlendState.AlphaToCoverageEnable);
        if (d.BlendState.IndependentBlendEnable > 1)
            return pso_shape_bad(PsoShape::kBadBlend,
                                 kBlend + offsetof(D3D12_BLEND_DESC, IndependentBlendEnable),
                                 d.BlendState.IndependentBlendEnable);
        for (UINT i = 0; i < 8; ++i) {
            // IndependentBlendEnable 为 FALSE 时只有 RT[0] 生效，RT[1..7] 允许为 0
            // （很多标题就是这么初始化的）——只校验"真正会被用到"的那一份，
            // 否则合法 desc 会被误判，日志反而误导下一个人。
            if (i != 0 && !d.BlendState.IndependentBlendEnable) continue;
            const auto& rt = d.BlendState.RenderTarget[i];
            const std::size_t b = kRt + static_cast<std::size_t>(i) * kRtStride;
            if (rt.BlendEnable > 1)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, BlendEnable),
                                     rt.BlendEnable);
            if (rt.LogicOpEnable > 1)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, LogicOpEnable),
                                     rt.LogicOpEnable);
            if (rt.SrcBlend < D3D12_BLEND_ZERO || rt.SrcBlend > D3D12_BLEND_INV_ALPHA_FACTOR)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, SrcBlend),
                                     rt.SrcBlend);
            if (rt.DestBlend < D3D12_BLEND_ZERO || rt.DestBlend > D3D12_BLEND_INV_ALPHA_FACTOR)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, DestBlend),
                                     rt.DestBlend);
            if (rt.BlendOp < D3D12_BLEND_OP_ADD || rt.BlendOp > D3D12_BLEND_OP_MAX)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, BlendOp),
                                     rt.BlendOp);
            if (rt.SrcBlendAlpha < D3D12_BLEND_ZERO ||
                rt.SrcBlendAlpha > D3D12_BLEND_INV_ALPHA_FACTOR)
                return pso_shape_bad(
                    PsoShape::kBadBlend,
                    b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, SrcBlendAlpha),
                    rt.SrcBlendAlpha);
            if (rt.DestBlendAlpha < D3D12_BLEND_ZERO ||
                rt.DestBlendAlpha > D3D12_BLEND_INV_ALPHA_FACTOR)
                return pso_shape_bad(
                    PsoShape::kBadBlend,
                    b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, DestBlendAlpha),
                    rt.DestBlendAlpha);
            if (rt.BlendOpAlpha < D3D12_BLEND_OP_ADD || rt.BlendOpAlpha > D3D12_BLEND_OP_MAX)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, BlendOpAlpha),
                                     rt.BlendOpAlpha);
            if (rt.LogicOp > D3D12_LOGIC_OP_OR_INVERTED)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, LogicOp),
                                     rt.LogicOp);
            if (rt.RenderTargetWriteMask & ~0x0Fu)
                return pso_shape_bad(
                    PsoShape::kBadBlend,
                    b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, RenderTargetWriteMask),
                    rt.RenderTargetWriteMask);
        }
    }
    // 5) 光栅化状态
    {
        constexpr std::size_t kBase =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, RasterizerState);
        const auto& rs = d.RasterizerState;
        if (rs.FillMode < D3D12_FILL_MODE_WIREFRAME || rs.FillMode > D3D12_FILL_MODE_SOLID)
            return pso_shape_bad(PsoShape::kBadRasterizer,
                                 kBase + offsetof(D3D12_RASTERIZER_DESC, FillMode), rs.FillMode);
        if (rs.CullMode < D3D12_CULL_MODE_NONE || rs.CullMode > D3D12_CULL_MODE_BACK)
            return pso_shape_bad(PsoShape::kBadRasterizer,
                                 kBase + offsetof(D3D12_RASTERIZER_DESC, CullMode), rs.CullMode);
        if (rs.FrontCounterClockwise > 1 || rs.DepthClipEnable > 1 ||
            rs.MultisampleEnable > 1 || rs.AntialiasedLineEnable > 1 ||
            rs.ConservativeRaster > 1)
            return pso_shape_bad(PsoShape::kBadRasterizer, kBase,
                                 static_cast<UINT64>(rs.FrontCounterClockwise) |
                                     (static_cast<UINT64>(rs.DepthClipEnable) << 8) |
                                     (static_cast<UINT64>(rs.MultisampleEnable) << 16) |
                                     (static_cast<UINT64>(rs.AntialiasedLineEnable) << 24) |
                                     (static_cast<UINT64>(rs.ConservativeRaster) << 32));
        // ForcedSampleCount 只允许 0/1/2/4/8（D3D12 的合法集合）
        switch (rs.ForcedSampleCount) {
            case 0: case 1: case 2: case 4: case 8: break;
            default:
                return pso_shape_bad(
                    PsoShape::kBadRasterizer,
                    kBase + offsetof(D3D12_RASTERIZER_DESC, ForcedSampleCount),
                    rs.ForcedSampleCount);
        }
    }
    // 6) 深度/模板状态
    {
        constexpr std::size_t kBase =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, DepthStencilState);
        const auto& ds = d.DepthStencilState;
        // DepthEnable / StencilEnable 为 FALSE 时对应功能不用，标题常把相关字段留 0；
        // 这种 desc 桌面是收的，所以只在功能开启时校验对应枚举（避免误判合法 desc）。
        if (ds.DepthEnable > 1)
            return pso_shape_bad(PsoShape::kBadDepthStencil,
                                 kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, DepthEnable),
                                 ds.DepthEnable);
        if (ds.DepthWriteMask > D3D12_DEPTH_WRITE_MASK_ALL)
            return pso_shape_bad(PsoShape::kBadDepthStencil,
                                 kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, DepthWriteMask),
                                 ds.DepthWriteMask);
        if (ds.DepthEnable &&
            (ds.DepthFunc < D3D12_COMPARISON_FUNC_NEVER ||
             ds.DepthFunc > D3D12_COMPARISON_FUNC_ALWAYS))
            return pso_shape_bad(PsoShape::kBadDepthStencil,
                                 kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, DepthFunc),
                                 ds.DepthFunc);
        if (ds.StencilEnable > 1)
            return pso_shape_bad(PsoShape::kBadDepthStencil,
                                 kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, StencilEnable),
                                 ds.StencilEnable);
        const D3D12_DEPTH_STENCILOP_DESC* faces[] = {&ds.FrontFace, &ds.BackFace};
        const std::size_t face_offsets[] = {
            kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, FrontFace),
            kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, BackFace)};
        for (int f = 0; f < 2 && ds.StencilEnable; ++f) {
            const auto& face = *faces[f];
            const std::size_t b = face_offsets[f];
            const D3D12_COMPARISON_FUNC func = face.StencilFunc;
            if (func < D3D12_COMPARISON_FUNC_NEVER || func > D3D12_COMPARISON_FUNC_ALWAYS)
                return pso_shape_bad(
                    PsoShape::kBadDepthStencil,
                    b + offsetof(D3D12_DEPTH_STENCILOP_DESC, StencilFunc), func);
            const D3D12_STENCIL_OP ops[] = {face.StencilFailOp, face.StencilDepthFailOp,
                                            face.StencilPassOp};
            if (ops[0] < D3D12_STENCIL_OP_KEEP || ops[0] > D3D12_STENCIL_OP_DECR ||
                ops[1] < D3D12_STENCIL_OP_KEEP || ops[1] > D3D12_STENCIL_OP_DECR ||
                ops[2] < D3D12_STENCIL_OP_KEEP || ops[2] > D3D12_STENCIL_OP_DECR)
                return pso_shape_bad(
                    PsoShape::kBadDepthStencil,
                    b + offsetof(D3D12_DEPTH_STENCILOP_DESC, StencilFailOp),
                    static_cast<UINT64>(ops[0]) | (static_cast<UINT64>(ops[1]) << 8) |
                        (static_cast<UINT64>(ops[2]) << 16));
        }
    }
    // 7) 输入布局
    {
        constexpr std::size_t kBase =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, InputLayout);
        if (d.InputLayout.NumElements > 128)
            return pso_shape_bad(PsoShape::kBadInputLayout,
                                 kBase + offsetof(D3D12_INPUT_LAYOUT_DESC, NumElements),
                                 d.InputLayout.NumElements);
        if (d.InputLayout.NumElements &&
            (!d.InputLayout.pInputElementDescs ||
             !host_readable_span(
                 reinterpret_cast<UINT64>(d.InputLayout.pInputElementDescs),
                 sizeof(D3D12_INPUT_ELEMENT_DESC) *
                     static_cast<std::size_t>(d.InputLayout.NumElements),
                 nullptr)))
            return pso_shape_bad(PsoShape::kBadInputLayout,
                                 kBase + offsetof(D3D12_INPUT_LAYOUT_DESC, pInputElementDescs),
                                 reinterpret_cast<UINT64>(d.InputLayout.pInputElementDescs));
    }
    // 8) 其余小字段
    if (d.IBStripCutValue > D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF)
        return pso_shape_bad(
            PsoShape::kBadStripCut,
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, IBStripCutValue), d.IBStripCutValue);
    if (d.PrimitiveTopologyType > D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH)
        return pso_shape_bad(PsoShape::kBadTopology,
                             offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, PrimitiveTopologyType),
                             d.PrimitiveTopologyType);
    if (d.NumRenderTargets > 8)
        return pso_shape_bad(PsoShape::kBadRenderTargets,
                             offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, NumRenderTargets),
                             d.NumRenderTargets);
    for (UINT i = 0; i < d.NumRenderTargets; ++i) {
        const UINT fmt = static_cast<UINT>(d.RTVFormats[i]);
        // 0 = DXGI_FORMAT_UNKNOWN：有 RTV 时桌面一定拒绝，属于"形状不合法"
        if (fmt == 0 || fmt > 0xC0)
            return pso_shape_bad(
                PsoShape::kBadRtvFormat,
                offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, RTVFormats) +
                    static_cast<std::size_t>(i) * sizeof(DXGI_FORMAT),
                fmt);
    }
    {
        const UINT fmt = static_cast<UINT>(d.DSVFormat);
        if (fmt > 0xC0)
            return pso_shape_bad(PsoShape::kBadDsvFormat,
                                 offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, DSVFormat), fmt);
    }
    {
        const UINT n = d.SampleDesc.Count;
        if (n != 1 && n != 2 && n != 4 && n != 8 && n != 16)
            return pso_shape_bad(PsoShape::kBadSample,
                                 offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, SampleDesc) +
                                     offsetof(DXGI_SAMPLE_DESC, Count),
                                 n);
        if (d.SampleDesc.Quality > 0xFFFFu)
            return pso_shape_bad(PsoShape::kBadSample,
                                 offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, SampleDesc) +
                                     offsetof(DXGI_SAMPLE_DESC, Quality),
                                 d.SampleDesc.Quality);
    }
    if (d.NodeMask & ~1u)  // 单节点主机；实测槽 8 的队列描述符 nodeMask=1
        return pso_shape_bad(PsoShape::kBadNodeMask,
                             offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, NodeMask),
                             d.NodeMask);
    {
        const auto r = host_check_cached_pso(
            d.CachedPSO, offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, CachedPSO));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    if (d.Flags & ~0xFu)  // 宽松上界：桌面只有 DEBUG=0x1，主机可能多几位
        return pso_shape_bad(PsoShape::kBadFlags,
                             offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, Flags), d.Flags);
    return {};
}

inline PsoShapeResult check_compute_pso_shape(const void* p) {
    constexpr std::size_t kSize = sizeof(D3D12_COMPUTE_PIPELINE_STATE_DESC);
    if (!p || host_readable_span(reinterpret_cast<UINT64>(p), kSize, nullptr) < kSize)
        return pso_shape_bad(PsoShape::kNotReadable, 0, reinterpret_cast<UINT64>(p));
    const auto& d = *static_cast<const D3D12_COMPUTE_PIPELINE_STATE_DESC*>(p);
    {
        const auto r = host_check_root_signature(
            d.pRootSignature, offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, pRootSignature));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    {
        const auto r =
            host_check_bytecode(d.CS, offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, CS));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    if (d.NodeMask & ~1u)
        return pso_shape_bad(PsoShape::kBadNodeMask,
                             offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, NodeMask), d.NodeMask);
    {
        const auto r = host_check_cached_pso(
            d.CachedPSO, offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, CachedPSO));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    if (d.Flags & ~0xFu)
        return pso_shape_bad(PsoShape::kBadFlags,
                             offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, Flags), d.Flags);
    return {};
}

// ---- 实验入口（默认关）：XBGTASIX_HOST_PSO_TRANSLATE=1 ----
// 每次调用都读一次环境变量（不是 static 缓存）：这样"先跑默认、再开开关"的实验
// 在同一进程内也成立（测试里要用到），PSO 创建本来就不是热路径。
inline bool host_pso_translate_requested() {
    char value[8] = {0};
    return GetEnvironmentVariableA("XBGTASIX_HOST_PSO_TRANSLATE", value, sizeof(value)) > 0 &&
           value[0] == '1';
}

// 图形 PSO 的**可行性实验**：形状自检通过时，用桌面布局**原样**试建一次
// （不做任何字段改写 —— 在布局未知时任何改写都是猜测），记 HRESULT 后立刻 Release。
// **不写回游戏的 out 参数**：它的位置/语义未知，把指针塞进来源不明的内存比明确失败
// 危险得多。因此这个函数不改变桩的返回值（仍是 E_NOTIMPL）。
inline void host_pso_try_create_graphics(DeviceProxy* self, UINT64 desc_addr) {
    if (!self->pc) {
        xbgtasix::logf("[d3d12_xs] slot=60 实验直通跳过：没有真实桌面设备（self->pc 为空）");
        return;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    std::memcpy(&desc, reinterpret_cast<const void*>(desc_addr), sizeof(desc));
    ID3D12PipelineState* created = nullptr;
    HRESULT hr = E_FAIL;
    {
        // 驱动编译可能几十秒；不标成"仅主机侧停顿"会被标题的开机 hang check 杀掉
        xbgtasix::host_stall::scope stall;
        hr = static_cast<ID3D12Device*>(self->pc)->CreateGraphicsPipelineState(
            &desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(&created));
    }
    xbgtasix::logf("[d3d12_xs] slot=60 实验直通 CreateGraphicsPipelineState("
                   "VS=%lluB PS=%lluB NumRT=%u RTV0=%d DSV=%d sample=%u/%u nodeMask=0x%x "
                   "cached=%lluB) -> hr=0x%08lx pso=%p（已释放；桩仍返回 E_NOTIMPL）",
                   static_cast<unsigned long long>(desc.VS.BytecodeLength),
                   static_cast<unsigned long long>(desc.PS.BytecodeLength),
                   desc.NumRenderTargets, static_cast<int>(desc.RTVFormats[0]),
                   static_cast<int>(desc.DSVFormat), desc.SampleDesc.Count,
                   desc.SampleDesc.Quality, desc.NodeMask,
                   static_cast<unsigned long long>(desc.CachedPSO.CachedBlobSizeInBytes),
                   static_cast<unsigned long>(hr), static_cast<void*>(created));
    if (created) created->Release();
}

// 主机 PSO 槽的统一桩：8 个参数全部记录，指针能读就 dump 64 B，然后**明确失败**。
// 参数 5..8（e..h）在调用方只传了更少参数时读到的是调用方的影子空间/栈 ——
// 这是安全的（只是读内存），但**可能不是真参数**，日志里要按"疑似"看待。
template <std::size_t N>
HRESULT WINAPI host_pso_slot_stub(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                  UINT64 d = 0, UINT64 e = 0, UINT64 f = 0, UINT64 g = 0,
                                  UINT64 h = 0, UINT64 i = 0, UINT64 j = 0, UINT64 k = 0,
                                  UINT64 l = 0) {
    static_assert(is_host_pso_slot(N), "host_pso_slot_stub 只用于 55/60/61/62/66/67");
    static std::atomic<int> detailed{24};  // 每个槽前 24 次调用打完整 dump
    static std::atomic<UINT64> calls{0};
    const UINT64 call_index = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    // 扩到 12 个：Xbox 的 PSO 创建通常还有 flags/nodeMask/ppPSO 等尾部参数，
    // 8 个不够定位 out 指针（实测首个 slot=62 调用前 8 个里没有可写的栈指针）。
    const UINT64 args[12] = {a, b, c, d, e, f, g, h, i, j, k, l};
    (void)self;

    if (detailed.fetch_sub(1, std::memory_order_relaxed) > 0) {
        // 调用方返回地址必须在本函数自己的栈帧里取：__builtin_return_address(0)
        // 放进 helper 会变成 helper 的调用者。所以这里重复了通用桩里那几行。
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE caller_module = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &caller_module) &&
            caller_module) {
            rva = reinterpret_cast<unsigned long long>(caller) -
                  reinterpret_cast<unsigned long long>(caller_module);
        }
        xbgtasix::logf("[d3d12_xs] 主机 PSO 槽 slot=%zu（%s）第 %llu 次调用 调用方=+0x%llX "
                       "a=0x%llx b=0x%llx c=0x%llx d=0x%llx e=0x%llx f=0x%llx g=0x%llx "
                       "h=0x%llx -> E_NOTIMPL（签名未实测，见 device_abi.h 该段注释）",
                       N, host_pso_slot_name(N), static_cast<unsigned long long>(call_index),
                       rva, static_cast<unsigned long long>(a),
                       static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c),
                       static_cast<unsigned long long>(d),
                       static_cast<unsigned long long>(e),
                       static_cast<unsigned long long>(f),
                       static_cast<unsigned long long>(g),
                       static_cast<unsigned long long>(h));
        for (int arg = 0; arg < 12; ++arg) {
            const UINT64 addr = args[arg];
            if (addr < 0x10000) continue;  // 小整数/空指针：不是可指向的地址
            MEMORY_BASIC_INFORMATION m{};
            const std::size_t span = host_readable_span(addr, 64, &m);
            const char tag = static_cast<char>('a' + i);
            if (span == 0) {
                xbgtasix::logf("[d3d12_xs]   slot=%zu %c=0x%llx 不可读（未提交/守卫页/"
                               "非用户地址），跳过 dump",
                               N, tag, static_cast<unsigned long long>(addr));
                continue;
            }
            unsigned char bytes[64] = {0};
            std::memcpy(bytes, reinterpret_cast<const void*>(addr), span);
            UINT64 first8 = 0;
            if (span >= 8) std::memcpy(&first8, bytes, sizeof(first8));
            const bool module_like = host_is_module_address(first8);
            const unsigned guid_version = span >= 16 ? host_guid_version(bytes) : 0;
            char note[192] = {0};
            if (module_like) {
                std::snprintf(note, sizeof(note),
                              " | 首 8 B=0x%llx 在模块内（疑似 vtable/函数指针）",
                              static_cast<unsigned long long>(first8));
            } else if (guid_version != 0) {
                std::snprintf(note, sizeof(note),
                              " | 前 16 B 像 GUID（版本 %u，疑似 REFIID 参数）", guid_version);
            }
            xbgtasix::logf("[d3d12_xs]   slot=%zu %c=0x%llx 区域基址=%p 大小=0x%llx "
                           "保护=0x%lx 可读=0x%zx B%s",
                           N, tag, static_cast<unsigned long long>(addr), m.BaseAddress,
                           static_cast<unsigned long long>(m.RegionSize),
                           static_cast<unsigned long>(m.Protect), span, note);
            for (std::size_t off = 0; off < 64 && off < span; off += 16) {
                char hex[3 * 16 + 1] = {0};
                for (std::size_t k = 0; k < 16 && off + k < span; ++k) {
                    std::snprintf(hex + k * 3, 4, "%02x ",
                                  static_cast<unsigned>(bytes[off + k]));
                }
                xbgtasix::logf("[d3d12_xs]     slot=%zu %c+0x%02zx: %s", N, tag, off, hex);
            }
        }
        // 60/62：对每个参数做"按桌面 desc 布局读是否合法"的自检。
        // 通过 = 最可能的 desc 参数；不合格 = 直接给出第一个非法字段的偏移与值。
        if constexpr (N == kHostGraphicsPsoSlot || N == kHostComputePsoSlot) {
            for (int arg = 0; arg < 12; ++arg) {
                const UINT64 addr = args[arg];
                if (addr < 0x10000) continue;
                const PsoShapeResult shape =
                    N == kHostGraphicsPsoSlot
                        ? check_graphics_pso_shape(reinterpret_cast<const void*>(addr))
                        : check_compute_pso_shape(reinterpret_cast<const void*>(addr));
                const char tag = static_cast<char>('a' + i);
                if (shape.shape == PsoShape::kPlausible) {
                    xbgtasix::logf("[d3d12_xs]   slot=%zu %c=0x%llx 形状自检=通过"
                                   "（按桌面 %s 读全部合法 → 最可能的 desc 参数）",
                                   N, tag, static_cast<unsigned long long>(addr),
                                   N == kHostGraphicsPsoSlot
                                       ? "GRAPHICS_PIPELINE_STATE_DESC"
                                       : "COMPUTE_PIPELINE_STATE_DESC");
                } else if (shape.shape != PsoShape::kNotReadable) {
                    xbgtasix::logf("[d3d12_xs]   slot=%zu %c=0x%llx 形状自检=不合格 "
                                   "原因=%s 字段偏移=+0x%zx 值=0x%llx",
                                   N, tag, static_cast<unsigned long long>(addr),
                                   pso_shape_name(shape.shape), shape.offset,
                                   static_cast<unsigned long long>(shape.value));
                }
            }
        }
    } else if (call_index % 256 == 0) {
        xbgtasix::logf("[d3d12_xs] 主机 PSO 槽 slot=%zu 已调用 %llu 次"
                       "（完整 dump 只打每个槽的前 24 次）",
                       N, static_cast<unsigned long long>(call_index));
    }

    // 唯一的真实创建入口：默认关，形状自检通过才试，且结果只写日志、不返回给调用方。
    if constexpr (N == kHostGraphicsPsoSlot) {
        if (host_pso_translate_requested()) {
            const PsoShapeResult shape =
                check_graphics_pso_shape(reinterpret_cast<const void*>(a));
            if (shape.shape == PsoShape::kPlausible) {
                host_pso_try_create_graphics(self, a);
            } else {
                xbgtasix::logf("[d3d12_xs] slot=60 实验直通跳过：a=0x%llx 形状自检=不合格 "
                               "原因=%s 字段偏移=+0x%zx 值=0x%llx",
                               static_cast<unsigned long long>(a),
                               pso_shape_name(shape.shape), shape.offset,
                               static_cast<unsigned long long>(shape.value));
            }
        }
    }
    return E_NOTIMPL;
}
