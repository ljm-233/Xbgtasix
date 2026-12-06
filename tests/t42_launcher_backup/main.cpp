// SPDX-License-Identifier: GPL-3.0-or-later
// t42_launcher_backup — xbgtasix.exe 的备份 / 还原决策（黑盒）
//
// 为什么要有它：run 覆盖游戏目录里的同名 DLL 之前必须备份，否则一次坏构建会永久改坏包。
// 而"备份"这件事有过两个历史事故：
//   1) 目标位置本来就是我们自己的产物（按 HANDOFF 用 bash cp 手工部署过、上一次被 kill -9、
//      另一条路径部署过），旧实现把它存成 *.xbgtasix-backup —— **真正的原版从此消失**；
//   2) 此后的 restore 把那个 shim 搬回原位，还打印"原件已回到原位"——报告和事实相反。
// 本仓库的 GTA6.Xbox.v1.0.2.1-CYBERLEEK 就是这么丢了 8 个原件。
//
// 现在的实现（tools/dll_deploy.sh + src/host/main.cpp 同一份状态机）改成：
//   <包>/.xbgtasix-deploy/{state.json,originals/<name>}，判"是不是原件"用构建标记，
//   跑完自动还原，失败保留备份并返回非 0。
//
// 断言（黑盒，不链接 shim；全部文件在 build/launcher_backup_test 下）：
//   A. 干净包：部署期间 state=deployed、8 个原件都进了 originals/、包内换成我们的 shim；
//      run 结束后**自动还原**、备份目录与包锁都消失
//   B. 目标是我们自己的产物且没有原件记录 -> **拒绝部署**（fail-closed），一个字节都不动
//   C. 同上但加 --force-run -> 继续部署；那两个位置记 had_original=false，还原时删除
//   D. 历史遗留的 *.xbgtasix-backup（带标记）-> 只报告"原件已丢失"，不导入、不改动
//   E. 原件副本缺失/内容对不上 -> restore 返回非 0、state=restore_failed、不谎报"已还原"
//   F. 旧格式兜底路径：带标记的备份 -> 明说"原件已丢失"
//
// 用法：t42_launcher_backup.exe <xbgtasix.exe 路径>（缺省 .\xbgtasix.exe）
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

int g_checks = 0;
int g_fail = 0;

void ok(bool cond, const char* what) {
    ++g_checks;
    if (!cond) ++g_fail;
    printf(cond ? "[ok]   %s\n" : "[FAIL] %s\n", what);
}

