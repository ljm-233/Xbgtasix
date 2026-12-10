// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "xbgtasix/trace.h"

namespace xbgtasix::d3d12::detail {

struct ShaderRootWord {
    UINT index, slot, kind, dword;
};

struct ShaderTableView {
    UINT slot, byte_offset;
    UINT constant_bytes;
};

struct ShaderSampler {
    UINT filter;
    UINT address[3];
    FLOAT bias;
    UINT anisotropy, comparison, border;
    FLOAT min_lod, max_lod;
};

struct ShaderView {
    const void* code = nullptr;
    SIZE_T code_size = 0;
    const ShaderRootWord* words = nullptr;
    SIZE_T word_count = 0;
    const ShaderSampler* samplers = nullptr;
    SIZE_T sampler_count = 0;
    const UINT8* cbvs = nullptr;
    SIZE_T cbv_count = 0;
    const UINT8* srvs = nullptr;
    SIZE_T srv_count = 0;
    const UINT8* uavs = nullptr;
    SIZE_T uav_count = 0;
    UINT user_dwords = 0;
    UINT table_status = 0;
    const ShaderTableView* table_views = nullptr;
    SIZE_T table_view_count = 0;
};
static_assert(sizeof(ShaderView) == 120);

struct RootViewBinding {
    D3D12_ROOT_PARAMETER_TYPE kind;
    UINT guest_slot, host_param;
};

struct StageBindings {
    ShaderView shader;
    UINT constants = UINT_MAX;
    std::vector<RootViewBinding> views;
};

class PipelineBindings final : public IUnknown {
public:
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::array<StageBindings, 2> stages;
    bool compute = false;
    bool rectangles = false;
    bool root_uav_bias = false;

    HRESULT WINAPI QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG WINAPI AddRef() override { return ++refs_; }
    ULONG WINAPI Release() override {
        const ULONG count = --refs_;
        if (!count) delete this;
        return count;
    }

private:
    std::atomic<ULONG> refs_{1};
};

inline constexpr GUID kTranslatedBindings{
    0x3521a8ea, 0xe7bc, 0x49f4, {0x94, 0xb9, 0x6e, 0x9e, 0x0f, 0xcc, 0x9e, 0x47}
};
inline constexpr UINT kGuestRootSlots = 64;
inline constexpr UINT kMaxRootWords = 64;

inline Microsoft::WRL::ComPtr<PipelineBindings> pipeline_bindings(ID3D12PipelineState* pso) {
    Microsoft::WRL::ComPtr<PipelineBindings> result;
#if defined(XBGTASIX_SHADER_BRIDGE)
    IUnknown* data = nullptr;
    UINT size = sizeof(data);
    if (pso && SUCCEEDED(pso->GetPrivateData(kTranslatedBindings, &size, &data))) {
        result.Attach(static_cast<PipelineBindings*>(data));
    }
#else
    (void)pso;
#endif
    return result;
}

class StreamRootCache {
public:
    HRESULT get(ID3D12Device* device, ID3DBlob* blob,
                Microsoft::WRL::ComPtr<ID3D12RootSignature>& result) {
        const auto* bytes = static_cast<const char*>(blob->GetBufferPointer());
        const auto size = blob->GetBufferSize();
        const std::string key(bytes, size);
        std::lock_guard lock(mutex_);
        if (const auto it = roots_.find(key); it != roots_.end()) {
            result = it->second;
            return S_OK;
        }
        const HRESULT hr = device->CreateRootSignature(0, bytes, size, IID_PPV_ARGS(&result));
        if (SUCCEEDED(hr)) roots_.emplace(key, result);
        return hr;
    }

private:
    std::mutex mutex_;
    std::unordered_map<std::string, Microsoft::WRL::ComPtr<ID3D12RootSignature>> roots_;
};

#if defined(XBGTASIX_SHADER_BRIDGE)

extern "C" HRESULT xbgtasix_translate_shader(const void* code, SIZE_T size, UINT kind,
                                             ShaderView* out, char* error, SIZE_T capacity);
extern "C" HRESULT xbgtasix_rectangle_shader(const ShaderView* vertex, const ShaderView* pixel,
                                             const void** code, SIZE_T* size,
                                             char* error, SIZE_T capacity);

// The Xbox stream and the input assembler have distinct enums for rectangles.
inline constexpr UINT kXboxRectanglePipelineType = 19;

template <typename Value>
struct alignas(void*) StreamSubobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE kind;
    Value value;
};
static_assert(sizeof(StreamSubobject<D3D12_SHADER_BYTECODE>) == 24);

