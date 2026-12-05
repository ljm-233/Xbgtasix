// xbgtasix: 日志 + 未实现 API 策略
#include "xbgtasix/trace.h"

#include <windows.h>
#include <winternl.h>   // RtlCaptureStackBackTrace

#include <mutex>
#include <set>
#include <cstring>
#include <string>

namespace xbgtasix {
// 终端 sink（定义在本文件后段）。ensure_open 的告警要直接写它：从那里再走 logf
// 会回头进 write_file_line -> ensure_open，形成递归，且此时 g_mu 已在调用方手里。
static HANDLE stderr_handle();

namespace {

std::mutex g_mu;
std::set<std::string> g_seen;
char g_root[MAX_PATH] = {0};

// 用 Win32 句柄 + FILE_APPEND_DATA 打开：每次 WriteFile 一整行，
// 在这一个句柄上原子追加（fprintf 走 stdio 缓冲，多模块并发时会切碎行）。
// exe 目录不可写时（Program Files / Game Pass 安装目录）回落到 %LOCALAPPDATA%。
HANDLE g_handle = INVALID_HANDLE_VALUE;
bool g_open_failed = false;

bool try_open(const char* path) {
    g_handle = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    return g_handle != INVALID_HANDLE_VALUE;
}

void ensure_open() {
    if (g_handle != INVALID_HANDLE_VALUE || g_open_failed) return;
    char path[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableA("XBGTASIX_LOG", path, MAX_PATH);
    if (n > 0) {
        if (try_open(path)) return;
        // 显式路径打不开时不能直接放弃：调用方（启动器）可能给了个相对/不可写路径。
        // 继续走下面的回落链，至少还能落一份日志。
        // 这条告警直接写终端 sink 而不是 stdio/fprintf：stdio 的 stderr 在 Proton wine 的
        // GUI 进程里是死句柄（fd=-2），写进去等于丢掉；也不能回头调 logf（会重入本函数）。
        char warn[600];
        _snprintf(warn, sizeof(warn),
                  "[xbgtasix] 警告：XBGTASIX_LOG=%s 打不开，改用回落路径\n", path);
        HANDLE eh = stderr_handle();
        if (eh && eh != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(eh, warn, static_cast<DWORD>(strlen(warn)), &w, nullptr);
        }
    }
    char exe[MAX_PATH] = {0};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (char* slash = strrchr(exe, '\\')) *(slash + 1) = 0;
    _snprintf(path, MAX_PATH, "%sxbgtasix.log", exe);
    if (try_open(path)) return;

    char base[MAX_PATH] = {0};
    const DWORD bn = GetEnvironmentVariableA("XBGTASIX_PLS_ROOT", base, MAX_PATH);
    if (bn > 0) {
        _snprintf(path, MAX_PATH, "%s\\xbgtasix.log", base);
    } else if (GetEnvironmentVariableA("LOCALAPPDATA", base, MAX_PATH) > 0) {
        _snprintf(path, MAX_PATH, "%s\\Xbgtasix\\xbgtasix.log", base);
        // 目录可能不存在：逐级建一次，失败就放弃落盘（stderr 仍有输出）
        std::string d = std::string(base) + "\\Xbgtasix";
        CreateDirectoryA(d.c_str(), nullptr);
    }
    if (!try_open(path)) g_open_failed = true;
}

// ---------- 栈帧符号化 ----------
// ASLR 下裸地址每重启一次就变、没有 PDB 时根本没法定位"谁调了未实现 API"。
// 把帧换算成 模块文件名+0xRVA 之后，只要事后对同一份 exe/dll 跑 objdump -d，
// 就能把 RVA 对回具体代码位置。
constexpr DWORD kNameW = 512;      // 模块全路径（宽字符）缓冲
constexpr size_t kNameU8 = 1600;   // UTF-8 文件名缓冲（最坏 3 字节/宽字符 + '\0'）

// 取模块的"仅文件名"（UTF-8）。日志里不需要长路径，而且各机器安装路径不同，
// 只有文件名在排障时才有意义。
bool module_short_name_utf8(HMODULE mod, char* out, size_t out_size) {
    if (!mod || !out || out_size == 0) return false;
    wchar_t wpath[kNameW] = {0};
    const DWORD nw = GetModuleFileNameW(mod, wpath, kNameW);
    if (nw == 0) return false;          // 句柄无效/路径取不到：交给调用方兜底
    if (nw >= kNameW) return false;     // 路径过长被截断：丢了文件名还不如直接兜底
    const DWORD len = nw;               // 未截断时 wpath[nw] 已经是 '\0'
    // 只保留文件名：同时认 '\\' 和 '/'，别的地方灌进来的路径可能是混合分隔符
    const wchar_t* base = wpath;
    for (DWORD i = 0; i < len; ++i) {
        if (wpath[i] == L'\\' || wpath[i] == L'/') base = wpath + i + 1;
    }
    if (*base == L'\0') return false;
    // 宽字符 -> UTF-8（项目日志统一 UTF-8）。cchWideChar 传 -1 让 API 自己算长度，
    // 不要手工按 n-1 传，否则会掉最后一个字符；返 byte 数含结尾 '\0'，直接可用。
    const int nb = WideCharToMultiByte(CP_UTF8, 0, base, -1, out, static_cast<int>(out_size),
                                       nullptr, nullptr);
    if (nb <= 0) return false;   // 缓冲不足（名字过长）时同样走兜底
    return true;
}

// 打一帧：#<序号> <模块文件名>+0x<RVA>；解析不到模块时打 <unknown>+0x<原始地址>。
// 注意：本函数不持有 g_mu —— logf 内部自己加锁，外面再套一把会死锁。
void log_frame(unsigned index, void* addr) {
    const uintptr_t u = reinterpret_cast<uintptr_t>(addr);
    if (addr) {
        HMODULE mod = nullptr;
        // GetModuleHandleExW 第一参数声明是 LPCWSTR，但 FROM_ADDRESS 模式下传的其实是
        // "地址"而不是字符串；按 Windows API 惯例直接 reinterpret_cast 强转（API 内部
        // 不会解引用它），这也是微软文档示例的标准写法。
        const BOOL ok = GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr), &mod);
        if (ok && mod) {
            char name[kNameU8] = {0};
            if (module_short_name_utf8(mod, name, sizeof(name))) {
                logf("[xbgtasix]   #%-2u %s+0x%llX", index, name,
                     static_cast<unsigned long long>(u - reinterpret_cast<uintptr_t>(mod)));
                return;
            }
        }
    }
    // 解析不到模块（JIT 生成代码、手工映射的内存、句柄获取失败）：保留原始地址，
    // 至少还能在调试器里对着地址下断点；这里不 return，每一帧都要打出去。
    logf("[xbgtasix]   #%-2u <unknown>+0x%llX", index, static_cast<unsigned long long>(u));
}

// 主模块基址：事后用 objdump 把上面的 RVA 映射回代码时要用。
// 只打主模块，枚举全部模块会让日志长得没法看。
void log_main_module_base() {
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return;
    char name[kNameU8] = {0};
    if (!module_short_name_utf8(exe, name, sizeof(name))) strcpy(name, "<unknown>");
    logf("[xbgtasix]   模块基址: %s=0x%016llX", name,
         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(exe)));
}

}  // namespace

UnimplMode unimpl_mode() {
    char buf[16] = {0};
    DWORD n = GetEnvironmentVariableA("XBGTASIX_UNIMPL", buf, sizeof(buf));
    if (n > 0 && _stricmp(buf, "log") == 0) return UnimplMode::Log;
    return UnimplMode::Stop;
}

void maybe_install_veh();   // 定义在下方

// ---------------------------------------------------------------- 输出 sink
// 目标：一行字节送到"使用者能看到的地方"，且只在真终端上上色；写进日志文件的永远是
// 纯文本（ESC 码绝不进 xbgtasix.log）。
//
// 为什么不能直接用 stdio 的 stderr（2026-12-05 实测，Proton wine-11.0 + kitty）：
//   ./tools/run_game.sh 起的是 GUI 子系统 exe，Proton 的 wine 不给它建 console，于是
//   GetStdHandle(STD_ERROR_HANDLE)=NULL、msvcrt 的 stderr 是 _NO_CONSOLE_FILENO(-2)，
//   每一次 fwrite(..., stderr) 都失败（ferror=16）——终端上一条 shim 日志都看不到。
//   但宿主侧 fd 2 仍然开着（就是脚本/kitty 的终端），所以下面这条解析链能把它拿回来。
//
// sink 解析（整个进程只算一次）：
//   1) GetStdHandle(STD_ERROR_HANDLE) 有效 → 直接用（真 Windows / 上游 wine / 用户重定向）
//   2) 否则重新打开宿主 fd 2：Z:\proc\self\fd\2（Wine 的 Z: 默认映射到 /）。
//      这条路上字节不过 conhost，UTF-8 与 ANSI 都原样到终端（实测 conhost 会把中文二次编码）
//   3) 都不行 → 只剩文件 sink
// 写端统一用 WriteFile 而不是 stdio：一行一次 write，多线程下不会把两条日志搅在一起。
static HANDLE g_err = INVALID_HANDLE_VALUE;
static std::once_flag g_err_once;
static const char* g_err_route = "<unresolved>";

static HANDLE resolve_stderr_handle() {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    const DWORD t = h ? GetFileType(h) : FILE_TYPE_UNKNOWN;
    if (h && t != FILE_TYPE_UNKNOWN) {
        g_err_route = "std";
        return h;
    }
    SetLastError(0);
    h = CreateFileA("Z:\\proc\\self\\fd\\2", FILE_APPEND_DATA,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        g_err_route = "host-fd2";
        return h;
    }
    g_err_route = "none";
    return INVALID_HANDLE_VALUE;
}

static HANDLE stderr_handle() {
    std::call_once(g_err_once, [] { g_err = resolve_stderr_handle(); });
    return g_err;
}

