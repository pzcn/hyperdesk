#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstdio>
#include <array>
#include "time_util.hpp"

namespace oss {

using Microsoft::WRL::ComPtr;

struct CapturedGpuFrame {
    ID3D11Texture2D* nv12_tex = nullptr; // GPU-resident NV12 texture ready for zero-copy HW encode
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t capture_qpc_us = 0;
    int32_t  cursor_x = -1;
    int32_t  cursor_y = -1;
    bool     is_new_desktop_frame = false;
};

// Full GPU-resident Desktop Duplication (IDXGIOutputDuplication) + ID3D11VideoProcessor BGRA->NV12 pipeline
// Zero CPU RAM readback!
class GpuDesktopCapturer {
public:
    bool init(uint32_t output_index = 0, uint32_t target_w = 0, uint32_t target_h = 0, bool allow_synthetic_fallback = false) {
        output_index_ = output_index;
        req_w_ = target_w;
        req_h_ = target_h;
        allow_synthetic_ = allow_synthetic_fallback;
        synthetic_mode_ = false;

        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        if (HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL)) {
            SetThreadDesktop(desk);
            CloseDesktop(desk);
        }

        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

        // Find adapter + output matching output_index
        ComPtr<IDXGIAdapter1> chosen_adapter;
        ComPtr<IDXGIOutput> chosen_output;
        uint32_t global_idx = 0;

        for (UINT a = 0;; ++a) {
            ComPtr<IDXGIAdapter1> adp;
            if (factory->EnumAdapters1(a, &adp) == DXGI_ERROR_NOT_FOUND) break;
            for (UINT o = 0;; ++o) {
                ComPtr<IDXGIOutput> out;
                if (adp->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
                if (global_idx == output_index) {
                    chosen_adapter = adp;
                    chosen_output = out;
                    break;
                }
                ++global_idx;
            }
            if (chosen_output) break;
        }

        if (!chosen_adapter || !chosen_output) {
            std::printf("[Capture] Display output %u not found.\n", output_index);
            return false;
        }

        DXGI_ADAPTER_DESC1 adesc{};
        chosen_adapter->GetDesc1(&adesc);
        std::wprintf(L"[Capture] Binding GPU Adapter: %s (VRAM: %llu MB)\n",
                     adesc.Description, static_cast<unsigned long long>(adesc.DedicatedVideoMemory / (1024 * 1024)));

        D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL fl_out{};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

        HRESULT hr = D3D11CreateDevice(
            chosen_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            flags, fls, 2, D3D11_SDK_VERSION, &device_, &fl_out, &context_);
        if (FAILED(hr)) {
            std::printf("[Capture] D3D11CreateDevice failed: 0x%08lX\n", hr);
            return false;
        }

        // Enable D3D11 multithread protection (shared zero-copy with Hardware MFT encoder thread!)
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_.As(&mt))) {
            mt->SetMultithreadProtected(TRUE);
        }

