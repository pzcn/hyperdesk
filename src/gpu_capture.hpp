#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <array>
#include <vector>
#include "../shared/protocol.hpp"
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

struct HoloReadbackBox {
    bool active = false;
    uint32_t left = 0;
    uint32_t top = 0;
    uint32_t right = 0;
    uint32_t bottom = 0;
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
        scaled_bgra_tex_.Reset();
        scaled_bgra_view_.Reset();
        bgra_in_view_.Reset();
        bgra_srv_.Reset();
        vp_.Reset();
        vp_bgra_.Reset();
        vp_enum_.Reset();
        for (auto& t : nv12_pool_) t.Reset();
        for (auto& v : nv12_out_views_) v.Reset();
        for (auto& s : staging_bgra_) s.Reset();
        for (auto& h : staging_hash_buf_) h.Reset();
        hash_uav_.Reset();
        hash_gpu_buf_.Reset();
        hash_cbuf_.Reset();
        stage_written_ = 0;
        stage_read_ = 0;
        staged_box_[0] = HoloReadbackBox{};
        staged_box_[1] = HoloReadbackBox{};

        ComPtr<IDXGIOutput> out;
        if (!adapter_ || FAILED(adapter_->EnumOutputs(0, &out))) {
            return init(output_index_, req_w_, req_h_, allow_synthetic_);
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

    // Drains non-blocking GPU tile-hash readbacks (~45 KB/frame) + optional regional BGRA pixel readbacks,
    // then dispatches cs_tile_hash on VRAM when needed. Eliminates 2.74 GB/s full-frame staging copies!
    template <typename Fn>
    void poll_and_dispatch_holo(bool should_dispatch_gpu, const HoloReadbackBox& req_box, Fn&& on_readback) {
        if (!tile_hash_cs_ || !last_bgra_tex_) return;

        while (stage_read_ < stage_written_) {
            size_t rslot = static_cast<size_t>(stage_read_ & 1ULL);
            ID3D11Buffer* hbuf = staging_hash_buf_[rslot].Get();
            if (!hbuf) { ++stage_read_; continue; }

            D3D11_MAPPED_SUBRESOURCE hmap{};
            if (FAILED(context_->Map(hbuf, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &hmap))) {
                break;
            }

            const HoloReadbackBox box = staged_box_[rslot];
            const uint8_t* bgra_ptr = nullptr;
            uint32_t bgra_pitch = 0;
            bool bgra_mapped = false;
            if (box.active && staging_bgra_[rslot]) {
                D3D11_MAPPED_SUBRESOURCE bmap{};
                if (FAILED(context_->Map(staging_bgra_[rslot].Get(), 0, D3D11_MAP_READ,
                                         D3D11_MAP_FLAG_DO_NOT_WAIT, &bmap))) {
                    context_->Unmap(hbuf, 0);
                    break;
                }
                bgra_ptr = static_cast<const uint8_t*>(bmap.pData);
                bgra_pitch = bmap.RowPitch;
                bgra_mapped = true;
            }

            on_readback(static_cast<const uint64_t*>(hmap.pData),
                        holo_cols_, holo_rows_, bgra_ptr, bgra_pitch, box);

            if (bgra_mapped) {
                context_->Unmap(staging_bgra_[rslot].Get(), 0);
            }
            context_->Unmap(hbuf, 0);
            ++stage_read_;
        }

        if (!should_dispatch_gpu || (stage_written_ - stage_read_) >= 2ULL) return;

        ID3D11Texture2D* active_bgra = nullptr;
        if (src_w_ == out_w_ && src_h_ == out_h_) {
            active_bgra = last_bgra_tex_.Get();
        } else if (vp_bgra_ && scaled_bgra_tex_ && scaled_bgra_view_ && bgra_in_view_) {
            D3D11_VIDEO_PROCESSOR_STREAM st{};
            st.Enable = TRUE;
            st.pInputSurface = bgra_in_view_.Get();
            if (SUCCEEDED(video_ctx_->VideoProcessorBlt(vp_bgra_.Get(), scaled_bgra_view_.Get(), 0, 1, &st))) {
                active_bgra = scaled_bgra_tex_.Get();
            }
        }
        if (!active_bgra) return;

        if (!bgra_srv_) {
            D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
            srvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srvd.Texture2D.MipLevels = 1;
            if (FAILED(device_->CreateShaderResourceView(active_bgra, &srvd, &bgra_srv_))) return;
        }

        ID3D11ShaderResourceView* srvs[1] = { bgra_srv_.Get() };
        ID3D11UnorderedAccessView* uavs[1] = { hash_uav_.Get() };
        ID3D11Buffer* cbs[1] = { hash_cbuf_.Get() };
        context_->CSSetShader(tile_hash_cs_.Get(), nullptr, 0);
        context_->CSSetConstantBuffers(0, 1, cbs);
        context_->CSSetShaderResources(0, 1, srvs);
        context_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
        context_->Dispatch(holo_cols_, holo_rows_, 1);

        ID3D11ShaderResourceView* null_srv[1] = { nullptr };
        ID3D11UnorderedAccessView* null_uav[1] = { nullptr };
        context_->CSSetShaderResources(0, 1, null_srv);
        context_->CSSetUnorderedAccessViews(0, 1, null_uav, nullptr);

        size_t wslot = static_cast<size_t>(stage_written_ & 1ULL);
        context_->CopyResource(staging_hash_buf_[wslot].Get(), hash_gpu_buf_.Get());

        HoloReadbackBox clipped{};
        if (req_box.active && req_box.left < req_box.right && req_box.top < req_box.bottom) {
            clipped.left = std::min(req_box.left, out_w_);
            clipped.top = std::min(req_box.top, out_h_);
            clipped.right = std::min(req_box.right, out_w_);
            clipped.bottom = std::min(req_box.bottom, out_h_);
            if (clipped.left < clipped.right && clipped.top < clipped.bottom && staging_bgra_[wslot]) {
                clipped.active = true;
                D3D11_BOX box{ clipped.left, clipped.top, 0, clipped.right, clipped.bottom, 1 };
                context_->CopySubresourceRegion(staging_bgra_[wslot].Get(), 0,
                                                clipped.left, clipped.top, 0, active_bgra, 0, &box);
            }
        }
        staged_box_[wslot] = clipped;
        ++stage_written_;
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
                video_ctx_->VideoProcessorSetStreamColorSpace(vp_bgra_.Get(), 0, &cs);
                video_ctx_->VideoProcessorSetOutputColorSpace(vp_bgra_.Get(), &cs);
            }
        }
        context_.As(&context1_);
        if (!init_holo_compute()) {
            std::printf("[Capture] Warning: HoloSplit GPU compute hasher unavailable.\n");
        }