// 着色判据不是"有没有 Windows 控制台"，而是"这串字节最后会不会被当成 ANSI 解释"：
//   · 有 console（真 Windows / wine 建了 console）→ 先打开 VTP，再上色
//   · 没有 console 但句柄是字符设备（Wine 下就是宿主终端）→ 字节直通终端，照样上色
//   · 文件/管道（用户重定向、被 tee）→ 纯文本
// 关闭方式：XBGTASIX_NO_COLOR=1；强制：CLICOLOR_FORCE=1。
// 故意不认 NO_COLOR —— 本机 NO_COLOR=1 是上游环境注入的，认它等于把这个功能关掉。
static int color_enabled() {
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 0;
    char v[8] = {0};
    const bool forced =
        GetEnvironmentVariableA("CLICOLOR_FORCE", v, sizeof(v)) > 0 && v[0] == '1';
    if (!forced) {
        if (GetEnvironmentVariableA("XBGTASIX_NO_COLOR", v, sizeof(v)) > 0) return cached;
        HANDLE h = stderr_handle();
        if (!h || h == INVALID_HANDLE_VALUE) return cached;
        if (GetFileType(h) != FILE_TYPE_CHAR) return cached;   // 文件/管道：保持纯文本
        DWORD mode = 0;
        if (GetConsoleMode(h, &mode)) {
            if (!(mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
            }
        }
        // 拿不到 console mode 不等于"不是终端"：Wine 的 GUI 进程没有 console，
        // 但句柄就是宿主终端，ESC 由 kitty/fish 自己解释。
    }
    cached = 1;
    return cached;
}

// 级别只影响"上不上色 / 上什么色"，不影响文本：日志文件里的行必须和以前逐字节一致
// （run_game.sh 与 tools/bench.py 都在 grep 这些行）。
enum class Lv { Info, Warn, Error };

// 一行终端文本怎么拼：整行级别色 > 模块标签 dim + 正文原色。
// 为什么要标签色：绝大多数行是普通进度信息（Present/提交/RVA），按"只给错误上色"的话
// 屏幕上 99% 的行是白的，使用者会再次觉得"没颜色"。标签着色只改终端字节，
// 文件 sink 仍然拿未着色的原文。
static const char* level_color(Lv lv, const char* line) {
    auto has = [line](const char* needle) { return std::strstr(line, needle) != nullptr; };
    if (lv == Lv::Error) return "\033[31m";
    if (lv == Lv::Warn) return "\033[33m";
    // 老调用点没有级别：按文本兜底（新代码请直接用 logw/loge）
    if (has("FATAL") || has("err:") || has("错误") || has("失败")) return "\033[31m";
    if (has("warn") || has("fixme") || has("警告")) return "\033[33m";
    if (has("PASS") || has("成功")) return "\033[32m";
    return nullptr;
}

// 把 [tag] 前缀单独染一下（dim）。前缀必须在行首、闭合方括号在 32 字节以内，
// 否则整行原样输出 —— 不能因为一行里恰好有方括号就把后半行吃掉。
static size_t tag_span(const char* line) {
    if (line[0] != '[') return 0;
    for (size_t i = 1; i < 32; ++i) {
        if (line[i] == ']') return i + 1;
        if (line[i] == '\0' || line[i] == '\n') return 0;
    }
    return 0;
}

// 生成终端字节：带码或纯文本，截断安全（绝不把 ESC[0m 切掉一半）。
static size_t build_terminal_line(char* out, size_t cap, Lv lv, const char* line) {
    const size_t len = strlen(line);
    if (!color_enabled() || cap < 16) {
        const size_t take = len < cap - 1 ? len : cap - 1;
        memcpy(out, line, take);
        out[take] = '\n';
        return take + 1;
    }
    const char* whole = level_color(lv, line);
    const size_t tag = whole ? 0 : tag_span(line);   // [tag] 前缀单独染色
    const size_t head = whole ? 5u : (tag ? 4u : 0u);
    size_t take = cap - head - 5;                    // 前缀 + 复位(4) + '\n'(1)
    if (take > len) take = len;
    size_t used = 0;
    if (whole) {
        memcpy(out, whole, 5);
        used = 5;
    } else if (tag) {
        memcpy(out, "\033[2m", 4);
        used = 4;
    }
    const size_t first = (tag && tag < take) ? tag : take;
    memcpy(out + used, line, first);
    used += first;
    if (tag && tag < take) {
        memcpy(out + used, "\033[0m", 4);
        used += 4;
        memcpy(out + used, line + first, take - first);
        used += take - first;
    }
    memcpy(out + used, "\033[0m", 4);
    used += 4;
    out[used++] = '\n';
    return used;
}

static void write_file_line(const char* text);
static void log_sink_diag(unsigned long long seq, Lv lv, bool write_ok, unsigned long wrote,
                          unsigned long err);

// 一次日志落两个 sink：终端（带码，且一行一次写）+ 文件（纯文本）。
static void log_emit(Lv lv, const char* fmt, va_list ap) {
    // 第一次写日志时装异常钩子：它必须在"游戏还没调用任何 shim 初始化"时就已经就位，
    // 否则游戏在更早的位置崩溃就抓不到（实测挂在 set_game_root 上装，游戏没走到那）。
    maybe_install_veh();
    char raw[2048];
    vsnprintf(raw, sizeof(raw), fmt, ap);

    // 可选时间戳（默认关）：XBGTASIX_LOG_TS=1 时给每行加 [+秒.毫秒]。
    // 默认关是因为 run_game.sh / bench.py 都用行首做 grep 与解析，
    // 一开就会破掉那些匹配 —— 属于"要看时间才开"的诊断项。
    static const bool ts_on = [] {
        char v[8] = {0};
        return GetEnvironmentVariableA("XBGTASIX_LOG_TS", v, sizeof(v)) > 0 && v[0] == '1';
    }();
    char line[2048];
    if (ts_on) {
        static const ULONGLONG t0 = GetTickCount64();
        const ULONGLONG dt = GetTickCount64() - t0;
        _snprintf(line, sizeof(line), "[+%llu.%03llu] %s",
                  static_cast<unsigned long long>(dt / 1000),
                  static_cast<unsigned long long>(dt % 1000), raw);
        line[sizeof(line) - 1] = '\0';
    } else {
        strncpy(line, raw, sizeof(line) - 1);
        line[sizeof(line) - 1] = '\0';
    }

    HANDLE h = stderr_handle();
    bool write_ok = false;
    unsigned long wrote = 0, werr = 0;
    if (h && h != INVALID_HANDLE_VALUE) {
        char buf[2112];
        const size_t used = build_terminal_line(buf, sizeof(buf), lv, line);
        SetLastError(0);
        write_ok = WriteFile(h, buf, static_cast<DWORD>(used), &wrote, nullptr) != FALSE;
        if (!write_ok) werr = static_cast<unsigned long>(GetLastError());
    }

    // 诊断按行计数，但只在 XBGTASIX_LOG_DIAG 打开时才有输出（默认零成本）。
    static const int diag_mode = [] {
        char v[8] = {0};
        return GetEnvironmentVariableA("XBGTASIX_LOG_DIAG", v, sizeof(v)) > 0 ? atoi(v) : 0;
    }();
    if (diag_mode > 0) {
        static unsigned long long n = 0;
        const unsigned long long seq = n++;
        if (seq == 0 || (diag_mode >= 2 && seq % 64 == 0)) {
            log_sink_diag(seq, lv, write_ok, wrote, werr);
        }
    }

    write_file_line(line);   // 文件 sink 只拿 line 本身：永远不含 ESC
}

// sink 自检：把"这条路到底通向哪"写进日志文件，不依赖终端本身能不能收。
// XBGTASIX_LOG_DIAG=1 每个进程第一行一次；=2 之后每 64 行一次（抓运行中被改写）。
static void log_sink_diag(unsigned long long seq, Lv lv, bool write_ok, unsigned long wrote,
                          unsigned long err) {
    HANDLE h = stderr_handle();
    DWORD mode = 0;
    const bool has_console = h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode);
    const unsigned long ftype =
        (h && h != INVALID_HANDLE_VALUE) ? static_cast<unsigned long>(GetFileType(h)) : 0;
    char term[64] = {0}, nc[16] = {0};
    if (GetEnvironmentVariableA("TERM", term, sizeof(term)) == 0) strcpy(term, "<unset>");
    if (GetEnvironmentVariableA("NO_COLOR", nc, sizeof(nc)) == 0) strcpy(nc, "<unset>");
    char msg[640];
    _snprintf(msg, sizeof(msg),
              "[xbgtasix] [diag#%llu] route=%s handle=0x%llX type=%lu(2=CHAR) console=%d "
              "mode=0x%lX color=%d lv=%d write_ok=%d wrote=%lu err=%lu TERM=%s NO_COLOR=%s",
              seq, g_err_route, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(h)),
              ftype, static_cast<int>(has_console), static_cast<unsigned long>(mode),
              color_enabled(), static_cast<int>(lv), static_cast<int>(write_ok), wrote, err, term,
              nc);
    write_file_line(msg);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        const size_t n = strlen(msg);
        WriteFile(h, msg, static_cast<DWORD>(n), &w, nullptr);
        WriteFile(h, "\n", 1, &w, nullptr);
    }
}

void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_emit(Lv::Info, fmt, ap);
    va_end(ap);
}

void logw(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_emit(Lv::Warn, fmt, ap);
    va_end(ap);
}

void loge(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_emit(Lv::Error, fmt, ap);
    va_end(ap);
}

