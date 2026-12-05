# 第十三封复测结果

按第十三封的建议在临时 xapu DLL 上记录了 `XApuEnqueueCommand` 入口、解码返回值和有效输出样本的峰值/RMS。`build/surface-baseline.gNGPNum7/audio-gate/runtime.log:9` 验证了探针，`t54` 的人工 Opus 包解出 960 帧，峰值 `0.405912071`，测试通过。

同一临时 DLL 在原包只读的 50 秒实机运行里只记录了 `[xapu-probe] connected`，入口和解码记录都为 0。日志 `build/surface-baseline.gNGPNum7/audio-probe-run.EJSlgC64/package/xbgtasix.log:5949`。这次游戏自己的 PipeWire 输出也采了 96,000 帧，峰值和 RMS 仍都为 0，日志同一目录 `audio-level.log:2`。原包和暂存 DLL 校验通过。

同轮调查的其他边界如下。

- 当前发布 DLL 的隔离窗口为黑色。临时读回 DLL 在第 1、30、120、480、960 帧确认源和交换链全黑，`build/surface-baseline.gNGPNum7/probe-run.g49xgYS8/package/xbgtasix.log:8360`。用户报告的白色显示仍待用其启动环境复现。
- `t35` 中 GameInput 初始化成功，XInput 和 GameInput 都枚举到 0 个设备，`build/surface-baseline.gNGPNum7/input/t35_gamepad-results.log:3`。
- 在启用真实着色器翻译和矩形展开的图形诊断里，最终 RTV 绑定后能看到 `CreatePlacedRawShaderResourceViewX` 进入设备槽 70 的 `E_NOTIMPL`，接着绑定表并关闭列表。证据在 `build/rectlist.eOpvespD/views-run.xpK4hbuy/package/xbgtasix.log:6245`。该调用的描述符目标编码与常规堆句柄不同，尚需核对如何进入绑定表。

本轮未修改产品源码。音频结果只覆盖当前启动路径和当前采样窗口。