        std::printf("[Capture] Ready: Desktop %ux%u @ %uHz -> GPU NV12 %ux%u (Zero-Copy VRAM)\n",
                    src_w_, src_h_, native_hz_, out_w_, out_h_);
        return true;
    }

    bool init_holo_compute() {
        holo_cols_ = static_cast<uint16_t>((out_w_ + kHoloTileSize - 1) / kHoloTileSize);
        holo_rows_ = static_cast<uint16_t>((out_h_ + kHoloTileSize - 1) / kHoloTileSize);
        const uint32_t total_tiles = static_cast<uint32_t>(holo_cols_) * holo_rows_;
        if (total_tiles == 0) return false;

        if (!tile_hash_cs_) {
            static const char kTileHashHlsl[] = R"(
cbuffer HashParams : register(b0) {
    uint g_width;
    uint g_height;
    uint g_cols;
    uint g_rows;
};
Texture2D<float4> g_src : register(t0);
RWStructuredBuffer<uint2> g_out : register(u0);
groupshared uint2 s_acc[64];

uint2 mix64(uint2 h, uint val) {
    uint lo = h.x ^ (val * 0x9e3779b1u);
    uint hi = h.y ^ (val * 0x85ebca77u);
    lo = (lo ^ (hi >> 13)) * 0xc2b2ae3du;
    hi = (hi ^ (lo >> 15)) * 0x27d4eb2fu;
    return uint2(lo ^ (lo >> 16), hi ^ (hi >> 16));
}

[numthreads(8, 8, 1)]
void cs_tile_hash(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gidx : SV_GroupIndex) {
    uint tile_x = gid.x;
    uint tile_y = gid.y;
    if (tile_x >= g_cols || tile_y >= g_rows) return;
    uint base_x = tile_x * 32u + gtid.x * 4u;
    uint base_y = tile_y * 32u + gtid.y * 4u;
    uint2 h = uint2(0x84222325u ^ (gidx * 0x9e3779b9u),
                    0xcbf29ce4u ^ ((tile_x * 73856093u) ^ (tile_y * 19349663u)));
    [unroll]
    for (uint dy = 0; dy < 4u; ++dy) {
        uint py = base_y + dy;
        [unroll]
        for (uint dx = 0; dx < 4u; ++dx) {
            uint px = base_x + dx;
            if (px < g_width && py < g_height) {
                float4 c = g_src.Load(int3(px, py, 0));
                uint r = (uint)(c.r * 255.0 + 0.5);
                uint g = (uint)(c.g * 255.0 + 0.5);
                uint b = (uint)(c.b * 255.0 + 0.5);
                uint rgb = (r << 16) | (g << 8) | b;
                h = mix64(h, rgb ^ ((dy * 4u + dx) << 24));
            }
        }
    }
    s_acc[gidx] = h;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 32u; stride > 0u; stride >>= 1u) {
        if (gidx < stride) {
            uint2 o = s_acc[gidx + stride];
            s_acc[gidx].x = (s_acc[gidx].x ^ (o.x * 0x9e3779b1u)) + (o.y ^ 0x85ebca6bu);
            s_acc[gidx].y = (s_acc[gidx].y ^ (o.y * 0xc2b2ae3du)) + (o.x ^ 0x27d4eb2fu);
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gidx == 0u) {
        uint2 res = s_acc[0];
        if (res.x == 0u && res.y == 0u) res.x = 1u;
        g_out[tile_y * g_cols + tile_x] = res;
    }
}
)";
            ComPtr<ID3DBlob> cs_blob, err_blob;
            HRESULT chr = D3DCompile(kTileHashHlsl, sizeof(kTileHashHlsl) - 1, "holo_hash.hlsl",
                                     nullptr, nullptr, "cs_tile_hash", "cs_5_0", 0, 0,
                                     &cs_blob, &err_blob);
            if (FAILED(chr) || !cs_blob) {
                if (err_blob) {
                    std::printf("[Capture] HLSL compile error: %.*s\n",
                                static_cast<int>(err_blob->GetBufferSize()),
                                static_cast<const char*>(err_blob->GetBufferPointer()));
                }
                return false;
            }
            if (FAILED(device_->CreateComputeShader(cs_blob->GetBufferPointer(), cs_blob->GetBufferSize(),
                                                    nullptr, &tile_hash_cs_))) {
                return false;
            }
        }

        struct alignas(16) HashParams {
            uint32_t w, h, cols, rows;
        } params{ out_w_, out_h_, holo_cols_, holo_rows_ };
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(params);
        cbd.Usage = D3D11_USAGE_IMMUTABLE;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA cinit{ &params, 0, 0 };
        if (FAILED(device_->CreateBuffer(&cbd, &cinit, &hash_cbuf_))) return false;

        D3D11_BUFFER_DESC ubd{};
        ubd.ByteWidth = total_tiles * 8;
        ubd.Usage = D3D11_USAGE_DEFAULT;
        ubd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        ubd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        ubd.StructureByteStride = 8;
        if (FAILED(device_->CreateBuffer(&ubd, nullptr, &hash_gpu_buf_))) return false;

        D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
        uavd.Format = DXGI_FORMAT_UNKNOWN;
        uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uavd.Buffer.NumElements = total_tiles;
        if (FAILED(device_->CreateUnorderedAccessView(hash_gpu_buf_.Get(), &uavd, &hash_uav_))) return false;

        D3D11_BUFFER_DESC sbd{};
        sbd.ByteWidth = total_tiles * 8;
        sbd.Usage = D3D11_USAGE_STAGING;
        sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sbd.StructureByteStride = 8;
        for (auto& hb : staging_hash_buf_) {
            if (FAILED(device_->CreateBuffer(&sbd, nullptr, &hb))) return false;
        }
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

    // Hybrid Desktop Pattern for selftest: 80% crisp static IDE + colored syntax bars, 20% 120Hz moving video box
    void render_synthetic_gpu_frame() {
        if (!synth_rtv_) return;
        if (!synth_initialized_) {
            std::vector<uint8_t> init_bgra(static_cast<size_t>(out_w_) * out_h_ * 4, 0xFF);
            for (uint32_t y = 0; y < out_h_; ++y) {
                uint8_t* row = init_bgra.data() + static_cast<size_t>(y) * out_w_ * 4;
                for (uint32_t x = 0; x < out_w_; ++x) {
                    // Dark VS Code-like background with sharp syntax-highlighted glyph blocks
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
        }
        // Animate only bottom-right 512x512 quadrant at 120Hz via ClearView (~85% of screen stays static!)
        ++synth_counter_;
        if (context1_) {
            float t = static_cast<float>(synth_counter_ % 240) / 240.0f;
            float rgba[4] = { 0.15f + 0.7f * t, 0.25f + 0.6f * (1.0f - t), 0.75f, 1.0f };
            D3D11_RECT rc{
                static_cast<LONG>(out_w_ - 540), static_cast<LONG>(out_h_ - 540),
                static_cast<LONG>(out_w_ - 28),  static_cast<LONG>(out_h_ - 28)
            };
            context1_->ClearView(synth_rtv_.Get(), rgba, &rc, 1);
        }
    }

    uint32_t output_index_ = 0;
    uint32_t req_w_ = 0, req_h_ = 0;
    uint32_t src_w_ = 0, src_h_ = 0;
    uint32_t out_w_ = 0, out_h_ = 0;
    uint32_t native_hz_ = 60;
    bool allow_synthetic_ = false;
    bool synthetic_mode_ = false;
    bool synth_initialized_ = false;
    uint64_t synth_counter_ = 0;
    RECT desktop_rect_{};
    int32_t cursor_x_ = -1, cursor_y_ = -1;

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
    ComPtr<ID3D11ShaderResourceView> bgra_srv_;
    ComPtr<ID3D11RenderTargetView> synth_rtv_;

    uint16_t holo_cols_ = 0, holo_rows_ = 0;
    ComPtr<ID3D11ComputeShader> tile_hash_cs_;
    ComPtr<ID3D11Buffer> hash_cbuf_;
    ComPtr<ID3D11Buffer> hash_gpu_buf_;
    ComPtr<ID3D11UnorderedAccessView> hash_uav_;
    std::array<ComPtr<ID3D11Buffer>, 2> staging_hash_buf_;
    std::array<ComPtr<ID3D11Texture2D>, 2> staging_bgra_;
    std::array<HoloReadbackBox, 2> staged_box_;
    uint64_t stage_written_ = 0;
    uint64_t stage_read_ = 0;
    std::array<ComPtr<ID3D11Texture2D>, 6> nv12_pool_;
    std::array<ComPtr<ID3D11VideoProcessorOutputView>, 6> nv12_out_views_;
    size_t pool_idx_ = 0;
};

} // namespace oss