// 文件 sink：纯文本、一次 WriteFile 一整行、锁内完成（多线程不会把两行搅在一起）。
// 调用方负责格式化；这里只负责追加和换行。
static void write_file_line(const char* text) {
    std::lock_guard<std::mutex> lock(g_mu);
    ensure_open();
    if (g_handle == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    char buf[2300];
    const int n = _snprintf(buf, sizeof(buf), "%s\n", text);
    WriteFile(g_handle, buf, static_cast<DWORD>(n > 0 ? n : 0), &written, nullptr);
}

// 环境变量只读一次：桩是热路径，而且运行期改 env 会让行为不确定
UnimplMode unimpl_mode_cached() {
    static const UnimplMode mode = unimpl_mode();
    return mode;
}

// ---------------------------------------------------------------------------
// 异常钩子：把首次致命异常（断言断点/非法访问）的地址符号化成 模块+RVA。
// 没有它，游戏崩了只会给一个退出码；有了它可以直接 objdump 出是哪个函数。
// 用 XBGTASIX_VEH=1 打开（默认关闭：它改变异常处理路径）。
// ---------------------------------------------------------------------------
// 前向声明：ctx 写断点（定义在文件后段）也要在异常钩子里用 —— 命中后要重建 ctx 读值。
void* ctx_from_teb();
void log_cstring_at(const char* what, const void* p);
extern unsigned long long g_int3_addr[2];
extern unsigned char g_int3_orig[2];
extern bool g_int3_done[2];

LONG WINAPI on_fatal(PEXCEPTION_POINTERS info) {
    // 只记一次会漏：第一个异常可能是可恢复的（例如 xmem 的按需提交 AV），
    // 它把额度用掉，真正致命的那次就不打印了。改成前 N 次都记。
    static int count = 0;
    // 上限从 8 提到 96：真实运行里 first-chance 事件很多（C++ throw、可恢复 AV 等），
    // 原来的 8 太早把额度用完，导致真正致命的那次没被记录。
    if (count++ >= 96) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    // 只报"致命类"：断言断点与访问冲突
    // 0xE06D7363 = MSVC 的 C++ 异常（throw）。它同样是 first-chance 可拦的，
    // 而游戏在 PSO 之后就是用 throw 走错误路径的 —— 不记它就没有抛出点。
    constexpr DWORD kCppException = 0xE06D7363UL;
    // 再加两类"安全失败"：0xC0000409 栈缓冲溢出/__fastfail、0xC0000374 堆损坏。
    // 它们不走 SEH 常规路径（__fastfail 直接 int 0x29），但作为异常仍可被 VEH 看到，
    // 给出地址就能定位是哪段代码触发的。
    constexpr DWORD kFastFail = 0xC0000409UL;
    constexpr DWORD kHeapCorruption = 0xC0000374UL;
    if (code != EXCEPTION_BREAKPOINT && code != EXCEPTION_ACCESS_VIOLATION &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW &&
        code != kCppException && code != kFastFail && code != kHeapCorruption) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // C++ 异常的抛出点由下面统一的符号化逻辑打印（地址 = ExceptionAddress）。
    void* addr = info->ExceptionRecord->ExceptionAddress;
    HMODULE mod = nullptr;
    char name[256] = "<unknown>";
    unsigned long long rva = reinterpret_cast<unsigned long long>(addr);
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) &&
        mod) {
        char full[MAX_PATH] = {0};
        GetModuleFileNameA(mod, full, MAX_PATH - 1);
        const char* base = full;
        for (const char* q = full; *q; ++q) {
            if (*q == '\\' || *q == '/') base = q + 1;
        }
        strncpy(name, base, sizeof(name) - 1);
        rva = reinterpret_cast<unsigned long long>(addr) - reinterpret_cast<unsigned long long>(mod);
    }
    // 这些是我们自己会接管的（on_illegal_instruction 仿真 CLZERO/monitor-wait），
    // on_fatal 注册得比它晚、调用得比它早，所以会先看到 —— 别记成 FATAL。
    if (code == (DWORD)0xC000001DL && info->ContextRecord) {
        const auto* ip = reinterpret_cast<const unsigned char*>(info->ContextRecord->Rip);
        if (ip && !IsBadReadPtr(ip, 3) && ip[0] == 0x0F && ip[1] == 0x01 &&
            (ip[2] == 0xFC || ip[2] == 0xC8 || ip[2] == 0xC9)) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
    }
    logf("[xbgtasix] FATAL 异常 0x%08lX at %s+0x%llX", code, name, rva);

    // 定点采集：game+0x247AF2D 是"跨度 <= 2 MiB-1"不变量断言。
    // 断言式：([rsp+0x78] - [rsp+0x70]) + qword[game+0x75E6FF0] <= 0x1FFFFF
    // 这里把三个操作数、减法结果与最终和全部打出来，并显式判断无符号回绕。
    if (code == EXCEPTION_SINGLE_STEP) {
        // 数据断点命中：Rip 是"写指令的下一条"。
        // Dr6 的 bit0/bit1 告诉我们命中的是 Dr0（g）还是 Dr1（ctx+0xC04）。
        const unsigned long long dr6 =
            info->ContextRecord ? static_cast<unsigned long long>(info->ContextRecord->Dr6) : 0;
        const bool hit_ctx = (dr6 & 0x2) != 0;
        const bool hit_g = (dr6 & 0x1) != 0;
        if (dr6 & 0x4) {   // Dr2：拼完路径之后，rbx = 缓冲区
            log_cstring_at("dv+0x56EB96 rbx", reinterpret_cast<const void*>(
                                                 info->ContextRecord->Rbx));
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (dr6 & 0x8) {   // Dr3：'$' 特判那里，rdi = 字符串
            log_cstring_at("dv+0x56EC0A rdi", reinterpret_cast<const void*>(
                                                 info->ContextRecord->Rdi));
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (hit_ctx) {
            // ctx 是线程本地的：重建一次，别缓存（换线程就换了对象）
            void* c = ctx_from_teb();
            if (c) {
                auto* p = static_cast<unsigned char*>(c);
                int v00 = *reinterpret_cast<volatile int*>(p + 0xC00);
                int v04 = *reinterpret_cast<volatile int*>(p + 0xC04);
                int v08 = *reinterpret_cast<volatile int*>(p + 0xC08);
                int v0c = *reinterpret_cast<volatile int*>(p + 0xC0C);
                logf("[xbgtasix] ★ ctx+0xC04 写断点命中！写指令结束于 %s+0x%llX，写后 +C00=%d "
                     "+C04=%d +C08=%d +C0C=%d", name, rva, v00, v04, v08, v0c);
            } else {
                logf("[xbgtasix] ★ ctx+0xC04 写断点命中（ctx 重建失败）于 %s+0x%llX", name, rva);
            }
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (hit_g || dr6 == 0) {
            // 读回 g 的当前值，并把命中点报成 模块+RVA。
            unsigned long long written = 0;
            HMODULE exe_now = GetModuleHandleW(nullptr);
            if (exe_now) {
                std::memcpy(&written,
                            reinterpret_cast<const void*>(
                                reinterpret_cast<unsigned long long>(exe_now) + 0x75E6FF0ULL),
                            sizeof(written));
            }
            logf("[xbgtasix] ★ g 写断点命中！写指令结束于 %s+0x%llX，写后 g=0x%llX", name, rva,
                 written);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    // 定点采集：game+0x2474606 是"SetUnhandledExceptionFilter 之后 int3"的自杀陷阱。
    // 崩前两条调用是 (设备槽 50) 与 (全局 0x1475df048 的槽 132)。
    // 这里把那个全局指向的对象、它的 vtable 归属、以及 vtable[132] 的归属都打出来，
    // 用来判断"槽 132 打到了谁身上"。
    // 定点采集：game+0x2237178 —— "诊断条目列表不能为空"那条断言（第 4 堵墙）。
    // 判据本身是 `[obj+0xC] != 0`，obj 是个 vector（+8 cap / +C count / +10 data）。
    // 之所以为空，是 0x14056EB10 那个 gate 返回了 false；这个 gate 里用到的"计数"
    // 在 ctx+0xC04（vector 之外的另一条线索）。这里把两边一起打出来：
    //   - ctx 及其 0xC00..0xC0C 四个字段（gate 的入口条件在这里）
    //   - 断言对象 rsi 的 {cap,count,data}（确认它是不是真的空）
    //   - gate 的两个字符串参数（.data 里 0x74539F6 / .rdata 里 0x678D1BB）
    // 一次性 int3 探针：命中就打出字符串、还原字节、把 Rip 拨回原指令，继续跑。
    if (code == EXCEPTION_BREAKPOINT) {
        for (int i = 0; i < 2; ++i) {
            if (!g_int3_addr[i] || g_int3_done[i]) continue;
            if (reinterpret_cast<unsigned long long>(addr) != g_int3_addr[i]) continue;
            const CONTEXT* r = info->ContextRecord;
            logf("[xbgtasix] 探针%d @game+0x%llX  rax=0x%llX rbx=0x%llX rcx=0x%llX rdx=0x%llX",
                 i, reinterpret_cast<unsigned long long>(addr) -
                        reinterpret_cast<unsigned long long>(GetModuleHandleW(nullptr)),
                 static_cast<unsigned long long>(r->Rax),
                 static_cast<unsigned long long>(r->Rbx),
                 static_cast<unsigned long long>(r->Rcx),
                 static_cast<unsigned long long>(r->Rdx));
            if (i == 0) {
                log_cstring_at("int3 探针0 rbx", reinterpret_cast<const void*>(r->Rbx));
                // 顺手从 Win32 这一侧验一下同一个路径到底能不能开 —— 用来区分
                // "文件真找不到"（路径/映射问题）与 "游戏自己的设备层不认"（语义问题）。
                {
                    const char* cand[3] = {"G:/appdata0.rpf", "G:\\appdata0.rpf",
                                           "D:\\GTA6\\GTA6.Xbox.v1.0.2.1-CYBERLEEK\\appdata0.rpf"};
                    for (int k = 0; k < 3; ++k) {
                        const DWORD attr = GetFileAttributesA(cand[k]);
                        HANDLE h = CreateFileA(cand[k], GENERIC_READ, FILE_SHARE_READ, nullptr,
                                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                        const DWORD err = (h == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
                        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                        logf("[xbgtasix]   Win32 侧自检 %s -> attr=%s open=%s%s", cand[k],
                             attr == INVALID_FILE_ATTRIBUTES ? "无" : "有",
                             h == INVALID_HANDLE_VALUE ? "失败" : "成功",
                             err ? "" : "");
                        if (err) logf("[xbgtasix]     GetLastError=%lu", err);
                    }
                }
            } else {
                log_cstring_at("int3 探针1 rdi", reinterpret_cast<const void*>(r->Rdi));
            }
            g_int3_done[i] = true;
            auto* target = reinterpret_cast<unsigned char*>(g_int3_addr[i]);
            DWORD oldp = 0;
            if (VirtualProtect(target, 1, PAGE_EXECUTE_READWRITE, &oldp)) {
                *target = g_int3_orig[i];
                DWORD tmp = 0;
                VirtualProtect(target, 1, oldp, &tmp);
                FlushInstructionCache(GetCurrentProcess(), target, 1);
            }
            info->ContextRecord->Rip = g_int3_addr[i];   // 回到原指令重新执行
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    if (code == EXCEPTION_BREAKPOINT && rva == 0x2237178) {
        void* c = ctx_from_teb();
        if (c) {
            auto* p8 = static_cast<unsigned char*>(c);
            logf("[xbgtasix] [0x2237178] ctx=0x%llX +C00=%d +C04=%d +C08=%d +C0C=%d",
                 reinterpret_cast<unsigned long long>(c),
                 *reinterpret_cast<volatile int*>(p8 + 0xC00),
                 *reinterpret_cast<volatile int*>(p8 + 0xC04),
                 *reinterpret_cast<volatile int*>(p8 + 0xC08),
                 *reinterpret_cast<volatile int*>(p8 + 0xC0C));
        } else {
            logf("[xbgtasix] [0x2237178] ctx 为空（TLS +0x7F0 是 NULL）");
        }
        const CONTEXT* cc = info->ContextRecord;
        if (cc) {
            auto* obj = reinterpret_cast<const unsigned char*>(cc->Rsi);
            if (obj) {
                int cap = 0, cnt = 0;
                unsigned long long data = 0;
                std::memcpy(&cap, obj + 0x8, 4);
                std::memcpy(&cnt, obj + 0xC, 4);
                std::memcpy(&data, obj + 0x10, 8);
                logf("[xbgtasix] [0x2237178] 断言对象=0x%llX cap=%d count=%d data=0x%llX",
                     reinterpret_cast<unsigned long long>(obj), cap, cnt, data);
            }
        }
        HMODULE exe_now = GetModuleHandleW(nullptr);
        if (exe_now) {
            const auto b = reinterpret_cast<unsigned long long>(exe_now);
            const auto* s1 = reinterpret_cast<const char*>(b + 0x74539F6ULL);
            char hex[3 * 24 + 1] = {0};
            for (int i = 0; i < 24; ++i) {
                static const char* d = "0123456789abcdef";
                hex[i * 3] = d[(static_cast<unsigned char>(s1[i]) >> 4) & 0xF];
                hex[i * 3 + 1] = d[static_cast<unsigned char>(s1[i]) & 0xF];
                hex[i * 3 + 2] = ' ';
            }
            hex[3 * 24] = 0;
            logf("[xbgtasix] [0x2237178] .data 0x74539F6 前 24 字节: %s", hex);
        }
    }

    if (code == EXCEPTION_BREAKPOINT && rva == 0x2474606) {
        auto rd = [](unsigned long long a, unsigned long long* out) -> bool {
            MEMORY_BASIC_INFORMATION m{};
            if (!a || !VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m))) return false;
            if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
            std::memcpy(out, reinterpret_cast<const void*>(a), sizeof(*out));
            return true;
        };
        const unsigned long long base = reinterpret_cast<unsigned long long>(addr) - rva;
        unsigned long long obj = 0, vt = 0, fn132 = 0, fn50 = 0;
        const bool ok_obj = rd(base + 0x75df048ULL, &obj);
        const bool ok_vt = ok_obj && rd(obj, &vt);
        const bool ok_fn = ok_vt && rd(vt + 132 * 8, &fn132);
        logf("[xbgtasix]   陷阱采集：全局[game+0x75DF048]=0x%llX（%s） 对象 vtable=0x%llX（%s）",
             obj, ok_obj ? "可读" : "不可读", vt, ok_vt ? "可读" : "不可读");
        if (ok_fn) {
            // 判定 vtable[132] 落进哪个模块
            HMODULE m132 = nullptr;
            char n132[128] = "<未知>";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(fn132), &m132) && m132) {
                char full[MAX_PATH] = {0};
                GetModuleFileNameA(m132, full, MAX_PATH - 1);
                const char* b = full;
                for (const char* q = full; *q; ++q) if (*q == '\\' || *q == '/') b = q + 1;
                std::snprintf(n132, sizeof(n132), "%s+0x%llX", b,
                              fn132 - reinterpret_cast<unsigned long long>(m132));
            }
            logf("[xbgtasix]   vtable[132] = 0x%llX -> %s", fn132, n132);
        }
        unsigned long long dev_vt = 0;
        const bool ok_dev = rd(base + 0x8759d00ULL, &dev_vt);
        logf("[xbgtasix]   设备全局[game+0x8759D00] 的 vtable=0x%llX（%s）", dev_vt,
             ok_dev ? "可读" : "不可读");
        (void)fn50;
    }

    if (code == EXCEPTION_BREAKPOINT && rva == 0x247AF2D) {
        const CONTEXT* c = info->ContextRecord;
        auto read_q = [](unsigned long long addr, unsigned long long* out) -> bool {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!addr) return false;
            if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
            std::memcpy(out, reinterpret_cast<const void*>(addr), sizeof(*out));
            return true;
        };
        unsigned long long begin = 0, end = 0, g = 0;
        const bool ok_b = read_q(c->Rsp + 0x70, &begin);
        const bool ok_e = read_q(c->Rsp + 0x78, &end);
        const bool ok_g = read_q(c->Rip - 0x247AF2D + 0x75E6FF0, &g);   // 同模块基址 + 全局 RVA
        const unsigned long long diff = end - begin;              // 无符号减法
        const bool wrapped = end < begin;
        const unsigned long long sum = diff + g;
        logf("[xbgtasix]   断言操作数: begin=[rsp+0x70]=0x%llX(%s) end=[rsp+0x78]=0x%llX(%s) "
             "g=0x%llX(%s)",
             begin, ok_b ? "可读" : "不可读", end, ok_e ? "可读" : "不可读", g,
             ok_g ? "可读" : "不可读");
        logf("[xbgtasix]   减法 end-begin = 0x%llX %s；加 g 后 = 0x%llX；阈值 0x1FFFFF -> %s",
             diff, wrapped ? "（发生无符号回绕！）" : "（无回绕）", sum,
             sum > 0x1FFFFFULL ? "超出（触发断言）" : "未超出");
    }
    // 现场寄存器 + 关键指针指向的内存：断言检查的是"某对象某字段非 0"，
    // 光有栈看不出那个对象是什么，把 rsi/rdi/rax 与 rsi 前 48 字节打出来。
    {
        const CONTEXT* c = info->ContextRecord;
        logf("[xbgtasix] 现场寄存器 rax=%p rbx=%p rcx=%p rdx=%p rsi=%p rdi=%p r8=%p r9=%p",
             reinterpret_cast<void*>(c->Rax), reinterpret_cast<void*>(c->Rbx),
             reinterpret_cast<void*>(c->Rcx), reinterpret_cast<void*>(c->Rdx),
             reinterpret_cast<void*>(c->Rsi), reinterpret_cast<void*>(c->Rdi),
             reinterpret_cast<void*>(c->R8), reinterpret_cast<void*>(c->R9));
        // 模块归属：崩溃点/寄存器里的指针落在哪个模块、模块内偏移多少。
        // 没有这个，"vtable 槽为 0"这类现场只能靠猜是谁的对象。
        auto where = [](const char* tag, unsigned long long addr) {
            if (!addr) { logf("[xbgtasix]   %s = 0（空指针）", tag); return; }
            HMODULE mod = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(addr), &mod) || !mod) {
                logf("[xbgtasix]   %s = %p（不在任何已加载模块内）", tag,
                     reinterpret_cast<void*>(addr));
                return;
            }
            wchar_t full[MAX_PATH] = {0};
            GetModuleFileNameW(mod, full, MAX_PATH);
            const wchar_t* base = wcsrchr(full, L'\\');
            char name[128] = {0};
            WideCharToMultiByte(CP_UTF8, 0, base ? base + 1 : full, -1, name, sizeof(name), nullptr, nullptr);
            logf("[xbgtasix]   %s = %p -> %s+0x%llX", tag, reinterpret_cast<void*>(addr), name,
                 static_cast<unsigned long long>(
                     addr - reinterpret_cast<unsigned long long>(mod)));
        };
        where("Rip", c->Rip);
        where("Rax", c->Rax);
        where("Rcx", c->Rcx);
        // 解引用 Rcx 前必须确认它可读：VEH 里踩到野指针会变成嵌套异常，现场全毁。
        {
            unsigned long long deref = 0;
            MEMORY_BASIC_INFORMATION mbi{};
            if (c->Rcx && VirtualQuery(reinterpret_cast<void*>(c->Rcx), &mbi, sizeof(mbi)) == sizeof(mbi) &&
                mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
                deref = *reinterpret_cast<unsigned long long*>(c->Rcx);
            }
            where("[Rcx]", deref);
        }
        where("Rdx", c->Rdx);
        // 如果 Rcx 是一个 COM 对象，把它的 vtable 前 12 项打出来：
        // "槽 9 读到 0"这类现场，知道 vtable 有几项、哪几项非空，就能反推是哪个接口。
        {
            MEMORY_BASIC_INFORMATION mbi{};
            const auto* obj = reinterpret_cast<const unsigned long long*>(c->Rcx);
            if (c->Rcx && VirtualQuery(reinterpret_cast<void*>(c->Rcx), &mbi, sizeof(mbi)) == sizeof(mbi) &&
                mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
                const auto vt = *reinterpret_cast<void* const* const*>(c->Rcx);
                MEMORY_BASIC_INFORMATION vmbi{};
                if (vt && VirtualQuery(vt, &vmbi, sizeof(vmbi)) == sizeof(vmbi) && vmbi.State == MEM_COMMIT &&
                    !(vmbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                    char line[512] = {0};
                    size_t used = 0;
                    for (int i = 0; i < 12; ++i) {
                        const auto fn = reinterpret_cast<const unsigned long long*>(vt)[i];
                        used += snprintf(line + used, sizeof(line) - used, "%s0x%llx", i ? " " : "",
                                         static_cast<unsigned long long>(fn));
                        if (used >= sizeof(line) - 32) break;
                    }
                    logf("[xbgtasix]   对象 %p 的 vtable@%p 前 12 项：%s", reinterpret_cast<void*>(c->Rcx),
                         vt, line);
                }
            }
        }
        auto dump = [](const char* tag, unsigned long long addr) {
            if (!addr) return;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == 0) return;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return;
            const auto* b = reinterpret_cast<const unsigned char*>(addr);
            char hex[3 * 96 + 1] = {0};
            char asc[97] = {0};
            for (int i = 0; i < 96; ++i) {
                snprintf(hex + i * 3, 4, "%02X ", b[i]);
                asc[i] = (b[i] >= 32 && b[i] < 127) ? static_cast<char>(b[i]) : '.';
            }
            logf("[xbgtasix]   %s @%p: %s |%s|", tag, reinterpret_cast<void*>(addr), hex, asc);
        };
        // 断言对象所在区域：基址/偏移/状态能区分"新分配的块"与"静态结构"
        if (c->Rsi) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(c->Rsi), &mbi, sizeof(mbi)) != 0) {
                logf("[xbgtasix] 断言对象所在区域 allocBase=%p base=%p size=0x%llX state=0x%lX "
                     "protect=0x%lX | 对象偏移=0x%llX",
                     mbi.AllocationBase, mbi.BaseAddress,
                     static_cast<unsigned long long>(mbi.RegionSize),
                     static_cast<unsigned long>(mbi.State), static_cast<unsigned long>(mbi.Protect),
                     static_cast<unsigned long long>(c->Rsi -
                                                     reinterpret_cast<unsigned long long>(mbi.AllocationBase)));
            }
        }
        dump("rsi", c->Rsi);
        dump("rdi", c->Rdi);

        // 故障指令**自己的**栈帧：有些断言比较的是 [rsp+K] 里的两个值（例如
        // "这个跨度必须落在 2 MB 以内"），寄存器里根本看不到，只有它的栈窗口能回答。
        // 用 ContextRecord->Rsp（故障那一刻的 rsp），不是 VEH 现在的 rsp。
        // 逐 qword 做 VirtualQuery，读到未提交页就停，绝不赌"栈总是可读"。
        if (c->Rsp) {
            char line[768] = {0};
            int used = 0;
            for (int i = 0; i < 20; ++i) {
                const auto addr = c->Rsp + static_cast<unsigned long long>(i) * 8;
                MEMORY_BASIC_INFORMATION m{};
                if (VirtualQuery(reinterpret_cast<const void*>(addr), &m, sizeof(m)) == 0) break;
                if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
                const int n = snprintf(line + used, sizeof(line) - static_cast<size_t>(used),
                                       " +0x%02X=%llx", i * 8,
                                       *reinterpret_cast<const unsigned long long*>(addr));
                if (n <= 0 || used + n >= static_cast<int>(sizeof(line))) break;
                used += n;
            }
            if (used > 0) logf("[xbgtasix] 故障栈帧%s", line);
        }
    }

    // 同时 dump 调用栈（模块+RVA）：断言点本身信息很少，栈才能说明"谁把它逼到这里"。
    // 尤其是崩在游戏内部时，栈上能看出最后一个返回去的是我们的哪个 DLL。
    {
        void* frames[24] = {0};
        const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
        for (USHORT i = 0; i < n; ++i) {
            void* fa = frames[i];
            HMODULE fm = nullptr;
            char fname[256] = "<unknown>";
            unsigned long long frva = reinterpret_cast<unsigned long long>(fa);
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(fa), &fm) &&
                fm) {
                char full[MAX_PATH] = {0};
                GetModuleFileNameA(fm, full, MAX_PATH - 1);
                const char* b = full;
                for (const char* q = full; *q; ++q) {
                    if (*q == '\\' || *q == '/') b = q + 1;
                }
                strncpy(fname, b, sizeof(fname) - 1);
                frva = reinterpret_cast<unsigned long long>(fa) -
                       reinterpret_cast<unsigned long long>(fm);
            }
            logf("[xbgtasix]   #%-2u %s+0x%llX", i, fname, frva);
        }
    }
    if (code == EXCEPTION_BREAKPOINT) {
        logf("[xbgtasix] 这是断点指令：通常是游戏自己的断言失败");
    } else if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
        logf("[xbgtasix] 访问类型=%llu 地址=%p", info->ExceptionRecord->ExceptionInformation[0],
             reinterpret_cast<void*>(info->ExceptionRecord->ExceptionInformation[1]));
    }
    // ---------------------------------------------------------------------
    // 可恢复陷阱：game+0x247AF2D 的"跨度 <= 2 MiB-1"不变量在本构建里结构性恒真
    // （实测 begin=0、end=0x4000000、g=0，无回绕，两项都是游戏自己的立即数）。
    // 这里允许显式跳过它以便观察**下一处**阻塞，但必须：
    //   * 只在环境变量里点名才生效（默认绝不改变游戏行为）
    //   * 大声记录"掩盖了游戏自身的不变量"
    //   * 恢复 rsi（0x247AF35 要用它，现场的 rsi 已被冲成小整数）
    // ---------------------------------------------------------------------
    if (code == EXCEPTION_SINGLE_STEP) {
        // 数据断点命中：Rip 是"写指令的下一条"。
        // 读回 g 的当前值，并把命中点报成 模块+RVA。
        unsigned long long written = 0;
        HMODULE exe_now = GetModuleHandleW(nullptr);
        if (exe_now) {
            std::memcpy(&written,
                        reinterpret_cast<const void*>(
                            reinterpret_cast<unsigned long long>(exe_now) + 0x75E6FF0ULL),
                        sizeof(written));
        }
        logf("[xbgtasix] ★ g 写断点命中！写指令结束于 %s+0x%llX，写后 g=0x%llX", name, rva,
             written);
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    // 定点采集：game+0x2474606 是"SetUnhandledExceptionFilter 之后 int3"的自杀陷阱。
    // 崩前两条调用是 (设备槽 50) 与 (全局 0x1475df048 的槽 132)。
    // 这里把那个全局指向的对象、它的 vtable 归属、以及 vtable[132] 的归属都打出来，
    // 用来判断"槽 132 打到了谁身上"。
    if (code == EXCEPTION_BREAKPOINT && rva == 0x2474606) {
        auto rd = [](unsigned long long a, unsigned long long* out) -> bool {
            MEMORY_BASIC_INFORMATION m{};
            if (!a || !VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m))) return false;
            if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
            std::memcpy(out, reinterpret_cast<const void*>(a), sizeof(*out));
            return true;
        };
        const unsigned long long base = reinterpret_cast<unsigned long long>(addr) - rva;
        unsigned long long obj = 0, vt = 0, fn132 = 0, fn50 = 0;
        const bool ok_obj = rd(base + 0x75df048ULL, &obj);
        const bool ok_vt = ok_obj && rd(obj, &vt);
        const bool ok_fn = ok_vt && rd(vt + 132 * 8, &fn132);
        logf("[xbgtasix]   陷阱采集：全局[game+0x75DF048]=0x%llX（%s） 对象 vtable=0x%llX（%s）",
             obj, ok_obj ? "可读" : "不可读", vt, ok_vt ? "可读" : "不可读");
        if (ok_fn) {
            // 判定 vtable[132] 落进哪个模块
            HMODULE m132 = nullptr;
            char n132[128] = "<未知>";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(fn132), &m132) && m132) {
                char full[MAX_PATH] = {0};
                GetModuleFileNameA(m132, full, MAX_PATH - 1);
                const char* b = full;
                for (const char* q = full; *q; ++q) if (*q == '\\' || *q == '/') b = q + 1;
                std::snprintf(n132, sizeof(n132), "%s+0x%llX", b,
                              fn132 - reinterpret_cast<unsigned long long>(m132));
            }
            logf("[xbgtasix]   vtable[132] = 0x%llX -> %s", fn132, n132);
        }
        unsigned long long dev_vt = 0;
        const bool ok_dev = rd(base + 0x8759d00ULL, &dev_vt);
        logf("[xbgtasix]   设备全局[game+0x8759D00] 的 vtable=0x%llX（%s）", dev_vt,
             ok_dev ? "可读" : "不可读");
        (void)fn50;
    }

    if (code == EXCEPTION_BREAKPOINT && rva == 0x247AF2D) {
        char env[256] = {0};
        const DWORD n = GetEnvironmentVariableA("XBGTASIX_SKIP_GAME_ASSERT", env, sizeof(env));
        if (n > 0 && std::strstr(env, "247AF2D")) {
            logf("[xbgtasix] ⚠ 跳过游戏断言 game+0x247AF2D（XBGTASIX_SKIP_GAME_ASSERT 已点名）");
            logf("[xbgtasix]   这**掩盖了游戏自身的不变量**：跨度 0x4000000 > 0x1FFFFF，"
                 "仅用于探测下一处阻塞");
            logf("[xbgtasix]   陷阱前 rsi=0x%llX rcx=0x%llX -> 用 rcx 恢复 rsi 并跳到 +0x247AF2E",
                 static_cast<unsigned long long>(info->ContextRecord->Rsi),
                 static_cast<unsigned long long>(info->ContextRecord->Rcx));
            // 可选实验：给游戏那块"瞬时块"播种（g_1475E6FF0 = game+0x75E6FF0）。
            // 目的只是测试"释放路径是否只缺一个非空基址"，不是修复：
            // 守卫式里 g 是加项，播种不能让它通过（已用算术证明），只能让跳过守卫后的
            // 释放路径有东西可用。默认关闭，必须显式点名。
            {
                char tb[32] = {0};
                if (GetEnvironmentVariableA("XBGTASIX_TRANSIENT_BLOCK", tb, sizeof(tb)) > 0 &&
                    tb[0] == '1') {
                    const unsigned long long base =
                        reinterpret_cast<unsigned long long>(addr) - rva;
                    auto* g = reinterpret_cast<unsigned long long*>(base + 0x75E6FF0);
                    MEMORY_BASIC_INFORMATION gm{};
                    if (VirtualQuery(g, &gm, sizeof(gm)) && gm.State == MEM_COMMIT &&
                        !(gm.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                        if (*g == 0) {
                            void* blk = VirtualAlloc(nullptr, 2u << 20, MEM_COMMIT | MEM_RESERVE,
                                                     PAGE_READWRITE);
                            *g = reinterpret_cast<unsigned long long>(blk);
                            logf("[xbgtasix] 实验：已为瞬时块播种 g=%p（2 MiB，仅测试释放路径）",
                                 blk);
                        } else {
                            logf("[xbgtasix] 实验：g 已非空（0x%llX），不覆盖",
                                 static_cast<unsigned long long>(*g));
                        }
                    } else {
                        logf("[xbgtasix] 实验：g 所在页不可读，放弃播种");
                    }
                }
            }
            // 反汇编 0x5C8FA70 的 pop 函数可知它在链表里按 (rsi, rdi) 两个键找节点：
            //     mov rax,[rax+0x18] / cmp [rax],rsi / cmp [rax+0x10],rdi
            // 键对不上就会一路走到 null 再解引用（实测崩点 0x5C8FA96）。
            // 现场 rsi 已被冲成小整数，正确的键是 scope id = game+0x56A2A60
            // （0x247AD4F 的 `lea rdx,[game+0x56A2A60]` 就是它）。
            // 用环境变量可以切换恢复策略，便于二分：
            {
                char mode[32] = {0};
                GetEnvironmentVariableA("XBGTASIX_TRAP_RSI", mode, sizeof(mode));
                const unsigned long long base0 =
                    reinterpret_cast<unsigned long long>(addr) - rva;
                if (mode[0] == 'n') {    // ★ 默认：**不改 rsi**（实测这才是对的，见下）
                    logf("[xbgtasix]   陷阱：不修改 rsi（rsi=0x%llX 本就是 pop 需要的键；"
                         "改成 rcx 会打断链表查找并在 0x5C8FA96 崩）",
                         static_cast<unsigned long long>(info->ContextRecord->Rsi));
                } else if (mode[0] == 't') {   // 按游戏 TLS 路径取回（实测与现场 rsi 相同）
                    // 游戏 0x144DE8620 的取法：
                    //   tls_array = gs:0x58
                    //   idx       = *(u32*)0x146E08B2C
                    //   blk       = *(void**)(tls_array + idx*8)
                    //   thread    = *(void**)(blk + 0x410)
                    void* thread_obj = nullptr;
                    const auto tls_array = reinterpret_cast<unsigned long long>(
                        __readgsqword(0x58));
                    const auto idx = *reinterpret_cast<const unsigned int*>(base0 + 0x6E08B2C);
                    if (tls_array && idx < 4096) {
                        const auto blk = *reinterpret_cast<const unsigned long long*>(
                            tls_array + static_cast<unsigned long long>(idx) * 8);
                        if (blk) {
                            thread_obj = *reinterpret_cast<void**>(
                                static_cast<char*>(reinterpret_cast<void*>(blk)) + 0x410);
                        }
                    }
                    if (thread_obj) {
                        info->ContextRecord->Rsi =
                            reinterpret_cast<unsigned long long>(thread_obj);
                        logf("[xbgtasix]   陷阱：已按 TLS 取回线程对象 %p（原来 rsi=0x%llX）",
                             thread_obj,
                             static_cast<unsigned long long>(info->ContextRecord->Rsi));
                    } else {
                        info->ContextRecord->Rsi = info->ContextRecord->Rcx;
                        logf("[xbgtasix]   陷阱：TLS 取回失败，退回 rsi=rcx");
                    }
                } else if (mode[0] == 'i') {    // 用 scope id（错误，仅对照）
                    info->ContextRecord->Rsi = base0 + 0x56A2A60;
                    info->ContextRecord->Rdx = info->ContextRecord->Rcx;
                    logf("[xbgtasix]   陷阱：rsi=scope id(game+0x56A2A60) rdx=rcx");
                } else if (mode[0] == 'n') {    // 不改
                    logf("[xbgtasix]   陷阱：不修改 rsi/rdx（对照）");
                } else if (mode[0] == 'c') {   // 显式要求：rsi=rcx（已知会崩，仅对照）
                    info->ContextRecord->Rsi = info->ContextRecord->Rcx;
                    logf("[xbgtasix]   陷阱：rsi=rcx（对照用，已知会在 0x5C8FA96 崩）");
                }
            }
            info->ContextRecord->Rip = reinterpret_cast<unsigned long long>(addr) - rva + 0x247AF2E;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        logf("[xbgtasix]   （想跨过去看下一处阻塞：设 XBGTASIX_SKIP_GAME_ASSERT=247AF2D）");
    }

    return EXCEPTION_CONTINUE_SEARCH;   // 继续原处理，不改变游戏行为
}

// ---------------------------------------------------------------------------
// 硬件写断点：监视 game+0x75E6FF0（瞬时块基址 g）有没有被写过。
//
// 这是整条瞬时块线索里最后一块未知：静态反汇编说它的唯一写点在同族 thunk 的
// `0x1456A2ACA` 处，而真机上 g 恒为 0。用 x86-64 的 Dr0/Dr7 在**当前线程**上
// 装一个 8 字节写断点，写一旦发生就触发 #DB，我们在 VEH 里记录 Rip（写指令的下一条）
// 和写入的值，从而确认这条路径到底有没有走过。
//
// 只装当前线程（游戏的主线程在建窗口/初始化阶段就是它）；其它线程不覆盖。
// Dr7: L0=1(bit0)、RW0=01(写, bits16-17)、LEN0=11(8 字节, bits18-19) -> 0x000D0001
// ---------------------------------------------------------------------------
inline void install_g_write_watchpoint() {
    char env[16] = {0};
    if (GetEnvironmentVariableA("XBGTASIX_WATCH_G", env, sizeof(env)) == 0 || env[0] != '1') return;
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return;
    const auto target = reinterpret_cast<unsigned long long>(exe) + 0x75E6FF0ULL;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    HANDLE th = GetCurrentThread();
    if (!GetThreadContext(th, &ctx)) {
        loge("[xbgtasix] 写断点：取线程上下文失败 err=%lu", GetLastError());
        return;
    }
    ctx.Dr0 = target;
    ctx.Dr7 = 0x000D0001ULL;      // 8 字节写断点，局部使能 0
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!SetThreadContext(th, &ctx)) {
        loge("[xbgtasix] 写断点：设置失败 err=%lu", GetLastError());
        return;
    }
    logf("[xbgtasix] 已对 game+0x75E6FF0（g）装硬件写断点：地址=0x%llX Dr7=0x%llX", target,
         static_cast<unsigned long long>(ctx.Dr7));
}

