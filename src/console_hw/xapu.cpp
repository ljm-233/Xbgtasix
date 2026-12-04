// SPDX-License-Identifier: GPL-3.0-or-later
// Xbox decoder ABI. Command and result layouts were checked against the
// observable xapu calls and the GPL-3.0-or-later Whiplash APU implementation.
#include <windows.h>

#include <cstdint>
#include <cstring>

#ifdef XBGTASIX_WITH_OPUS
#include <opus/opus.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>
#endif

#include "xbgtasix/trace.h"

namespace {
constexpr UINT kDecodeOpus = 1;
constexpr UINT kMaxStreams = 500;
constexpr UINT kMaxMemory = 0x20000000;

#ifdef XBGTASIX_WITH_OPUS
constexpr HRESULT kQueueFull = static_cast<HRESULT>(0x8ac81000u);
constexpr HRESULT kNoResult = static_cast<HRESULT>(0x8ac81001u);
constexpr HRESULT kBadCommand = static_cast<HRESULT>(0x8ac81002u);
constexpr HRESULT kBadStream = static_cast<HRESULT>(0x8ac81003u);
constexpr HRESULT kStreamActive = static_cast<HRESULT>(0x8ac81005u);
constexpr HRESULT kBadPacket = static_cast<HRESULT>(0x8ac81008u);
constexpr UINT kDeinterleave = 4;
constexpr UINT kResultEvent = 8;
constexpr UINT kMaxFrames = 5760;

#pragma pack(push, 1)
struct CommandId {
    UINT kind;
    UINT stream;
    UINT sequence;
    UINT options;
    UINT64 context;
};
struct Process {
    CommandId id;
    FLOAT pitch_ramp;
    FLOAT target_pitch;
    UINT first_frame;
    UINT frame_count;
    UINT input_length;
    const unsigned char* input;
    UINT output_length;
    unsigned char* output;
};
struct Result {
    CommandId id;
    UINT state;
    UINT64 state_data;
    UINT64 usec;
    HRESULT error;
    UINT frames;
    UINT output_length;
    unsigned char* output;
    FLOAT pitch;
    UINT input_length;
    const unsigned char* input;
};
#pragma pack(pop)
static_assert(sizeof(CommandId) == 0x18);
static_assert(sizeof(Process) == 0x40);
static_assert(sizeof(Result) == 0x50);

struct DecoderDeleter {
    void operator()(OpusDecoder* decoder) const { opus_decoder_destroy(decoder); }
};
struct Stream {
    std::unique_ptr<OpusDecoder, DecoderDeleter> decoder;
    UINT channels = 0;
    UINT queued = 0;
};

struct Connection {
    Connection(UINT count, UINT depth, UINT flags)
        : streams(count), results(count * depth), depth(depth), flags(flags) {}
    ~Connection() {
        if (event) CloseHandle(event);
        if (memory) VirtualFree(memory, 0, MEM_RELEASE);
    }
    std::mutex mutex;
    std::vector<Stream> streams;
    std::vector<Result> results;
    size_t head = 0;
    size_t pending = 0;
    UINT submitted = 0;
    UINT dequeued = 0;
    UINT depth;
    UINT flags;
    void* memory = nullptr;
    HANDLE event = nullptr;
    bool open = true;
};

struct Connections {
    std::mutex mutex;
    std::unordered_map<size_t, std::shared_ptr<Connection>> sessions;
    size_t next_handle = 1;
};

Connections& connections() {
    static Connections* instance = new Connections;
    return *instance;
}

std::shared_ptr<Connection> find_connection(size_t handle) {
    auto& all = connections();
    std::lock_guard lock(all.mutex);
    const auto it = all.sessions.find(handle);
    return it == all.sessions.end() ? nullptr : it->second;
}

HRESULT decode(Stream& stream, UINT flags, const Process& command, Result& result) {
    if (!stream.decoder) return kBadStream;
    result.input = command.input;
    result.input_length = command.input_length;
    result.output = command.output;
    if (!command.input || !command.output || !command.input_length ||
        command.input_length > INT32_MAX) return E_INVALIDARG;

    std::array<float, kMaxFrames * 2> pcm;
    const int samples = opus_decode_float(stream.decoder.get(), command.input,
        static_cast<opus_int32>(command.input_length), pcm.data(), kMaxFrames, 0);
    if (samples < 0) return kBadPacket;

    const UINT first = std::min(command.first_frame, static_cast<UINT>(samples));
    const UINT frames = std::min({static_cast<UINT>(samples) - first, command.frame_count,
                                  command.output_length / (4 * stream.channels)});
    const float* input = pcm.data() + first * stream.channels;
    result.frames = frames;
    result.output_length = frames * stream.channels * sizeof(float);
    if (stream.channels == 2 && (flags & kDeinterleave)) {
        for (UINT i = 0; i < frames; ++i) {
            std::memcpy(command.output + i * 4, input + i * 2, 4);
            std::memcpy(command.output + (frames + i) * 4, input + i * 2 + 1, 4);
        }
    } else {
        std::memcpy(command.output, input, result.output_length);
    }
    return S_OK;
}
#endif
}  // namespace

