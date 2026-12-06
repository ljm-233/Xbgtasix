// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "diag/device_removed.h"
#include "diag/rgba_readback.h"

namespace xbgtasix::d3d12::detail {

// Public Microsoft samples supply a token, resource count and resource array.
// The Xbox queue ABI places those members at offsets 0, 8 and 16.
struct PresentPlaneHeader {
    UINT64 token;
    UINT resource_count;
    ID3D12Resource* const* resources;
};
static_assert(offsetof(PresentPlaneHeader, resources) == 16);

struct PresentPlacement {
    float left;
    float top;
    float right;
    float bottom;
};

struct PresentPlane {
    PresentPlaneHeader header;
    const RECT* source_rects;
    const PresentPlacement* placements;
    DXGI_COLOR_SPACE_TYPE color_space;
    UINT scale_filter;
    UINT extension_count;
    const void* extensions;
    UINT flags;
};
static_assert(offsetof(PresentPlane, flags) == 64 && sizeof(PresentPlane) == 72);

struct PresentParameters {
    float immediate_threshold;
    UINT view_count;
    UINT extension_count;
    const void* extensions;
    UINT flags;
};
static_assert(offsetof(PresentParameters, flags) == 24 && sizeof(PresentParameters) == 32);

inline bool is_full_surface(const PresentPlane& plane, const D3D12_RESOURCE_DESC& desc) {
    if (plane.color_space != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 || plane.scale_filter ||
        plane.extension_count || plane.flags) return false;
    if (const auto* rect = plane.source_rects) {
        if (rect->left != 0 || rect->top != 0 || rect->right != static_cast<LONG>(desc.Width) ||
            rect->bottom != static_cast<LONG>(desc.Height)) return false;
    }
    if (const auto* placement = plane.placements) {
        if (placement->left != 0 || placement->top != 0 || placement->right != 1 ||
            placement->bottom != 1) return false;
    }
    return true;
}

template <typename T>
class PresentCom {
public:
    PresentCom() = default;
    PresentCom(const PresentCom&) = delete;
    PresentCom& operator=(const PresentCom&) = delete;
    ~PresentCom() { if (ptr_) ptr_->Release(); }
    T* get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    T** out() { return &ptr_; }
private:
    T* ptr_ = nullptr;
};

class PresentWindow {
public:
    ~PresentWindow() {
        if (thread_) {
            SetEvent(stop_);
            WaitForSingleObject(thread_, INFINITE);
            CloseHandle(thread_);
        }
        if (ready_) CloseHandle(ready_);
        if (stop_) CloseHandle(stop_);
    }

    HRESULT open(UINT width, UINT height) {
        xbgtasix::logf("[d3d12_xs] present 诊断：PresentWindow::open(%u, %u) 开始", width, height);
        width_ = static_cast<int>(width);
        height_ = static_cast<int>(height);
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop_) return HRESULT_FROM_WIN32(GetLastError());
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ready_) return HRESULT_FROM_WIN32(GetLastError());
        thread_ = CreateThread(nullptr, 0, &run, this, 0, nullptr);
        if (!thread_) return HRESULT_FROM_WIN32(GetLastError());
        if (WaitForSingleObject(ready_, INFINITE) != WAIT_OBJECT_0)
            return HRESULT_FROM_WIN32(GetLastError());
        xbgtasix::logf("[d3d12_xs] present 诊断：窗口线程就绪 hwnd=%p err=0x%08lx",
                       static_cast<void*>(window_), static_cast<unsigned long>(window_error_));
        return window_error_;
    }

    HWND get() const { return window_; }

