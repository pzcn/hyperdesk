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
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <array>
#include <string>
#include <vector>
#include "../shared/protocol.hpp"
#include "time_util.hpp"

namespace oss {

using Microsoft::WRL::ComPtr;

struct HoloMoveRect {
    int32_t src_x = 0;
    int32_t src_y = 0;
    RECT dst{};
};

struct CapturedGpuFrame {
    ID3D11Texture2D* nv12_tex = nullptr; // GPU-resident NV12 texture ready for zero-copy HW encode
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t capture_qpc_us = 0;
    int32_t  cursor_x = -1;
    int32_t  cursor_y = -1;
    bool     is_new_desktop_frame = false;
    bool     has_damage_rects = false;
    bool     is_unscaled_1to1 = false;
    std::vector<HoloMoveRect> move_rects;
    std::vector<RECT> dirty_rects;
};

struct HoloReadbackBox {
    bool active = false;
    uint32_t left = 0;
    uint32_t top = 0;
    uint32_t right = 0;
    uint32_t bottom = 0;
    uint64_t req_gen = 0;
};

// Full GPU-resident Desktop Duplication (IDXGIOutputDuplication) + ID3D11VideoProcessor BGRA->NV12 pipeline
// Zero CPU RAM readback!
class GpuDesktopCapturer {
public:
    ~GpuDesktopCapturer() { shutdown(); }

    void reset_capture_pipeline() {
        dupl_.Reset();
        last_bgra_tex_.Reset();
        scaled_bgra_tex_.Reset();
        scaled_bgra_view_.Reset();
        bgra_in_view_.Reset();
        synth_rtv_.Reset();
        vp_.Reset();
        vp_bgra_.Reset();
        vp_enum_.Reset();
        for (auto& t : nv12_pool_) t.Reset();
        for (auto& v : nv12_out_views_) v.Reset();
        for (auto& s : staging_bgra_) s.Reset();
        stage_written_ = 0;
        stage_read_ = 0;
        staged_box_[0] = HoloReadbackBox{};
        staged_box_[1] = HoloReadbackBox{};
        pool_idx_ = 0;
        had_first_frame_ = false;
        need_initial_emit_ = false;
        synth_initialized_ = false;
        synth_counter_ = 0;
    }

    void shutdown() {
        reset_capture_pipeline();
        video_ctx_.Reset();
        video_dev_.Reset();
        context1_.Reset();
        context_.Reset();
        device_.Reset();
        adapter_.Reset();
        desktop_rect_ = {};
        src_w_ = src_h_ = 0;
        out_w_ = out_h_ = 0;
        synthetic_mode_ = false;
    }