extern "C" {

__declspec(dllexport) HRESULT WINAPI XApuConnect(
    const UINT* params, unsigned char* region, size_t* handle) {
    if (!region || !handle) return E_POINTER;
    *handle = 0;
    std::memset(region, 0, 16);
    if (!params) return E_INVALIDARG;

    UINT config[6];
    std::memcpy(config, params, sizeof(config));
    const auto [codec, streams, depth, memory_size, frame, options] = config;
    if (codec < kDecodeOpus || codec > 3 || !streams || streams > kMaxStreams ||
        !depth || depth > 16 || (options & ~0xfu)) return E_INVALIDARG;
    if (codec != kDecodeOpus && (frame < 0x80 || frame > 0x400 || (frame & 1))) return E_INVALIDARG;
    if (memory_size > kMaxMemory) return E_OUTOFMEMORY;
    if (codec != kDecodeOpus) return E_NOTIMPL;
#ifndef XBGTASIX_WITH_OPUS
    xbgtasix::logf("[xapu] XApuConnect codec=%u streams=%u: build requires a static libopus", codec, streams);
    return E_NOTIMPL;
#else
    if (frame || !memory_size) return E_INVALIDARG;
    try {
        auto connection = std::make_shared<Connection>(streams, depth, options);
        connection->memory = VirtualAlloc(nullptr, memory_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!connection->memory) return E_OUTOFMEMORY;
        if (options & kResultEvent) {
            connection->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!connection->event) return HRESULT_FROM_WIN32(GetLastError());
        }
        {
            auto& all = connections();
            std::lock_guard lock(all.mutex);
            const size_t id = all.next_handle++;
            all.sessions.emplace(id, connection);
            *handle = id;
        }
        std::memcpy(region, &connection->memory, sizeof(connection->memory));
        std::memcpy(region + 8, &connection->event, sizeof(connection->event));
        xbgtasix::logf("[xapu] XApuConnect Opus streams=%u depth=%u memory=0x%x options=0x%x",
                       streams, depth, memory_size, options);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
#endif
}

__declspec(dllexport) HRESULT WINAPI XApuDisconnect(size_t handle) {
#ifndef XBGTASIX_WITH_OPUS
    (void)handle;
    return E_INVALIDARG;
#else
    auto& all = connections();
    std::lock_guard registry_lock(all.mutex);
    const auto it = all.sessions.find(handle);
    if (it == all.sessions.end()) return E_INVALIDARG;
    const auto connection = it->second;
    std::lock_guard lock(connection->mutex);
    if (connection->pending) return kNoResult;
    connection->open = false;
    all.sessions.erase(it);
    return S_OK;
#endif
}

__declspec(dllexport) HRESULT WINAPI XApuEnqueueCommand(
    size_t handle, const unsigned char* command, UINT* sequence) {
    if (sequence) *sequence = 0;
#ifndef XBGTASIX_WITH_OPUS
    (void)handle;
    (void)command;
    return E_INVALIDARG;
#else
    const auto connection = find_connection(handle);
    if (!connection || !command) return E_INVALIDARG;
    const auto started = std::chrono::steady_clock::now();
    std::lock_guard lock(connection->mutex);
    if (!connection->open) return E_INVALIDARG;
    CommandId id{};
    std::memcpy(&id, command, sizeof(id));
    if (id.stream >= connection->streams.size()) return kBadStream;
    auto& stream = connection->streams[id.stream];
    if (stream.queued >= connection->depth) return kQueueFull;
    Result result{};
    result.id = id;
    result.pitch = 1;
    switch (id.kind) {
        case 1: {
            UINT channels = 0;
            std::memcpy(&channels, command + sizeof(id), sizeof(channels));
            if (stream.decoder) result.error = kStreamActive;
            else if (channels == 0 || channels > 2) result.error = E_INVALIDARG;
            else {
                int opus_error = OPUS_OK;
                stream.decoder.reset(opus_decoder_create(48000, static_cast<int>(channels), &opus_error));
                if (!stream.decoder) result.error = opus_error == OPUS_ALLOC_FAIL ? E_OUTOFMEMORY : E_INVALIDARG;
                else stream.channels = channels;
            }
            break;
        }
        case 2:
            stream.decoder.reset();
            break;
        case 3: {
            Process process{};
            std::memcpy(&process, command, sizeof(process));
            result.error = decode(stream, connection->flags, process, result);
            break;
        }
        case 4:
            break;  // The Notify command produces the command result and optional event below.
        case 5:
            if (!stream.decoder) result.error = kBadStream;
            else if (opus_decoder_ctl(stream.decoder.get(), OPUS_RESET_STATE) != OPUS_OK) result.error = E_FAIL;
            break;
        default:
            return kBadCommand;
    }
    result.usec = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count();
    connection->results[(connection->head + connection->pending) % connection->results.size()] = result;
    ++connection->pending;
    ++stream.queued;
    ++connection->submitted;
    if (sequence) *sequence = connection->submitted;
    if ((id.options & 1) && connection->event) SetEvent(connection->event);
    return S_OK;
#endif
}

__declspec(dllexport) HRESULT WINAPI XApuDequeueResult(size_t handle, unsigned char* out) {
#ifndef XBGTASIX_WITH_OPUS
    (void)handle;
    (void)out;
    return E_INVALIDARG;
#else
    const auto connection = find_connection(handle);
    if (!connection) return E_INVALIDARG;
    if (!out) return E_POINTER;
    std::lock_guard lock(connection->mutex);
    if (!connection->open) return E_INVALIDARG;
    if (!connection->pending) return kNoResult;
    const auto& result = connection->results[connection->head];
    std::memcpy(out, &result, sizeof(result));
    --connection->streams[result.id.stream].queued;
    connection->head = (connection->head + 1) % connection->results.size();
    --connection->pending;
    ++connection->dequeued;
    return S_OK;
#endif
}

__declspec(dllexport) UINT WINAPI XApuGetResultCount(size_t handle, UINT* count) {
    if (count) *count = 0;
#ifndef XBGTASIX_WITH_OPUS
    (void)handle;
    return 0;
#else
    const auto connection = find_connection(handle);
    if (!connection) return 0;
    std::lock_guard lock(connection->mutex);
    if (!connection->open) return 0;
    if (count) *count = connection->dequeued;
    return static_cast<UINT>(connection->pending);
#endif
}

}  // extern "C"
