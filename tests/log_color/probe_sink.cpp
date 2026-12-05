// SPDX-License-Identifier: GPL-3.0-or-later
// probe_sink.exe —— 探针：进程里 Windows 标准句柄是 NULL 时，有没有别的路把字节写到宿主终端。
//
// 背景（实测）：Proton 的 wine-11.0 起 GUI 子系统进程时 GetStdHandle(STD_ERROR)=NULL，
// 于是 msvcrt 的 stderr 是 _NO_CONSOLE_FILENO(-2)，logf 的 stderr 写全部 EBADF 失败，
// 终端上一条 shim 日志都没有。本探针按"哪条路真能把字节送到 pty"逐条验证：
//
//   zfd      CreateFileA("Z:\\proc\\self\\fd\\2") 重新打开宿主 fd 2（Wine + Z: -> /）
//   attach   AttachConsole(ATTACH_PARENT_PROCESS) / AllocConsole -> CONOUT$
//   free     GetStdHandle / FreeConsole 之后的状态（对照组）
//
// 每条路径写一个 MARK-xxx 到候选句柄；能不能在 pty 捕获里看到，就是判定。
// 结论同时写进 report 文件（不依赖 stderr）。

#include <windows.h>
#include <io.h>
#include <cstdio>
#include <cstring>

namespace {

FILE* g_report = nullptr;

void rep(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_report) {
        fputs(buf, g_report);
        fputc('\n', g_report);
        fflush(g_report);
    }
}

void rep_sink(const char* tag, HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) {
        rep("%s: handle invalid", tag);
        return;
    }
    const char* line = nullptr;
    if (!strcmp(tag, "zfd")) line = "MARK-ZFD\r\n";
    else if (!strcmp(tag, "attach")) line = "MARK-ATTACH\r\n";
    else if (!strcmp(tag, "alloc")) line = "MARK-ALLOC\r\n";
    else line = "MARK-?\r\n";
    DWORD wrote = 0;
    SetLastError(0);
    const BOOL ok = WriteFile(h, line, static_cast<DWORD>(strlen(line)), &wrote, nullptr);
    rep("%s: WriteFile ok=%d wrote=%lu err=%lu", tag, static_cast<int>(ok),
        static_cast<unsigned long>(wrote), static_cast<unsigned long>(GetLastError()));
    // 颜色 + 中文一起过一遍：这条路过的是 conhost（会重编码/解释 ANSI）还是裸 pty（原样直通），
    // 从捕获里的字节形态一看就知道。[31m 有没被吃掉、UTF-8 有没有被二次编码。
    DWORD w2 = 0;
    const char* cn = "[xbgtasix] CN-失败 \033[31mESC-RED\033[0m tail\r\n";
    rep("%s: cn WriteFile ok=%d", tag,
        static_cast<int>(WriteFile(h, cn, static_cast<DWORD>(strlen(cn)), &w2, nullptr)));
}

}  // namespace

int main(int argc, char** argv) {
    const char* mode = (argc > 1) ? argv[1] : "free";

    g_report = fopen("probe_sink_report.txt", "a");

    const HANDLE h_err = GetStdHandle(STD_ERROR_HANDLE);
    rep("== mode=%s pid=%lu GetStdHandle(STD_ERROR)=%p fileno=%d isatty=%d", mode,
        static_cast<unsigned long>(GetCurrentProcessId()), reinterpret_cast<void*>(h_err),
        _fileno(stderr), _isatty(_fileno(stderr)));

    if (!strcmp(mode, "zfd")) {
        // Wine 的 Z: 默认映射到宿主根目录；/proc/self/fd/2 是宿主侧的 fd 2（pty 从设备）。
        // CreateFile 会跟着符号链接打开那个字符设备，等于"把 fd 2 重新拿回来"。
        SetLastError(0);
        HANDLE h = CreateFileA("Z:\\proc\\self\\fd\\2", GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                               nullptr);
        rep("zfd: CreateFile err=%lu handle=%p", static_cast<unsigned long>(GetLastError()),
            reinterpret_cast<void*>(h));
        rep_sink("zfd", h);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    } else if (!strcmp(mode, "attach")) {
        SetLastError(0);
        const BOOL a = AttachConsole(ATTACH_PARENT_PROCESS);
        rep("attach: AttachConsole(ATTACH_PARENT_PROCESS)=%d err=%lu", static_cast<int>(a),
            static_cast<unsigned long>(GetLastError()));
        if (a) rep_sink("attach", GetStdHandle(STD_ERROR_HANDLE));
        SetLastError(0);
        const BOOL c = AllocConsole();
        rep("attach: AllocConsole=%d err=%lu", static_cast<int>(c),
            static_cast<unsigned long>(GetLastError()));
        if (c) {
            SetLastError(0);
            HANDLE h = CreateFileA("CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
            rep("attach: CreateFile(CONOUT$) err=%lu handle=%p",
                static_cast<unsigned long>(GetLastError()), reinterpret_cast<void*>(h));
            rep_sink("alloc", h);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
    } else {
        SetLastError(0);
        const BOOL f = FreeConsole();
        rep("free: FreeConsole=%d err=%lu", static_cast<int>(f),
            static_cast<unsigned long>(GetLastError()));
        rep("free: after FreeConsole GetStdHandle=%p",
            reinterpret_cast<void*>(GetStdHandle(STD_ERROR_HANDLE)));
    }

    if (g_report) fclose(g_report);
    return 0;
}
