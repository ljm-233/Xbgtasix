// 诊断：每条命令列表最近用过的 16 个槽（P4 从业务路径剥离）
//
// 用途：vkd3d 的 check_end_of_command_list_cleanup 会在 Close 里处理挂起的
// clear/copy，那些操作是哪几个槽录进去的，看这个环形记录最直接。
// 本文件在 namespace xbgtasix::d3d12::detail 内部被 include。
#pragma once

// 每条命令列表最近用过的 16 个槽（环形）。Close 时打出来：
// vkd3d 的 check_end_of_command_list_cleanup 会在 Close 里处理挂起的 clear/copy，
// 那些操作是哪几个槽录进去的，看这个序列最直接。
struct ListSlotRing {
    unsigned short slot[16]{};
    unsigned char head = 0;
    unsigned char count = 0;
    void push(unsigned short n) {
        slot[head] = n;
        head = static_cast<unsigned char>((head + 1) % 16);
        if (count < 16) ++count;
    }
};

struct ListRingEntry {
    void* owner = nullptr;
    ListSlotRing ring;
};

inline ListSlotRing* list_ring_for(void* owner) {
    static ListRingEntry entries[8] = {};
    if (!owner) return &entries[0].ring;
    for (auto& e : entries) {
        if (e.owner == owner) return &e.ring;
    }
    for (auto& e : entries) {
        if (!e.owner) {
            e.owner = owner;
            return &e.ring;
        }
    }
    return &entries[0].ring;   // 超过 8 条列表就复用第 0 条（只影响诊断）
}

inline void record_list_slot(void* owner, unsigned short n) { list_ring_for(owner)->push(n); }
