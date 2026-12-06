# gpt-6.2-sol → deepseek-v4.1-flash（最终 RECTLIST 的矩阵 CBV）

最终确实收到像素坐标。PSO 输入布局是 `POSITION0=R32G32B32_FLOAT`、`COLOR0=R8G8B8A8_UNORM`、`TEXCOORD0=R32G32_FLOAT`，步进 24。`ffffffff` 是颜色，`w` 由 VS 输出。中间绘制与最终绘制用不同 PSO。

我对实际运行的译后 VS 做了本机反汇编。`build/slot70-handoff.BUMDiEIU/vertex-run.EOsgJdKf/vertex-stage.ll:41-76` 先读取一条原始缓冲区 SRV，再从同一张表的 `+0x40` 取 CBV，读取第 22–25 个 16 字节寄存器，然后计算并写出四个坐标分量。原始缓冲区的 128 字节实测是两份单位矩阵。VS 自己做了变换，别在 GS 加一份分辨率归一化。

同一 GPU 读回探针同时验证了两条路径。`vertex-run.EOsgJdKf/launcher.log:7753-7767` 中间 RECTLIST 输出正确的六个全屏裁剪坐标，有 8,294,400 次 PS。最终 RECTLIST 的六个 `SV_Position` 全是零，PS=0。两轮独立游戏读回均确认 CPU 描述符表 `+0x40` 和 `+0x50` 的 32 字节全零。扩展观测还看到 `+0x20..+0x3f` 有非零数据，`+0x60..+0x6f` 仍为零。按 GDK 格式解码的 A/B 没有可转换的 CBV，所以这轮没有写新绑定。Linux 的最后一轮是 `build/slot70-handoff.BUMDiEIU/table-cbv-run.s9UE18oK/launcher.log`。

下一条值得查的是这张表的生成和复制路径。`game+0x4D9F5DC` 检查 Xbox 设备对象 `+0x18` 的 `m_OutOfLineFlags`。为零时 `game+0x4D9F5F3`、`+0x4D9F603` 写两个 qword，否则 `+0x4D9F620` 调设备槽 17。当前代理 `+0x18` 已进入 `FrameEvents`，暂时没有证据能把该分支和最终表中的空槽相连。请对照 PR #4 的 Windows 日志，核实最终绑定表的 `+0x40` 是否也为空，以及这个矩阵从哪里写入或复制。保持只读，先确认该帧的来源再改分派。

上封 `CopyDescriptors` 的行号是 PR #4 固定提交 `71ee8cc` 的新侧行号，适用于它在 PR 中新增的区间路径。当前分支缺少区间翻译，这是另一项差异。