inline SIZE_T stream_subobject_size(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE kind) {
    switch (kind) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            return sizeof(StreamSubobject<ID3D12RootSignature*>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
            return sizeof(StreamSubobject<D3D12_SHADER_BYTECODE>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
            return sizeof(StreamSubobject<D3D12_STREAM_OUTPUT_DESC>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
            return sizeof(StreamSubobject<D3D12_BLEND_DESC>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
            return sizeof(StreamSubobject<D3D12_RASTERIZER_DESC>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            return sizeof(StreamSubobject<D3D12_DEPTH_STENCIL_DESC>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
            return sizeof(StreamSubobject<D3D12_DEPTH_STENCIL_DESC1>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
            return sizeof(StreamSubobject<D3D12_INPUT_LAYOUT_DESC>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
            return sizeof(StreamSubobject<D3D12_RT_FORMAT_ARRAY>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
            return sizeof(StreamSubobject<DXGI_SAMPLE_DESC>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            return sizeof(StreamSubobject<D3D12_CACHED_PIPELINE_STATE>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
            return sizeof(StreamSubobject<D3D12_VIEW_INSTANCING_DESC>);
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
            return sizeof(StreamSubobject<UINT>);
        default:
            return 0;
    }
}

inline HRESULT make_stream_root(ID3D12Device* device, StreamRootCache& cache, PipelineBindings& binding) {
    std::vector<D3D12_ROOT_PARAMETER1> params;
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    UINT root_cost = 0;
    for (SIZE_T i = 0; i < binding.stages.size(); ++i) {
        auto& stage = binding.stages[i];
        const auto& shader = stage.shader;
        if (!shader.code) continue;
        const auto visibility = binding.compute ? D3D12_SHADER_VISIBILITY_ALL :
            (i == 0 ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL);
        if (shader.user_dwords != 0) {
            stage.constants = static_cast<UINT>(params.size());
            D3D12_ROOT_PARAMETER1 param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            param.Constants = {0, 0, shader.user_dwords};
            param.ShaderVisibility = visibility;
            params.push_back(param);
            root_cost += shader.user_dwords;
        }
        auto add_views = [&](const UINT8* slots, SIZE_T count, D3D12_ROOT_PARAMETER_TYPE kind) {
            for (SIZE_T n = 0; n < count; ++n) {
                stage.views.push_back({kind, slots[n], static_cast<UINT>(params.size())});
                D3D12_ROOT_PARAMETER1 param{};
                param.ParameterType = kind;
                param.Descriptor = {slots[n], 1, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
                param.ShaderVisibility = visibility;
                params.push_back(param);
                root_cost += 2;
            }
        };
        add_views(shader.cbvs, shader.cbv_count, D3D12_ROOT_PARAMETER_TYPE_CBV);
        add_views(shader.srvs, shader.srv_count, D3D12_ROOT_PARAMETER_TYPE_SRV);
        add_views(shader.uavs, shader.uav_count, D3D12_ROOT_PARAMETER_TYPE_UAV);
        for (SIZE_T n = 0; n < shader.sampler_count; ++n) {
            const auto& s = shader.samplers[n];
            samplers.push_back({
                static_cast<D3D12_FILTER>(s.filter),
                static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.address[0]),
                static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.address[1]),
                static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.address[2]),
                s.bias, s.anisotropy, static_cast<D3D12_COMPARISON_FUNC>(s.comparison),
                static_cast<D3D12_STATIC_BORDER_COLOR>(s.border), s.min_lod, s.max_lod,
                static_cast<UINT>(n), 0, visibility
            });
        }
    }
    if (root_cost > kMaxRootWords) return E_NOTIMPL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    const UINT flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED |
        (binding.compute ? 0 : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    desc.Desc_1_1 = {static_cast<UINT>(params.size()), params.data(),
                    static_cast<UINT>(samplers.size()), samplers.data(),
                    static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(flags)};
    using Serialize = HRESULT (WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    static const auto serialize = reinterpret_cast<Serialize>(
        GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12SerializeVersionedRootSignature"));
    if (!serialize) return E_NOINTERFACE;
    Microsoft::WRL::ComPtr<ID3DBlob> blob, error;
    const HRESULT hr = serialize(&desc, &blob, &error);
    if (FAILED(hr)) {
        static std::atomic<unsigned> failures{0};
        if (error && failures.fetch_add(1) < 12) {
            logf("[d3d12_xs] slot 86 root serialization hr=0x%08lx: %.*s", static_cast<ULONG>(hr),
                 static_cast<int>(error->GetBufferSize()), static_cast<const char*>(error->GetBufferPointer()));
        }
        return hr;
    }
    return cache.get(device, blob.Get(), binding.root);
}

// The translated program adds this byte offset to its raw UAV accesses.
inline constexpr UINT kRootViewBias = 0x103;

inline HRESULT create_translated_compute_pipeline(ID3D12Device* device, StreamRootCache& cache,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC& guest, REFIID iid, ID3D12PipelineState** out) {
    if (iid != __uuidof(ID3D12PipelineState)) return E_NOINTERFACE;
    Microsoft::WRL::ComPtr<PipelineBindings> binding;
    binding.Attach(new PipelineBindings());
    binding->compute = true;
    binding->root_uav_bias = true;
    auto& shader = binding->stages[0].shader;
    char error[256]{};
    HRESULT hr = xbgtasix_translate_shader(guest.CS.pShaderBytecode, guest.CS.BytecodeLength,
                                           D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, &shader,
                                           error, sizeof(error));
    if (hr != S_OK) {
        logf("[d3d12_xs] slot 62 shader translation hr=0x%08lx: %s", static_cast<ULONG>(hr), error);
        return hr == S_FALSE ? E_NOTIMPL : hr;
    }

    // The experimental slot 62 path rebinds raw root UAVs and constants.
    if (shader.srv_count || shader.cbv_count || shader.sampler_count || !shader.uav_count ||
        shader.user_dwords > kMaxRootWords) return E_NOTIMPL;
    UINT64 biases = 0;
    for (SIZE_T i = 0; i < shader.word_count; ++i) {
        const auto& word = shader.words[i];
        if (word.slot >= kGuestRootSlots || word.index >= shader.user_dwords) return E_NOTIMPL;
        if (word.kind == kRootViewBias && word.dword == 0) biases |= UINT64{1} << word.slot;
        else if (word.kind != 0 || word.dword >= kMaxRootWords) return E_NOTIMPL;
    }
    UINT64 views = 0;
    for (SIZE_T i = 0; i < shader.uav_count; ++i) {
        const auto slot = shader.uavs[i];
        if (slot >= kGuestRootSlots) return E_NOTIMPL;
        views |= UINT64{1} << slot;
    }
    if (biases != views) return E_NOTIMPL;

    hr = make_stream_root(device, cache, *binding.Get());
    if (FAILED(hr)) return hr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC host = guest;
    host.pRootSignature = binding->root.Get();
    host.CS = {shader.code, shader.code_size};
    host.CachedPSO = {};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    hr = device->CreateComputePipelineState(&host, IID_PPV_ARGS(&pso));
    if (SUCCEEDED(hr)) hr = pso ? pso->SetPrivateDataInterface(kTranslatedBindings, binding.Get()) : E_FAIL;
    logf("[d3d12_xs] slot 62 translated compute PSO hr=0x%08lx bytes=%zu uavs=%zu words=%zu pso=%p",
         static_cast<ULONG>(hr), shader.code_size, shader.uav_count, shader.word_count,
         static_cast<void*>(pso.Get()));
    if (SUCCEEDED(hr)) *out = pso.Detach();
    return hr;
}

using ReadableSpan = bool (*)(const void*, SIZE_T);

inline HRESULT create_stream_pipeline(ID3D12Device* device, StreamRootCache& cache,
                                      const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid,
                                      void** out, ReadableSpan readable) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!readable(desc, sizeof(*desc)) || !desc->SizeInBytes || desc->SizeInBytes > (64u << 10) ||
        !readable(desc->pPipelineStateSubobjectStream, desc->SizeInBytes)) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Device2> dev2;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dev2));
    if (FAILED(hr)) return hr;

    const auto* source = static_cast<const std::byte*>(desc->pPipelineStateSubobjectStream);
    std::vector<std::byte> stream(source, source + desc->SizeInBytes);
    Microsoft::WRL::ComPtr<PipelineBindings> binding;
    binding.Attach(new PipelineBindings);
    SIZE_T root_at = SIZE_MAX, cache_at = SIZE_MAX, geometry_at = SIZE_MAX, topology_at = SIZE_MAX;
    bool translated = false, native = false, graphics = false, compute = false;
    for (SIZE_T at = 0; at < stream.size();) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE kind{};
        if (stream.size() - at < sizeof(kind)) return E_INVALIDARG;
        std::memcpy(&kind, stream.data() + at, sizeof(kind));
        const SIZE_T bytes = stream_subobject_size(kind);
        if (!bytes) {
            static std::atomic<unsigned> unsupported{0};
            if (unsupported.fetch_add(1) < 12)
                logf("[d3d12_xs] slot 86 unsupported stream subobject %u at %zu", kind, at);
            return E_NOTIMPL;
        }
        if (bytes > stream.size() - at) return E_INVALIDARG;
        auto* entry = stream.data() + at;
        if (kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) root_at = at;
        if (kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) cache_at = at;
        if (kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) geometry_at = at;
        if (kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) topology_at = at;
        if (kind >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS &&
            kind <= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) {
            StreamSubobject<D3D12_SHADER_BYTECODE> shader{};
            std::memcpy(&shader, entry, sizeof(shader));
            if (shader.value.BytecodeLength != 0) {
                if (shader.value.BytecodeLength > (16u << 20) ||
                    !readable(shader.value.pShaderBytecode, shader.value.BytecodeLength)) return E_INVALIDARG;
                compute |= kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS;
                graphics |= kind != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS;
                if (compute && graphics) return E_INVALIDARG;
                if (kind != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS &&
                    kind != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS &&
                    kind != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) return E_NOTIMPL;
                auto& stage = binding->stages[kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ? 1 : 0];
                char error[256]{};
                hr = xbgtasix_translate_shader(shader.value.pShaderBytecode, shader.value.BytecodeLength,
                                               kind, &stage.shader, error, sizeof(error));
                if (FAILED(hr)) {
                    static std::atomic<unsigned> failures{0};
                    if (failures.fetch_add(1) < 24)
                        logf("[d3d12_xs] slot 86 shader stage=%u hr=0x%08lx: %s",
                             kind, static_cast<ULONG>(hr), error);
                    return hr;
                }
                native |= hr == S_FALSE;
                if (hr == S_OK) {
                    translated = true;
                    shader.value = {stage.shader.code, stage.shader.code_size};
                    std::memcpy(entry, &shader, sizeof(shader));
                }
            }
        }
        at += bytes;
    }
    if (!translated) return dev2->CreatePipelineState(desc, iid, out);
    if (native) return E_NOTIMPL;

    binding->compute = compute;
    hr = make_stream_root(device, cache, *binding.Get());
    if (FAILED(hr)) return hr;
    if (topology_at != SIZE_MAX && !compute) {
        StreamSubobject<UINT> topology{};
        std::memcpy(&topology, stream.data() + topology_at, sizeof(topology));
        if (topology.value == kXboxRectanglePipelineType) {
            StreamSubobject<D3D12_SHADER_BYTECODE> geometry{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, {}};
            char error[256]{};
            hr = xbgtasix_rectangle_shader(&binding->stages[0].shader, &binding->stages[1].shader,
                                          &geometry.value.pShaderBytecode, &geometry.value.BytecodeLength,
                                          error, sizeof(error));
            if (FAILED(hr)) {
                static std::atomic<unsigned> failures{0};
                if (failures.fetch_add(1) < 16)
                    logf("[d3d12_xs] slot 86 rectangle shader unavailable hr=0x%08lx: %s",
                         static_cast<ULONG>(hr), error);
                return hr;
            }
            if (geometry_at == SIZE_MAX) {
                geometry_at = stream.size();
                stream.resize(geometry_at + sizeof(geometry));
            }
            std::memcpy(stream.data() + geometry_at, &geometry, sizeof(geometry));
            topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            std::memcpy(stream.data() + topology_at, &topology, sizeof(topology));
            binding->rectangles = true;
        }
    }
    const StreamSubobject<ID3D12RootSignature*> root{
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, binding->root.Get()
    };
    if (root_at == SIZE_MAX) {
        root_at = stream.size();
        stream.resize(root_at + sizeof(root));
    }
    std::memcpy(stream.data() + root_at, &root, sizeof(root));
    if (cache_at != SIZE_MAX) {
        const StreamSubobject<D3D12_CACHED_PIPELINE_STATE> no_cache{
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, {}
        };
        std::memcpy(stream.data() + cache_at, &no_cache, sizeof(no_cache));
    }

    const D3D12_PIPELINE_STATE_STREAM_DESC host{stream.size(), stream.data()};
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    hr = dev2->CreatePipelineState(&host, IID_PPV_ARGS(&pso));
    static std::atomic<unsigned> created{0}, failed{0};
    const unsigned n = (SUCCEEDED(hr) ? created : failed).fetch_add(1) + 1;
    if (n <= 16 || (n & (n - 1)) == 0) {
        logf("[d3d12_xs] slot 86 translated %s stream bytes=%zu pso=%p hr=0x%08lx count=%u",
             compute ? "compute" : (binding->rectangles ? "rectangles" : "graphics"),
             host.SizeInBytes, static_cast<void*>(pso.Get()),
             static_cast<ULONG>(hr), n);
    }
    if (FAILED(hr)) return hr;
    hr = pso->SetPrivateDataInterface(kTranslatedBindings, binding.Get());
    if (FAILED(hr)) return hr;
    return pso->QueryInterface(iid, out);
}

#endif

}  // namespace xbgtasix::d3d12::detail
