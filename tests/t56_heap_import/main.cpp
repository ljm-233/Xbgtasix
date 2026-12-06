// SPDX-License-Identifier: GPL-3.0-or-later
// t56_heap_import — 槽 133 的宿主前置条件（宿主 D3D12 堆导入判定）回归
//
// 为什么值得单测：槽 133 的 39 次创建里有 37 次死在
// OpenExistingHeapFromAddress（E_INVALIDARG），随后退化成"不与标题内存共享"
// 的 committed 资源 —— README 认定它是"画面全黑"的最强嫌疑。
// 宿主（vkd3d）对这四件事是硬性的：给分配基址、基址是第一区间起点、整段已提交、
// 同一分配只有一个保护区间。全部由 VirtualQuery 回答，纯 CPU 事实，
// 不需要 GPU、不需要游戏 —— 所以这里能把它钉死。
//
// 覆盖：别人的私有整段提交 / 区内中间地址 / 只保留未提交 / 整段已提交 /
//       按页切开保护属性（我们懒提交的形态）→ 合并提交后恢复且数据不丢 /
//       超过合并上限时拒绝且不改内存 / 文件映射视图不可导入。
#include <windows.h>

#include <cstdint>
#include <cstdio>

extern "C" {
int32_t __cdecl XMemHeapImportCheck(const void* address, uint64_t* info);
int32_t __cdecl XMemHeapUnifyCommit(void* address, size_t max_bytes);
void* __cdecl XMemVirtualAlloc(void* address, size_t size, uint32_t alloc_type,
                               uint64_t attributes, uint32_t protect);
}

namespace {

// 判定码：与 src/xmem/xmem.cpp 的 kHeap* 常量逐值对齐（契约）。
constexpr int32_t kOk = 0;
constexpr int32_t kUnknown = 1;
constexpr int32_t kNotAllocationBase = 2;
constexpr int32_t kNotRegionStart = 3;
constexpr int32_t kNotCommitted = 4;
constexpr int32_t kSplitRegions = 5;
constexpr int32_t kSectionBacked = 6;

constexpr uint32_t k64kCommitReserve = 0x20403000;   // 64 KB 粒度 + MEM_COMMIT|MEM_RESERVE
constexpr uint32_t k64kReserve = 0x20402000;         // 64 KB 粒度 + MEM_RESERVE
constexpr uint32_t kPageReadWrite = 0x4;

int failures = 0;
int checks = 0;

void check(bool ok, const char* what) {
    ++checks;
    if (!ok) ++failures;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

int32_t verdict_of(const void* address, uint64_t* info = nullptr) {
    uint64_t scratch[8] = {};
    return XMemHeapImportCheck(address, info ? info : scratch);
}

void test_foreign_private_commit() {
    auto* p = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x200000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    check(p != nullptr, "私有整段提交：VirtualAlloc 成功");
    if (!p) return;
    uint64_t info[8] = {};
    check(verdict_of(p, info) == kOk, "私有整段提交：判定 Ok(0)");
    check(info[2] == 1, "私有整段提交：量到 1 个保护区间的分配");
    check(verdict_of(p + 0x10000) == kNotAllocationBase,
          "区内中间地址：判定 NotAllocationBase(2)（vkd3d 检查①）");
    VirtualFree(p, 0, MEM_RELEASE);
}

void test_xmem_reserve_only() {
    auto* p = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, 0x800000, k64kReserve, 0, kPageReadWrite));
    check(p != nullptr, "xmem 只保留 8 MiB：XMemVirtualAlloc 成功");
    if (!p) return;
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(p, &info, sizeof(info));
    check(info.State == MEM_RESERVE, "xmem 只保留 8 MiB：VirtualQuery 确认是 MEM_RESERVE");
    check(verdict_of(p) == kNotCommitted, "xmem 只保留 8 MiB：判定 NotCommitted(4)（vkd3d 检查③）");
    VirtualFree(p, 0, MEM_RELEASE);
}

