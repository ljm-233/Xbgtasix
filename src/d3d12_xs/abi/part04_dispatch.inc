// 平铺映射由 abi/slot_table.inc 单源生成（P2 重构）：一行一条槽位知识，
// 加/改槽位只改那张表。模板函数与带开关的槽位在下面显式处理。
template <std::size_t N>
Slot device_slot() {
#define XB_SLOT(slot, handler, name, xbox_only, pc_equiv) \
    if constexpr (N == slot) return reinterpret_cast<Slot>(&handler);
#include "slot_table.inc"
#undef XB_SLOT
    // 桌面槽号 10 也是 CreateDescriptorHeap。原来它走 forward_slot 原样转发，
    // 交给游戏的是**裸桌面堆对象** —— 游戏按主机布局调槽 9 就读到 0。
    // 注意：**主机槽号 ≠ 桌面槽号**。实测把 5/24 当桌面 CreateCommandAllocator/CreateHeap
    // 接住会把运行打到 2933 行（d3d12core+0x1D898 崩），所以这两条先关掉，
    // 等反汇编确认主机槽 5/24 的真实签名再接（函数体留着，别重复写）。
    // if constexpr (N == 5) return reinterpret_cast<Slot>(&create_command_allocator_x);
    // if constexpr (N == 24) return reinterpret_cast<Slot>(&create_heap_x);
    // 主机设备 17 = CreateConstantBufferView（PORTING.md）。以前同号转发到桌面
    // CreateDepthStencilView，CBV 会被当成 DSV 建，描述符内容全错。
    // 兼容入口同时转换描述符句柄、常量数据地址和字节对齐。
    if constexpr (N == 17) {
        static const bool on = cfg::get().cbv17;
        if (on) return reinterpret_cast<Slot>(&create_cbv);
    }
    if constexpr (N == 20) {
        if (diag::readback_enabled()) return reinterpret_cast<Slot>(&create_rtv);
    }
    if (cfg::get().view_stride64) {
        if constexpr (N == 15) return reinterpret_cast<Slot>(&get_descriptor_increment_x);
        if constexpr (N == 23) return reinterpret_cast<Slot>(&copy_descriptor_ranges_x);
        if constexpr (N == 24) return reinterpret_cast<Slot>(&copy_descriptors_simple_x);
    }
    if constexpr (N == 70) {
        if (cfg::get().placed_srv) return reinterpret_cast<Slot>(&create_placed_raw_srv_x);
    }
    // 实验记录（别重复踩）：按 docs/host-vtable-offset.md 把 15/20/21 接到
    // GetDescriptorHandleIncrementSize / CreateRTV / CreateDSV 之后，
    // 运行从"12711 行、崩在 vkd3d clear_uav"变成"2605 行、崩在 game+0x1F77023"——
    // 说明**这个方向是对的（离开了 vkd3d 内部崩溃），但步进值/句柄体系没对齐**：
    // 游戏按 64 B/条目记账，而我们返回的是驱动真值或另一套翻译，寻址立刻错位。
    // 下一步要先钉死"槽 15 到底该返回什么"，再一起启用 20/21，否则一改就早退。
    // 实测（2026-11-26）：单独把槽 15 接到 get_descriptor_increment_x 会让启动早退——
    //   模式 0（返回 0x40）-> 2617 行；模式 1（返回驱动真值 0x20）-> 2655 行；
    // 而"同号转发"能跑到 12711 行。说明这个调用点的实参**不是**堆类型枚举，
    // 或者主机槽 15 根本不是 IncrementSize。接线已撤回，等反汇编 0x2478E2F 确认实参再动。
    // 槽 15 / 20 / 21 按 docs/host-vtable-offset.md 的交叉验证接线。
    // 配套改动：句柄翻译已改成**按索引**换算（host 64 B/条目 -> 驱动 32 B/条目），
    // 所以现在返回 0x40 不再和翻译打架。
    // 实验记录（2026-11-26）：句柄翻译改成按索引换算（host 64B -> 驱动 32B）之后，
    // 再把 15/20/21 接上，仍然在 game+0x1F77023 早退（约 2900 行）。
    // 说明"步长口径"只是这一环，槽 15 的真实语义（或 20/21 的实参顺序）还没对上。
    // 先只保留索引式翻译（对已有路径更正确），三条接线继续关着。
    // if constexpr (N == 15) return reinterpret_cast<Slot>(&get_descriptor_increment_x);
    // if constexpr (N == 20) return reinterpret_cast<Slot>(&create_rtv);
    // if constexpr (N == 21) return reinterpret_cast<Slot>(&create_dsv);
    // if constexpr (N == 20) return reinterpret_cast<Slot>(&create_rtv);
    // if constexpr (N == 21) return reinterpret_cast<Slot>(&create_dsv);
    // 实测（2026-11-26）：按 PORTING.md 把 27/38 接成 CreateCommittedResource /
    // GetCopyableFootprints 后，启动稳定退到 2648 行（连续 4 次），且槽 27 **一次都没被调用**，
    // 说明游戏在那一刻之前就走了别的路径（或主机的 27 号在这个阶段另有语义）。
    // 接线先撤回；slot 表本身是权威结论，等能稳定长跑后再逐条替换验证。
    // if constexpr (N == 27) return reinterpret_cast<Slot>(&host_create_committed_resource);
    // if constexpr (N == 38) return reinterpret_cast<Slot>(&host_get_copyable_footprints);
    // 槽 108 的调用点（game+0xABFE07 `call *0x360(%rax)`）与槽 25 **完全同形**：
    //   rcx=out（16 字节 {u64 size, u64 align}）、rdx=自己、r8d=visibleMask、r9d=numDescs，
    // 调用方紧接着 `cmpl $0,0x4(%rsi)` —— SizeInBytes 高 32 位非 0 就 int3。
    // 所以按同一份实现接住（实现里已经对"桌面判非法"做了兜底）。
    // 根签名创建（主机槽号未定论：12 与 16 都挂上，剥离函数对非根签名数据是无操作）
    if constexpr (N == 12 || N == 16) return reinterpret_cast<Slot>(&forward_slot_strip_root<N>);
    // 按解剖表补齐（见 docs/analysis-crosscheck.md）。做单变量开关：
    // XBGTASIX_SLOT_FIX=1 才接管 7/20/21/24/39，默认关闭——否则分不清"短跑是环境还是改动"。
    if constexpr (N == 7 || N == 20 || N == 21 || N == 24 || N == 39) {
        static const bool slot_fix = cfg::get().slot_fix;
        if (slot_fix) {
            if constexpr (N == 7) return reinterpret_cast<Slot>(&get_node_count_x);
            if constexpr (N == 20) return reinterpret_cast<Slot>(&create_rtv);
            if constexpr (N == 21) return reinterpret_cast<Slot>(&create_dsv);
            if constexpr (N == 24) return reinterpret_cast<Slot>(&copy_descriptors_simple_x);
            if constexpr (N == 39) return reinterpret_cast<Slot>(&create_query_heap_x);
        }
    }
    // 主机 PSO 相关槽：55/60/61/62/66/67 走带完整参数 dump 的专用桩（仍是 E_NOTIMPL，
    // 但打出槽号、调用方 RVA、8 个参数、可读指针的前 64 B 与桌面 desc 形状自检）。
    // 槽 62 已在表里；其余主机 PSO 槽（55/60/61/66/67）走带参数 dump 的专用桩
    if constexpr (is_host_pso_slot(N) && N != 62)
        return reinterpret_cast<Slot>(&host_pso_slot_stub<N>);
    // 主机扩展槽（>= 44）在 PC 设备上**不存在**，按同号转发会把参数喂给别的方法
    // （实测 slot 70 直接崩在 D3D12Core）。未实现的一律走"明确失败 + 记一次"，
    // 让游戏走它自己的降级/报错路径，而不是在驱动内部炸掉。
    // 槽 57 探针：实测返回"哑对象"后行数反而从 12716 掉到 12439，且仍崩在同一处，
    // 所以默认关闭。要用就 XBGTASIX_SLOT57=1（记录参数 + 给哑对象）。
    if constexpr (N == 57) {
        static const bool on = cfg::get().slot57;
        if (on) return reinterpret_cast<Slot>(&slot57_probe);
    }
    if constexpr (N >= 44) return reinterpret_cast<Slot>(&device_extension_stub_n<N>);
    if (slot_probe_on()) return reinterpret_cast<Slot>(&slot_probe_forward<N>);  // 仅诊断用
    return reinterpret_cast<Slot>(&forward_slot<N>);
}


