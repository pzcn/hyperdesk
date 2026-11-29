#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <functional>
#include <string>
#include <cstdio>
#include "../shared/protocol.hpp"
#include "../shared/holosplit_codec.hpp"

namespace oss {

using Microsoft::WRL::ComPtr;

// Ultra-low-latency D3D11 Flip-Discard Tearing-Enabled Viewer Renderer
class D3D11LowLatencyViewer {
public:
    using InputCallback = std::function<void(const InputEventMsg&)>;

    bool init(uint32_t stream_w, uint32_t stream_h, bool headless, InputCallback on_input, bool enable_input_default) {
        stream_w_ = stream_w;
        stream_h_ = stream_h;
        headless_ = headless;
        on_input_ = std::move(on_input);
        forward_input_ = enable_input_default;

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL fl_out{};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     flags, fls, 2, D3D11_SDK_VERSION, &device_, &fl_out, &context_))) {
            return false;
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);

        if (headless_) return true;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &D3D11LowLatencyViewer::wnd_proc_static;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = L"OpenSuperScreenViewerWnd";
        RegisterClassExW(&wc);

        int scr_w = GetSystemMetrics(SM_CXSCREEN);
        int scr_h = GetSystemMetrics(SM_CYSCREEN);
        win_w_ = std::min<uint32_t>(stream_w, static_cast<uint32_t>(scr_w * 85 / 100));
        win_h_ = std::min<uint32_t>(stream_h, static_cast<uint32_t>(scr_h * 85 / 100));

        RECT rc{0, 0, static_cast<LONG>(win_w_), static_cast<LONG>(win_h_)};
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);

        hwnd_ = CreateWindowExW(
            0, wc.lpszClassName, L"OpenSuperScreen LAN Viewer (Initializing...)",
            WS_OVERLAPPEDWINDOW | WS_VISIBLE,
            CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
            nullptr, nullptr, wc.hInstance, this);
        if (!hwnd_) return false;

        ComPtr<IDXGIDevice1> dxgi_dev;
        device_.As(&dxgi_dev);
        if (dxgi_dev) dxgi_dev->SetMaximumFrameLatency(1);

        ComPtr<IDXGIFactory2> factory2;
        CreateDXGIFactory1(IID_PPV_ARGS(&factory2));
        ComPtr<IDXGIFactory5> factory5;
        if (SUCCEEDED(factory2.As(&factory5))) {
            BOOL allow = FALSE;
            if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) {
                allow_tearing_ = (allow == TRUE);
            }
        }

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = win_w_;
        scd.Height = win_h_;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.Flags = allow_tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

        if (FAILED(factory2->CreateSwapChainForHwnd(device_.Get(), hwnd_, &scd, nullptr, nullptr, &swapchain_))) {
            return false;
        }
        factory2->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);

        return init_video_processor(stream_w_, stream_h_);
    }

    bool pump_messages() {
        if (headless_) return !closed_;
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                closed_ = true;
                return false;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return !closed_;
    }

    void upload_holo_region(uint32_t px, uint32_t py, uint32_t pw, uint32_t ph,
                            const uint8_t* bgra, size_t stride) {
        if (headless_ || !device_ || !context_ || pw == 0 || ph == 0) return;
        if (!holo_atlas_tex_) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = stream_w_;
            td.Height = stream_h_;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            std::vector<uint8_t> zeros(static_cast<size_t>(stream_w_) * stream_h_ * 4, 0);
            D3D11_SUBRESOURCE_DATA init{ zeros.data(), stream_w_ * 4, 0 };
            if (FAILED(device_->CreateTexture2D(&td, &init, &holo_atlas_tex_))) return;
        }
        D3D11_BOX box{};
        box.left   = px;
        box.top    = py;
        box.right  = std::min<UINT>(px + pw, stream_w_);
        box.bottom = std::min<UINT>(py + ph, stream_h_);
        box.front = 0;
        box.back = 1;
        if (box.left >= box.right || box.top >= box.bottom) return;
        context_->UpdateSubresource(holo_atlas_tex_.Get(), 0, &box, bgra, static_cast<UINT>(stride), 0);
    }

    // Presents decoded GPU NV12 texture + overlays 100% lossless HoloSplit RGB 4:4:4 static tiles
    bool present_nv12(ID3D11Texture2D* gpu_tex, UINT subresource_idx,
                      const uint8_t* cpu_nv12, size_t cpu_len,
                      const HoloSplitReceiver* holo = nullptr) {
        if (headless_) return true;
        if (!swapchain_ || !video_dev_ || !video_ctx_ || !vp_) return false;

        ID3D11Texture2D* src_tex = gpu_tex;
        UINT src_sub = subresource_idx;

        if (!src_tex && cpu_nv12 && cpu_len >= stream_w_ * stream_h_ * 3 / 2) {
            if (!staging_nv12_) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = stream_w_;
                td.Height = stream_h_;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_NV12;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                device_->CreateTexture2D(&td, nullptr, &staging_nv12_);
            }
            if (staging_nv12_) {
                context_->UpdateSubresource(staging_nv12_.Get(), 0, nullptr, cpu_nv12, stream_w_, 0);
                src_tex = staging_nv12_.Get();
                src_sub = 0;
            }
        }
        if (!src_tex) return false;

        ComPtr<ID3D11Texture2D> backbuf;
        if (FAILED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&backbuf)))) return false;

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = src_sub;

        ComPtr<ID3D11VideoProcessorInputView> in_view;
        if (FAILED(video_dev_->CreateVideoProcessorInputView(src_tex, vp_enum_.Get(), &ivd, &in_view)))
            return false;

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ovd.Texture2D.MipSlice = 0;

        ComPtr<ID3D11VideoProcessorOutputView> out_view;
        if (FAILED(video_dev_->CreateVideoProcessorOutputView(backbuf.Get(), vp_enum_.Get(), &ovd, &out_view)))
            return false;

        RECT dst_rc{0, 0, static_cast<LONG>(win_w_), static_cast<LONG>(win_h_)};
        video_ctx_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &dst_rc);

        D3D11_VIDEO_PROCESSOR_STREAM st{};
        st.Enable = TRUE;
        st.pInputSurface = in_view.Get();
        video_ctx_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst_rc);

        if (FAILED(video_ctx_->VideoProcessorBlt(vp_.Get(), out_view.Get(), 0, 1, &st)))
            return false;

        // Composite solidified bit-exact RGB 4:4:4 static tiles ONLY when HoloSplit session is active
        if (holo && holo->session_id() != 0 && holo_atlas_tex_ &&
            win_w_ == stream_w_ && win_h_ == stream_h_ && holo->lossless_coverage_pct() > 0.0) {
            const uint8_t* state = holo->tile_state_data();
            uint16_t cols = holo->cols(), rows = holo->rows();
            for (uint16_t ty = 0; ty < rows; ++ty) {
                uint16_t tx = 0;
                while (tx < cols) {
                    if (state[static_cast<size_t>(ty) * cols + tx] != 1) { ++tx; continue; }
                    uint16_t run_start = tx;
                    while (tx < cols && state[static_cast<size_t>(ty) * cols + tx] == 1) ++tx;
                    UINT px0 = static_cast<UINT>(run_start) * kHoloTileSize;
                    UINT px1 = std::min<UINT>(stream_w_, static_cast<UINT>(tx) * kHoloTileSize);
                    UINT py0 = static_cast<UINT>(ty) * kHoloTileSize;
                    UINT py1 = std::min<UINT>(stream_h_, py0 + kHoloTileSize);
                    D3D11_BOX box{px0, py0, 0, px1, py1, 1};
                    context_->CopySubresourceRegion(backbuf.Get(), 0, px0, py0, 0, holo_atlas_tex_.Get(), 0, &box);
                }
            }
        }

        UINT present_flags = allow_tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0;
        swapchain_->Present(0, present_flags);
        return true;
    }

    void set_title_hud(const wchar_t* text) {
        if (hwnd_ && !headless_) SetWindowTextW(hwnd_, text);
    }

    void reset_holo_atlas() {
        holo_atlas_tex_.Reset();
    }

    ID3D11Device* device() const { return device_.Get(); }
    bool input_enabled() const { return forward_input_; }