// ---------------------------------------------------------------------------
// 用内存 patch 取代"异常里改 Rip"。
//
// 把指定的 int3（0xCC）就地改成 nop（0x90）：检查照常执行、断言不再触发，
// 后续指令一个字节都不偏移，也不走异常路径。
//
// 支持多个地址（逗号分隔），因为这类"内层函数返回 false -> 外层断言"是成对出现的：
//   内层 0x247AF2D（2 MiB 跨度不变量）
//   外层 0x19F4F58（`test al,al / jne ok / int3`，检查内层的返回值）
// 开关：XBGTASIX_PATCH_ASSERT=247AF2D,19F4F58
// ---------------------------------------------------------------------------
inline void patch_game_assert() {
    char env[128] = {0};
    if (GetEnvironmentVariableA("XBGTASIX_PATCH_ASSERT", env, sizeof(env)) == 0) return;
    if (env[0] == '0') return;
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return;
    auto base = reinterpret_cast<unsigned long long>(exe);

    // 逐项解析（逗号/分号/空格分隔）；'1' 单独出现表示用默认列表。
    const char* p = env;
    char token[32] = {0};
    int patched = 0, already = 0, missing = 0;
    auto handle_one = [&](const char* tok) {
        unsigned long long rva = 0;
        if (tok[0] == '1' && tok[1] == '\0') {
            rva = 0x247AF2DULL;   // 默认：内层那条
        } else if (tok[0] == '0' && tok[1] == 'x') {
            rva = std::strtoull(tok, nullptr, 16);
        } else {
            rva = std::strtoull(tok, nullptr, 16);
        }
        if (!rva) return;
        auto* target = reinterpret_cast<unsigned char*>(base + rva);
        DWORD old_protect = 0;
        if (!VirtualProtect(target, 1, PAGE_EXECUTE_READWRITE, &old_protect)) {
            loge("[xbgtasix] patch 断言：0x%llX 处 VirtualProtect 失败 err=%lu", rva,
                 GetLastError());
            return;
        }
        if (*target != 0xCC) {
            DWORD tmp = 0;
            VirtualProtect(target, 1, old_protect, &tmp);
            if (*target == 0x90) { ++already; }
            else {
                ++missing;
                logf("[xbgtasix] patch 断言：0x%llX 处不是 int3（实际 0x%02X），跳过", rva,
                     static_cast<unsigned>(*target));
            }
            return;
        }
        *target = 0x90;
        DWORD tmp = 0;
        VirtualProtect(target, 1, old_protect, &tmp);
        FlushInstructionCache(GetCurrentProcess(), target, 1);
        ++patched;
        logf("[xbgtasix] ★ 已把 game+0x%llX 的 int3 patch 成 nop", rva);
    };
    while (*p) {
        if (*p == ',' || *p == ';' || *p == ' ') {
            if (token[0]) { handle_one(token); token[0] = 0; }
        } else if (static_cast<std::size_t>(p - env) < sizeof(env) - 1) {
            const std::size_t n = std::strlen(token);
            if (n + 1 < sizeof(token)) { token[n] = *p; token[n + 1] = 0; }
        }
        ++p;
    }
    if (token[0]) handle_one(token);
    logf("[xbgtasix] patch 断言汇总：新 patch %d 处，已是 nop %d 处，非 int3 %d 处",
         patched, already, missing);
}