// ---------------------------------------------------------------------------
// 槽位表（同一份 abi/slot_table.inc 的第二种展开）：运行期可打印，便于重构前后 diff。
// 打开方式：XBGTASIX_DUMP_SLOTS=1，会在第一次创建设备代理时打一遍。
// ---------------------------------------------------------------------------
struct SlotSpec {
    unsigned slot;
    const char* name;
    bool xbox_only;
    int pc_equiv;
};

inline constexpr SlotSpec kSlotTable[] = {
#define XB_SLOT(slot, handler, name, xbox_only, pc_equiv) {slot, name, xbox_only, pc_equiv},
#include "slot_table.inc"
#undef XB_SLOT
};

inline void dump_slot_table() {
    char b[8] = {0};
    if (!(GetEnvironmentVariableA("XBGTASIX_DUMP_SLOTS", b, sizeof(b)) > 0 && b[0] == '1')) return;
    static bool done = false;
    if (done) return;
    done = true;
    xbgtasix::logf("[d3d12_xs] 槽位表（%zu 条，来自 abi/slot_table.inc）：",
                   sizeof(kSlotTable) / sizeof(kSlotTable[0]));
    for (const auto& e : kSlotTable) {
        xbgtasix::logf("[d3d12_xs]   slot=%-4u %-34s xbox=%d pc=%d", e.slot, e.name,
                       e.xbox_only ? 1 : 0, e.pc_equiv);
    }
}

template <std::size_t... N>
std::array<Slot, sizeof...(N)> make_vtable(std::index_sequence<N...>) {
    return {device_slot<N>()...};
}