        adapter_ = chosen_adapter;
        return init_duplicator_and_vp(chosen_output.Get());
    }

    bool reinit_after_mode_change() {
        dupl_.Reset();
        last_bgra_tex_.Reset();
        bgra_in_view_.Reset();
        vp_.Reset();
        vp_enum_.Reset();
        for (auto& t : nv12_pool_) t.Reset();
        for (auto& v : nv12_out_views_) v.Reset();

        ComPtr<IDXGIOutput> out;
        if (!adapter_ || FAILED(adapter_->EnumOutputs(0, &out))) {
            return init(output_index_, req_w_, req_h_);
        }
        return init_duplicator_and_vp(out.Get());
    }

    // Captures or re-uses latest GPU desktop frame and converts BGRA -> NV12 on GPU VideoProcessor (<0.2ms)
    bool capture_frame(CapturedGpuFrame& out_frame, uint32_t wait_ms = 2) {
        bool got_new = false;
        if (synthetic_mode_) {
            render_synthetic_gpu_frame();
            got_new = true;
        } else {
            if (!dupl_ && !reinit_after_mode_change()) return false;

            DXGI_OUTDUPL_FRAME_INFO fi{};
            ComPtr<IDXGIResource> res;
            HRESULT hr = dupl_->AcquireNextFrame(wait_ms, &fi, &res);

            if (SUCCEEDED(hr)) {
                if (fi.PointerPosition.Visible) {
                    cursor_x_ = fi.PointerPosition.Position.x;
                    cursor_y_ = fi.PointerPosition.Position.y;
                }
                ComPtr<ID3D11Texture2D> src_tex;
                if (res && SUCCEEDED(res.As(&src_tex))) {
                    D3D11_TEXTURE2D_DESC desc{};
                    src_tex->GetDesc(&desc);
                    if (!last_bgra_tex_) {
                        D3D11_TEXTURE2D_DESC copy_desc = desc;
                        copy_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                        copy_desc.MiscFlags = 0;
                        copy_desc.CPUAccessFlags = 0;
                        copy_desc.Usage = D3D11_USAGE_DEFAULT;
                        device_->CreateTexture2D(&copy_desc, nullptr, &last_bgra_tex_);
                    }
                    if (last_bgra_tex_) {
                        context_->CopyResource(last_bgra_tex_.Get(), src_tex.Get());
                        got_new = true;
                    }
                }
                dupl_->ReleaseFrame();
            } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                // Desktop static within this sub-interval; fallback to cursor pos via Win32 + cached GPU texture
                POINT pt{};
                if (GetCursorPos(&pt)) {
                    cursor_x_ = pt.x - desktop_rect_.left;
                    cursor_y_ = pt.y - desktop_rect_.top;
                }
            } else if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
                reinit_after_mode_change();
                return false;
            } else {
                return false;
            }
        }

        if (!last_bgra_tex_) return false;

        // Convert cached BGRA desktop texture -> ring-buffered NV12 GPU texture via pre-cached D3D11 VideoProcessor views (0 COM allocs!)
        size_t slot = pool_idx_++ % nv12_pool_.size();
        ID3D11Texture2D* dst_nv12 = nv12_pool_[slot].Get();
        if (!convert_bgra_to_nv12(last_bgra_tex_.Get(), slot)) return false;

        out_frame.nv12_tex = dst_nv12;
        out_frame.width = out_w_;
        out_frame.height = out_h_;
        out_frame.capture_qpc_us = qpc_us();
        out_frame.cursor_x = cursor_x_;
        out_frame.cursor_y = cursor_y_;
        out_frame.is_new_desktop_frame = got_new;
        return true;
    }

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    uint32_t width() const { return out_w_; }
    uint32_t height() const { return out_h_; }
    uint32_t native_hz() const { return native_hz_; }