std::string read_all(const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return {};
    std::string s;
    char buf[4096];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

bool write_all(const std::string& p, const std::string& s) {
    FILE* f = fopen(p.c_str(), "wb");
    if (!f) return false;
    const bool ok_w = fwrite(s.data(), 1, s.size(), f) == s.size();
    fclose(f);
    return ok_w;
}

bool exists(const std::string& p) {
    return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool is_dir(const std::string& p) {
    const DWORD a = GetFileAttributesA(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool has(const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; }

// 取报告里 "<prefix>=<值>" 那一行的值；没有就返回空串
std::string value_of(const std::string& text, const std::string& prefix) {
    const std::string key = prefix + "=";
    size_t p = 0;
    while ((p = text.find(key, p)) != std::string::npos) {
        const bool line_start = (p == 0 || text[p - 1] == '\n');
        if (line_start) {
            const size_t e = text.find('\n', p);
            return text.substr(p + key.size(),
                               e == std::string::npos ? std::string::npos : e - (p + key.size()));
        }
        p += key.size();
    }
    return {};
}

// 跑一条命令并把 stdout+stderr 收成字符串（启动器是控制台程序，输出就是它的报告）
int run_capture(const std::string& cmd, const std::string& out_file, std::string* out_text) {
    const std::string full = cmd + " > \"" + out_file + "\" 2>&1";
    const int rc = system(full.c_str());
    if (out_text) *out_text = read_all(out_file);
    return rc;
}

const char* kShims[] = {"xgameruntime.dll", "xmem.dll", "d3d12_xs.dll", "AcpHal.dll",
                        "xapu.dll", "chad.dll", "xg_xs.dll", "XCRDAPI.dll"};
constexpr int kShimCount = 8;

std::string g_work;      // 假包目录
std::string g_shims;     // 假 "build" 目录（8 个 shim）
std::string g_launcher;  // 被测启动器

std::string pkg_path(const std::string& name) { return g_work + "\\" + name; }
std::string deploy_dir() { return g_work + "\\.xbgtasix-deploy"; }
std::string state_file() { return deploy_dir() + "\\state.json"; }

void clear_dir(const std::string& d) {
    const std::string cmd = "cmd /c rmdir /s /q \"" + d + "\" > nul 2>&1";
    if (system(cmd.c_str()) != 0) { /* 不存在时非 0，正常 */ }
}

// 重置假包：ours_idx[i] = true 表示这个位置放"我们自己的产物"
void reset_pkg(const bool* ours_idx) {
    clear_dir(deploy_dir());
    clear_dir(g_work + "\\.xbgtasix-deploy.lock");
    clear_dir(g_work + "\\logs");
    DeleteFileA(pkg_path("child.txt").c_str());
    DeleteFileA(pkg_path("run.out").c_str());
    DeleteFileA(pkg_path("restore.out").c_str());
    for (int i = 0; i < kShimCount; ++i) {
        const std::string name = kShims[i];
        DeleteFileA(pkg_path(name + ".xbgtasix-backup").c_str());
        DeleteFileA(pkg_path(name + ".orig").c_str());
        const std::string body = ours_idx[i] ? ("xbgtasix old build " + name)
                                             : ("CONSOLE ORIGINAL " + name);
        write_all(pkg_path(name), body);
    }
}

// 手写一份 state.json（旧格式无关；形状必须与 tools/dll_deploy.sh 一致）
void write_state(int had_mask, const char* state) {
    std::string s = "{\n  \"v\": 1,\n";
    s += std::string("  \"state\": \"") + state + "\",\n";
    s += "  \"owner\": {\"pid\": 4242, \"boot\": \"\"},\n";
    s += "  \"entries\": {\n";
    for (int i = 0; i < kShimCount; ++i) {
        const bool had = (had_mask >> i) & 1;
        s += std::string("    \"") + kShims[i] + "\": {\"had_original\": ";
        s += had ? "true" : "false";
        s += ", \"sha256\": ";
        s += had ? "\"0000000000000000000000000000000000000000000000000000000000000000\""
                 : "null";
        s += "}";
        if (i + 1 < kShimCount) s += ",";
        s += "\n";
    }
    s += "  }\n}\n";
    CreateDirectoryA(deploy_dir().c_str(), nullptr);
    CreateDirectoryA((deploy_dir() + "\\originals").c_str(), nullptr);
    write_all(state_file(), s);
}

}  // namespace

// ---------------------------------------------------------------------------
// 被启动器当成"假游戏"拉起时的分支：此刻包里是已经部署好的状态，
// 在这里取现场（父进程只能看 run 结束后自动还原的样子）。
static int child_main() {
    std::string rep;
    const std::string st = read_all(".xbgtasix-deploy\\state.json");
    rep += "state=";
    if (has(st, "\"state\": \"deployed\"")) rep += "deployed";
    else if (has(st, "\"state\": \"deploying\"")) rep += "deploying";
    else if (has(st, "\"state\": \"restoring\"")) rep += "restoring";
    else if (has(st, "\"state\": \"restore_failed\"")) rep += "restore_failed";
    else rep += "none";
    rep += "\n";
    rep += std::string("lock=") + (is_dir(".xbgtasix-deploy.lock") ? "1" : "0") + "\n";
    for (int i = 0; i < kShimCount; ++i) {
        const std::string name = kShims[i];
        rep += "dll." + name + "=" + read_all(name) + "\n";
        rep += "orig." + name + "=" + read_all(".xbgtasix-deploy\\originals\\" + name) + "\n";
        // state.json 里这一项的 had_original（每条一行，直接在行里找）
        std::string had = "0";
        const std::string key = std::string("\"") + name + "\": {\"had_original\": ";
        const size_t p = st.find(key);
        if (p != std::string::npos && st.compare(p + key.size(), 4, "true") == 0) had = "1";
        rep += "had." + name + "=" + had + "\n";
    }
    write_all("child.txt", rep);
    return 0;
}

int main(int argc, char** argv) {
    if (getenv("XBGTASIX_TEST_CHILD")) return child_main();

    g_launcher = (argc > 1 && argv[1][0]) ? argv[1] : ".\\xbgtasix.exe";
    g_work = "launcher_backup_test";
    g_shims = g_work + "\\shims";

    if (!exists(g_launcher)) {
        printf("[skip] 缺 %s —— 先跑 build.sh（或把路径当第一个参数传进来）\n", g_launcher.c_str());
        return 2;
    }

    clear_dir(g_work);
    if (system(("cmd /c mkdir \"" + g_work + "\"").c_str()) != 0 ||
        system(("cmd /c mkdir \"" + g_shims + "\"").c_str()) != 0) {
        printf("[FAIL] 建不出工作目录 %s\n", g_work.c_str());
        return 1;
    }
    if (!CopyFileA(argv[0], pkg_path("fake_game.exe").c_str(), FALSE)) {
        printf("[FAIL] 复制假游戏失败 err=%lu\n", GetLastError());
        return 1;
    }
    for (int i = 0; i < kShimCount; ++i) {
        write_all(g_shims + "\\" + kShims[i], std::string("xbgtasix new build ") + kShims[i]);
    }

    // 拉起的子进程会继承这个变量 -> 假游戏只取现场、立刻成功退出
    SetEnvironmentVariableA("XBGTASIX_TEST_CHILD", "1");

    const std::string kAllOrig8 = "11111111";   // 只用于注释性可读
    (void)kAllOrig8;
    bool ours[kShimCount] = {false, false, false, false, false, false, false, false};
    const std::string run1 = g_launcher + " run \"" + pkg_path("fake_game.exe") + "\" --dll-dir \"" +
                             g_shims + "\"";
    const std::string restore1 = g_launcher + " restore \"" + g_work + "\"";

    // ---------------------------------------------------------------- A
    printf("== A: 干净包 -> 部署期间有备份，run 结束自动还原 ==\n");
    reset_pkg(ours);
    std::string out;
    int rc = run_capture(run1, pkg_path("run.out"), &out);
    ok(rc == 0, "run 正常结束（rc=0）");
    const std::string child = read_all(pkg_path("child.txt"));
    ok(!child.empty(), "假游戏在部署状态下被拉起来了");
    ok(value_of(child, "state") == "deployed", "部署期间 state=deployed");
    ok(value_of(child, "lock") == "1", "部署期间持有包锁");
    {
        bool all_had = true, all_orig = true, all_shim = true;
        for (int i = 0; i < kShimCount; ++i) {
            const std::string name = kShims[i];
            all_had = all_had && value_of(child, "had." + name) == "1";
            all_orig = all_orig && value_of(child, "orig." + name) == ("CONSOLE ORIGINAL " + name);
            all_shim = all_shim && value_of(child, "dll." + name) == ("xbgtasix new build " + name);
        }
        ok(all_had, "8 个位置都记了 had_original=true");
        ok(all_orig, "8 个原件都进了 originals/，内容 == 原版");
        ok(all_shim, "部署期间包内换成我们的 shim");
    }
    {
        bool restored = true;
        for (int i = 0; i < kShimCount; ++i)
            restored = restored && read_all(pkg_path(kShims[i])) == (std::string("CONSOLE ORIGINAL ") + kShims[i]);
        ok(restored, "run 结束后 8 个 DLL 自动还原成原版");
    }
    ok(!is_dir(deploy_dir()), "run 结束后备份目录已删除");
    ok(!is_dir(g_work + "\\.xbgtasix-deploy.lock"), "run 结束后包锁已释放");
    ok(has(out, "已部署") && has(out, "已还原"), "输出里说明了部署与还原");

    // ---------------------------------------------------------------- B
    printf("== B: 目标是我们自己的产物（无原件记录）-> fail-closed ==\n");
    ours[1] = true;   // xmem
    ours[2] = true;   // d3d12_xs
    reset_pkg(ours);
    const std::string before_xmem = read_all(pkg_path("xmem.dll"));
    rc = run_capture(run1, pkg_path("run.out"), &out);
    ok(rc != 0, "run 拒绝执行（非 0）");
    ok(has(out, "原件已丢失"), "报告里点名'原件已丢失'");
    ok(has(out, "拒绝部署"), "报告里明确拒绝部署");
    ok(read_all(pkg_path("xmem.dll")) == before_xmem, "被拒时包内文件一个字节没动");
    ok(!is_dir(deploy_dir()), "被拒时没有留下备份目录");
    ok(!exists(pkg_path("child.txt")), "被拒时没有拉起游戏");

    // ---------------------------------------------------------------- C
    printf("== C: --force-run 接管：记 had_original=false，还原时删除 ==\n");
    rc = run_capture(run1 + " --force-run", pkg_path("run.out"), &out);
    ok(rc == 0, "--force-run 正常结束");
    const std::string child3 = read_all(pkg_path("child.txt"));
    ok(value_of(child3, "had.xmem.dll") == "0", "xmem 记 had_original=false（不伪造原件）");
    ok(value_of(child3, "had.xgameruntime.dll") == "1", "其余位置仍按原件备份");
    ok(!exists(pkg_path("xmem.dll")), "还原时把那个位置删掉了（本来就没有原件）");
    ok(read_all(pkg_path("xgameruntime.dll")) == "CONSOLE ORIGINAL xgameruntime.dll",
       "其余位置还原成原版");

    // ---------------------------------------------------------------- D
    printf("== D: 历史遗留的 *.xbgtasix-backup（带标记）只报告、不导入 ==\n");
    for (int i = 0; i < kShimCount; ++i) ours[i] = false;   // 干净包：xmem 是真正的原件
    reset_pkg(ours);
    write_all(pkg_path("xmem.dll.xbgtasix-backup"), "xbgtasix older shim");
    rc = run_capture(run1, pkg_path("run.out"), &out);
    ok(has(out, "原件已丢失"), "报告里指出旧备份里是我们的产物");
    ok(read_all(pkg_path("xmem.dll.xbgtasix-backup")) == "xbgtasix older shim",
       "旧备份文件没被删、没被改");
    ok(read_all(pkg_path("xmem.dll")) == "CONSOLE ORIGINAL xmem.dll",
       "没有把旧备份的内容悄悄装回包里");

    // ---------------------------------------------------------------- E
    printf("== E: 原件副本缺失/对不上 -> restore 不谎报 ==\n");
    reset_pkg(ours);
    for (int i = 0; i < kShimCount; ++i) write_all(pkg_path(kShims[i]), "xbgtasix shim kept");
    write_state(0xFF, "deployed");                       // 8 个都声称有原件
    for (int i = 0; i < kShimCount; ++i)
        if (i != 1) write_all(deploy_dir() + "\\originals\\" + kShims[i], "X");
    DeleteFileA((deploy_dir() + "\\originals\\xmem.dll").c_str());   // 缺一个
    rc = run_capture(restore1, pkg_path("restore.out"), &out);
    ok(rc != 0, "restore 返回非 0");
    ok(has(out, "原件副本不见了") || has(out, "还原失败"), "明说还原失败，不谎报'已还原'");
    ok(has(read_all(state_file()), "restore_failed"), "state 变成 restore_failed");
    ok(read_all(pkg_path("xmem.dll")) == "xbgtasix shim kept", "还原不了的位置保留原样、不删");
    ok(is_dir(deploy_dir()), "失败时备份目录保留");

    // ---------------------------------------------------------------- F
    printf("== F: 旧格式兜底路径 ==\n");
    reset_pkg(ours);
    clear_dir(deploy_dir());
    write_all(pkg_path("xapu.dll.xbgtasix-backup"), "xbgtasix even older shim");
    rc = run_capture(restore1, pkg_path("restore.out"), &out);
    ok(has(out, "原件已丢失"), "旧兜底路径也明说'原件已丢失'");

    printf("== 结论 ==\n");
    printf("%d checks, %d failures\n", g_checks, g_fail);
    if (g_fail == 0) {
        printf("PASS: 不伪造原件、不谎报还原、跑完自动还原、旧污染备份只报告\n");
        return 0;
    }
    printf("FAIL: %d 项断言不成立\n", g_fail);
    return 1;
}