// ---------------------------------------------------------------------------
// 硬件写断点（第二个）：盯游戏线程本地上下文里的那个计数 ctx+0xC04。
//
// 为什么要它：第 4 堵墙（game+0x2237178）的判据是"某个 vector 不能为空"，而那个 vector
// 之所以为空，是因为 `0x14056EB10` 一进门就看 `cmpl $0x0,0xC04(%rcx); jle -> return false`。
// 静态读到这里只能说"这个计数是 0"，说不清"谁该把它加上去"。
// 这里从"猜"切到"看"：谁写 ctx+0xC04、写了多少，一次就看见。
//
// ctx 的取法与游戏完全一致（0x140643CD0 的那三条指令）：
//   TEB+0x58 -> TLS 数组 -> [0]（模块 TLS 块）-> +0x7F0
// 断点装在 Dr1，与既有的 g 断点（Dr0）并存：
//   L1=bit2, RW1=写(bits20-21=01), LEN1=4 字节(bits22-23=11) -> Dr7 |= 0x00D00004
// 开关：XBGTASIX_WATCH_CTX=1
// ---------------------------------------------------------------------------
void* ctx_from_teb() {
    auto* teb = reinterpret_cast<unsigned char*>(NtCurrentTeb());
    if (!teb) return nullptr;
    auto** tls = *reinterpret_cast<void***>(teb + 0x58);
    if (!tls) return nullptr;
    void* block = tls[0];
    if (!block) return nullptr;
    return *reinterpret_cast<void**>(static_cast<unsigned char*>(block) + 0x7F0);
}

