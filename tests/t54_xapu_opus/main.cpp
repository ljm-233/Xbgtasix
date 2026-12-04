// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>
#include <opus/opus.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

extern "C" {
HRESULT WINAPI XApuConnect(const UINT*, unsigned char*, size_t*);
HRESULT WINAPI XApuDisconnect(size_t);
HRESULT WINAPI XApuEnqueueCommand(size_t, const unsigned char*, UINT*);
HRESULT WINAPI XApuDequeueResult(size_t, unsigned char*);
UINT WINAPI XApuGetResultCount(size_t, UINT*);
}

template <class T>
void store(unsigned char* bytes, size_t offset, T value) {
    std::memcpy(bytes + offset, &value, sizeof(value));
}

template <class T>
T load(const unsigned char* bytes, size_t offset) {
    T value{};
    std::memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

int main() {
    const auto fail = [](const char* why) {
        std::fprintf(stderr, "[t54] FAIL %s\n", why);
        return 1;
    };
    constexpr UINT config[] = {1, 1, 1, 0x10000, 0, 12};
    unsigned char region[16]{};
    size_t handle = 0;
    if (FAILED(XApuConnect(config, region, &handle)) || !handle) return fail("connect Opus");
    auto* memory = load<unsigned char*>(region, 0);
    const auto event = load<HANDLE>(region, 8);
    if (!memory || !event) return fail("connection memory and event");

    unsigned char command[0x40]{};
    unsigned char result[0x50]{};
    store(command, 0, 1u);
    store(command, 8, 0x11u);
    store(command, 12, 1u);
    store(command, 24, 2u);
    UINT submitted = 0;
    if (FAILED(XApuEnqueueCommand(handle, command, &submitted)) || submitted != 1 ||
        XApuGetResultCount(handle, nullptr) != 1 || WaitForSingleObject(event, 1000) != WAIT_OBJECT_0)
        return fail("activate and signal");
    if (XApuEnqueueCommand(handle, command, nullptr) != static_cast<HRESULT>(0x8ac81000u))
        return fail("enforce per-stream depth");
    if (FAILED(XApuDequeueResult(handle, result)) || load<UINT>(result, 8) != 0x11 ||
        load<HRESULT>(result, 44) != S_OK) return fail("read activate result");

    constexpr UINT frames = 960;
    std::array<float, frames * 2> signal{};
    for (UINT i = 0; i < frames; ++i) {
        signal[i * 2] = 0.4f * std::sin(0.07f * i);
        signal[i * 2 + 1] = 0.15f * std::cos(0.12f * i);
    }
    int opus_error = 0;
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &opus_error), opus_encoder_destroy);
    if (!encoder) return fail("create the test Opus encoder");
    const int encoded = opus_encode_float(encoder.get(), signal.data(), frames, memory, 4096);
    if (encoded <= 0) return fail("encode a non-silent stereo packet");

    auto* output = memory + 4096;
    constexpr UINT output_bytes = frames * 2 * sizeof(float);
    std::memset(command, 0, sizeof(command));
    store(command, 0, 3u);
    store(command, 8, 0x22u);
    store(command, 28, 1.0f);
    store(command, 36, frames);
    store(command, 40, static_cast<UINT>(encoded));
    store(command, 44, static_cast<const unsigned char*>(memory));
    store(command, 52, output_bytes);
    store(command, 56, output);
    output[output_bytes] = 0xa5;
    if (FAILED(XApuEnqueueCommand(handle, command, &submitted)) || submitted != 2 ||
        FAILED(XApuDequeueResult(handle, result)) || load<HRESULT>(result, 44) != S_OK ||
        load<UINT>(result, 48) != frames || load<UINT>(result, 52) != output_bytes ||
        load<void*>(result, 56) != output || output[output_bytes] != 0xa5)
        return fail("decode a stereo packet within the guest buffer");
    double left = 0, right = 0;
    for (UINT i = 0; i < frames; ++i) {
        const float l = load<float>(output, i * sizeof(float));
        const float r = load<float>(output, (frames + i) * sizeof(float));
        left += l * l;
        right += r * r;
    }
    if (left <= 1 || right <= 1 || left <= right) return fail("non-silent deinterleaved PCM");
    UINT dequeued = 0;
    if (XApuGetResultCount(handle, &dequeued) || dequeued != 2 ||
        FAILED(XApuDisconnect(handle)) || XApuDisconnect(handle) != E_INVALIDARG)
        return fail("drain and close the connection");
    std::puts("[t54] PASS Opus packet decoded to non-silent stereo PCM");
    return 0;
}
