// SPDX-License-Identifier: GPL-3.0-or-later
// probe_tty.exe —— 探针：在真实 wine 环境里打印"stderr 到底是不是终端"的硬证据。
//
// 为什么要这个探针：着色判据里有 _isatty(_fileno(stderr)) 和 GetConsoleMode 两层，
// 光看源码猜不出 GUI 子系统进程 / console 子系统进程在这两项上的实际返回值。
// 本探针把两项都打出来，并直接调用真实的 xbgtasix::logf()，用有没有 ESC 说话。
//
// 编译（同一份源码两个子系统版本，模拟 game_scarlett_master.exe 的 GUI 子系统）：
//   g++ -mconsole ... probe_tty.cpp ../src/trace.cpp -o probe_tty_console.exe
//   g++ -mwindows ... probe_tty.cpp ../src/trace.cpp -o probe_tty_gui.exe
//
// 输出：全部写 stderr，一眼可 diff。最后一行固定 "PROBE_END"。

#include <windows.h>
#include <io.h>
#include <cstdio>
#include <cstring>

#include "xbgtasix/trace.h"

namespace {

const char* env_or_none(const char* name, char* buf, size_t n) {
    DWORD got = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(n));
    if (got == 0) {
        const DWORD err = GetLastError();
        if (err == ERROR_ENVVAR_NOT_FOUND) return "<unset>";
        return "<empty-or-error>";
    }
    if (got >= n) return "<too-long>";
    return buf;
}

// PE 头里的子系统：2 = GUI，3 = console。这是"wine 给不给这个进程分配 console"的源头。
WORD pe_subsystem() {
    HMODULE mod = GetModuleHandleW(nullptr);
    if (!mod) return 0;
    const auto* base = reinterpret_cast<const unsigned char*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return nt->OptionalHeader.Subsystem;
}

}  // namespace

int main() {
    const char* wine_ver = "<no wine_get_version>";
    if (HMODULE nt = GetModuleHandleA("ntdll.dll")) {
        using wine_get_version_t = const char*(CDECL*)();
        if (auto fn = reinterpret_cast<wine_get_version_t>(
                reinterpret_cast<void*>(GetProcAddress(nt, "wine_get_version")))) {
            if (const char* v = fn()) wine_ver = v;
        }
    }

    const int fd2 = _fileno(stderr);
    const int isatty2 = _isatty(fd2);
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    const DWORD ftype = GetFileType(h);
    DWORD mode = 0;
    SetLastError(0);
    const BOOL gcm = GetConsoleMode(h, &mode);
    const DWORD gcm_err = GetLastError();
    const HWND cw = GetConsoleWindow();

    fprintf(stderr, "PROBE subsystem=%u (2=GUI 3=CONSOLE) wine=%s\n",
            static_cast<unsigned>(pe_subsystem()), wine_ver);
    fprintf(stderr, "PROBE fileno(stderr)=%d _isatty=%d\n", fd2, isatty2);
    fprintf(stderr, "PROBE GetStdHandle(STD_ERROR)=%p GetFileType=0x%lx (1=DISK 2=CHAR 3=PIPE)\n",
            reinterpret_cast<void*>(h), static_cast<unsigned long>(ftype));
    fprintf(stderr, "PROBE GetConsoleMode ok=%d err=%lu mode=0x%lx GetConsoleWindow=%p\n",
            static_cast<int>(gcm), static_cast<unsigned long>(gcm_err),
            static_cast<unsigned long>(mode), reinterpret_cast<void*>(cw));
    // 四个变量各自一块缓冲：共用一个 buf 时 fprintf 的实参求值顺序会把它们串成同一个值。
    char e_term[128], e_no[128], e_force[128], e_xno[128];
    const char* v_term = env_or_none("TERM", e_term, sizeof(e_term));
    const char* v_no = env_or_none("NO_COLOR", e_no, sizeof(e_no));
    const char* v_force = env_or_none("CLICOLOR_FORCE", e_force, sizeof(e_force));
    const char* v_xno = env_or_none("XBGTASIX_NO_COLOR", e_xno, sizeof(e_xno));
    fprintf(stderr, "PROBE TERM=%s NO_COLOR=%s CLICOLOR_FORCE=%s XBGTASIX_NO_COLOR=%s\n",
            v_term, v_no, v_force, v_xno);
    // 裸 ESC：终端能不能解释跟 logf 无关，先把"字节到没到终端"这条链路证掉。
    fprintf(stderr, "PROBE raw-esc=\033[35mMAGENTA\033[0m\n");

    // 真实代码路径：这两行的上色与否就是使用者看到的全部差别。
    fprintf(stderr, "PROBE call-logf-begin\n");
    xbgtasix::logf("[xbgtasix] PROBE 失败 这一行应当变红");
    xbgtasix::logf("[xbgtasix] PROBE 普通行（不该有颜色）");
    fprintf(stderr, "PROBE call-logf-end\n");
    fflush(stderr);
    fprintf(stderr, "PROBE_END\n");
    fflush(stderr);
    return 0;
}
