# 第三方 AI 静态解剖结果 与 我方实测 的交叉核对

来源：`device-slots-exact.txt`、`03-设备槽调用表.txt`、`EXE-全量解剖.zip`、`40-全部函数.csv`
（对方方法：.pdata 全函数表 + 调用点扫描 + 设备全局 `0x148759D00` 严格校验）

## 1. 结论先说

**核心结论一致，而且补上了我们缺的那块：主机设备槽的完整命名表。**

对方给出的映射规则可以总结为一条：**主机设备槽 = 桌面设备槽 + 4**（标准 D3D12 段），
超出部分才是 Xbox 专有方法。逐条验证：

| 主机槽 | 对方命名 | 桌面槽 | 差值 | 我方独立证据 |
|---:|---|---:|---:|---|
| 7 | GetNodeCount | 3 | +4 | — |
| 9 | CreateCommandAllocator | 5 | +4 | 我方槽位探针实测游戏会调 9 |
| 14 | CreateDescriptorHeap | 10 | +4 | 已实现（代理 + arena） |
| 15 | GetDescriptorHandleIncrementSize | 11 | +4 | 调用点 0x2478E42 与我方反汇编**逐字节吻合** |
| 17 | CreateConstantBufferView | 13 | +4 | 我方探针实测调过 1 次（与对方"1 次"一致） |
| 18 | CreateShaderResourceView | 14 | +4 | — |
| 19 | CreateUnorderedAccessView | 15 | +4 | 已实现 create_uav_x |
| 20 | CreateRenderTargetView | 16 | +4 | — |
| 21 | CreateDepthStencilView | 17 | +4 | — |
| 24 | CopyDescriptorsSimple | 20 | +4 | 我方探针实测调用过 |
| 25 | GetResourceAllocationInfo | 21 | +4 | 已实现（归一化 + 兜底） |
| 26 | GetCustomHeapProperties | 22 | +4 | — |
| 27 | CreateCommittedResource | 23 | +4 | 与 PORTING.md 表一致 |
| 36 | CreateFence | 32 | +4 | 已实现（16 槽代理） |
| 39 | CreateQueryHeap | 35 | +4 | — |
| 41 | CreateCommandSignature | 37 | +4 | 已实现（IID 确证） |
| 80 | WaitFrameEventX | — | Xbox 专有 | 我方反汇编 `call *0x280(%rax)` @0x2482448 **与其列出的调用点完全一致** |
| 81 | GetFrameStatisticsX | — | Xbox 专有 | 已实现（清 0x20 字节） |
| 62 | CreateComputePipelineStateX | — | Xbox 专有 | 已实现（54 个 PSO） |
| 73 | CreateCommandListX | — | Xbox 专有 | 已实现（代理） |

## 2. 我们现在的错（据该表）

以下槽目前是"同号转发"，按表应该 **-4**：

```
7  -> 桌面 3  (GetNodeCount)
9  -> 桌面 5  (CreateCommandAllocator)
18 -> 桌面 14 (CreateShaderResourceView)
20 -> 桌面 16 (CreateRenderTargetView)
21 -> 桌面 17 (CreateDepthStencilView)
24 -> 桌面 20 (CopyDescriptorsSimple)
26 -> 桌面 22 (GetCustomHeapProperties)
39 -> 桌面 35 (CreateQueryHeap)
```

后果举例：槽 20 现在打到桌面 `CopyDescriptorsSimple`、槽 24 打到桌面 `CreateHeap`、
槽 9 打到桌面 `CheckFeatureSupport`——参数全错位，返回的"分配器"其实是垃圾。

**这解释了为什么描述符体系一直对不上。**

## 3. 对方补充的、我方没记录的信息

- 窗口：`CreateWindowExA` @0x247853A，类名 `sgaWindowClass`（我方只到 0x2478440 这一段）
- 设备参数 80 字节：`Version=0x20004`、`RingSize=1MB`、`+0x3C=0x20 (NO_RUNTIME_COMPILATION)`
- 帧循环：`WaitFrameEventX` 先 `type=2(DISPLAY_FLIP)` 且 **timeout=INFINITE**，再 `type=0(ORIGIN)`
- 呈现记账 @0x24826A0：4 槽环 + `GetFrameStatisticsX(r8=0x11100)`，按统计类型做显示节流
- Xbox 专有槽语义：55 派生图形 PSO、57/67 反序列化 PSO、61 CreateSamplerX、
  70/71 放置型 Raw SRV/UAV、74 RegisterPagePoolX、78 SetFrameIntervalX、79 ScheduleFrameEventX、
  48 CreateCommandQueueX、49 SetDriverHintX、50 SetHangCallbacksX

## 4. 差异与保留意见

- 对方说槽 27（CreateCommittedResource）有 1 个调用点 `0x2481BCF`；我方在**短跑**里从未触发。
  合理：短跑死在 PSO 批量阶段，还没走到资源创建。长跑时应能命中，可作验证点。
- 对方槽 17 记 1 次，我方探针也是 1 次——一致。但把 17 接成 CBV 后启动会 `ExitProcess(3)`，
  说明**光改槽位不够**：句柄/步进体系必须同时一致（见 host-walls §11）。
- 对方没有覆盖命令列表与队列的槽表（只有设备），那两块仍以 PORTING.md 为准。

## 5. 下一步（可执行）

1. 设备转发统一加 `-4`（仅标准段，Xbox 专有槽保持显式实现），用 `XBGTASIX_DEV_SLOT_DELTA` 单变量对照。
2. 槽 9/20/21/24/26/39 接上后，描述符创建/拷贝链路才能自洽——这是 clear/render 的前置。
3. 槽 70/71（放置型 Raw SRV/UAV）与 74（PagePool）是主机专有资源路径，长跑后会撞上。
4. 帧循环按对方数据实现：先 DISPLAY_FLIP 无限等待、再 ORIGIN，配合 81 的统计节流。
