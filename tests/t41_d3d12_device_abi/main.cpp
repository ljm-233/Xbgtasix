// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the observed console device ABI without launching a game or using its data.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

#include "frame_events.h"
#include "present_x.h"
#include "d3d12_xs/descriptor_heap_abi.h"
#include "d3d12_xs/descriptor_index_table.h"
#include "d3d12_xs/descriptor_table_scratch.h"
#include "d3d12_xs/shader_program.h"

extern "C" HRESULT WINAPI D3D12XboxCreateDevice(IUnknown*, void*, REFIID, void**);

namespace {

constexpr GUID kDevice11 = {0x5405c344, 0xd457, 0x444e,
                            {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}};

template <class T>
struct ReleaseCom {
    void operator()(T* p) const { p->Release(); }
};
template <class T>
using Com = std::unique_ptr<T, ReleaseCom<T>>;

int fail(const char* check, HRESULT hr = E_FAIL) {
    std::fprintf(stderr, "[t41] FAIL: %s (hr=0x%08lx)\n", check,
                 static_cast<unsigned long>(hr));
    return 1;
}

bool equal(const D3D12_HEAP_PROPERTIES& a, const D3D12_HEAP_PROPERTIES& b) {
    return a.Type == b.Type && a.CPUPageProperty == b.CPUPageProperty &&
           a.MemoryPoolPreference == b.MemoryPoolPreference &&
           a.CreationNodeMask == b.CreationNodeMask && a.VisibleNodeMask == b.VisibleNodeMask;
}

int check_shader_program_kind() {
    using xbgtasix::d3d12::detail::shader_digest_matches;
    using xbgtasix::d3d12::detail::shader_program_kind;
    const auto fourcc = [](const char (&name)[5]) {
        std::uint32_t word;
        std::memcpy(&word, name, sizeof(word));
        return word;
    };
    std::array<std::uint32_t, 28> shader{
        fourcc("DXBC"), 0, 0, 0, 0, 1, 112, 3, 44, 60, 76,
        fourcc("ISG1"), 8, 0, 8,
        fourcc("OSG1"), 8, 0, 8,
        fourcc("DXIL"), 28, 0x50060, 7, fourcc("DXIL"), 0x100, 16, 4, 0xdec04342,
    };
    const auto bytes = std::as_bytes(std::span{shader});
    shader[1] = 0xefcdab01;
    if (!shader_digest_matches(bytes, "01ABCDEF000000000000000000000000") ||
        shader_digest_matches(bytes, "01abcdef000000000000000000000001") ||
        shader_digest_matches(bytes.first(16), "01abcdef000000000000000000000000"))
        return fail("exact DXBC digest selection");
    if (shader_program_kind(bytes) != 5) return fail("DXIL compute stage with empty signatures");
    shader[21] = 0x60;
    if (shader_program_kind(bytes) != 0) return fail("DXIL pixel stage");
    shader[25] = UINT32_MAX;
    if (shader_program_kind(bytes)) return fail("DXIL bitcode outside the executable part");
    shader[25] = 16;
    shader[10] = 112;
    if (shader_program_kind(bytes)) return fail("DXBC part outside the container");
    std::puts("[t41] DXIL stage and container bounds passed");
    return 0;
}

int check_descriptor_stride() {
    using namespace xbgtasix::d3d12::detail;
    constexpr SIZE_T guest = 0x100000, native = 0x200000;
    constexpr UINT64 gpu = 0x300000;
    {
        std::lock_guard lock(descriptor_maps_mutex());
        handle_maps().push_back({guest, 64 * 3, native, gpu, 32, 64, 2});
    }
    const bool mapped = translate_cpu({guest + 64}).ptr == native + 32 &&
                        translate_gpu(guest + 64) == gpu + 32;
    const bool bounded = translate_cpu({guest + 128}).ptr == 0 &&
                         translate_gpu(guest + 128) == 0;
    const bool copy_bounded = translate_cpu({guest}, 2).ptr == native &&
                              translate_cpu({guest + 64}, 1).ptr == native + 32 &&
                              translate_cpu({guest + 64}, 2).ptr == 0;
    forget_descriptor_heap(guest);
    if (!mapped || !bounded || translate_gpu(guest + 64) != guest + 64)
        return fail("descriptor mapping must use the guest index and native capacity");
    if (!copy_bounded)
        return fail("descriptor copy range must fit within the native heap");
    std::puts("[t41] descriptor mapping passed for 64-byte guest and 32-byte native stride");
    std::puts("[t41] descriptor copy range passed at the native heap boundary");
    UINT table_word = 0;
    if (!descriptor_table_word(gpu, 4, 32, 64, gpu + 32, 64, table_word) || table_word != 64 ||
        descriptor_table_word(gpu, 4, 32, 64, gpu + 32, 32, table_word) ||
        descriptor_table_word(gpu, 4, 32, 64, gpu + 96, 64, table_word))
        return fail("table index must preserve the guest stride and native capacity");
    std::puts("[t41] descriptor index table bounds and guest stride passed");
    return 0;
}

int check_table_constants() {
    using namespace xbgtasix::d3d12::detail;
    alignas(16) const std::array<std::byte, 480> data{};
    const auto address = reinterpret_cast<UINT64>(data.data());
    UINT64 record[]{address | 0x0010000000000000ull, 0x0002403c0000001eull};
    const auto handle = reinterpret_cast<UINT64>(record);
    UINT64 decoded = 0;
    UINT size = 0;
    if (!read_table_cbv(handle, 416, decoded, size) || decoded != address || size != data.size() ||
        read_table_cbv(handle, 481, decoded, size)) return fail("inline table CBV address and extent");
    record[1] ^= UINT64{1} << 32;
    if (read_table_cbv(handle, 416, decoded, size) || read_table_cbv(0, 416, decoded, size))
        return fail("reject invalid table CBV records");
    TableDescriptorSlots slots(802816);
    const UINT first = slots.acquire();
    const UINT second = slots.acquire();
    if (first != 802816 || second != first + 1) return fail("reserve shader scratch past title slots");
    slots.release(first);
    if (slots.acquire() != first) return fail("reuse a released shader scratch slot");
    std::puts("[t41] inline table CBV bounds and reserved descriptor reuse passed");
    return 0;
}

using XboxListCall = HRESULT (WINAPI*)(ID3D12Device*, const void*, ID3D12CommandAllocator*,
                                       ID3D12PipelineState*, const GUID*, void**);

struct CloseEvent {
    void operator()(void* h) const { CloseHandle(h); }
};

int check_fence_address(ID3D12Device* xbox, ID3D12Device* native, ID3D12CommandQueue* queue) {
    void* raw = nullptr;
    HRESULT hr = xbox->CreateFence(5, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence1), &raw);
    if (FAILED(hr) || !raw) return fail("create Xbox Fence1", hr);
    Com<ID3D12Fence1> fence(static_cast<ID3D12Fence1*>(raw));
    hr = native->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence1), &raw);
    if (FAILED(hr) || !raw) return fail("create native fence for comparison", hr);
    Com<ID3D12Fence1> native_fence(static_cast<ID3D12Fence1*>(raw));

    using Slot = void (WINAPI*)();
    const Slot* fence_vtable = nullptr;
    const Slot* native_vtable = nullptr;
    std::memcpy(&fence_vtable, fence.get(), sizeof(fence_vtable));
    std::memcpy(&native_vtable, native_fence.get(), sizeof(native_vtable));
    if (fence_vtable == native_vtable) return fail("Xbox Fence1 must expose slot 12");

    using GetAddress = D3D12_GPU_VIRTUAL_ADDRESS (WINAPI*)(ID3D12Fence1*);
    const auto address_x = reinterpret_cast<GetAddress>(fence_vtable[12]);
    const auto address = address_x(fence.get());
    if (!address || address % alignof(LONG64)) return fail("slot 12 returns an aligned completion address");
    auto* completion = reinterpret_cast<volatile LONG64*>(address);
    const auto read_completion = [completion] { return InterlockedCompareExchange64(completion, 0, 0); };
    if (read_completion() != 5) return fail("slot 12 publishes the initial fence value");

    hr = xbox->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &raw);
    if (FAILED(hr) || !raw) return fail("create GPU wait gate", hr);
    Com<ID3D12Fence> gate(static_cast<ID3D12Fence*>(raw));
    const Slot* queue_vtable = nullptr;
    std::memcpy(&queue_vtable, queue, sizeof(queue_vtable));
    using QueueFenceCall = HRESULT (WINAPI*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
    const auto signal_x = reinterpret_cast<QueueFenceCall>(queue_vtable[16]);
    const auto wait_x = reinterpret_cast<QueueFenceCall>(queue_vtable[17]);
    hr = wait_x(queue, gate.get(), 1);
    if (FAILED(hr)) return fail("Xbox slot 17 must wait on the native gate", hr);
    hr = signal_x(queue, fence.get(), 6);
    const bool still_waiting = read_completion() == 5 && fence->GetCompletedValue() == 5;
    const HRESULT release_gate = gate->Signal(1);
    if (FAILED(hr)) return fail("Xbox slot 16 must signal the native fence", hr);
    if (FAILED(release_gate)) return fail("open GPU wait gate", release_gate);
    if (!still_waiting) return fail("slot 12 published a signal queued behind an unfinished wait");

    const ULONGLONG deadline = GetTickCount64() + 10000;
    while (read_completion() == 5 && GetTickCount64() < deadline) Sleep(1);
    if (read_completion() != 6 || fence->GetCompletedValue() != 6)
        return fail("slot 12 did not observe native GPU completion");
    hr = fence->Signal(7);
    if (FAILED(hr) || read_completion() != 7 || address_x(fence.get()) != address)
        return fail("CPU signal must update the same fence address", hr);
    std::puts("[t41] Fence1 slot 12: stable address tracked queued GPU and CPU completion");
    return 0;
}

