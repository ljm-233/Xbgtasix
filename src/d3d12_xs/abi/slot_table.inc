// P2：把 device_slot() 里的"平铺映射"抽成单源数据表。
//
// 这里每一行就是一条槽位知识：槽号、处理函数、语义名、是否 Xbox 专有、桌面等价槽(-1=无)。
// 用途有两个（同一份数据，两种展开）：
//   1) abi/part04_dispatch.inc 里生成 `if constexpr (N == slot) return &handler;`
//   2) abi/slot_table_dump.inc 里生成运行期可打印的 kSlotTable[]
// 加/改槽位 = 改这里一行，不用再动分派代码。
//
// 注意：模板处理函数（forward_slot_strip_root<N>、host_pso_slot_stub<N>、
// device_extension_stub_n<N>）和带环境开关的槽（17/57/15/20/21/24/39）无法用这个宏表达，
// 仍然在 part04_dispatch.inc 里显式处理。
XB_SLOT(0,   query_interface,            "QueryInterface",                    0,  0)
XB_SLOT(1,   add_ref,                    "AddRef",                            0,  1)
XB_SLOT(2,   release,                    "Release",                           0,  2)
XB_SLOT(8,   create_command_queue_x,     "CreateCommandQueueX",               1,  4)
XB_SLOT(9,   create_command_allocator_x, "CreateCommandAllocator",            0,  9)
// 槽 10 = CreateGraphicsPipelineState（官方 GDK 头 D3D12Device_Function_Table tbl[3]，
// 对象槽 10；桌面 d3d12.h 的 ID3D12DeviceVtbl[10] 也是同名方法）。
// 以前这里错接成 create_descriptor_heap_x——descriptor heap 是槽 14。这里删掉，
// 落到默认转发即等于桌面 CreateGraphicsPipelineState，语义才对。
XB_SLOT(14,  create_descriptor_heap_x,   "CreateDescriptorHeap",              0, 10)
XB_SLOT(18,  create_srv,                 "CreateShaderResourceView",         0, 18)
XB_SLOT(19,  create_uav_x,               "CreateUnorderedAccessView",         0, 15)
XB_SLOT(25,  get_allocation_info_x,      "GetResourceAllocationInfo",         0, 21)
XB_SLOT(26,  custom_heap_properties,     "GetCustomHeapProperties",           0, 22)
XB_SLOT(31,  create_shared_handle_x,     "CreateSharedHandle",                0, 31)
XB_SLOT(32,  open_shared_handle_x,       "OpenSharedHandle",                  0, 32)
XB_SLOT(36,  create_fence_x,             "CreateFence",                       0, 36)
XB_SLOT(41,  create_command_signature_x, "CreateCommandSignature",            0, 37)
XB_SLOT(48,  queue_or_open_heap,         "QueueOrOpenHeapX",                  1, -1)
XB_SLOT(62,  create_compute_pso_x,       "CreateComputePipelineStateX",       1, -1)
XB_SLOT(73,  create_command_list_x,      "CreateCommandListX",                1, -1)
XB_SLOT(74,  slot74_ok,                  "RegisterPagePoolX(桩)",             1, -1)
XB_SLOT(78,  set_frame_interval_x,       "SetFrameIntervalX",                 1, -1)
XB_SLOT(79,  schedule_frame_event_x,     "ScheduleFrameEventX",               1, -1)
XB_SLOT(80,  wait_frame_event_x,         "WaitFrameEventX",                   1, -1)
XB_SLOT(81,  frame_statistics_x,         "GetFrameStatisticsX",               1, -1)
XB_SLOT(86,  create_pipeline_stream_x,   "CreatePipelineState",              0, 47)
XB_SLOT(108, get_allocation_info_x,      "GetResourceAllocationInfo(别名)",   0, 21)
XB_SLOT(127, create_committed_resource3_x, "CreateCommittedResource3",        0, 23)
XB_SLOT(132, slot132_ok,                 "SetDriverHintX(桩)",                1, -1)
XB_SLOT(133, create_resource_from_address_x, "CreatePlacedResourceFromAddress", 1, -1)