// ---------------------------------------------------------------------------
// ExitProcess 钩子：短跑是"游戏自己 exit(3)"，日志里看不到原因。
// 这里把 kernel32!ExitProcess 的前 12 字节改成 `mov rax,imm64; jmp rax`，
// 跳到我们的记录函数：打印调用栈（模块+偏移）后再调原函数。
// ---------------------------------------------------------------------------
typedef void(WINAPI* ExitProcessFn)(UINT);
static ExitProcessFn g_exit_orig = nullptr;

static void WINAPI exit_hook(UINT code) {
    void* frames[24] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    logf("[xbgtasix] ★ ExitProcess(%u) 被调用，调用栈：", code);
    for (USHORT i = 0; i < n && i < 8; ++i) {
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(frames[i]);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(frames[i]), &mod) && mod) {
            rva -= reinterpret_cast<unsigned long long>(mod);
        }
        wchar_t wpath[MAX_PATH] = {0};
        const char* base = "?";
        char ansi[MAX_PATH] = {0};
        if (mod && GetModuleFileNameW(mod, wpath, MAX_PATH)) {
            const wchar_t* slash = wcsrchr(wpath, L'\\');
            if (WideCharToMultiByte(CP_UTF8, 0, slash ? slash + 1 : wpath, -1, ansi, MAX_PATH,
                                    nullptr, nullptr) > 0) {
                base = ansi;
            }
        }
        logf("[xbgtasix]   exit#%u %s+0x%llX", i, base, rva);
    }
    if (g_exit_orig) g_exit_orig(code);
}

static void install_exit_hook() {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) return;
    auto* target = reinterpret_cast<unsigned char*>(GetProcAddress(k32, "ExitProcess"));
    if (!target) return;
    DWORD old = 0;
    if (!VirtualProtect(target, 12, PAGE_EXECUTE_READWRITE, &old)) return;
    static unsigned char saved[12] = {};
    std::memcpy(saved, target, 12);
    // ⚠ 必须做 trampoline：直接把 g_exit_orig 指向被打过补丁的入口 = 无限递归
    // （实测表现为 877 次 ExitProcess、栈里全是 XCRDAPI+0xB21F，进程以 0x7C 退出）。
    {
        auto* tramp = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!tramp) return;
        std::memcpy(tramp, saved, 12);                 // 原 12 字节
        tramp[12] = 0x48;                              // mov rax, imm64
        tramp[13] = 0xB8;
        const auto back = reinterpret_cast<unsigned long long>(target + 12);
        std::memcpy(tramp + 14, &back, 8);
        tramp[22] = 0xFF;                              // jmp rax
        tramp[23] = 0xE0;
        FlushInstructionCache(GetCurrentProcess(), tramp, 32);
        g_exit_orig = reinterpret_cast<ExitProcessFn>(tramp);
    }
    unsigned char patch[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
    const auto addr = reinterpret_cast<unsigned long long>(&exit_hook);
    std::memcpy(patch + 2, &addr, 8);
    std::memcpy(target, patch, 12);
    VirtualProtect(target, 12, old, &old);
    logf("[xbgtasix] 已挂 ExitProcess 钩子（记录 exit 调用栈）");
}

