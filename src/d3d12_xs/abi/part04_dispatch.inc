template <std::size_t N>
Slot device_slot() {
    if constexpr (N == 0) return reinterpret_cast<Slot>(&query_interface);
    if constexpr (N == 1) return reinterpret_cast<Slot>(&add_ref);
    if constexpr (N == 2) return reinterpret_cast<Slot>(&release);
    if constexpr (N == kXboxCreateCommandQueueSlot)
        return reinterpret_cast<Slot>(&create_command_queue_x);
    // 桌面槽号 10 也是 CreateDescriptorHeap。原来它走 forward_slot 原样转发，
    // 交给游戏的是**裸桌面堆对象** —— 游戏按主机布局调槽 9 就读到 0。
    if constexpr (N == 10 || N == 14) return reinterpret_cast<Slot>(&create_descriptor_heap_x);
    // 注意：**主机槽号 ≠ 桌面槽号**。实测把 5/24 当桌面 CreateCommandAllocator/CreateHeap
    // 接住会把运行打到 2933 行（d3d12core+0x1D898 崩），所以这两条先关掉，
    // 等反汇编确认主机槽 5/24 的真实签名再接（函数体留着，别重复写）。
    // if constexpr (N == 5) return reinterpret_cast<Slot>(&create_command_allocator_x);
    // if constexpr (N == 24) return reinterpret_cast<Slot>(&create_heap_x);
    if constexpr (N == 19) return reinterpret_cast<Slot>(&create_uav_x);
    // 主机设备 17 = CreateConstantBufferView（PORTING.md）。以前同号转发到桌面
    // CreateDepthStencilView，CBV 会被当成 DSV 建，描述符内容全错。
    // ⚠ 实测（2026-11-26 18:40）：接上之后日志里只出现 1 次 CBV，随后进程
    // `NtTerminateProcess exit_code 3`（**主动退出**，不是崩溃），且连续 6 次复现。
    // 所以先用环境开关做单变量：默认关闭，XBGTASIX_CBV17=1 才启用。
    if constexpr (N == 17) {
        static const bool on = []() {
            char b[8] = {0};
            return GetEnvironmentVariableA("XBGTASIX_CBV17", b, sizeof(b)) > 0 && b[0] == '1';
        }();
        if (on) return reinterpret_cast<Slot>(&create_cbv);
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
    if constexpr (N == 133) return reinterpret_cast<Slot>(&create_resource_from_address_x);
    if constexpr (N == 127) return reinterpret_cast<Slot>(&create_committed_resource3_x);
    // 实测（2026-11-26）：按 PORTING.md 把 27/38 接成 CreateCommittedResource /
    // GetCopyableFootprints 后，启动稳定退到 2648 行（连续 4 次），且槽 27 **一次都没被调用**，
    // 说明游戏在那一刻之前就走了别的路径（或主机的 27 号在这个阶段另有语义）。
    // 接线先撤回；slot 表本身是权威结论，等能稳定长跑后再逐条替换验证。
    // if constexpr (N == 27) return reinterpret_cast<Slot>(&host_create_committed_resource);
    // if constexpr (N == 38) return reinterpret_cast<Slot>(&host_get_copyable_footprints);
    if constexpr (N == 25) return reinterpret_cast<Slot>(&get_allocation_info_x);
    // 槽 108 的调用点（game+0xABFE07 `call *0x360(%rax)`）与槽 25 **完全同形**：
    //   rcx=out（16 字节 {u64 size, u64 align}）、rdx=自己、r8d=visibleMask、r9d=numDescs，
    // 调用方紧接着 `cmpl $0,0x4(%rsi)` —— SizeInBytes 高 32 位非 0 就 int3。
    // 所以按同一份实现接住（实现里已经对"桌面判非法"做了兜底）。
    if constexpr (N == 108) return reinterpret_cast<Slot>(&get_allocation_info_x);
    // 根签名创建（主机槽号未定论：12 与 16 都挂上，剥离函数对非根签名数据是无操作）
    if constexpr (N == 12 || N == 16) return reinterpret_cast<Slot>(&forward_slot_strip_root<N>);
    // 按解剖表补齐（见 docs/analysis-crosscheck.md）。做单变量开关：
    // XBGTASIX_SLOT_FIX=1 才接管 7/20/21/24/39，默认关闭——否则分不清"短跑是环境还是改动"。
    if constexpr (N == 7 || N == 20 || N == 21 || N == 24 || N == 39) {
        static const bool slot_fix = []() {
            char b[8] = {0};
            return GetEnvironmentVariableA("XBGTASIX_SLOT_FIX", b, sizeof(b)) > 0 && b[0] == '1';
        }();
        if (slot_fix) {
            if constexpr (N == 7) return reinterpret_cast<Slot>(&get_node_count_x);
            if constexpr (N == 20) return reinterpret_cast<Slot>(&create_rtv);
            if constexpr (N == 21) return reinterpret_cast<Slot>(&create_dsv);
            if constexpr (N == 24) return reinterpret_cast<Slot>(&copy_descriptors_simple_x);
            if constexpr (N == 39) return reinterpret_cast<Slot>(&create_query_heap_x);
        }
    }
    if constexpr (N == kCustomHeapPropertiesSlot)
        return reinterpret_cast<Slot>(&custom_heap_properties);
    if constexpr (N == kQueueOrOpenHeapSlot)
        return reinterpret_cast<Slot>(&queue_or_open_heap);
    if constexpr (N == kXboxCreateCommandListSlot)
        return reinterpret_cast<Slot>(&create_command_list_x);
    if constexpr (N == 78) return reinterpret_cast<Slot>(&set_frame_interval_x);
    if constexpr (N == 79) return reinterpret_cast<Slot>(&schedule_frame_event_x);
    if constexpr (N == 80) return reinterpret_cast<Slot>(&wait_frame_event_x);
    if constexpr (N == 81) return reinterpret_cast<Slot>(&frame_statistics_x);
    // 主机 PSO 相关槽：55/60/61/62/66/67 走带完整参数 dump 的专用桩（仍是 E_NOTIMPL，
    // 但打出槽号、调用方 RVA、8 个参数、可读指针的前 64 B 与桌面 desc 形状自检）。
    if constexpr (is_host_pso_slot(N))
        if constexpr (N == 62) {
            return reinterpret_cast<Slot>(&create_compute_pso_x);
        } else {
            return reinterpret_cast<Slot>(&host_pso_slot_stub<N>);
        }
    // 主机扩展槽（>= 44）在 PC 设备上**不存在**，按同号转发会把参数喂给别的方法
    // （实测 slot 70 直接崩在 D3D12Core）。未实现的一律走"明确失败 + 记一次"，
    // 让游戏走它自己的降级/报错路径，而不是在驱动内部炸掉。
    if constexpr (N == 41) return reinterpret_cast<Slot>(&create_command_signature_x);
    if constexpr (N == 36) return reinterpret_cast<Slot>(&create_fence_x);
    // 槽 57 探针：实测返回"哑对象"后行数反而从 12716 掉到 12439，且仍崩在同一处，
    // 所以默认关闭。要用就 XBGTASIX_SLOT57=1（记录参数 + 给哑对象）。
    if constexpr (N == 57) {
        static const bool on = []() {
            char b[8] = {0};
            return GetEnvironmentVariableA("XBGTASIX_SLOT57", b, sizeof(b)) > 0 && b[0] == '1';
        }();
        if (on) return reinterpret_cast<Slot>(&slot57_probe);
    }
    if constexpr (N == 74) return reinterpret_cast<Slot>(&slot74_ok);
    if constexpr (N == 132) return reinterpret_cast<Slot>(&slot132_ok);
    if constexpr (N >= 44) return reinterpret_cast<Slot>(&device_extension_stub_n<N>);
    if (slot_probe_on()) return reinterpret_cast<Slot>(&slot_probe_forward<N>);  // 仅诊断用
    return reinterpret_cast<Slot>(&forward_slot<N>);
}

template <std::size_t... N>
std::array<Slot, sizeof...(N)> make_vtable(std::index_sequence<N...>) {
    return {device_slot<N>()...};
}