    bool init(uint32_t output_index = 0, uint32_t target_w = 0, uint32_t target_h = 0,
              bool allow_synthetic_fallback = false, const wchar_t* preferred_device = nullptr) {
        std::wstring pref_copy = (preferred_device && preferred_device[0]) ? preferred_device : L"";
        shutdown();

        output_index_ = output_index;
        req_w_ = target_w;
        req_h_ = target_h;
        allow_synthetic_ = allow_synthetic_fallback;
        preferred_device_ = std::move(pref_copy);

        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        if (HDESK desk = OpenInputDesktop(0, FALSE, GENERIC_ALL)) {
            SetThreadDesktop(desk);
            CloseDesktop(desk);
        }

        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

        // Find adapter + output matching preferred_device_ (first priority), primary (0,0) when index==0,
        // or the output_index-th AttachedToDesktop output.
        ComPtr<IDXGIAdapter1> chosen_adapter;
        ComPtr<IDXGIOutput> chosen_output;
        ComPtr<IDXGIAdapter1> primary_adapter;
        ComPtr<IDXGIOutput> primary_output;
        ComPtr<IDXGIAdapter1> indexed_adapter;
        ComPtr<IDXGIOutput> indexed_output;
        uint32_t attached_idx = 0;

        for (UINT a = 0;; ++a) {
            ComPtr<IDXGIAdapter1> adp;
            if (factory->EnumAdapters1(a, &adp) == DXGI_ERROR_NOT_FOUND) break;
            for (UINT o = 0;; ++o) {
                ComPtr<IDXGIOutput> out;
                if (adp->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC od{};
                if (FAILED(out->GetDesc(&od)) || !od.AttachedToDesktop) continue;

                if (!preferred_device_.empty() && _wcsicmp(od.DeviceName, preferred_device_.c_str()) == 0) {
                    chosen_adapter = adp;
                    chosen_output = out;
                    break;
                }
                if (!primary_output && od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0) {
                    primary_adapter = adp;
                    primary_output = out;
                }
                if (attached_idx == output_index) {
                    indexed_adapter = adp;
                    indexed_output = out;
                }
                ++attached_idx;
            }
            if (chosen_output) break;
        }

        if (!chosen_output) {
            if (output_index == 0 && primary_output) {
                chosen_adapter = primary_adapter;
                chosen_output = primary_output;
            } else if (indexed_output) {
                chosen_adapter = indexed_adapter;
                chosen_output = indexed_output;
            } else if (primary_output) {
                chosen_adapter = primary_adapter;
                chosen_output = primary_output;
            }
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
        reset_capture_pipeline();

        ComPtr<IDXGIOutput> matched;
        if (adapter_) {
            uint32_t attached_idx = 0;
            for (UINT o = 0;; ++o) {
                ComPtr<IDXGIOutput> out;
                if (adapter_->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC od{};
                if (FAILED(out->GetDesc(&od)) || !od.AttachedToDesktop) continue;
                if (!preferred_device_.empty()) {
                    if (_wcsicmp(od.DeviceName, preferred_device_.c_str()) == 0) {
                        matched = out;
                        break;
                    }
                } else if (output_index_ == 0 && od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0) {
                    matched = out;
                    break;
                } else if (attached_idx == output_index_) {
                    matched = out;
                    break;
                }
                ++attached_idx;
            }
        }
        if (!matched) {
            return init(output_index_, req_w_, req_h_, allow_synthetic_,
                        preferred_device_.empty() ? nullptr : preferred_device_.c_str());
        }
        return init_duplicator_and_vp(matched.Get());
    }

    void set_static_synthetic(bool v) { static_synthetic_ = v; }

    // Captures or re-uses latest GPU desktop frame, extracts DXGI move/dirty rects, and converts BGRA -> NV12 (<0.2ms)
    bool capture_frame(CapturedGpuFrame& out_frame, uint32_t wait_ms = 2) {
        out_frame.move_rects.clear();
        out_frame.dirty_rects.clear();
        out_frame.has_damage_rects = false;
        out_frame.is_unscaled_1to1 = (src_w_ == out_w_ && src_h_ == out_h_);

        bool got_new = false;
        if (synthetic_mode_) {
            got_new = render_synthetic_gpu_frame(out_frame);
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
                const bool desktop_updated = (fi.LastPresentTime.QuadPart != 0) || !had_first_frame_;
                if (desktop_updated && res) {
                    ComPtr<ID3D11Texture2D> src_tex;
                    if (SUCCEEDED(res.As(&src_tex))) {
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
                            need_initial_emit_ = false;
                        }
                    }

                    if (!had_first_frame_) {
                        if (got_new) {
                            had_first_frame_ = true;
                        }
                        out_frame.has_damage_rects = false; // Initial frame dirties full screen
                    } else if (fi.TotalMetadataBufferSize > 0) {
                        extract_dxgi_damage_rects(fi.TotalMetadataBufferSize, out_frame);
                    } else {
                        out_frame.has_damage_rects = false;
                    }
                } else {
                    // Cursor-only AcquireNextFrame: zero pixel changes
                    got_new = false;
                    out_frame.has_damage_rects = true;
                }
                dupl_->ReleaseFrame();
            } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                POINT pt{};
                if (GetCursorPos(&pt)) {
                    cursor_x_ = pt.x - desktop_rect_.left;
                    cursor_y_ = pt.y - desktop_rect_.top;
                }
                out_frame.has_damage_rects = true;
            } else if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
                reinit_after_mode_change();
                return false;
            } else {
                return false;
            }
        }

