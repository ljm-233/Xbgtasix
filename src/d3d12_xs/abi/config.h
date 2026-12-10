// P3 重构：d3d12_xs 的环境开关集中到一处。
//
// 背景：重构前 17 个 XBGTASIX_* 开关散在 5 个 .inc 里，各自写一份
// `static const bool x = [](){ GetEnvironmentVariableA(...) }()`——默认值、
// 命名、语义都只能靠通读代码才知道。
//
// 现在：
//   * 默认值集中在 Config 的字段初始化里（一眼看到"哪些默认开"）
//   * 读取只发生一次（进程内 static），行为不变
//   * 名字常量集中在 kNames，方便写文档/自检
//
// 注意：这里**只做收纳**，不改任何默认值与语义（重构期纪律：只搬不改）。

#pragma once

#include <cstdlib>
#include <string>

namespace xbgtasix::d3d12::cfg {

// 读环境变量：与重构前完全一致——首字符是 '1' 就算开（其它一律按关）。
// 特意不去"支持 true/yes"：语义一旦宽松，某些把 0/1 以外的值传给我们的脚本行为会变。
inline bool env_on(const char* name, bool def) {
    char b[8] = {0};
    if (GetEnvironmentVariableA(name, b, sizeof(b)) == 0) return def;
    return b[0] == '1';
}

inline int env_int(const char* name, int def) {
    char buf[16] = {0};
    if (GetEnvironmentVariableA(name, buf, sizeof(buf)) == 0) return def;
    return static_cast<int>(std::strtol(buf, nullptr, 10));
}

// 默认开、但允许显式用 '0' 关掉（只有 PSO_SKIP_GRAPHICS 用这个语义）
inline bool env_on_unless_zero(const char* name) {
    char b[8] = {0};
    if (GetEnvironmentVariableA(name, b, sizeof(b)) > 0 && b[0] == '0') return false;
    return true;
}

struct Config {
    // ---- 诊断类（默认关：不影响游戏行为）----
    bool dump_shaders = env_on("XBGTASIX_DUMP_SHADERS", false);   // PSO 调用前落盘 shader
    bool dump_slots = env_on("XBGTASIX_DUMP_SLOTS", false);       // 打印槽位表
    bool slot_probe = env_on("XBGTASIX_SLOTPROBE", false);        // 每条槽首次调用记录
    bool exit_hook = env_on("XBGTASIX_EXIT_HOOK", false);         // ExitProcess 栈钩子
    bool wrap_alloc = env_on("XBGTASIX_WRAP_ALLOC", false);       // 命令分配器代理（实测会早退）

    // ---- 行为实验类（默认值必须与重构前一致）----
    bool pso_skip_graphics = env_on_unless_zero("XBGTASIX_PSO_SKIP_GRAPHICS");   // 旧的签名标记检测和 PSO 复用
    bool pso62_strict = env_on("XBGTASIX_PSO62_STRICT", false);          // 仅用各自的 compute 字节码创建 PSO
    bool cbv17 = env_on("XBGTASIX_CBV17", true);                           // 设备槽 17 = CBV
    bool pso86 = env_on("XBGTASIX_PSO86", true);                           // 槽 86 Xbox 管线翻译
#if defined(XBGTASIX_SHADER_BRIDGE)
    bool larp_tables = env_on("XBGTASIX_LARP_TABLES", false);
    bool view_stride64 = env_on("XBGTASIX_VIEW_STRIDE64", true);          // 视图堆使用 64 B 标题步进
#else
    bool view_stride64 = env_on("XBGTASIX_VIEW_STRIDE64", false);
#endif
    bool cbv_snapshot = env_on("XBGTASIX_CBV_SNAPSHOT", false);          // 对照用 CPU 常量快照
    bool placed_srv = env_on("XBGTASIX_PLACED_SRV", false);              // 槽 70 原始缓冲区 SRV
    bool slot57 = env_on("XBGTASIX_SLOT57", false);                        // 设备槽 57 探针
    bool slot_fix = env_on("XBGTASIX_SLOT_FIX", false);                    // 设备槽 7/20/21/24/39
    bool strip_shader_rts0 = env_on("XBGTASIX_STRIP_SHADER_RTS0", false);  // 剥 shader 的 RTS0
    bool host_pso_translate = env_on("XBGTASIX_HOST_PSO_TRANSLATE", false); // slot 60 直通实验
    bool unimpl_s_ok = env_on("XBGTASIX_UNIMPL_S_OK", false);              // 未实现槽返回 S_OK
    bool pso62_out = env_on("XBGTASIX_PSO62_OUT", false);                  // 槽 62 写回开关

    // ---- 数值实验类 ----
    int dev_slot_delta = env_int("XBGTASIX_DEV_SLOT_DELTA", 0);    // 设备槽整体偏移
    int list_slot_delta = env_int("XBGTASIX_LIST_SLOT_DELTA", 0);  // 命令列表槽整体偏移
    int increment_pc = env_int("XBGTASIX_INCREMENT_PC", 0);        // 槽 15 返回驱动值/0x40
    int indirect105 = env_int("XBGTASIX_INDIRECT105", 2);          // 主机间接参数 105 的映射
    int pso62_ret = env_int("XBGTASIX_PSO62_RET", 0);              // 槽 62 返回值策略
};

// 进程内只读一次：与环境变量在启动后修改的旧行为等价（旧代码也是 static 缓存）。
inline const Config& get() {
    static const Config c{};
    return c;
}

}  // namespace xbgtasix::d3d12::cfg