void install_ctx_write_watchpoint() {
    char env[8] = {0};
    if (GetEnvironmentVariableA("XBGTASIX_WATCH_CTX", env, sizeof(env)) == 0 || env[0] != '1') return;
    void* ctx = ctx_from_teb();
    if (!ctx) {
        logf("[xbgtasix] ctx 写断点：TLS +0x7F0 还是空的，这一轮先不装（说明还没到那一步）");
        return;
    }
    const auto target = reinterpret_cast<unsigned long long>(ctx) + 0xC04ULL;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    HANDLE th = GetCurrentThread();
    if (!GetThreadContext(th, &c)) {
        loge("[xbgtasix] ctx 写断点：取线程上下文失败 err=%lu", GetLastError());
        return;
    }
    if (c.Dr1 == target && (c.Dr7 & 0x4)) return;   // 已经装在同一地址上了
    c.Dr1 = target;
    c.Dr7 |= 0x00D00004ULL;
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!SetThreadContext(th, &c)) {
        loge("[xbgtasix] ctx 写断点：设置失败 err=%lu", GetLastError());
        return;
    }
    logf("[xbgtasix] 已对 ctx+0xC04 装硬件写断点：ctx=0x%llX 目标=0x%llX Dr7=0x%llX 当前值=%d",
         reinterpret_cast<unsigned long long>(ctx), target,
         static_cast<unsigned long long>(c.Dr7),
         *reinterpret_cast<volatile int*>(reinterpret_cast<unsigned char*>(ctx) + 0xC04));
}