        if (!got_new && need_initial_emit_ && last_bgra_tex_) {
            got_new = true;
            need_initial_emit_ = false;
            out_frame.has_damage_rects = false;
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

    // Drains completed regional BGRA staging reads (D3D11_MAP_FLAG_DO_NOT_WAIT) and copies ONLY req_box
    // when HoloSplit requests pixel readback for newly-settled damaged tiles (0ms cost when idle or in heavy motion!).
    template <typename Fn>
    void poll_and_request_holo_bgra(const HoloReadbackBox& req_box, Fn&& on_bgra_mapped) {
        if (!last_bgra_tex_) return;

        while (stage_read_ < stage_written_) {
            size_t rslot = static_cast<size_t>(stage_read_ & 1ULL);
            ID3D11Texture2D* stg = staging_bgra_[rslot].Get();
            if (!stg || !staged_box_[rslot].active) {
                ++stage_read_;
                continue;
            }
            D3D11_MAPPED_SUBRESOURCE bmap{};
            if (FAILED(context_->Map(stg, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &bmap))) {
                break;
            }
            on_bgra_mapped(static_cast<const uint8_t*>(bmap.pData), bmap.RowPitch, staged_box_[rslot]);
            context_->Unmap(stg, 0);
            ++stage_read_;
        }

        if (!req_box.active || (stage_written_ - stage_read_) >= 2ULL) return;
        if (req_box.left >= req_box.right || req_box.top >= req_box.bottom) return;

        HoloReadbackBox clipped{};
        clipped.left = std::min(req_box.left, out_w_);
        clipped.top = std::min(req_box.top, out_h_);
        clipped.right = std::min(req_box.right, out_w_);
        clipped.bottom = std::min(req_box.bottom, out_h_);
        clipped.req_gen = req_box.req_gen;
        if (clipped.left >= clipped.right || clipped.top >= clipped.bottom) return;

        size_t wslot = static_cast<size_t>(stage_written_ & 1ULL);
        ID3D11Texture2D* dst_stg = staging_bgra_[wslot].Get();
        if (!dst_stg) return;

        ID3D11Texture2D* src_tex = nullptr;
        if (src_w_ == out_w_ && src_h_ == out_h_) {
            src_tex = last_bgra_tex_.Get();
        } else if (vp_bgra_ && scaled_bgra_tex_ && scaled_bgra_view_ && bgra_in_view_) {
            RECT full_rc{ 0, 0, static_cast<LONG>(out_w_), static_cast<LONG>(out_h_) };
            RECT target_rc{
                static_cast<LONG>(clipped.left), static_cast<LONG>(clipped.top),
                static_cast<LONG>(clipped.right), static_cast<LONG>(clipped.bottom)
            };
            video_ctx_->VideoProcessorSetStreamDestRect(vp_bgra_.Get(), 0, TRUE, &full_rc);
            video_ctx_->VideoProcessorSetOutputTargetRect(vp_bgra_.Get(), TRUE, &target_rc);
            D3D11_VIDEO_PROCESSOR_STREAM st{};
            st.Enable = TRUE;
            st.pInputSurface = bgra_in_view_.Get();
            if (SUCCEEDED(video_ctx_->VideoProcessorBlt(vp_bgra_.Get(), scaled_bgra_view_.Get(), 0, 1, &st))) {
                src_tex = scaled_bgra_tex_.Get();
            }
        }
        if (!src_tex) return;

        clipped.active = true;
        D3D11_BOX box{ clipped.left, clipped.top, 0, clipped.right, clipped.bottom, 1 };
        context_->CopySubresourceRegion(dst_stg, 0, clipped.left, clipped.top, 0, src_tex, 0, &box);
        staged_box_[wslot] = clipped;
        ++stage_written_;
    }

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    uint32_t width() const { return out_w_; }
    uint32_t height() const { return out_h_; }
    uint32_t src_width() const { return src_w_; }
    uint32_t src_height() const { return src_h_; }
    uint32_t native_hz() const { return native_hz_; }
    RECT desktop_rect() const { return desktop_rect_; }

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
                    std::printf("[Capture] DuplicateOutput returned 0x%08lX (non-interactive/locked session); using GPU hybrid static+motion pattern.\n", hr);
                    synthetic_mode_ = true;
                    synth_initialized_ = false;
                    // Synthesize directly at target out_w_ x out_h_
                    src_w_ = out_w_;
                    src_h_ = out_h_;
                    D3D11_TEXTURE2D_DESC td{};
                    td.Width = out_w_;
                    td.Height = out_h_;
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

        // Convert Full RGB (0..255) desktop -> BT.709 Studio (16..235) NV12 matching hardware encoder/VideoToolbox
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
        in_cs.Usage = 0;
        in_cs.RGB_Range = 0;     // Full range RGB input (0..255)
        in_cs.YCbCr_Matrix = 1;  // BT.709
        in_cs.Nominal_Range = 2; // 0..255

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
        out_cs.Usage = 0;
        out_cs.RGB_Range = 0;
        out_cs.YCbCr_Matrix = 1;  // BT.709
        out_cs.Nominal_Range = 1; // 16..235 studio range NV12
        video_ctx_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &in_cs);
        video_ctx_->VideoProcessorSetOutputColorSpace(vp_.Get(), &out_cs);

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