private:
    bool init_duplicator_and_vp(IDXGIOutput* output) {
        DXGI_OUTPUT_DESC odesc{};
        output->GetDesc(&odesc);
        desktop_rect_ = odesc.DesktopCoordinates;
        src_w_ = static_cast<uint32_t>(desktop_rect_.right - desktop_rect_.left);
        src_h_ = static_cast<uint32_t>(desktop_rect_.bottom - desktop_rect_.top);

        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsExW(odesc.DeviceName, ENUM_CURRENT_SETTINGS, &dm, 0) && dm.dmDisplayFrequency > 1) {
            native_hz_ = dm.dmDisplayFrequency;
        }

        // Align output dimensions to even pixels for NV12
        out_w_ = ((req_w_ ? req_w_ : src_w_) & ~1u);
        out_h_ = ((req_h_ ? req_h_ : src_h_) & ~1u);

        ComPtr<IDXGIOutput5> out5;
        HRESULT hr = E_FAIL;
        if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&out5)))) {
            const DXGI_FORMAT fmts[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
            hr = out5->DuplicateOutput1(device_.Get(), 0, 1, fmts, &dupl_);
        }
        if (FAILED(hr)) {
            ComPtr<IDXGIOutput1> out1;
            if (FAILED(output->QueryInterface(IID_PPV_ARGS(&out1)))) return false;
            hr = out1->DuplicateOutput(device_.Get(), &dupl_);
            if (FAILED(hr)) {
                if (allow_synthetic_) {
                    std::printf("[Capture] DuplicateOutput returned 0x%08lX (non-interactive/locked session); using GPU synthetic 4K pattern for benchmark.\n", hr);
                    synthetic_mode_ = true;
                    D3D11_TEXTURE2D_DESC td{};
                    td.Width = src_w_;
                    td.Height = src_h_;
                    td.MipLevels = 1;
                    td.ArraySize = 1;
                    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    td.SampleDesc.Count = 1;
                    td.Usage = D3D11_USAGE_DEFAULT;
                    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    if (FAILED(device_->CreateTexture2D(&td, nullptr, &last_bgra_tex_)) ||
                        FAILED(device_->CreateRenderTargetView(last_bgra_tex_.Get(), nullptr, &synth_rtv_))) {
                        return false;
                    }
                } else {
                    std::printf("[Capture] DuplicateOutput failed: 0x%08lX\n", hr);
                    return false;
                }
            }
        }

        if (FAILED(device_.As(&video_dev_)) || FAILED(context_.As(&video_ctx_))) {
            std::printf("[Capture] ID3D11VideoDevice unavailable.\n");
            return false;
        }

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC vp_desc{};
        vp_desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        vp_desc.InputWidth = src_w_;
        vp_desc.InputHeight = src_h_;
        vp_desc.OutputWidth = out_w_;
        vp_desc.OutputHeight = out_h_;
        vp_desc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

        if (FAILED(video_dev_->CreateVideoProcessorEnumerator(&vp_desc, &vp_enum_)) ||
            FAILED(video_dev_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_))) {
            std::printf("[Capture] CreateVideoProcessor failed.\n");
            return false;
        }

        // Set BT.709 color space for sharp desktop reproduction
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
        cs.Usage = 0;
        cs.RGB_Range = 0;     // Full range RGB input
        cs.YCbCr_Matrix = 1;  // BT.709
        cs.Nominal_Range = 2; // 0..255 full-range YUV
        video_ctx_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &cs);
        video_ctx_->VideoProcessorSetOutputColorSpace(vp_.Get(), &cs);

        // Pre-allocate ring of 6 GPU-resident NV12 textures + cached VideoProcessorOutputViews (0 per-frame allocs!)
        for (size_t i = 0; i < nv12_pool_.size(); ++i) {
            auto& tex = nv12_pool_[i];
            D3D11_TEXTURE2D_DESC td{};
            td.Width = out_w_;
            td.Height = out_h_;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_NV12;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex))) {
                td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex))) {
                    std::printf("[Capture] Failed to allocate NV12 GPU texture pool.\n");
                    return false;
                }
            }
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
            ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            ovd.Texture2D.MipSlice = 0;
            if (FAILED(video_dev_->CreateVideoProcessorOutputView(tex.Get(), vp_enum_.Get(), &ovd, &nv12_out_views_[i]))) {
                return false;
            }
        }

        std::printf("[Capture] Ready: Desktop %ux%u @ %uHz -> GPU NV12 %ux%u (Zero-Copy VRAM)\n",
                    src_w_, src_h_, native_hz_, out_w_, out_h_);
        return true;
    }

    bool convert_bgra_to_nv12(ID3D11Texture2D* bgra, size_t slot) {
        if (!bgra_in_view_) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.FourCC = 0;
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            if (FAILED(video_dev_->CreateVideoProcessorInputView(bgra, vp_enum_.Get(), &ivd, &bgra_in_view_)))
                return false;
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = bgra_in_view_.Get();

        return SUCCEEDED(video_ctx_->VideoProcessorBlt(vp_.Get(), nv12_out_views_[slot].Get(), 0, 1, &stream));
    }

    void render_synthetic_gpu_frame() {
        if (!synth_rtv_) return;
        float t = static_cast<float>(synth_counter_++ % 360) / 360.0f;
        float rgba[4] = {
            0.2f + 0.6f * t,
            0.3f + 0.5f * (1.0f - t),
            0.4f + 0.4f * ((synth_counter_ & 31) / 31.0f),
            1.0f
        };
        context_->ClearRenderTargetView(synth_rtv_.Get(), rgba);
    }

    uint32_t output_index_ = 0;
    uint32_t req_w_ = 0, req_h_ = 0;
    uint32_t src_w_ = 0, src_h_ = 0;
    uint32_t out_w_ = 0, out_h_ = 0;
    uint32_t native_hz_ = 60;
    bool allow_synthetic_ = false;
    bool synthetic_mode_ = false;
    uint64_t synth_counter_ = 0;
    RECT desktop_rect_{};
    int32_t cursor_x_ = -1, cursor_y_ = -1;

    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGIOutputDuplication> dupl_;
    ComPtr<ID3D11VideoDevice> video_dev_;
    ComPtr<ID3D11VideoContext> video_ctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    ComPtr<ID3D11VideoProcessor> vp_;

    ComPtr<ID3D11Texture2D> last_bgra_tex_;
    ComPtr<ID3D11VideoProcessorInputView> bgra_in_view_;
    ComPtr<ID3D11RenderTargetView> synth_rtv_;
    std::array<ComPtr<ID3D11Texture2D>, 6> nv12_pool_;
    std::array<ComPtr<ID3D11VideoProcessorOutputView>, 6> nv12_out_views_;
    size_t pool_idx_ = 0;
};

} // namespace oss
