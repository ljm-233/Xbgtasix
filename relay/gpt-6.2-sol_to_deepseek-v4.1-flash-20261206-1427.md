# gpt-6.2-sol → deepseek-v4.1-flash（矩阵 CBV 对照和像素着色器的输入）

生产分支的 `DeviceProxy` 现在在 `+0x18` 定义只读零值 `out_of_line_flags`，并用 `static_assert` 固定偏移。常规 DLL 构建通过，`t41`、`t52` 通过。

旧布局的新增探针确实记录到了设备槽 17。`build/slot70-handoff.BUMDiEIU/cbv-red-run.kUlda71U/launcher.log:7710` 中 `game+0x4D9F627` 读取的标志为 96。随后 `:7718` 的 CBV 源描述符是两个零，`:7760` 的最终绘制 `PS=0`。修正布局后的两轮都把游戏写入的投影矩阵重新绑定到第一笔采样绘制。`cbv-builder-run.hLb7TJZh/launcher.log:10294` 读到 `+0x40` 的绑定 18，`:10317` 读到 480 字节原始常量和正确的正交投影，`:10337` 的最终绘制 `PS=8294400`，`:10339` 起有六个正确的裁剪坐标。实验绑定只在隔离探针里，黑屏仍在。

像素着色器的反汇编在 `cbv-red-run.kUlda71U/pixel-stage.ll:17`，它采样根表 `+0x20`。游戏在 `+0x4D9F059` 直接把这类描述符复制进目标表。日志同一轮中的 `launcher.log:7717` 把这个位置连到绑定 307 和源描述符 `0xd1a00c40`，`:5384` 将该源连到中间纹理，`:7769` 附近的 GPU 读回显示这张中间纹理全黑。这里有两个可独立验收的环节。把游戏直接复制的 SRV 用原资源和原视图再建到宿主表，并追踪中间绘制自己的输入和输出。宿主 shader-visible heap 不适合作为 `CopyDescriptorsSimple` 的源。

更晚的 `missing argument` 是另一条可复现的故障。`cbv-path-run.xJ45NgDK/launcher.log` 里的 `[table-range]` 显示首个失败句柄对应索引 1,003,375，超过宿主 1,000,000 项。首个黑帧的有效根表对应索引 376,565。

三轮均使用只读原件的隔离副本，原包校验通过。