private:
    bool init_video_processor(uint32_t in_w, uint32_t in_h) {
        if (FAILED(device_.As(&video_dev_)) || FAILED(context_.As(&video_ctx_))) return false;
        vp_.Reset();
        vp_enum_.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = in_w;
        desc.InputHeight = in_h;
        desc.OutputWidth = std::max<uint32_t>(win_w_, 64);
        desc.OutputHeight = std::max<uint32_t>(win_h_, 64);
        desc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

        if (FAILED(video_dev_->CreateVideoProcessorEnumerator(&desc, &vp_enum_)) ||
            FAILED(video_dev_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_))) {
            return false;
        }
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
        in_cs.Usage = 0;
        in_cs.YCbCr_Matrix = 1;  // BT.709
        in_cs.Nominal_Range = 1; // 16..235 studio range NV12
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
        out_cs.Usage = 0;
        out_cs.RGB_Range = 0;    // Full range RGB (0..255)
        out_cs.YCbCr_Matrix = 1;
        out_cs.Nominal_Range = 2;
        video_ctx_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &in_cs);
        video_ctx_->VideoProcessorSetOutputColorSpace(vp_.Get(), &out_cs);
        return true;
    }

    void toggle_fullscreen() {
        if (!hwnd_) return;
        DWORD style = GetWindowLongW(hwnd_, GWL_STYLE);
        if (!fullscreen_) {
            GetWindowRect(hwnd_, &saved_window_rect_);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
            SetWindowLongW(hwnd_, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd_, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen_ = true;
        } else {
            SetWindowLongW(hwnd_, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd_, nullptr,
                         saved_window_rect_.left, saved_window_rect_.top,
                         saved_window_rect_.right - saved_window_rect_.left,
                         saved_window_rect_.bottom - saved_window_rect_.top,
                         SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen_ = false;
        }
    }

    static LRESULT CALLBACK wnd_proc_static(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        D3D11LowLatencyViewer* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<D3D11LowLatencyViewer*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<D3D11LowLatencyViewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->wnd_proc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_DESTROY:
                closed_ = true;
                PostQuitMessage(0);
                return 0;
            case WM_SIZE: {
                uint32_t nw = LOWORD(lp), nh = HIWORD(lp);
                if (nw > 0 && nh > 0 && swapchain_) {
                    win_w_ = nw;
                    win_h_ = nh;
                    swapchain_->ResizeBuffers(0, win_w_, win_h_, DXGI_FORMAT_UNKNOWN,
                                              allow_tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
                    init_video_processor(stream_w_, stream_h_);
                }
                return 0;
            }
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN: {
                if (wp == VK_F11) {
                    toggle_fullscreen();
                    return 0;
                }
                if (wp == VK_F8) {
                    forward_input_ = !forward_input_;
                    return 0;
                }
                if (forward_input_ && on_input_) {
                    InputEventMsg ev{};
                    ev.hdr.kind = static_cast<uint8_t>(PacketKind::InputEvent);
                    ev.input_kind = static_cast<uint8_t>(InputKind::KeyScancode);
                    ev.scancode = static_cast<uint16_t>((lp >> 16) & 0xFF);
                    ev.button_or_down = 0x80 | (((lp >> 24) & 1) ? 0x40 : 0);
                    on_input_(ev);
                }
                return 0;
            }
            case WM_KEYUP:
            case WM_SYSKEYUP: {
                if (forward_input_ && on_input_ && wp != VK_F11 && wp != VK_F8) {
                    InputEventMsg ev{};
                    ev.hdr.kind = static_cast<uint8_t>(PacketKind::InputEvent);
                    ev.input_kind = static_cast<uint8_t>(InputKind::KeyScancode);
                    ev.scancode = static_cast<uint16_t>((lp >> 16) & 0xFF);
                    ev.button_or_down = (((lp >> 24) & 1) ? 0x40 : 0);
                    on_input_(ev);
                }
                return 0;
            }
            case WM_MOUSEMOVE: {
                if (forward_input_ && on_input_ && win_w_ > 1 && win_h_ > 1) {
                    int x = GET_X_LPARAM(lp);
                    int y = GET_Y_LPARAM(lp);
                    InputEventMsg ev{};
                    ev.hdr.kind = static_cast<uint8_t>(PacketKind::InputEvent);
                    ev.input_kind = static_cast<uint8_t>(InputKind::MouseMoveAbs);
                    ev.x_or_dx = std::clamp(x * 65535 / static_cast<int>(win_w_ - 1), 0, 65535);
                    ev.y_or_dy = std::clamp(y * 65535 / static_cast<int>(win_h_ - 1), 0, 65535);
                    on_input_(ev);
                }
                return 0;
            }
            case WM_LBUTTONDOWN: case WM_LBUTTONUP:
            case WM_RBUTTONDOWN: case WM_RBUTTONUP:
            case WM_MBUTTONDOWN: case WM_MBUTTONUP: {
                if (forward_input_ && on_input_) {
                    InputEventMsg ev{};
                    ev.hdr.kind = static_cast<uint8_t>(PacketKind::InputEvent);
                    ev.input_kind = static_cast<uint8_t>(InputKind::MouseButton);
                    uint8_t btn = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) ? 1 :
                                  (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 2 : 3;
                    bool down = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN);
                    ev.button_or_down = (down ? 0x80 : 0x00) | btn;
                    on_input_(ev);
                }
                return 0;
            }
            case WM_MOUSEWHEEL: {
                if (forward_input_ && on_input_) {
                    InputEventMsg ev{};
                    ev.hdr.kind = static_cast<uint8_t>(PacketKind::InputEvent);
                    ev.input_kind = static_cast<uint8_t>(InputKind::MouseWheel);
                    ev.wheel_delta = GET_WHEEL_DELTA_WPARAM(wp);
                    on_input_(ev);
                }
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    uint32_t stream_w_ = 1920, stream_h_ = 1080;
    uint32_t win_w_ = 1280, win_h_ = 720;
    bool headless_ = false;
    bool closed_ = false;
    bool allow_tearing_ = false;
    bool fullscreen_ = false;
    bool forward_input_ = false;
    RECT saved_window_rect_{};
    HWND hwnd_ = nullptr;
    InputCallback on_input_;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain1> swapchain_;
    ComPtr<ID3D11VideoDevice> video_dev_;
    ComPtr<ID3D11VideoContext> video_ctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    ComPtr<ID3D11Texture2D> staging_nv12_;
    ComPtr<ID3D11Texture2D> holo_atlas_tex_;
};

} // namespace oss