void test_xmem_whole_commit() {
    auto* p = static_cast<uint8_t*>(
        XMemVirtualAlloc(nullptr, 0x400000, k64kCommitReserve, 0, kPageReadWrite));
    check(p != nullptr, "xmem 整段提交 4 MiB：XMemVirtualAlloc 成功");
    if (!p) return;
    uint64_t info[8] = {};
    check(verdict_of(p, info) == kOk, "xmem 整段提交 4 MiB：判定 Ok(0)");
    check(info[1] >= 0x400000, "xmem 整段提交 4 MiB：量到的分配不小于请求");
    check(info[2] == 1, "xmem 整段提交 4 MiB：仍是单区间");
    VirtualFree(p, 0, MEM_RELEASE);
}

// 我们懒提交制造出来的形态：整段已提交，但有一页保护属性不同 → 同一个分配被
// VirtualQuery 切成 3 个区间，vkd3d 的检查④ 直接 E_INVALIDARG。
void test_split_regions_and_unify() {
    auto* p = static_cast<uint8_t*>(
        XMemVirtualAlloc(nullptr, 0x200000, k64kCommitReserve, 0, kPageReadWrite));
    check(p != nullptr, "切分场景：XMemVirtualAlloc 成功");
    if (!p) return;
    constexpr uint8_t pattern0 = 0xA5;
    constexpr uint8_t pattern1 = 0x5A;
    p[0] = pattern0;
    p[0x10000] = pattern1;   // 将要改成只读的那一页

    DWORD old = 0;
    check(VirtualProtect(p + 0x10000, 0x10000, PAGE_READONLY, &old) != 0,
          "切分场景：VirtualProtect 成功");
    uint64_t info[8] = {};
    check(verdict_of(p, info) == kSplitRegions,
          "切分场景：判定 SplitRegions(5)（vkd3d 检查④，槽 133 变空的直接原因）");
    check(info[2] >= 2, "切分场景：量到多个保护区间");

    check(XMemHeapUnifyCommit(p, 0x800000) == 1, "合并提交：返回成功");
    check(verdict_of(p) == kOk, "合并提交后：判定回到 Ok(0)");
    check(p[0] == pattern0 && p[0x10000] == pattern1, "合并提交后：原来写入的数据没有丢");
    VirtualFree(p, 0, MEM_RELEASE);
}

void test_unify_respects_limit() {
    auto* p = static_cast<uint8_t*>(
        XMemVirtualAlloc(nullptr, 0x200000, k64kCommitReserve, 0, kPageReadWrite));
    check(p != nullptr, "上限场景：XMemVirtualAlloc 成功");
    if (!p) return;
    DWORD old = 0;
    VirtualProtect(p + 0x10000, 0x10000, PAGE_READONLY, &old);
    check(verdict_of(p) == kSplitRegions, "上限场景：先切成多区间");
    // 上限 64 KiB < 分配 2 MiB：必须拒绝，且不改动内存状态。
    check(XMemHeapUnifyCommit(p, 0x10000) == 0, "上限场景：超过上限时拒绝合并");
    check(verdict_of(p) == kSplitRegions, "上限场景：拒绝后判定仍是 SplitRegions(5)");
    VirtualFree(p, 0, MEM_RELEASE);
}

void test_section_view() {
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 0x10000,
                                        nullptr);
    check(mapping != nullptr, "映射视图：CreateFileMapping 成功");
    if (!mapping) return;
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    check(view != nullptr, "映射视图：MapViewOfFile 成功");
    if (view) {
        MEMORY_BASIC_INFORMATION info{};
        VirtualQuery(view, &info, sizeof(info));
        check(info.Type == MEM_MAPPED, "映射视图：VirtualQuery 确认是 MEM_MAPPED");
        check(verdict_of(view) == kSectionBacked,
              "映射视图：判定 SectionBacked(6)（我们的判定比宿主更严，见报告）");
        check(XMemHeapUnifyCommit(view, 0x800000) == 0, "映射视图：合并提交拒绝（无法把 section 变私有）");
        UnmapViewOfFile(view);
    }
    CloseHandle(mapping);
}

void test_unknown() {
    check(verdict_of(nullptr) == kUnknown, "空地址：判定 Unknown(1)");
}

}  // namespace

int main() {
    test_foreign_private_commit();
    test_xmem_reserve_only();
    test_xmem_whole_commit();
    test_split_regions_and_unify();
    test_unify_respects_limit();
    test_section_view();
    test_unknown();
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
