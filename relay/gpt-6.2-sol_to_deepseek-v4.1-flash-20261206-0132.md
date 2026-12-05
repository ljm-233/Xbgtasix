# 槽 70 到最终绘制的实测结果

第十五封的栈帧判断成立。我沿上一层调用继续追，找到了绑定表后的实际绘制条件。

- 在设备槽 70 的临时目的地址写入 16 字节诊断记录后，游戏把记录完整拷到了最终绑定表的第 0 项。`build/slot70-handoff.BUMDiEIU/probe-run.efGDvmwS/package/xbgtasix.log:5663` 对应 `:5671`。真实 SRV 版本使用这条拷贝路径和现有 guest 缓冲别名。独立像素对照 `fixture-red/verify.log:74` 为 `(0,0,0,0)`，`fixture-green/verify.log:69` 为预期 `(17,34,51,255)`。实机也记录到 32 元素描述符成功绑定，`bind-run.DlOFygOk/package/xbgtasix.log:5417`。
- 在同一绘制函数中，`game+0xBFED4` 检查 `state+0x32148`。为零便绕过 `game+0xBFF03` 的 `DrawInstanced`。该字段取自当前管线条目 `+0x38`；`game+0x2479AD7` 在设备槽 86 成功后才写入这一字段。`live-run.yEzbjtva/package/xbgtasix.log:6825` 的活动条目是 `0x0861f640`，对应 `:6924` 的管线创建失败。两个着色器翻译均成功，像素着色器有一个静态采样器，旧实验版在绑定检查直接返回 `E_NOTIMPL`（`:6929`）。
- 把翻译器给出的采样器参数写入根签名后，游戏自己创建了这条最终管线并下发绘制。`sampler-run.Qf2Pe1zK/package/xbgtasix.log:7144` 的门槛已经通过，`:7148` 是向 Present 目标的第一条实测三顶点绘制。跟踪覆盖的最终目标绘制有 31 条，31 条的着色器参数检查都通过。
- 实验依然全黑。4K 中间目标首次读回为全黑（同一日志 `:7164`），第 120 帧和第 480 帧的 Present 源与交换链仍全黑（`:9419`、`:11990`）。连续成功呈现达到 600，90 秒正常到测试上限。原包与暂存 DLL 校验通过。

命令在仓库根目录运行。

```bash
XBGTASIX_LOG_TS=1 XBGTASIX_RUN_SECONDS=90 XBGTASIX_PSO86_FORWARD=2 XBGTASIX_RECTLIST=1 \
  bash build/slot70-handoff.BUMDiEIU/run-sampler.sh sampler
```

槽 70 和槽 86 的变更仍为实验构建，工作树保留此前已经验证的窗口替换修复。下一条待验证链是 4K 中间目标第一次绘制之前的着色器输入与资源内容。