int check_desktop_list(ID3D12Device* device, ID3D12CommandQueue* queue,
    ID3D12CommandAllocator* allocator, ID3D12GraphicsCommandList* list,
    D3D12_COMMAND_LIST_TYPE type) {
    if (list->GetType() != type) return fail("slot 73 desktop list has wrong type");
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 64;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES upload_heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                       D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    auto readback_heap = upload_heap;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    void* raw = nullptr;
    auto hr = device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), &raw);
    if (FAILED(hr) || !raw) return fail("create upload buffer for slot 73", hr);
    Com<ID3D12Resource> upload(static_cast<ID3D12Resource*>(raw));
    if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        const D3D12_VERTEX_BUFFER_VIEW view{upload->GetGPUVirtualAddress(), sizeof(UINT), sizeof(UINT)};
        list->IASetVertexBuffers(0, 1, &view);
    }
    raw = nullptr;
    hr = device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &raw);
    if (FAILED(hr) || !raw) return fail("create readback buffer for slot 73", hr);
    Com<ID3D12Resource> readback(static_cast<ID3D12Resource*>(raw));
    raw = nullptr;
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &raw);
    if (FAILED(hr) || !raw) return fail("create slot 73 fence", hr);
    Com<ID3D12Fence> fence(static_cast<ID3D12Fence*>(raw));
    std::unique_ptr<void, CloseEvent> completed(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!completed) return fail("create slot 73 fence event", HRESULT_FROM_WIN32(GetLastError()));
    using Slot = void (WINAPI*)();
    using SignalCall = HRESULT (WINAPI*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
    using ExecuteCall = void (WINAPI*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*, UINT64, UINT);
    const Slot* queue_vtable = nullptr;
    std::memcpy(&queue_vtable, queue, sizeof(queue_vtable));
    const auto xbox_signal = reinterpret_cast<SignalCall>(queue_vtable[16]);
    const auto xbox_execute = reinterpret_cast<ExecuteCall>(queue_vtable[35]);
    const Slot* fence_vtable = nullptr;
    std::memcpy(&fence_vtable, fence.get(), sizeof(fence_vtable));

    // Submit one copy on the initially open list, then reuse both allocator and
    // list after the fence. Read the bytes back to prove each copy ran on the queue.
    constexpr D3D12_RANGE no_range{0, 0};
    for (UINT64 iteration : {1u, 2u}) {
        if (iteration == 2) {
            hr = allocator->Reset();
            if (FAILED(hr)) return fail("reset slot 73 allocator after fence", hr);
            hr = list->Reset(allocator, nullptr);
            if (FAILED(hr)) return fail("reopen slot 73 list", hr);
        }
        const UINT payload = 0x8e930100u | (static_cast<UINT>(type) << 4) |
                             static_cast<UINT>(iteration);
        constexpr D3D12_RANGE word_range{0, sizeof(payload)};
        void* mapped = nullptr;
        hr = upload->Map(0, &no_range, &mapped);
        if (FAILED(hr) || !mapped) return fail("map slot 73 upload buffer", hr);
        std::memcpy(mapped, &payload, sizeof(payload));
        upload->Unmap(0, &word_range);
        list->CopyBufferRegion(readback.get(), 0, upload.get(), 0, sizeof(payload));
        hr = list->Close();
        if (FAILED(hr)) return fail("close slot 73 desktop list", hr);
        ID3D12CommandList* lists[]{list};
        if (iteration == 1) queue->ExecuteCommandLists(1, lists);
        else xbox_execute(queue, 1, lists, 7, 3);
        // Exercise both the desktop alias and the actual Xbox queue slot.
        hr = iteration == 1 ? queue->Signal(fence.get(), iteration)
                            : xbox_signal(queue, fence.get(), iteration);
        const Slot* current_fence_vtable = nullptr;
        std::memcpy(&current_fence_vtable, fence.get(), sizeof(current_fence_vtable));
        if (current_fence_vtable != fence_vtable) {
            // The old route overwrites the vtable. Avoid a virtual Release on that object.
            fence.release();
            return fail("Xbox queue slot 16 overwrote the fence vtable", hr);
        }
        if (FAILED(hr)) return fail("signal slot 73 submission fence", hr);
        hr = fence->SetEventOnCompletion(iteration, completed.get());
        if (FAILED(hr)) return fail("arm slot 73 fence event", hr);
        if (WaitForSingleObject(completed.get(), 10000) != WAIT_OBJECT_0)
            return fail("slot 73 submission fence wait failed");
        const auto value = fence->GetCompletedValue();
        if (value == UINT64_MAX || value < iteration) return fail("slot 73 submission did not complete");
        mapped = nullptr;
        hr = readback->Map(0, &word_range, &mapped);
        if (FAILED(hr) || !mapped) return fail("map slot 73 readback buffer", hr);
        UINT seen = 0;
        std::memcpy(&seen, mapped, sizeof(seen));
        readback->Unmap(0, &no_range);
        if (seen != payload) return fail("slot 73 queue did not copy the expected payload");
    }
    std::printf("[t41] slot 73 %s: two GPU copies matched after fence (including Xbox queue slots 16 and 35)\n",
        type == D3D12_COMMAND_LIST_TYPE_DIRECT ? "DIRECT" : "COMPUTE");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (const int shader = check_shader_program_kind()) return shader;
    if (const int stride = check_descriptor_stride()) return stride;
    if (const int constants = check_table_constants()) return constants;
    const bool hardware = argc == 2 && std::strcmp(argv[1], "--hardware") == 0;
    if (argc != 1 && !hardware) return fail("usage: t41_d3d12_device_abi [--hardware]");
    void* raw = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory4), &raw);
    if (FAILED(hr)) {
        std::printf("[t41] SKIP: DXGI factory4 unavailable\n");
        return 2;
    }
    Com<IDXGIFactory4> factory(static_cast<IDXGIFactory4*>(raw));
    Com<IDXGIAdapter> adapter;
    if (hardware) {
        // Match the shim's default preference: hardware with most dedicated VRAM.
        SIZE_T best_vram = 0;
        DXGI_ADAPTER_DESC1 best{};
        for (UINT i = 0;; ++i) {
            IDXGIAdapter1* item = nullptr;
            hr = factory->EnumAdapters1(i, &item);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(hr)) return fail("enumerate hardware adapters", hr);
            Com<IDXGIAdapter1> candidate(item);
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(candidate->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                continue;
            if (!adapter || desc.DedicatedVideoMemory > best_vram) {
                best_vram = desc.DedicatedVideoMemory;
                best = desc;
                adapter.reset(candidate.release());
            }
        }
        if (!adapter) {
            std::printf("[t41] SKIP: no hardware DXGI adapter\n");
            return 2;
        }
        std::printf("[t41] adapter: %ls\n", best.Description);
    } else {
        hr = factory->EnumWarpAdapter(__uuidof(IDXGIAdapter), &raw);
        if (FAILED(hr)) {
            std::printf("[t41] SKIP: WARP unavailable\n");
            return 2;
        }
        adapter.reset(static_cast<IDXGIAdapter*>(raw));
    }

    // Use the exact version observed in the game if the desktop runtime offers it.
    const GUID* iid = &kDevice11;
    hr = D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_11_0, *iid, &raw);
    if (hr == E_NOINTERFACE) {
        iid = &__uuidof(ID3D12Device);
        hr = D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_11_0, *iid, &raw);
    }
    if (FAILED(hr)) return fail("create reference desktop device", hr);
    Com<ID3D12Device> native(static_cast<ID3D12Device*>(raw));
    raw = nullptr;
    hr = D3D12XboxCreateDevice(adapter.get(), nullptr, *iid, &raw);
    if (FAILED(hr) || !raw) return fail("create Xbox device proxy", hr);
    Com<ID3D12Device> xbox(static_cast<ID3D12Device*>(raw));
    if (xbox.get() == native.get()) return fail("Xbox device must not be the native COM pointer");

    {
        raw = nullptr;
        hr = D3D12XboxCreateDevice(adapter.get(), nullptr, *iid, &raw);
        if (FAILED(hr) || !raw) return fail("create second Xbox device proxy", hr);
        Com<ID3D12Device> other(static_cast<ID3D12Device*>(raw));
        if (check_frame_events(xbox.get(), other.get())) return 1;
    }

    // The ordering here deliberately differs from the C++ PC signature.
    using XboxHeapCall = D3D12_HEAP_PROPERTIES* (WINAPI*)(D3D12_HEAP_PROPERTIES*,
                                                         ID3D12Device*, UINT, D3D12_HEAP_TYPE);
    using Slot = void (WINAPI*)();
    const Slot* vtable;
    std::memcpy(&vtable, static_cast<void*>(xbox.get()), sizeof(vtable));
    auto heap_props = reinterpret_cast<XboxHeapCall>(vtable[26]);
    for (const auto type : {D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_TYPE_READBACK}) {
        struct {
            UINT begin = 0x11223344;
            D3D12_HEAP_PROPERTIES out{};
            UINT end = 0xaabbccdd;
        } result;
        const auto expected = native->GetCustomHeapProperties(1, type);
        if (heap_props(&result.out, xbox.get(), 1, type) != &result.out ||
            result.begin != 0x11223344 || result.end != 0xaabbccdd || !equal(result.out, expected)) {
            return fail("slot 26 must write desktop-equivalent heap properties to the Xbox buffer");
        }
    }

    using XboxQueueCall = HRESULT (WINAPI*)(ID3D12Device*, const void*, REFIID, void**);
    const auto create_queue = reinterpret_cast<XboxQueueCall>(vtable[8]);
    const UINT direct_desc[] = {0, 0, 0, 1};
    raw = nullptr;
    hr = create_queue(xbox.get(), direct_desc, __uuidof(ID3D12CommandQueue), &raw);
    if (FAILED(hr) || !raw) return fail("slot 8 must create the title's direct queue", hr);
    Com<ID3D12CommandQueue> direct_queue(static_cast<ID3D12CommandQueue*>(raw));
    using QueueDescription = D3D12_COMMAND_QUEUE_DESC* (WINAPI*)(
        ID3D12CommandQueue*, D3D12_COMMAND_QUEUE_DESC*);
    using QueueFrequency = HRESULT (WINAPI*)(ID3D12CommandQueue*, UINT64*);
    const auto queue_slots = [](ID3D12CommandQueue* queue) {
        return *reinterpret_cast<const Slot* const*>(queue);
    };
    const auto queue_description = [&](ID3D12CommandQueue* queue) {
        D3D12_COMMAND_QUEUE_DESC desc{};
        reinterpret_cast<QueueDescription>(queue_slots(queue)[20])(queue, &desc);
        return desc;
    };
    struct FrequencyResult {
        UINT64 value = 0;
        UINT64 canary = 0x8a921df4b6cf4c44ULL;
    } frequency;
    hr = reinterpret_cast<QueueFrequency>(queue_slots(direct_queue.get())[18])(
        direct_queue.get(), &frequency.value);
    if (FAILED(hr) || !frequency.value || frequency.canary != 0x8a921df4b6cf4c44ULL)
        return fail("Xbox queue slot 18 must only write the timestamp frequency", hr);

    const auto direct = queue_description(direct_queue.get());
    if (direct.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || direct.Priority != 0 ||
        direct.Flags != D3D12_COMMAND_QUEUE_FLAG_NONE || direct.NodeMask != 1) {
        return fail("slot 8 must preserve the direct queue descriptor");
    }
    hr = create_queue(xbox.get(), direct_desc, __uuidof(ID3D12Heap), &raw);
    if (hr != E_NOINTERFACE || raw) return fail("slot 8 must reject unrelated interfaces", hr);
    hr = create_queue(xbox.get(), nullptr, __uuidof(ID3D12CommandQueue), &raw);
    if (hr != E_INVALIDARG || raw) return fail("slot 8 must reject a null descriptor", hr);
    if (check_fence_address(xbox.get(), native.get(), direct_queue.get())) return 1;

    using XboxDescriptorHeapCall = HRESULT (WINAPI*)(ID3D12Device*,
        const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    const auto make_descriptor_heap = reinterpret_cast<XboxDescriptorHeapCall>(vtable[14]);
    const D3D12_DESCRIPTOR_HEAP_DESC sampler_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
        128, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 1};
    hr = make_descriptor_heap(xbox.get(), &sampler_heap_desc, __uuidof(ID3D12DescriptorHeap), &raw);
    if (FAILED(hr) || !raw) return fail("slot 14 must create the title's sampler heap", hr);
    Com<ID3D12DescriptorHeap> sampler_heap(static_cast<ID3D12DescriptorHeap*>(raw));
    const auto heap_desc = sampler_heap->GetDesc();
    if (heap_desc.Type != sampler_heap_desc.Type || heap_desc.NumDescriptors != 128 ||
        heap_desc.Flags != sampler_heap_desc.Flags || heap_desc.NodeMask != 1) {
        return fail("slot 14 must preserve the sampler heap descriptor");
    }
    hr = sampler_heap->QueryInterface(__uuidof(ID3D12Pageable), &raw);
    if (FAILED(hr) || raw != sampler_heap.get()) return fail("sampler heap QI identity", hr);
    sampler_heap.reset();
    sampler_heap.reset(static_cast<ID3D12DescriptorHeap*>(raw));
    hr = sampler_heap->GetDevice(*iid, &raw);
    if (FAILED(hr) || raw != xbox.get()) return fail("sampler heap device identity", hr);
    static_cast<IUnknown*>(raw)->Release();

    const Slot* descriptor_vtable;
    std::memcpy(&descriptor_vtable, sampler_heap.get(), sizeof(descriptor_vtable));
    using CpuStart = SIZE_T (WINAPI*)(ID3D12DescriptorHeap*);
    using GpuStart = UINT64 (WINAPI*)(ID3D12DescriptorHeap*);
    const auto cpu = reinterpret_cast<CpuStart>(descriptor_vtable[9])(sampler_heap.get());
    const auto gpu = reinterpret_cast<GpuStart>(descriptor_vtable[10])(sampler_heap.get());
    if (cpu == 0 || gpu == 0) return fail("sampler heap must return CPU and GPU handles in registers");
    const D3D12_SAMPLER_DESC sampler{D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0, 1,
        D3D12_COMPARISON_FUNC_NEVER, {}, 0, D3D12_FLOAT32_MAX};
    xbox->CreateSampler(&sampler, {cpu});

    // The four observed Xbox queue descriptors. Slot 48 on desktop is
    // OpenExistingHeapFromAddress, not a queue creation method.
    const auto queue_call = reinterpret_cast<XboxQueueCall>(vtable[48]);
    const UINT queue_descs[][4] = {{2, 0, 1, 0}, {2, 0, 2, 0}, {2, 0, 3, 0}, {2, 0, 0, 1}};
    for (const auto& desc : queue_descs) {
        raw = nullptr;
        hr = queue_call(xbox.get(), desc, __uuidof(ID3D12CommandQueue), &raw);
        if (FAILED(hr) || !raw) return fail("slot 48 must create a real compute queue", hr);
        Com<ID3D12CommandQueue> queue(static_cast<ID3D12CommandQueue*>(raw));
        const D3D12_COMMAND_QUEUE_DESC expected{D3D12_COMMAND_LIST_TYPE_COMPUTE, 0,
            static_cast<D3D12_COMMAND_QUEUE_FLAGS>(desc[2] & 1u), desc[3]};
        hr = native->CreateCommandQueue(&expected, __uuidof(ID3D12CommandQueue), &raw);
        if (FAILED(hr) || !raw) return fail("reference compute queue", hr);
        Com<ID3D12CommandQueue> reference(static_cast<ID3D12CommandQueue*>(raw));
        const auto actual = queue_description(queue.get());
        const auto native_desc = reference->GetDesc();
        if (actual.Type != native_desc.Type || actual.Priority != native_desc.Priority ||
            actual.Flags != native_desc.Flags || actual.NodeMask != native_desc.NodeMask) {
            return fail("slot 48 queue descriptor must match the translated desktop queue");
        }
        hr = xbox->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &raw);
        if (FAILED(hr) || !raw) return fail("create queue test fence", hr);
        Com<ID3D12Fence> fence(static_cast<ID3D12Fence*>(raw));
        hr = queue->Signal(fence.get(), 1);
        if (FAILED(hr)) return fail("slot 48 queue must accept a fence signal", hr);
    }
    const UINT unsupported_desc[4] = {2, 0, 0x80000000, 0};
    raw = xbox.get();
    hr = queue_call(xbox.get(), unsupported_desc, __uuidof(ID3D12CommandQueue), &raw);
    if (hr != E_INVALIDARG || raw) return fail("slot 48 must reject unknown flags", hr);
    raw = xbox.get();
    hr = queue_call(xbox.get(), nullptr, __uuidof(ID3D12CommandQueue), &raw);
    if (hr != E_INVALIDARG || raw) return fail("slot 48 must reject a null descriptor", hr);
    const D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 1};
    hr = xbox->CreateQueryHeap(&query_desc, __uuidof(ID3D12QueryHeap), &raw);
    if (FAILED(hr) || !raw) return fail("regular CreateQueryHeap forwarding", hr);
    static_cast<ID3D12QueryHeap*>(raw)->Release();

    if (iid == &kDevice11) {
        void* address = VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!address) return fail("allocate desktop slot 48 test region");
        const auto heap_iid = __uuidof(ID3D12Heap);
        void* reference_heap = nullptr;
        const auto native_hr = static_cast<ID3D12Device3*>(native.get())->OpenExistingHeapFromAddress(
            address, heap_iid, &reference_heap);
        if (reference_heap) static_cast<ID3D12Heap*>(reference_heap)->Release();
        raw = nullptr;
        hr = queue_call(xbox.get(), address, heap_iid, &raw);
        const bool same_result = hr == native_hr && (raw != nullptr) == (reference_heap != nullptr);
        if (raw) static_cast<ID3D12Heap*>(raw)->Release();
        VirtualFree(address, 0, MEM_RELEASE);
        if (!same_result) return fail("slot 48 must preserve OpenExistingHeapFromAddress", hr);
    }

    if (xbox->GetNodeCount() != native->GetNodeCount()) return fail("pass through GetNodeCount");
    raw = nullptr;
    hr = xbox->QueryInterface(__uuidof(IUnknown), &raw);
    if (FAILED(hr) || raw != xbox.get()) return fail("proxy IUnknown identity", hr);
    static_cast<IUnknown*>(raw)->Release();
    hr = xbox->QueryInterface(*iid, &raw);
    if (FAILED(hr) || raw != xbox.get()) return fail("proxy device interface identity", hr);
    static_cast<IUnknown*>(raw)->Release();
    raw = xbox.get();
    hr = xbox->QueryInterface(__uuidof(ID3D12CommandQueue), &raw);
    if (hr != E_NOINTERFACE || raw) return fail("proxy must reject unrelated interfaces", hr);

    // Slot 73 uses the Xbox descriptor ABI and returns a command-list proxy for
    // the console-only IID. The proxy must keep the native list alive while its
    // console extension slots are called.
    const auto make_list = reinterpret_cast<XboxListCall>(vtable[73]);
    constexpr GUID xbox_list_iid{0xc3827890, 0x4024, 0x474c,
        {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable = {1, &range};
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_ROOT_SIGNATURE_DESC signature{1, &parameter, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* serialized = nullptr;
    hr = D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr);
    if (FAILED(hr) || !serialized) return fail("serialize the root descriptor table", hr);
    Com<ID3DBlob> signature_data(serialized);
    hr = native->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                     __uuidof(ID3D12RootSignature), &raw);
    if (FAILED(hr) || !raw) return fail("create the root descriptor table signature", hr);
    Com<ID3D12RootSignature> root_signature(static_cast<ID3D12RootSignature*>(raw));
    for (const auto type : {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE}) {
        raw = nullptr;
        hr = xbox->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), &raw);
        if (FAILED(hr) || !raw) return fail("create slot 73 test allocator", hr);
        Com<ID3D12CommandAllocator> allocator(static_cast<ID3D12CommandAllocator*>(raw));
        void* allocator_owner = nullptr;
        hr = allocator->GetDevice(__uuidof(ID3D12Device), &allocator_owner);
        Com<ID3D12Device> allocator_device(static_cast<ID3D12Device*>(allocator_owner));
        if (FAILED(hr) || allocator_device.get() != xbox.get())
            return fail("Xbox allocator must return its Xbox device", hr);
        const Slot* allocator_slots = nullptr;
        std::memcpy(&allocator_slots, allocator.get(), sizeof(allocator_slots));
        using AllocationCallback = void (WINAPI*)(ID3D12CommandAllocator*, const void*, void*);
        reinterpret_cast<AllocationCallback>(allocator_slots[9])(allocator.get(), nullptr, nullptr);
        const UINT desc[] = {static_cast<UINT>(type), 2, 1, 0};
        struct {
            UINT_PTR before = 0x11223344;
            void* out;
            UINT_PTR after = 0xaabbccdd;
        } result{0x11223344, xbox.get(), 0xaabbccdd};
        hr = make_list(xbox.get(), desc, allocator.get(), nullptr, &xbox_list_iid, &result.out);
        if (FAILED(hr) || !result.out || result.before != 0x11223344 || result.after != 0xaabbccdd)
            return fail("slot 73 must create the Xbox command-list proxy", hr);
        Com<ID3D12GraphicsCommandList> xbox_list(
            static_cast<ID3D12GraphicsCommandList*>(result.out));
        const Slot* list_vtable = nullptr;
        std::memcpy(&list_vtable, xbox_list.get(), sizeof(list_vtable));
        using XboxListStateCall = void (WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT64);
        const GUID xbox_list5_iid{0x55050859, 0x4024, 0x474c,
            {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};
        void* queried = nullptr;
        hr = xbox_list->QueryInterface(xbox_list5_iid, &queried);
        if (FAILED(hr) || queried != xbox_list.get()) return fail("Xbox command-list QI for list5", hr);
        static_cast<IUnknown*>(queried)->Release();
        auto list131 = reinterpret_cast<XboxListStateCall>(list_vtable[131]);
        auto list132 = reinterpret_cast<XboxListStateCall>(list_vtable[132]);
        list131(xbox_list.get(), 0xc3c0, 0x80020000, 0, 0xffffffffff00ull);
        list132(xbox_list.get(), 0x700000, 0, 0, 0xffffffffff00ull);
        if (xbox_list->Close() != S_OK) return fail("Xbox command-list proxy initial Close");
        using ResetX = HRESULT (WINAPI*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*,
                                          ID3D12PipelineState*, UINT);
        hr = reinterpret_cast<ResetX>(list_vtable[139])(xbox_list.get(), allocator.get(), nullptr, 0);
        if (FAILED(hr)) return fail("Xbox slot 139 must reopen a closed list", hr);
        using SetHeaps = void (WINAPI*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
        using SetRoot = void (WINAPI*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
        using SetRootTable = void (WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
        const bool graphics = type == D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12DescriptorHeap* xbox_heaps[] = {nullptr, sampler_heap.get()};
        reinterpret_cast<SetHeaps>(list_vtable[32])(xbox_list.get(), 2, xbox_heaps);
        reinterpret_cast<SetRoot>(list_vtable[graphics ? 34 : 33])(xbox_list.get(), root_signature.get());
        reinterpret_cast<SetRootTable>(list_vtable[graphics ? 36 : 35])(xbox_list.get(), 0, {gpu});
        if (xbox_list->Close() != S_OK) return fail("Xbox command-list proxy Close");
        hr = make_list(xbox.get(), desc, allocator.get(), nullptr, &__uuidof(ID3D12CommandQueue),
                       &result.out);
        if (hr != E_NOINTERFACE || result.out) return fail("slot 73 must reject an unrelated IID", hr);
        hr = make_list(xbox.get(), desc, allocator.get(), nullptr, &xbox_list_iid, nullptr);
        if (hr != E_POINTER) return fail("slot 73 must reject a null output", hr);

        const auto& desktop_list_iid = __uuidof(ID3D12GraphicsCommandList);
        const UINT chained_desc[] = {desc[0], 6, 1, 0};
        hr = make_list(xbox.get(), chained_desc, allocator.get(), nullptr, &desktop_list_iid, &raw);
        if (FAILED(hr) || !raw) return fail("create a chained list with the desktop IID", hr);
        Com<ID3D12GraphicsCommandList> chained_list(static_cast<ID3D12GraphicsCommandList*>(raw));
        const Slot* chained_slots = nullptr;
        std::memcpy(&chained_slots, chained_list.get(), sizeof(chained_slots));
        if (chained_slots != list_vtable) return fail("chained list must use the Xbox recording ABI");
        if (FAILED(chained_list->Close())) return fail("close the chained list");
        const UINT invalid_descs[][4] = {
            {99, 2, 1, 0}, // unsupported list type
            {static_cast<UINT>(type), 2, 0, 0}, // node mask zero is not a console descriptor
        };
        for (auto& invalid : invalid_descs) {
            result.out = xbox.get();
            hr = make_list(xbox.get(), invalid, allocator.get(), nullptr, &desktop_list_iid,
                           &result.out);
            if (hr != E_INVALIDARG || result.out) return fail("slot 73 must reject unknown descriptors", hr);
        }
        hr = make_list(xbox.get(), desc, allocator.get(), nullptr, &desktop_list_iid, &result.out);
        if (FAILED(hr) || !result.out || result.before != 0x11223344 || result.after != 0xaabbccdd)
            return fail("slot 73 desktop IID must create a real command list", hr);
        Com<ID3D12GraphicsCommandList> list(static_cast<ID3D12GraphicsCommandList*>(result.out));
        ID3D12DescriptorHeap* heaps[] = {sampler_heap.get()};
        list->SetDescriptorHeaps(1, heaps);
        if (graphics) {
            list->SetGraphicsRootSignature(root_signature.get());
            list->SetGraphicsRootDescriptorTable(0, {gpu});
        } else {
            list->SetComputeRootSignature(root_signature.get());
            list->SetComputeRootDescriptorTable(0, {gpu});
        }

        const UINT queue_desc[]{static_cast<UINT>(type), 0, 0, xbox->GetNodeCount() == 1 ? 0u : 1u};
        raw = nullptr;
        hr = queue_call(xbox.get(), queue_desc, __uuidof(ID3D12CommandQueue), &raw);
        if (FAILED(hr) || !raw) return fail("create matching slot 48 queue for slot 73", hr);
        Com<ID3D12CommandQueue> queue(static_cast<ID3D12CommandQueue*>(raw));
        if (check_desktop_list(xbox.get(), queue.get(), allocator.get(), list.get(), type)) return 1;
    }

    // Arguments beyond the four Windows x64 argument registers must also survive the thunk.
    const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                       D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = 64;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = xbox->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buffer,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                     __uuidof(ID3D12Resource), &raw);
    if (FAILED(hr) || !raw) return fail("pass through CreateCommittedResource", hr);
    static_cast<ID3D12Resource*>(raw)->Release();

    if (present_test::check_present_x(xbox.get(), native.get())) return 1;

    std::printf("[t41] PASS: %s, slot 8 queue, slot 14 descriptor heap, heap types 1/2/3, slot 48 queue/list proxies, slot 73 Xbox list extensions and GPU copies, IUnknown identity, native passthrough\n",
                iid == &kDevice11 ? "ID3D12Device11" : "ID3D12Device");
    return 0;
}