        // Allocate double-buffered CPU-readable staging BGRA textures for non-blocking HoloSplit tile hashing
        for (size_t i = 0; i < staging_bgra_.size(); ++i) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = out_w_;
            sd.Height = out_h_;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            device_->CreateTexture2D(&sd, nullptr, &staging_bgra_[i]);
        }
        if (src_w_ != out_w_ || src_h_ != out_h_) {
            D3D11_TEXTURE2D_DESC sb{};
            sb.Width = out_w_;
            sb.Height = out_h_;
            sb.MipLevels = 1;
            sb.ArraySize = 1;
            sb.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sb.SampleDesc.Count = 1;
            sb.Usage = D3D11_USAGE_DEFAULT;
            sb.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (SUCCEEDED(device_->CreateTexture2D(&sb, nullptr, &scaled_bgra_tex_)) &&
                SUCCEEDED(video_dev_->CreateVideoProcessor(vp_enum_.Get(), 0, &vp_bgra_))) {
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                video_dev_->CreateVideoProcessorOutputView(scaled_bgra_tex_.Get(), vp_enum_.Get(), &ovd, &scaled_bgra_view_);
                video_ctx_->VideoProcessorSetStreamColorSpace(vp_bgra_.Get(), 0, &in_cs);
                video_ctx_->VideoProcessorSetOutputColorSpace(vp_bgra_.Get(), &in_cs);
            }
        }
        context_.As(&context1_);

        if (!synthetic_mode_) {
            seed_initial_desktop_frame(odesc.DeviceName);
        }