private:
    static DWORD WINAPI run(void* context) {
        auto& self = *static_cast<PresentWindow*>(context);
        constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT bounds{0, 0, self.width_, self.height_};
        if (AdjustWindowRectEx(&bounds, style, FALSE, 0)) {
            self.window_ = CreateWindowExW(0, L"STATIC", L"Xbgtasix", style,
                CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left, bounds.bottom - bounds.top,
                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        }
        self.window_error_ = self.window_ ? S_OK : HRESULT_FROM_WIN32(GetLastError());
        SetEvent(self.ready_);
        if (!self.window_) return 0;

        ShowWindow(self.window_, SW_SHOWNOACTIVATE);
        while (MsgWaitForMultipleObjects(1, &self.stop_, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (IsWindow(self.window_)) DestroyWindow(self.window_);
        return 0;
    }

    HANDLE stop_ = nullptr;
    HANDLE ready_ = nullptr;
    HANDLE thread_ = nullptr;
    HWND window_ = nullptr;
    HRESULT window_error_ = E_FAIL;
    int width_ = 0;
    int height_ = 0;
};

// 找游戏自己的顶层窗口。
//
// 为什么需要：主机 PresentX 不带 HWND，当初的做法是自己 CreateWindow 一个
// "Xbgtasix" 窗口来挂交换链。结果是屏幕上出现两个窗口（游戏自己的 + 我们的），
// 而且我们的那个尺寸是按纹理反推的，和游戏窗口对不上。
//
// 判定条件（缺一不可）：
//   * 同一个进程（shim 就在游戏进程里）
//   * WS_VISIBLE 且没有 owner（排除工具窗口/对话框）
//   * 客户区非空
//   * 类名不是 Static（我们自己建的窗口用的就是 STATIC，用它排除，避免 SendMessage 死锁）
// 多个候选时取客户区面积最大的那个。
struct GameWindowSearch {
    HWND best = nullptr;
    LONG best_area = 0;
};

inline BOOL CALLBACK find_game_window_proc(HWND hwnd, LPARAM param) {
    auto* search = reinterpret_cast<GameWindowSearch*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
    // 这里**不能**用 GetWindowTextW：它是跨线程 SendMessage，而此刻游戏 UI 线程
    // 很可能正在等渲染线程（也就是本线程），互等就是死锁 —— 实测现象是日志停在
    // "PresentState::initialize 开始"，60 秒没有任何后续输出。
    // GetClassNameW 只查窗口类名，不走消息，安全。
    wchar_t cls[64] = {0};
    GetClassNameW(hwnd, cls, 64);
    if (_wcsicmp(cls, L"Static") == 0) return TRUE;   // 我们自己建的窗口就是 STATIC
    RECT client{};
    if (!GetClientRect(hwnd, &client)) return TRUE;
    const LONG area = (client.right - client.left) * (client.bottom - client.top);
    if (area <= 0) return TRUE;
    if (area > search->best_area) {
        search->best_area = area;
        search->best = hwnd;
    }
    return TRUE;
}

inline HWND find_visible_game_window() {
    GameWindowSearch search;
    EnumWindows(&find_game_window_proc, reinterpret_cast<LPARAM>(&search));
    return search.best;
}

// 等一小会儿再放弃：实测游戏窗口（Americas）约 8 秒出现、首次 Present 约 20 秒，
// 顺序上安全；但仍留 2 秒重试窗口，避免慢机器上偶发回退成"两个窗口"。
inline HWND find_game_window() {
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (HWND window = find_visible_game_window()) return window;
        Sleep(100);
    }
    return nullptr;
}

class PresentState {
public:
    HRESULT initialize(ID3D12CommandQueue* queue, ID3D12Device* device,
                       const D3D12_RESOURCE_DESC& source, HWND game_window = nullptr) {
        xbgtasix::logf("[d3d12_xs] present 诊断：PresentState::initialize 开始 %ux%u fmt=%d",
                       static_cast<unsigned>(source.Width), source.Height,
                       static_cast<int>(source.Format));
        HRESULT hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(allocator_.out()));
        if (FAILED(hr)) return hr;
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.get(),
            nullptr, IID_PPV_ARGS(list_.out()));
        if (FAILED(hr)) return hr;
        diag::label_gpu_object(list_.get(), L"present copy list");
        hr = list_->Close();
        if (FAILED(hr)) return hr;
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.out()));
        if (FAILED(hr)) return hr;

        // 优先用游戏自己的窗口：PresentX 不带 HWND，自己建窗口会在屏幕上多出
        // 第二个窗口，尺寸也与游戏窗口对不上。找不到才回退（t41 这类独立进程
        // 本来就没有游戏窗口，走的就是回退路径，行为与以前一致）。
        target_ = game_window ? game_window : find_game_window();
        if (target_) {
            RECT client{};
            GetClientRect(target_, &client);
            xbgtasix::logf("[d3d12_xs] present 诊断：复用游戏窗口 hwnd=%p 客户区=%ux%u（纹理 %ux%u）",
                           static_cast<void*>(target_), static_cast<UINT>(client.right - client.left),
                           static_cast<UINT>(client.bottom - client.top),
                           static_cast<unsigned>(source.Width), source.Height);
        } else {
            hr = window_.open(static_cast<UINT>(source.Width), source.Height);
            if (FAILED(hr)) return hr;
            target_ = window_.get();
            owns_window_ = true;
            xbgtasix::logf("[d3d12_xs] present 诊断：没找到游戏窗口，回退为自建窗口 hwnd=%p",
                           static_cast<void*>(target_));
        }
        PresentCom<IDXGIFactory2> factory;
        hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.out()));
        if (FAILED(hr)) return hr;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = static_cast<UINT>(source.Width);
        desc.Height = source.Height;
        desc.Format = source.Format;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        // 复用游戏窗口时，缓冲尺寸(纹理 3840x2160)与窗口客户区通常不一致，
        // 交给 DXGI 拉伸显示。**不随窗口尺寸 ResizeBuffers**：游戏窗口在
        // Proton 下一般不会改尺寸，而重建缓冲要释放所有后备缓冲引用，
        // 时机错一次就是设备移除。真要 1:1 显示时再补。
        desc.Scaling = DXGI_SCALING_STRETCH;
        PresentCom<IDXGISwapChain1> swap;
        xbgtasix::logf("[d3d12_xs] present 诊断：建交换链 queue=%p hwnd=%p %ux%u fmt=%d", queue,
                       static_cast<void*>(target_), desc.Width, desc.Height,
                       static_cast<int>(desc.Format));
        hr = factory->CreateSwapChainForHwnd(queue, target_, &desc, nullptr, nullptr, swap.out());
        if (FAILED(hr)) {
            xbgtasix::logf("[d3d12_xs] present 诊断：CreateSwapChainForHwnd 失败 hr=0x%08lx hwnd=%p",
                           static_cast<unsigned long>(hr), static_cast<void*>(target_));
            return hr;
        }
        // 只关掉 DXGI 对 Alt+Enter 的接管；不要接管游戏自己的窗口过程
        hr = factory->MakeWindowAssociation(target_, DXGI_MWA_NO_ALT_ENTER);
        if (FAILED(hr)) return hr;
        hr = swap->QueryInterface(IID_PPV_ARGS(chain_.out()));
        if (FAILED(hr)) return hr;
        mode_ = desc;
        return S_OK;
    }

    HRESULT present(ID3D12CommandQueue* queue, ID3D12Resource* source,
                    const D3D12_RESOURCE_DESC& desc, UINT sync_interval = 1) {
        // 检查真正挂着交换链的窗口：复用游戏窗口时 window_ 是我们自己的空对象，
        // 拿它做 IsWindow 会恒假、每帧返回 DXGI_ERROR_INVALID_CALL（实测 0x887A0001）。
        if (!IsWindow(target_)) return HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE);
        if (FAILED(copy_error_)) return copy_error_;
        if (desc.Width != mode_.Width || desc.Height != mode_.Height || desc.Format != mode_.Format) {
            const HRESULT hr = chain_->ResizeBuffers(mode_.BufferCount,
                static_cast<UINT>(desc.Width), desc.Height, desc.Format, 0);
            if (FAILED(hr)) return hr;
            mode_.Width = static_cast<UINT>(desc.Width);
            mode_.Height = desc.Height;
            mode_.Format = desc.Format;
        }

        PresentCom<ID3D12Resource> buffer;
        HRESULT hr = chain_->GetBuffer(chain_->GetCurrentBackBufferIndex(),
            IID_PPV_ARGS(buffer.out()));
        if (FAILED(hr)) return hr;
        hr = allocator_->Reset();
        if (FAILED(hr)) return hr;
        hr = list_->Reset(allocator_.get(), nullptr);
        if (FAILED(hr)) return hr;

        // Xbox samples hand the surface over in PRESENT (the same state value
        // as COMMON). The copy runs on the game's original queue and restores
        // both resources before DXGI takes the back buffer.
        D3D12_RESOURCE_BARRIER barriers[]{
            transition(source, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(buffer.get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
        };
        list_->ResourceBarrier(2, barriers);
        list_->CopyResource(buffer.get(), source);
        diag::RgbaReadback pixels;
        bool sampled_back_buffer = false;
        if (diag::readback_enabled() &&
            (consecutive_presents_ < 3 || consecutive_presents_ % 120 == 119)) {
            PresentCom<ID3D12Device> device;
            if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(device.out()))) &&
                pixels.initialize(device.get(), desc, 2)) {
                pixels.record(list_.get(), source, 0);
                const auto to_read = transition(buffer.get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_COPY_SOURCE);
                list_->ResourceBarrier(1, &to_read);
                pixels.record(list_.get(), buffer.get(), 1);
                sampled_back_buffer = true;
            }
        }
        for (auto& barrier : barriers)
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        if (sampled_back_buffer) barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list_->ResourceBarrier(2, barriers);
        hr = list_->Close();
        if (FAILED(hr)) return hr;

        ID3D12CommandList* lists[]{list_.get()};
        queue->ExecuteCommandLists(1, lists);
        hr = queue->Signal(fence_.get(), ++fence_value_);
        if (SUCCEEDED(hr)) {
            // Passing no event performs a blocking wait. The command
            // allocator and both surfaces stay valid through completion.
            hr = fence_->SetEventOnCompletion(fence_value_, nullptr);
            if (SUCCEEDED(hr) && fence_->GetCompletedValue() == UINT64_MAX)
                hr = DXGI_ERROR_DEVICE_REMOVED;
        }
        if (FAILED(hr)) {
            copy_error_ = hr;
            return hr;
        }
        if (sampled_back_buffer) pixels.report("present", consecutive_presents_ + 1);
        hr = chain_->Present(sync_interval, 0);
        if (hr == S_OK) {
            ++consecutive_presents_;
            if (consecutive_presents_ == 1 || consecutive_presents_ % 120 == 0) {
                xbgtasix::logf("[d3d12_xs] DXGI Present consecutive=%llu size=%ux%u format=%u",
                               static_cast<unsigned long long>(consecutive_presents_), mode_.Width,
                               mode_.Height, static_cast<unsigned>(mode_.Format));
            }
        } else {
            consecutive_presents_ = 0;
            static std::atomic<int> seen{0};
            if (seen.fetch_add(1, std::memory_order_relaxed) < 4) {
                xbgtasix::logf("[d3d12_xs] present 诊断：Present(1,0) 失败 hr=0x%08lx",
                               static_cast<unsigned long>(hr));
            }
        }
        return hr;
    }

private:
    static D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource,
            D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER result{};
        result.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        result.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        return result;
    }

    PresentWindow window_;
    HWND target_ = nullptr;      // 交换链挂的窗口：游戏自己的窗口，或回退时我们自建的
    bool owns_window_ = false;   // true 才由 window_ 负责销毁；游戏窗口不能碰
    PresentCom<IDXGISwapChain3> chain_;
    PresentCom<ID3D12CommandAllocator> allocator_;
    PresentCom<ID3D12GraphicsCommandList> list_;
    PresentCom<ID3D12Fence> fence_;
    DXGI_SWAP_CHAIN_DESC1 mode_{};
    UINT64 fence_value_ = 0;
    UINT64 consecutive_presents_ = 0;
    HRESULT copy_error_ = S_OK;
};

inline bool supported_present_texture(const D3D12_RESOURCE_DESC& desc) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        desc.Width != 0 && desc.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        desc.Height != 0 && desc.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        desc.DepthOrArraySize == 1 && desc.MipLevels == 1 &&
        desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0 &&
        (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
}

}  // namespace xbgtasix::d3d12::detail
