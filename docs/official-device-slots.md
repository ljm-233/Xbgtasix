# 官方 GDK 头里的设备槽位表（2026-12-03 核对）

来源：微软 GDK 安装包 `2026.10-GDKX-10.0.26100.9661`（6.4 GB，189 个 CAB）。
从 CAB 里解出的 `d3d12_x.h`（580 KB，"Xbox One Direct3D 12.X constants, structures,
and interfaces"）含 `struct D3D12Device_Function_Table`，即主机设备的**方法表**。

> 这些头只放在本机 `gdk/official/`（不入库，遵守 GDK 许可）。

## 结论一：主机对象槽 = GDK 表索引 + 7

`D3D12Device_Function_Table` 的索引 0 是 `GetNodeCount`；游戏调用的对象 vtable 里
`GetNodeCount` 在槽 7（前面是 IUnknown 3 个 + ID3D12Object 4 个）。所以：

```
对象槽 = 表索引 + 7
例：CreateCommandQueueX 表[41] -> 槽 48；WaitFrameEventX 表[73] -> 槽 80
```

这解释了第三方解剖表里"48/49/50、62、73/74、78/79/80/81"那组数字——它们本来就是对象槽，
和我们实测（`call *0x280(%rax)` = 槽 80 命中 WaitFrameEventX）完全一致。

## 结论二：标准段"主机槽 = 桌面槽"，不需要任何偏移

| 槽 | 官方（主机） | 桌面 `ID3D12DeviceVtbl` | 一致? |
|---:|---|---|---|
| 7 | GetNodeCount | 7 GetNodeCount | ✅ |
| 8 | CreateCommandQueue | 8 CreateCommandQueue | ✅ |
| 9 | CreateCommandAllocator | 9 CreateCommandAllocator | ✅ |
| 10 | **CreateGraphicsPipelineState** | 10 CreateGraphicsPipelineState | ✅ |
| 14 | CreateDescriptorHeap | 14 CreateDescriptorHeap | ✅ |
| 15 | GetDescriptorHandleIncrementSize | 15 同名 | ✅ |
| 17 | CreateConstantBufferView | 17 同名 | ✅ |
| 19 | CreateUnorderedAccessView | 19 同名 | ✅ |
| 20 | CreateRenderTargetView | 20 同名 | ✅ |
| 21 | CreateDepthStencilView | 21 同名 | ✅ |
| 24 | CopyDescriptorsSimple | 24 同名 | ✅ |
| 25 | GetResourceAllocationInfo | 25 同名 | ✅ |
| 26 | GetCustomHeapProperties | 26 同名 | ✅ |
| 27 | CreateCommittedResource | 27 同名 | ✅ |
| 36 | CreateFence | 36 CreateFence | ✅ |
| 38 | GetCopyableFootprints | 38 同名 | ✅ |
| 39 | CreateQueryHeap | 39 同名 | ✅ |
| 41 | CreateCommandSignature | 41 同名 | ✅ |

**所以"同号转发"本来就是对的**；之前 `docs/host-vtable-offset.md` 里那个
"主机槽 = 桌面槽 + 4"是把 GDK **表索引**当成了对象槽，属于读表错误。

## 结论三：据此查出的一个真实 bug（已修）

我们曾把槽 **10** 接成 `create_descriptor_heap_x`。官方与桌面都明确：**10 = CreateGraphicsPipelineState**，
descriptor heap 是 **14**。这属于"错接了但游戏没调用所以没暴露"，已从 `abi/slot_table.inc` 删掉，
现在槽 10 走默认转发 = 桌面 `CreateGraphicsPipelineState`，语义正确。

## 官方设备方法表（槽 7 … 86，按对象槽编号）

```
 7 GetNodeCount                        8 CreateCommandQueue
 9 CreateCommandAllocator             10 CreateGraphicsPipelineState
11 CreateComputePipelineState         12 CreateCommandList
13 CheckFeatureSupport                14 CreateDescriptorHeap
15 GetDescriptorHandleIncrementSize   16 CreateRootSignature
17 CreateConstantBufferView           18 CreateShaderResourceView
19 CreateUnorderedAccessView          20 CreateRenderTargetView
21 CreateDepthStencilView             22 CreateSampler
23 CopyDescriptors                    24 CopyDescriptorsSimple
25 GetResourceAllocationInfo          26 GetCustomHeapProperties
27 CreateCommittedResource            28 CreateHeap
29 CreatePlacedResource               30 CreateReservedResource
31 CreateSharedHandle                 32 OpenSharedHandle
33 OpenSharedHandleByName              34 MakeResident
35 Evict                              36 CreateFence
37 GetDeviceRemovedReason             38 GetCopyableFootprints
39 CreateQueryHeap                    40 SetStablePowerState
41 CreateCommandSignature             42 GetResourceTiling
43 GetAdapterLuid                     44 CreatePlacedResourceX
45 CreateComponentPlacedResourceX     46 CreatePlacedShaderResourceViewX
47 CreatePlacedUnorderedAccessViewX   48 CreateCommandQueueX
49 SetDriverHintX                     50 SetHangCallbacksX
51 ReportGpuHangX                     52 SetDebugFlagsX
53 GetDebugFlagsX                     54 SetDebugCallbackX
55 CreateDerivedGraphicsPipelineStateX 56 SerializeGraphicsPipelineStateX
57 DeserializeGraphicsPipelineStateX  58 EnableManualGraphicsTLBInvalidationX
59 GetDefaultMSAAParametersX          60 CreateGraphicsPipelineStateX
61 CreateSamplerX                     62 CreateComputePipelineStateX
63 CreateDerivedComputePipelineStateX 64 RegisterCustomFenceLocationX
65 UnregisterCustomFenceLocationX     66 SerializeComputePipelineStateX
67 DeserializeComputePipelineStateX   68 GetGpuHardwareConfigurationX
69 SetDebugErrorFilterX               70 CreatePlacedRawShaderResourceViewX
71 CreatePlacedRawUnorderedAccessViewX 72 SetGpuMemoryPriorityX
73 CreateCommandListX                 74 RegisterPagePoolX
75 UnregisterPagePoolX                76 CreateCommittedResourceX
77 CreateComponentPlacedResourceX1    78 SetFrameIntervalX
79 ScheduleFrameEventX                80 WaitFrameEventX
81 GetFrameStatisticsX                82 CreateCounterSetX
83 CreateCommittedOpaqueResourceX     84 CreatePlacedOpaqueResourceX
85 GetOpaqueResourceAllocationInfoX   86 CreateFeedbackUnorderedAccessViewX
```

## 同批解出的其它官方头（本机 `gdk/official/`）

| 文件 | 大小 | 内容 |
|---|---|---|
| `d3d12_x.h` | 580 KB | XS D3D12 接口全集（本次核对的权威依据） |
| `d3dx12_x.h` | 136 KB | XS 版 D3DX12 工具库 |
| `D3D12Shader.h` | 29 KB | DXBC 容器/反射结构 |
| `dstorage_x.h` | 36 KB | `IDStorageFactoryX` / DStorage 队列接口 |
| `xg_memory.h` / `xg_memory_inline.h` | 122 KB / 52 KB | XG 内存运行时（XMem 的内联实现） |