// ---------------------------------------------------------------------------
// 执行断点（Dr2/Dr3）：把"某个 RVA 被走到时的寄存器/缓冲区"打出来。
//
// 起因：第 4 堵墙那条 gate 里，唯一看不见的就是"它到底在找哪个路径" ——
// 拼路径的调用是 `call 0x14128BB70(dst, 0x100, …)`，之后 `rbx` 一直是这块栈缓冲。
// 于是在**调用之后那条指令**上下执行断点，命中时把 rbx 当 C 字符串打出来，
// 比反汇编去猜快得多，也不用改游戏的一个字节（硬件断点）。
//
// 开关：XBGTASIX_TRACE_AT=<rva 十六进制>,<rva>   （最多两个，对应 Dr2/Dr3）
//   Dr2 命中（Dr6 bit2）→ 打 rbx 指向的字符串
//   Dr3 命中（Dr6 bit3）→ 打 rdi 指向的字符串
// 用法实例（第 4 堵墙）：
//   XBGTASIX_TRACE_AT=56EB96,56EC0A
//   56EB96 = 0x14056EB91 `call 0x14128BB70` 的**下一条**（拼完路径之后）
//   56EC0A = `cmpb $0x24,(%rdi)`（'$' 特判那一条，看它走没走到）
// ---------------------------------------------------------------------------
void log_cstring_at(const char* what, const void* p) {
    if (!p) {
        logf("[xbgtasix] 执行断点：%s 是空指针", what);
        return;
    }
    char out[256];
    int n = 0;
    const auto* b = static_cast<const unsigned char*>(p);
    for (; n < static_cast<int>(sizeof(out)) - 1 && n < 512; ++n) {
        const unsigned char ch = b[n];
        if (ch == 0) break;
        out[n] = (ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '?';
    }
    out[n] = 0;
    if (n == 0) {
        logf("[xbgtasix] 执行断点：%s -> 空字符串（前 8 字节 %02X %02X %02X %02X %02X %02X %02X %02X）",
             what, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        return;
    }
    logf("[xbgtasix] 执行断点：%s -> \"%s\"（长度 %d）", what, out, n);
}

void install_trace_breakpoints() {
    char env[64] = {0};
    if (GetEnvironmentVariableA("XBGTASIX_TRACE_AT", env, sizeof(env)) == 0) return;
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return;
    const auto base = reinterpret_cast<unsigned long long>(exe);
    unsigned long long rvas[2] = {0, 0};
    int idx = 0;
    const char* p = env;
    char tok[24] = {0};
    int tn = 0;
    for (;; ++p) {
        const char c = *p;
        if (c == ',' || c == ';' || c == 0) {
            if (tn > 0 && idx < 2) {
                tok[tn] = 0;
                rvas[idx++] = std::strtoull(tok, nullptr, 16);
            }
            tn = 0;
            if (c == 0) break;
            continue;
        }
        if (tn + 1 < static_cast<int>(sizeof(tok))) tok[tn++] = c;
    }
    if (!rvas[0] && !rvas[1]) return;

    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    HANDLE th = GetCurrentThread();
    if (!GetThreadContext(th, &c)) {
        logf("[xbgtasix] 执行断点：取线程上下文失败 err=%lu", GetLastError());
        return;
    }
    unsigned long long seen[4] = {c.Dr0, c.Dr1, c.Dr2, c.Dr3};
    unsigned long long want[2] = {rvas[0] ? base + rvas[0] : 0, rvas[1] ? base + rvas[1] : 0};
    bool same = true;
    if (want[0]) {
        if (c.Dr2 == want[0] && (c.Dr7 & 0x10)) { /* 已装 */ } else same = false;
    }
    if (want[1]) {
        if (c.Dr3 == want[1] && (c.Dr7 & 0x40)) { /* 已装 */ } else same = false;
    }
    (void)seen;
    if (same) return;
    if (want[0]) { c.Dr2 = want[0]; c.Dr7 |= 0x10; }   // L2=bit4, RW/LEN=00 → 1 字节执行断点
    if (want[1]) { c.Dr3 = want[1]; c.Dr7 |= 0x40; }   // L3=bit6
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!SetThreadContext(th, &c)) {
        logf("[xbgtasix] 执行断点：设置失败 err=%lu", GetLastError());
        return;
    }
    logf("[xbgtasix] 已装执行断点：Dr2=game+0x%llX Dr3=game+0x%llX Dr7=0x%llX", rvas[0], rvas[1],
         static_cast<unsigned long long>(c.Dr7));
}

// ---------------------------------------------------------------------------
// 一次性 int3 探针（因为本机 wine 不投递硬件执行断点的 #DB，实测 Dr2/Dr3 装上了却零命中）：
// 把游戏某条指令的首字节改成 0xCC，命中时打出 rbx/rdi 指向的字符串，**然后还原该字节**、
// 把 Rip 拨回指令开头继续跑。只抓第一次，够看清"它在找什么"就行。
// 只改内存，不碰游戏文件（与 patch_game_assert 同一套做法）。
//
// 开关：XBGTASIX_INT3_AT=<rva>,<rva>
//   第一个命中打 rbx，第二个命中打 rdi（与执行断点的约定一致，方便同一条命令换着用）。
// ---------------------------------------------------------------------------
unsigned long long g_int3_addr[2] = {0, 0};
unsigned char g_int3_orig[2] = {0, 0};
bool g_int3_done[2] = {false, false};

void install_int3_probes() {
    char env[64] = {0};
    if (GetEnvironmentVariableA("XBGTASIX_INT3_AT", env, sizeof(env)) == 0) return;
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return;
    const auto base = reinterpret_cast<unsigned long long>(exe);
    unsigned long long rvas[2] = {0, 0};
    int idx = 0;
    const char* p = env;
    char tok[24] = {0};
    int tn = 0;
    for (;; ++p) {
        const char c = *p;
        if (c == ',' || c == ';' || c == 0) {
            if (tn > 0 && idx < 2) { tok[tn] = 0; rvas[idx++] = std::strtoull(tok, nullptr, 16); }
            tn = 0;
            if (c == 0) break;
            continue;
        }
        if (tn + 1 < static_cast<int>(sizeof(tok))) tok[tn++] = c;
    }
    int armed = 0;
    for (int i = 0; i < 2; ++i) {
        if (!rvas[i]) continue;
        if (g_int3_addr[i]) continue;                 // 已装
        auto* target = reinterpret_cast<unsigned char*>(base + rvas[i]);
        DWORD oldp = 0;
        if (!VirtualProtect(target, 1, PAGE_EXECUTE_READWRITE, &oldp)) {
            logf("[xbgtasix] int3 探针：game+0x%llX VirtualProtect 失败 err=%lu", rvas[i],
                 GetLastError());
            continue;
        }
        g_int3_orig[i] = *target;
        *target = 0xCC;
        DWORD tmp = 0;
        VirtualProtect(target, 1, oldp, &tmp);
        FlushInstructionCache(GetCurrentProcess(), target, 1);
        g_int3_addr[i] = base + rvas[i];
        ++armed;
        logf("[xbgtasix] 已装 int3 探针 %d：game+0x%llX（原字节 0x%02X）", i, rvas[i],
             g_int3_orig[i]);
    }
    if (armed) logf("[xbgtasix] int3 探针汇总：新装 %d 个", armed);
}

// ---------------------------------------------------------------------------
// AMD 专用指令 CLZERO 的仿真（0x0F 0x01 0xFC = CLZERO RAX）
//
// 为什么必须有：标题是给 Xbox（Zen）编译的，里面的"清一条 cache line"用的是
// **AMD 独有的 CLZERO**。本机是 Intel，执行到就 #UD -> 0xC000001D。
// 实测现场：崩溃点 game+0x4E8AA70，前后是
//     1428eaa73  add $0x40,%rax
//     1428eaa77  cmp %r10,%rax
//     1428eaa7a  jb  0x1428eaa70     ← 循环体只有这一条 3 字节指令
// 语义就是"把 [RAX & ~63] 起的 64 字节清零"，按这个仿真即可（不改游戏代码）。
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// 空调用仿真：`call` 的目标是 0 时，等价于"这个方法返回 0(S_OK)"。
//
// 为什么要它：主机对象（例如 ID3D12CommandAllocator，桌面 vtable 只有 9 项）被游戏
// 按**主机布局**访问槽 9 时，读到的是 0，于是 RIP 变 0、进程 0xC0000005。
// 给对象包代理是更"正确"的做法，但实测会破坏 vkd3d 的类型假设（分配器交回
// CreateCommandList/Reset 时死得更早）。所以这里退一步：不动对象布局，
// 只把这**一次调用**当作成功返回，让游戏自己继续走，看下一堵墙。
//
// 判据严格三连：异常码是 AV、访问类型是"执行"(8)、故障地址是 0，且 RIP 也为 0。
// 任何一条不满足就不接管（绝不掩盖别的崩溃）。
// ---------------------------------------------------------------------------
static LONG WINAPI on_null_call(PEXCEPTION_POINTERS info) {
    auto* rec = info->ExceptionRecord;
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    if (rec->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    if (rec->ExceptionInformation[0] != 8 || rec->ExceptionInformation[1] != 0)
        return EXCEPTION_CONTINUE_SEARCH;
    auto* ctx = info->ContextRecord;
    if (ctx->Rip != 0) return EXCEPTION_CONTINUE_SEARCH;

    const auto* sp = reinterpret_cast<const ULONG_PTR*>(ctx->Rsp);
    MEMORY_BASIC_INFORMATION mbi{};
    if (!sp || VirtualQuery(sp, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    const ULONG_PTR ret = *sp;          // call 压进去的返回地址
    if (!ret) return EXCEPTION_CONTINUE_SEARCH;

    static unsigned seen = 0;
    if (seen++ < 16) {
        HMODULE mod = nullptr;
        unsigned long long rva = ret;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(ret), &mod) && mod) {
            rva = ret - reinterpret_cast<ULONG_PTR>(mod);
        }
        logf("[xbgtasix] 空调用仿真：目标=0 调用方=+0x%llX 对象Rcx=%p Rdx=%p -> 当作返回 S_OK(0)",
             rva, reinterpret_cast<void*>(ctx->Rcx), reinterpret_cast<void*>(ctx->Rdx));

        // 到底是"哪个对象的哪个槽是空的"——这是判断该补哪个接口的唯一线索。
        // 只读：先确认 [rcx] 与 vtable 各条目所在页可读，再逐条解析归属模块；
        // 解析不出模块就写裸地址，绝不写内存。
        auto readable_qword = [](ULONG_PTR p, ULONG_PTR* out) -> bool {
            MEMORY_BASIC_INFORMATION m{};
            if (!p || VirtualQuery(reinterpret_cast<void*>(p), &m, sizeof(m)) != sizeof(m)) return false;
            if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
            const auto region_end = reinterpret_cast<ULONG_PTR>(m.BaseAddress) + m.RegionSize;
            if (p + sizeof(ULONG_PTR) > region_end) return false;
            *out = *reinterpret_cast<const ULONG_PTR*>(p);
            return true;
        };
        auto where = [](ULONG_PTR addr, char* buf, size_t cap) {
            HMODULE m = nullptr;
            if (addr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           reinterpret_cast<LPCWSTR>(addr), &m) && m) {
                char name[MAX_PATH] = {0};
                GetModuleFileNameA(m, name, MAX_PATH);
                const char* base = name;
                for (const char* p = name; *p; ++p) {
                    if (*p == '\\' || *p == '/') base = p + 1;
                }
                std::snprintf(buf, cap, "%s+0x%llX", base,
                              static_cast<unsigned long long>(addr - reinterpret_cast<ULONG_PTR>(m)));
                return;
            }
            std::snprintf(buf, cap, "%p", reinterpret_cast<void*>(addr));
        };
        ULONG_PTR vptr = 0;
        if (readable_qword(ctx->Rcx, &vptr)) {
            char v[128];
            where(vptr, v, sizeof(v));
            logf("[xbgtasix]   ↑ 对象 vtable=%s", v);
            for (int i = 0; i < 16; ++i) {
                ULONG_PTR fn = 0;
                if (!readable_qword(vptr + static_cast<ULONG_PTR>(i) * 8, &fn)) break;
                if (!fn) {
                    logf("[xbgtasix]     vtable[%d] = 0  <-- 空槽", i);
                    continue;
                }
                char w[128];
                where(fn, w, sizeof(w));
                logf("[xbgtasix]     vtable[%d] = %s", i, w);
            }
        } else {
            logf("[xbgtasix]   ↑ 对象 %p 不可读，无法解析 vtable",
                 reinterpret_cast<void*>(ctx->Rcx));
        }
    }

    ctx->Rip = ret;      // 直接"返回"到调用之后
    ctx->Rsp += 8;       // 弹出返回地址
    ctx->Rax = 0;        // 返回值 = S_OK
    return EXCEPTION_CONTINUE_EXECUTION;
}

struct MonitoredWord {
    volatile ULONG64* address;
    ULONG64 value;
};

static bool emulate_monitor_wait(CONTEXT* ctx, unsigned char opcode) {
    // The title uses MONITORX/MWAITX to wait for an aligned fence value and
    // rechecks it on every wake. A bounded host wait also permits spurious
    // wakes if a writer does not call RtlWakeAddressAll.
    static thread_local MonitoredWord monitor{};
    if (opcode == 0xFA) {  // MONITORX
        const auto address = static_cast<ULONG_PTR>(ctx->Rax);
        if (!address || address % alignof(ULONG64) || static_cast<DWORD>(ctx->Rcx) ||
            static_cast<DWORD>(ctx->Rdx) || IsBadReadPtr(reinterpret_cast<void*>(address), sizeof(ULONG64))) {
            monitor = {};
            return false;
        }
        monitor.address = reinterpret_cast<volatile ULONG64*>(address);
        monitor.value = *monitor.address;
        return true;
    }

    if (opcode != 0xFB || !monitor.address ||
        (static_cast<DWORD>(ctx->Rcx) & ~DWORD{2}) != 0 || static_cast<DWORD>(ctx->Rax)) return false;

    using Wait = NTSTATUS (NTAPI*)(volatile void*, const void*, SIZE_T, const LARGE_INTEGER*);
    static const auto wait = reinterpret_cast<Wait>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlWaitOnAddress"));
    LARGE_INTEGER slice{};
    slice.QuadPart = -10000;  // Relative 1 ms upper-bound request, in 100 ns units.
    if (wait) wait(monitor.address, &monitor.value, sizeof(ULONG64), &slice);
    else Sleep(1);
    monitor = {};
    return true;
}

static LONG WINAPI on_illegal_instruction(PEXCEPTION_POINTERS info) {
    if (info->ExceptionRecord->ExceptionCode != (DWORD)0xC000001DL) return EXCEPTION_CONTINUE_SEARCH;
    auto* ctx = info->ContextRecord;
    const auto* rip = reinterpret_cast<const unsigned char*>(ctx->Rip);
    if (!rip || IsBadReadPtr(rip, 3)) return EXCEPTION_CONTINUE_SEARCH;
    if (rip[0] != 0x0F || rip[1] != 0x01) return EXCEPTION_CONTINUE_SEARCH;
    if (rip[2] != 0xFC) {
        if (!emulate_monitor_wait(ctx, rip[2])) return EXCEPTION_CONTINUE_SEARCH;
        ctx->Rip += 3;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    // CLZERO rax：清零 [rax & ~0x3F] 的 64 字节
    auto* line = reinterpret_cast<unsigned char*>(static_cast<uintptr_t>(ctx->Rax) & ~uintptr_t(0x3F));
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(line, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT &&
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
        std::memset(line, 0, 0x40);
        static unsigned n = 0;
        if (n++ < 8) {
            logf("[xbgtasix] 仿真 CLZERO（AMD 专用）于 %p：清零 %p 起 64 字节", rip, line);
        }
        ctx->Rip += 3;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    logf("[xbgtasix] CLZERO 仿真失败：目标 %p 不可写（%s）", line, "跳过会破坏语义");
    return EXCEPTION_CONTINUE_SEARCH;
}

void maybe_install_veh() {
    static bool done = false;
    if (done) return;
    done = true;
    char buf[8] = {0};
    if (GetEnvironmentVariableA("XBGTASIX_VEH", buf, sizeof(buf)) == 0 || buf[0] != '1') return;
    AddVectoredExceptionHandler(1, on_null_call);           // 空调用 -> 当成功返回
    AddVectoredExceptionHandler(1, on_illegal_instruction);  // CLZERO 等主机指令仿真
    // 诊断钩子：默认关闭。实测挂上之后运行会在 `<unknown>+0x820008` 崩（0xC0000005），
    // 怀疑 ExitProcess 被打 12 字节补丁影响了别的路径（或补丁期间其它线程正执行它）。
    // 需要看 exit 栈时：XBGTASIX_EXIT_HOOK=1
    {
        char b[8] = {0};
        if (GetEnvironmentVariableA("XBGTASIX_EXIT_HOOK", b, sizeof(b)) > 0 && b[0] == '1') {
            install_exit_hook();
        }
    }
    AddVectoredExceptionHandler(1, on_fatal);
    logf("[xbgtasix] 已安装异常钩子（XBGTASIX_VEH=1）");
    install_g_write_watchpoint();
    install_ctx_write_watchpoint();
    patch_game_assert();
}

void unimpl(const char* api) {
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (!g_seen.insert(api).second) {
            // 只报第一次，避免日志被刷爆
            if (unimpl_mode() == UnimplMode::Log) return;
        }
    }
    logf("[xbgtasix] UNIMPLEMENTED: %s", api);
    if (unimpl_mode_cached() == UnimplMode::Stop) {
        // 退出前先留下"谁调的"：只有 API 名对定位没帮助，栈比名字有用得多。
        void* frames[24] = {0};
        const USHORT n = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
        log_main_module_base();   // 先给基址，再把每帧换算成 模块+0xRVA
        for (USHORT i = 0; i < n; ++i) {
            log_frame(i, frames[i]);   // 逐帧 logf；解析失败走 <unknown> 兜底，不中断
        }
        logf("[xbgtasix] stop (set XBGTASIX_UNIMPL=log to continue)");
        // ExitProcess 会等所有 DLL 的 DllMain(detach)：若我们此刻正持有 loader lock，
        // 就会互等死锁。TerminateProcess 跳过这些回调，适合"诊断性退出"。
        if (GetModuleHandleA("ntdll.dll")) {
            using PFN = VOID(WINAPI*)(HANDLE, UINT);
            auto fn = reinterpret_cast<PFN>(
                GetProcAddress(GetModuleHandleA("kernel32.dll"), "TerminateProcess"));
            if (fn) fn(GetCurrentProcess(), 70);
        }
        ExitProcess(70);
    }
}

void set_game_root(const char* path) {
    maybe_install_veh();
    std::lock_guard<std::mutex> lock(g_mu);
    strncpy(g_root, path ? path : "", MAX_PATH - 1);
}

const char* game_root() { return g_root; }

}  // namespace xbgtasix