        std::wprintf(L"[Capture] Ready: %s (%ux%u @ %uHz) -> GPU NV12 %ux%u (Zero-Copy VRAM)\n",
                     odesc.DeviceName, src_w_, src_h_, native_hz_, out_w_, out_h_);
        return true;
    }

    void seed_initial_desktop_frame(const wchar_t* dev_name) {
        if (!dupl_ || src_w_ == 0 || src_h_ == 0) return;

        // 1. Try DXGI AcquireNextFrame with a 60ms initial budget first
        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dupl_->AcquireNextFrame(60, &fi, &res);
        if (SUCCEEDED(hr)) {
            if (fi.PointerPosition.Visible) {
                cursor_x_ = fi.PointerPosition.Position.x;
                cursor_y_ = fi.PointerPosition.Position.y;
            }
            if (fi.LastPresentTime.QuadPart != 0 && res) {
                ComPtr<ID3D11Texture2D> src_tex;
                if (SUCCEEDED(res.As(&src_tex))) {
                    D3D11_TEXTURE2D_DESC desc{};
                    src_tex->GetDesc(&desc);
                    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    desc.MiscFlags = 0;
                    desc.CPUAccessFlags = 0;
                    desc.Usage = D3D11_USAGE_DEFAULT;
                    if (SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &last_bgra_tex_))) {
                        context_->CopyResource(last_bgra_tex_.Get(), src_tex.Get());
                        had_first_frame_ = true;
                        need_initial_emit_ = true;
                    }
                }
            }
            dupl_->ReleaseFrame();
        }
        if (last_bgra_tex_) return;

        // 2. Static desktop fallback: seed Frame 1 via single GDI BitBlt so idle desktops show immediately (<15ms)
        HDC src_dc = nullptr;
        bool created_dc = false;
        int copy_x = 0, copy_y = 0;
        if (dev_name && dev_name[0]) {
            src_dc = CreateDCW(L"DISPLAY", dev_name, nullptr, nullptr);
            created_dc = (src_dc != nullptr);
        }
        if (!src_dc) {
            src_dc = GetDC(nullptr);
            copy_x = desktop_rect_.left;
            copy_y = desktop_rect_.top;
        }
        if (!src_dc) return;

        HDC mem_dc = CreateCompatibleDC(src_dc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(src_w_);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(src_h_); // Top-down BGRA
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* dib_bits = nullptr;
        HBITMAP bmp = mem_dc ? CreateDIBSection(src_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0) : nullptr;
        if (bmp && dib_bits) {
            HGDIOBJ old_obj = SelectObject(mem_dc, bmp);
            if (BitBlt(mem_dc, 0, 0, static_cast<int>(src_w_), static_cast<int>(src_h_),
                       src_dc, copy_x, copy_y, SRCCOPY)) {
                auto* px = static_cast<uint32_t*>(dib_bits);
                size_t total_px = static_cast<size_t>(src_w_) * src_h_;
                for (size_t i = 0; i < total_px; ++i) {
                    px[i] |= 0xFF000000U;
                }
                D3D11_TEXTURE2D_DESC td{};
                td.Width = src_w_;
                td.Height = src_h_;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &last_bgra_tex_))) {
                    context_->UpdateSubresource(last_bgra_tex_.Get(), 0, nullptr, dib_bits, src_w_ * 4, 0);
                    need_initial_emit_ = true;
                    std::printf("[Capture] Seeded initial static desktop frame via GDI snapshot (%ux%u).\n",
                                src_w_, src_h_);
                }
            }
            SelectObject(mem_dc, old_obj);
        }
        if (bmp) DeleteObject(bmp);
        if (mem_dc) DeleteDC(mem_dc);
        if (created_dc) DeleteDC(src_dc);
        else ReleaseDC(nullptr, src_dc);
    }

    RECT scale_rect_to_out(const RECT& r) const {
        if (src_w_ == 0 || src_h_ == 0) return RECT{0, 0, 0, 0};
        if (src_w_ == out_w_ && src_h_ == out_h_) {
            return RECT{
                std::clamp<LONG>(r.left, 0, static_cast<LONG>(out_w_)),
                std::clamp<LONG>(r.top, 0, static_cast<LONG>(out_h_)),
                std::clamp<LONG>(r.right, 0, static_cast<LONG>(out_w_)),
                std::clamp<LONG>(r.bottom, 0, static_cast<LONG>(out_h_))
            };
        }
        int64_t l = (static_cast<int64_t>(r.left)   * out_w_) / src_w_ - 1;
        int64_t t = (static_cast<int64_t>(r.top)    * out_h_) / src_h_ - 1;
        int64_t ri = (static_cast<int64_t>(r.right)  * out_w_ + src_w_ - 1) / src_w_ + 1;
        int64_t b = (static_cast<int64_t>(r.bottom) * out_h_ + src_h_ - 1) / src_h_ + 1;
        return RECT{
            static_cast<LONG>(std::clamp<int64_t>(l, 0, out_w_)),
            static_cast<LONG>(std::clamp<int64_t>(t, 0, out_h_)),
            static_cast<LONG>(std::clamp<int64_t>(ri, 0, out_w_)),
            static_cast<LONG>(std::clamp<int64_t>(b, 0, out_h_))
        };
    }

    void extract_dxgi_damage_rects(UINT total_meta_bytes, CapturedGpuFrame& out_frame) {
        if (meta_buf_.size() < total_meta_bytes) {
            meta_buf_.resize(total_meta_bytes);
        }
        UINT move_bytes = total_meta_bytes;
        HRESULT mhr = dupl_->GetFrameMoveRects(
            move_bytes, reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(meta_buf_.data()), &move_bytes);
        if (FAILED(mhr)) {
            out_frame.has_damage_rects = false;
            return;
        }
        UINT move_cnt = move_bytes / sizeof(DXGI_OUTDUPL_MOVE_RECT);
        const auto* moves = reinterpret_cast<const DXGI_OUTDUPL_MOVE_RECT*>(meta_buf_.data());
        for (UINT i = 0; i < move_cnt; ++i) {
            if (out_frame.is_unscaled_1to1) {
                HoloMoveRect mr{};
                mr.src_x = moves[i].SourcePoint.x;
                mr.src_y = moves[i].SourcePoint.y;
                mr.dst = scale_rect_to_out(moves[i].DestinationRect);
                if (mr.dst.left < mr.dst.right && mr.dst.top < mr.dst.bottom) {
                    out_frame.move_rects.push_back(mr);
                }
            } else {
                RECT r = scale_rect_to_out(moves[i].DestinationRect);
                if (r.left < r.right && r.top < r.bottom) {
                    out_frame.dirty_rects.push_back(r);
                }
            }
        }

        UINT dirty_avail = (total_meta_bytes > move_bytes) ? (total_meta_bytes - move_bytes) : 0;
        UINT dirty_bytes = dirty_avail;
        if (dirty_avail > 0) {
            HRESULT dhr = dupl_->GetFrameDirtyRects(
                dirty_bytes, reinterpret_cast<RECT*>(meta_buf_.data() + move_bytes), &dirty_bytes);
            if (FAILED(dhr)) {
                out_frame.has_damage_rects = false;
                return;
            }
            UINT dirty_cnt = dirty_bytes / sizeof(RECT);
            const auto* dirties = reinterpret_cast<const RECT*>(meta_buf_.data() + move_bytes);
            for (UINT i = 0; i < dirty_cnt; ++i) {
                RECT r = scale_rect_to_out(dirties[i]);
                if (r.left < r.right && r.top < r.bottom) {
                    out_frame.dirty_rects.push_back(r);
                }
            }
        }
        out_frame.has_damage_rects = true;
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

    // Hybrid Desktop Pattern for selftest: 90%+ crisp static IDE + colored syntax bars, bottom-right moving video box
    bool render_synthetic_gpu_frame(CapturedGpuFrame& out_frame) {
        if (!synth_rtv_) return false;
        if (!synth_initialized_) {
            std::vector<uint8_t> init_bgra(static_cast<size_t>(out_w_) * out_h_ * 4, 0xFF);
            for (uint32_t y = 0; y < out_h_; ++y) {
                uint8_t* row = init_bgra.data() + static_cast<size_t>(y) * out_w_ * 4;
                for (uint32_t x = 0; x < out_w_; ++x) {
                    bool sidebar = (x < out_w_ / 6);
                    bool code_line = ((y % 24) >= 6 && (y % 24) <= 18) && ((x % 14) < 9) && (x > out_w_ / 6 + 32);
                    uint8_t r = 30, g = 30, b = 34;
                    if (sidebar) { r = 24; g = 24; b = 28; }
                    if (code_line) {
                        uint32_t tok = (x / 96 + y / 24) % 4;
                        if (tok == 0) { r = 86;  g = 156; b = 214; }
                        else if (tok == 1) { r = 206; g = 145; b = 120; }
                        else if (tok == 2) { r = 78;  g = 201; b = 176; }
                        else { r = 220; g = 220; b = 220; }
                    }
                    row[x * 4 + 0] = b; row[x * 4 + 1] = g; row[x * 4 + 2] = r; row[x * 4 + 3] = 0xFF;
                }
            }
            context_->UpdateSubresource(last_bgra_tex_.Get(), 0, nullptr, init_bgra.data(), out_w_ * 4, 0);
            synth_initialized_ = true;
            had_first_frame_ = true;
            out_frame.has_damage_rects = false; // Initial frame dirties full screen
            return true;
        }
        if (static_synthetic_) {
            out_frame.has_damage_rects = true;
            return false; // Pure static screen after frame 1
        }
        ++synth_counter_;
        if (context1_) {
            float t = static_cast<float>(synth_counter_ % 240) / 240.0f;
            float rgba[4] = { 0.15f + 0.7f * t, 0.25f + 0.6f * (1.0f - t), 0.75f, 1.0f };
            D3D11_RECT rc{
                static_cast<LONG>(out_w_ - 540), static_cast<LONG>(out_h_ - 540),
                static_cast<LONG>(out_w_ - 28),  static_cast<LONG>(out_h_ - 28)
            };
            context1_->ClearView(synth_rtv_.Get(), rgba, &rc, 1);
            out_frame.has_damage_rects = true;
            out_frame.dirty_rects.push_back(rc);
        }
        return true;
    }

    uint32_t output_index_ = 0;
    uint32_t req_w_ = 0, req_h_ = 0;
    uint32_t src_w_ = 0, src_h_ = 0;
    uint32_t out_w_ = 0, out_h_ = 0;
    uint32_t native_hz_ = 60;
    bool allow_synthetic_ = false;
    bool synthetic_mode_ = false;
    bool static_synthetic_ = false;
    bool synth_initialized_ = false;
    bool had_first_frame_ = false;
    bool need_initial_emit_ = false;
    std::wstring preferred_device_;
    uint64_t synth_counter_ = 0;
    RECT desktop_rect_{};
    int32_t cursor_x_ = -1, cursor_y_ = -1;
    std::vector<uint8_t> meta_buf_;

    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext1> context1_;
    ComPtr<IDXGIOutputDuplication> dupl_;
    ComPtr<ID3D11VideoDevice> video_dev_;
    ComPtr<ID3D11VideoContext> video_ctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    ComPtr<ID3D11VideoProcessor> vp_bgra_;

    ComPtr<ID3D11Texture2D> last_bgra_tex_;
    ComPtr<ID3D11Texture2D> scaled_bgra_tex_;
    ComPtr<ID3D11VideoProcessorOutputView> scaled_bgra_view_;
    ComPtr<ID3D11VideoProcessorInputView> bgra_in_view_;
    ComPtr<ID3D11RenderTargetView> synth_rtv_;

    std::array<ComPtr<ID3D11Texture2D>, 2> staging_bgra_;
    std::array<HoloReadbackBox, 2> staged_box_;
    uint64_t stage_written_ = 0;
    uint64_t stage_read_ = 0;
    std::array<ComPtr<ID3D11Texture2D>, 6> nv12_pool_;
    std::array<ComPtr<ID3D11VideoProcessorOutputView>, 6> nv12_out_views_;
    size_t pool_idx_ = 0;
};

} // namespace oss
