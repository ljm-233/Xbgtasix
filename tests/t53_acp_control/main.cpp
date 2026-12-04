// SPDX-License-Identifier: GPL-3.0-or-later
#include "xbgtasix/acp_abi.h"

#include <cstdio>
#include <cstring>
#include <memory>

extern "C" {
HRESULT WINAPI AcpHalCreate(void** out);
HRESULT ApuAlloc(void** out, UINT* address, UINT size, UINT alignment, UINT heap);
HRESULT ApuFree(void* address);
}

int main() {
    using namespace xbgtasix::acp;
    const auto fail = [](const char* what) {
        std::fprintf(stderr, "[t53] FAIL %s\n", what);
        return 1;
    };
    if (AcpHalCreate(nullptr) != E_INVALIDARG) return fail("create must require an output");

    void* raw = nullptr;
    if (FAILED(AcpHalCreate(&raw)) || !raw) return fail("create the ACP interface");
    const Methods* methods = nullptr;
    std::memcpy(&methods, raw, sizeof(methods));
    std::unique_ptr<Interface, decltype(methods->release)> owner(
        static_cast<Interface*>(raw), methods->release);
    auto* acp = owner.get();
    constexpr UINT initial_mask = 0xc0;
    constexpr UINT immediate = UINT32_MAX;
    if (methods->submit(acp, 2, 0, immediate, &initial_mask, 0) != E_FAIL)
        return fail("submit requires a connection");
    if (FAILED(methods->connect(acp, 0x1000, 1))) return fail("connect");
    if (FAILED(methods->submit(acp, 2, 0xf0f0f0f0, immediate, &initial_mask, 0)) ||
        methods->message_count(acp)) return fail("title registration mask");

    UINT address = 0;
    if (FAILED(ApuAlloc(&raw, &address, sizeof(LONG), alignof(LONG), 1)) || !raw || !address)
        return fail("allocate an APU notification");
    std::unique_ptr<void, decltype(&ApuFree)> notification(raw, ApuFree);
    auto* signaled = static_cast<volatile LONG*>(raw);
    *signaled = 0;
    constexpr UINT completion_mask = 0x10;
    constexpr UINT64 message_id = 0x1122334455667788;
    if (FAILED(methods->submit(acp, 2, message_id, immediate, &completion_mask, address)) ||
        *signaled != 1 || methods->message_count(acp) != 1)
        return fail("register completions and signal the APU word");
    if (FAILED(methods->submit(acp, 2, 12, immediate, &completion_mask, 0)) ||
        methods->message_count(acp) != 1) return fail("the result queue must respect its capacity");

    Message message{};
    if (!methods->pop_message(acp, &message) || message.kind != 0x10 || message.dropped)
        return fail("read the queued completion");
    UINT64 actual_id = 0;
    std::memcpy(&actual_id, message.data.data() + 4, sizeof(actual_id));
    if (actual_id != message_id) return fail("preserve all 64 bits of the command ID");
    if (FAILED(methods->submit(acp, 2, 13, immediate, &completion_mask, 0)) ||
        !methods->pop_message(acp, &message) || message.dropped != 1)
        return fail("report the dropped message");

    *signaled = 0;
    if (methods->submit(acp, 1, 14, immediate, &completion_mask, address) != E_NOTIMPL ||
        *signaled || methods->message_count(acp))
        return fail("an unsupported flowgraph must not generate a completion");
    if (FAILED(methods->submit(acp, 3, 15, immediate, &completion_mask, 0)) ||
        methods->message_count(acp)) return fail("unregister completion messages");
    if (FAILED(methods->disconnect(acp)) || !methods->pop_message(acp, &message) ||
        message.kind != 0x80 || methods->message_count(acp)) return fail("disconnect message");

    std::puts("[t53] PASS ACP registration, bounded completions, APU notification and disconnect");
    return 0;
}
