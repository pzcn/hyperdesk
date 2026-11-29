#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <wrl/client.h>
#include <atomic>
#include <vector>
#include <string>
#include <cstdio>
#include "../shared/protocol.hpp"
#include "../shared/annexb_filter.hpp"

namespace oss {

using Microsoft::WRL::ComPtr;

struct EncodedBitStream {
    std::vector<uint8_t> data;
    bool is_keyframe = false;
};

// Hardware GPU Zero-Copy Video Encoder (AMD AMF / NVIDIA NVENC / Intel QSV via Hardware MFT + IMFDXGIDeviceManager)
// Handles both Asynchronous Hardware MFTs (METransformNeedInput/HaveOutput) and Synchronous MFTs!
class HwVideoEncoder {
public:
    ~HwVideoEncoder() { shutdown(); }

    bool init(ID3D11Device* d3d_device, uint32_t width, uint32_t height, uint32_t fps,
              uint32_t bitrate_kbps, bool prefer_hevc = true,
              EncoderPreset preset = EncoderPreset::Speed) {
        MFStartup(MF_VERSION);
        width_ = width;
        height_ = height;
        fps_ = fps;
        preset_ = preset;
        stripped_filler_bytes_.store(0, std::memory_order_relaxed);
        bitrate_bps_ = static_cast<uint64_t>(bitrate_kbps) * 1000ULL;

        UINT reset_token = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr_)) ||
            FAILED(dxgi_mgr_->ResetDevice(d3d_device, reset_token))) {
            std::printf("[Encoder] MFCreateDXGIDeviceManager failed.\n");
            return false;
        }

        if (prefer_hevc && try_create_encoder(CodecType::HEVC, true)) {
            codec_ = CodecType::HEVC;
            return true;
        }
        if (try_create_encoder(CodecType::H264, true)) {
            codec_ = CodecType::H264;
            return true;
        }
        // Fallback to software low-latency MFT if running on a headless/VM adapter without HW MFT
        if (try_create_encoder(CodecType::H264, false)) {
            codec_ = CodecType::H264;
            return true;
        }
        return false;
    }

    void force_keyframe() {
        force_idr_ = true;
    }

    // Dynamic live bitrate adjustment (called by PearsonLinkController / Burst-AIMD without resetting stream!)
    void set_bitrate_kbps(uint32_t kbps) {
        uint64_t new_bps = static_cast<uint64_t>(kbps) * 1000ULL;
        if (new_bps == bitrate_bps_ || !codec_api_) return;
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = (kbps > 400000) ? 400000000UL : static_cast<ULONG>(new_bps);
        if (SUCCEEDED(codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v))) {
            bitrate_bps_ = new_bps;
        }
    }

    bool encode_texture(ID3D11Texture2D* nv12_tex, EncodedBitStream& out_bs) {
        out_bs.data.clear();
        out_bs.is_keyframe = false;
        if (!mft_) return false;

        if (force_idr_.exchange(false) && codec_api_) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = 1;
            codec_api_->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        }

        ComPtr<IMFMediaBuffer> dxgi_buf;
        if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12_tex, 0, FALSE, &dxgi_buf)))
            return false;

        ComPtr<IMF2DBuffer> buf2d;
        if (SUCCEEDED(dxgi_buf.As(&buf2d))) {
            DWORD len2d = 0;
            if (SUCCEEDED(buf2d->GetContiguousLength(&len2d))) {
                dxgi_buf->SetCurrentLength(len2d);
            }
        }

        ComPtr<IMFSample> in_sample;
        MFCreateSample(&in_sample);
        in_sample->AddBuffer(dxgi_buf.Get());
        LONGLONG dur = 10000000LL / (fps_ ? fps_ : 60);
        in_sample->SetSampleTime(pts_100ns_);
        in_sample->SetSampleDuration(dur);
        pts_100ns_ += dur;

        bool ok = false;
        if (is_async_) {
            ok = encode_async_step(in_sample.Get(), out_bs);
        } else {
            ok = encode_sync_step(in_sample.Get(), out_bs);
        }
        if (ok && !out_bs.data.empty()) {
            size_t removed = strip_annexb_filler_nalus(out_bs.data, codec_);
            if (removed > 0) {
                stripped_filler_bytes_.fetch_add(removed, std::memory_order_relaxed);
            }
        }
        return ok;
    }

    uint64_t consume_stripped_filler_bytes() {
        return stripped_filler_bytes_.exchange(0, std::memory_order_relaxed);
    }
    uint32_t requested_quality_vs_speed() const { return req_qvs_; }
    int32_t actual_quality_vs_speed() const { return actual_qvs_; }

    CodecType codec() const { return codec_; }
    uint32_t current_bitrate_kbps() const { return static_cast<uint32_t>(bitrate_bps_ / 1000ULL); }

    void shutdown() {
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        }
        event_gen_.Reset();
        codec_api_.Reset();
        mft_.Reset();
        dxgi_mgr_.Reset();
    }

private:
    bool try_create_encoder(CodecType ctype, bool hw_only) {
        MFT_REGISTER_TYPE_INFO out_info{};
        out_info.guidMajorType = MFMediaType_Video;
        out_info.guidSubtype = (ctype == CodecType::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264;

        UINT32 flags = MFT_ENUM_FLAG_SORTANDFILTER |
                       (hw_only ? MFT_ENUM_FLAG_HARDWARE : (MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT));

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &out_info, &activates, &count);
        if (FAILED(hr) || count == 0) return false;

        bool ok = false;
        for (UINT32 i = 0; i < count && !ok; ++i) {
            WCHAR* friendly = nullptr;
            UINT32 cch = 0;
            activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, &cch);

            ComPtr<IMFTransform> candidate;
            if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&candidate)))) {
                if (configure_mft(candidate.Get(), ctype, hw_only)) {
                    mft_ = candidate;
                    std::wprintf(L"[Encoder] Activated %s (%s): %s | %ux%u @ %ufps, %u Mbps | QualityVsSpeed req=%u actual=%d\n",
                                 ctype == CodecType::HEVC ? L"HEVC" : L"H.264",
                                 hw_only ? L"GPU Zero-Copy HW" : L"SW Fallback",
                                 friendly ? friendly : L"MFT",
                                 width_, height_, fps_,
                                 static_cast<uint32_t>(bitrate_bps_ / 1000000ULL),
                                 req_qvs_, actual_qvs_);
                    ok = true;
                } else {
                    activates[i]->ShutdownObject();
                }
            }
            if (friendly) CoTaskMemFree(friendly);
        }

        for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
        CoTaskMemFree(activates);
        return ok;
    }

    bool configure_mft(IMFTransform* mft, CodecType ctype, bool use_d3d) {
        is_async_ = false;
        event_gen_.Reset();
        codec_api_.Reset();

        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs) {
            UINT32 async_flag = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_flag)) && async_flag) {
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                is_async_ = true;
            }
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        }

        if (use_d3d) {
            if (FAILED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                           reinterpret_cast<ULONG_PTR>(dxgi_mgr_.Get())))) {
                // Non-fatal on some MFTs, continue
            }
        }

        DWORD in_cnt = 0, out_cnt = 0;
        if (FAILED(mft->GetStreamCount(&in_cnt, &out_cnt))) return false;
        if (FAILED(mft->GetStreamIDs(1, &in_stream_id_, 1, &out_stream_id_))) {
            in_stream_id_ = 0;
            out_stream_id_ = 0;
        }

        // Apply low-latency & strict VBV rate control BEFORE and AFTER media type setup
        if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&codec_api_)))) {
            apply_low_latency_codec_api();
        }

        // 1. Set Output Media Type (HEVC / H264)
        ComPtr<IMFMediaType> out_mt;
        MFCreateMediaType(&out_mt);
        out_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_mt->SetGUID(MF_MT_SUBTYPE, (ctype == CodecType::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        UINT32 clamped_bps = (bitrate_bps_ > 400000000ULL) ? 400000000U : static_cast<UINT32>(bitrate_bps_);
        out_mt->SetUINT32(MF_MT_AVG_BITRATE, clamped_bps);
        MFSetAttributeSize(out_mt.Get(), MF_MT_FRAME_SIZE, width_, height_);
        MFSetAttributeRatio(out_mt.Get(), MF_MT_FRAME_RATE, fps_, 1);
        MFSetAttributeRatio(out_mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        out_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        out_mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        out_mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        out_mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        out_mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        if (ctype == CodecType::H264) {
            out_mt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        }

        if (FAILED(mft->SetOutputType(out_stream_id_, out_mt.Get(), 0))) return false;

        // 2. Find matching NV12 Input Media Type
        bool in_set = false;
        for (DWORD idx = 0; idx < 32; ++idx) {
            ComPtr<IMFMediaType> cand;
            if (FAILED(mft->GetInputAvailableType(in_stream_id_, idx, &cand))) break;
            GUID sub{};
            cand->GetGUID(MF_MT_SUBTYPE, &sub);
            if (sub == MFVideoFormat_NV12) {
                MFSetAttributeSize(cand.Get(), MF_MT_FRAME_SIZE, width_, height_);
                MFSetAttributeRatio(cand.Get(), MF_MT_FRAME_RATE, fps_, 1);
                cand->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                cand->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                cand->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                cand->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
                cand->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                if (SUCCEEDED(mft->SetInputType(in_stream_id_, cand.Get(), 0))) {
                    in_set = true;
                    break;
                }
            }
        }
        if (!in_set) {
            ComPtr<IMFMediaType> in_mt;
            MFCreateMediaType(&in_mt);
            in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            MFSetAttributeSize(in_mt.Get(), MF_MT_FRAME_SIZE, width_, height_);
            MFSetAttributeRatio(in_mt.Get(), MF_MT_FRAME_RATE, fps_, 1);
            in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            in_mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            in_mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            in_mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            in_mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            if (FAILED(mft->SetInputType(in_stream_id_, in_mt.Get(), 0))) return false;
        }

        if (codec_api_) apply_low_latency_codec_api();

        if (is_async_ && FAILED(mft->QueryInterface(IID_PPV_ARGS(&event_gen_)))) {
            return false;
        }

        MFT_OUTPUT_STREAM_INFO osi{};
        mft->GetOutputStreamInfo(out_stream_id_, &osi);
        provides_samples_ = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        out_buf_size_ = osi.cbSize ? osi.cbSize : (width_ * height_ * 2);

        if (FAILED(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0)) ||
            FAILED(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0))) {
            return false;
        }

        pending_need_input_ = 0;
        return true;
    }

    void apply_low_latency_codec_api() {
        VARIANT v{};
        // Zero B-frames + immediate frame output
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        codec_api_->SetValue(&CODECAPI_AVLowLatencyMode, &v);

        v.vt = VT_UI4; v.ulVal = 0;
        codec_api_->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);

        // CBR / Tight VBV buffer (~4 frames worth of bits) to prevent keyframe micro-burst overflow at 144Hz
        v.vt = VT_UI4; v.ulVal = eAVEncCommonRateControlMode_CBR;
        codec_api_->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);

        UINT32 bps = (bitrate_bps_ > 400000000ULL) ? 400000000U : static_cast<UINT32>(bitrate_bps_);
        v.vt = VT_UI4; v.ulVal = bps;
        codec_api_->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);

        // Peak headroom (1.35x mean) + generous 250ms VBV buffer avoids scrolling/transition macroblocks
        v.vt = VT_UI4; v.ulVal = static_cast<UINT32>(std::min<uint64_t>(bps * 135ULL / 100ULL, 400000000ULL));
        codec_api_->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);

        v.vt = VT_UI4; v.ulVal = std::max<UINT32>(bps / 4, 2 * 1024 * 1024);
        codec_api_->SetValue(&CODECAPI_AVEncCommonBufferSize, &v);

        // Long GOP (on-demand IDR via PLI/ViewerHello avoids periodic giant keyframe stutter!)
        v.vt = VT_UI4; v.ulVal = fps_ * 10;
        codec_api_->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);

        // Microsoft CodecAPI: 0 = fastest encode / lowest latency, 50 = balanced quality+speed, 85 = high quality
        req_qvs_ = (preset_ == EncoderPreset::Quality) ? 85U
                 : (preset_ == EncoderPreset::Balanced) ? 50U : 0U;
        v.vt = VT_UI4; v.ulVal = req_qvs_;
        codec_api_->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);

        actual_qvs_ = -1;
        VARIANT rb{};
        VariantInit(&rb);
        if (SUCCEEDED(codec_api_->GetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &rb))) {
            if (rb.vt == VT_UI4 || rb.vt == VT_I4) actual_qvs_ = static_cast<int32_t>(rb.ulVal);
            else if (rb.vt == VT_UI1) actual_qvs_ = static_cast<int32_t>(rb.bVal);
            VariantClear(&rb);
        }
    }

    bool encode_async_step(IMFSample* in_sample, EncodedBitStream& out_bs) {
        bool fed = false;
        // Pump MFT events until input is accepted and output is produced
        for (int iter = 0; iter < 16; ++iter) {
            if (!fed && pending_need_input_ > 0) {
                --pending_need_input_;
                if (SUCCEEDED(mft_->ProcessInput(in_stream_id_, in_sample, 0))) {
                    fed = true;
                }
            }

            DWORD flags = fed ? 0 : 0; // Block briefly until NeedInput or HaveOutput
            ComPtr<IMFMediaEvent> ev;
            HRESULT hr = event_gen_->GetEvent(fed ? MF_EVENT_FLAG_NO_WAIT : 0, &ev);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) {
                if (fed && out_bs.data.empty()) {
                    // Wait synchronously up to a short turn for ultra-low-latency output
                    hr = event_gen_->GetEvent(0, &ev);
                } else {
                    break;
                }
            }
            if (FAILED(hr) || !ev) break;

            MediaEventType met = MEUnknown;
            ev->GetType(&met);
            if (met == METransformNeedInput) {
                if (!fed) {
                    if (SUCCEEDED(mft_->ProcessInput(in_stream_id_, in_sample, 0))) {
                        fed = true;
                    }
                } else {
                    ++pending_need_input_;
                }
            } else if (met == METransformHaveOutput) {
                pull_output_sample(out_bs);
                if (fed && !out_bs.data.empty()) {
                    // Drain any remaining immediate events non-blockingly
                    ComPtr<IMFMediaEvent> extra;
                    while (SUCCEEDED(event_gen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &extra)) && extra) {
                        MediaEventType em = MEUnknown;
                        extra->GetType(&em);
                        if (em == METransformNeedInput) ++pending_need_input_;
                        else if (em == METransformHaveOutput) pull_output_sample(out_bs);
                        extra.Reset();
                    }
                    return true;
                }
            }
        }
        return !out_bs.data.empty();
    }

    bool encode_sync_step(IMFSample* in_sample, EncodedBitStream& out_bs) {
        if (FAILED(mft_->ProcessInput(in_stream_id_, in_sample, 0))) return false;
        while (pull_output_sample(out_bs)) {}
        return !out_bs.data.empty();
    }

    bool pull_output_sample(EncodedBitStream& out_bs) {
        MFT_OUTPUT_DATA_BUFFER odb{};
        odb.dwStreamID = out_stream_id_;
        ComPtr<IMFSample> alloc_sample;
        if (!provides_samples_) {
            MFCreateSample(&alloc_sample);
            ComPtr<IMFMediaBuffer> mb;
            MFCreateMemoryBuffer(out_buf_size_, &mb);
            alloc_sample->AddBuffer(mb.Get());
            odb.pSample = alloc_sample.Get();
        }

        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);
        if (odb.pEvents) odb.pEvents->Release();

        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> new_mt;
            if (SUCCEEDED(mft_->GetOutputAvailableType(out_stream_id_, 0, &new_mt))) {
                mft_->SetOutputType(out_stream_id_, new_mt.Get(), 0);
            }
            if (provides_samples_ && odb.pSample) odb.pSample->Release();
            return false;
        }
        if (FAILED(hr) || !odb.pSample) {
            if (provides_samples_ && odb.pSample) odb.pSample->Release();
            return false;
        }

        UINT32 clean = 0;
        if (SUCCEEDED(odb.pSample->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean) {
            out_bs.is_keyframe = true;
        }

        ComPtr<IMFMediaBuffer> contig;
        if (SUCCEEDED(odb.pSample->ConvertToContiguousBuffer(&contig))) {
            BYTE* ptr = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(contig->Lock(&ptr, nullptr, &len)) && len > 0) {
                size_t old = out_bs.data.size();
                out_bs.data.resize(old + len);
                std::memcpy(out_bs.data.data() + old, ptr, len);
                contig->Unlock();
            }
        }

        if (provides_samples_ && odb.pSample) odb.pSample->Release();
        return true;
    }

    uint32_t width_ = 0, height_ = 0, fps_ = 60;
    EncoderPreset preset_ = EncoderPreset::Speed;
    uint32_t req_qvs_ = 0;
    int32_t actual_qvs_ = -1;
    uint64_t bitrate_bps_ = 80000000ULL;
    LONGLONG pts_100ns_ = 0;
    CodecType codec_ = CodecType::HEVC;
    bool is_async_ = false;
    bool provides_samples_ = false;
    DWORD in_stream_id_ = 0, out_stream_id_ = 0;
    DWORD out_buf_size_ = 0;
    int pending_need_input_ = 0;
    std::atomic<bool> force_idr_{true};
    std::atomic<uint64_t> stripped_filler_bytes_{0};

    ComPtr<IMFDXGIDeviceManager> dxgi_mgr_;
    ComPtr<IMFTransform> mft_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<ICodecAPI> codec_api_;
};

// Hardware GPU D3D11VA Low-Latency Video Decoder (Outputs GPU ID3D11Texture2D NV12 directly!)
class HwVideoDecoder {
public:
    ~HwVideoDecoder() { shutdown(); }

    bool init(ID3D11Device* d3d_device, CodecType codec, uint32_t width, uint32_t height) {
        MFStartup(MF_VERSION);
        codec_ = codec;
        width_ = width;
        height_ = height;

        UINT token = 0;
        if (FAILED(MFCreateDXGIDeviceManager(&token, &dxgi_mgr_)) ||
            FAILED(dxgi_mgr_->ResetDevice(d3d_device, token))) {
            return false;
        }

        MFT_REGISTER_TYPE_INFO in_info{};
        in_info.guidMajorType = MFMediaType_Video;
        in_info.guidSubtype = (codec == CodecType::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264;

        UINT32 flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &in_info, nullptr, &activates, &count)) || count == 0) {
            flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
            if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &in_info, nullptr, &activates, &count)) || count == 0) {
                std::printf("[Decoder] No %s decoder MFT found.\n", codec == CodecType::HEVC ? "HEVC" : "H.264");
                return false;
            }
        }

        bool ok = false;
        for (UINT32 i = 0; i < count && !ok; ++i) {
            WCHAR* friendly = nullptr;
            UINT32 cch = 0;
            activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, &cch);

            ComPtr<IMFTransform> cand;
            if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&cand))) && configure_decoder(cand.Get())) {
                mft_ = cand;
                std::wprintf(L"[Decoder] Activated %s D3D11VA Low-Latency Decoder: %s (%ux%u)\n",
                             codec == CodecType::HEVC ? L"HEVC" : L"H.264",
                             friendly ? friendly : L"MFT", width_, height_);
                ok = true;
            } else {
                activates[i]->ShutdownObject();
            }
            if (friendly) CoTaskMemFree(friendly);
        }
        for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
        CoTaskMemFree(activates);
        return ok;
    }

    // Decodes bitstream and invokes callback(ID3D11Texture2D* tex, UINT subresource_index) for each ready GPU frame
    template <typename Fn>
    bool decode(const uint8_t* data, size_t len, Fn&& on_gpu_surface) {
        if (!mft_ || len == 0) return false;

        ComPtr<IMFMediaBuffer> mb;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(len), &mb))) return false;
        BYTE* dst = nullptr;
        if (SUCCEEDED(mb->Lock(&dst, nullptr, nullptr))) {
            std::memcpy(dst, data, len);
            mb->Unlock();
            mb->SetCurrentLength(static_cast<DWORD>(len));
        }

        ComPtr<IMFSample> sample;
        MFCreateSample(&sample);
        sample->AddBuffer(mb.Get());
        sample->SetSampleTime(pts_100ns_);
        sample->SetSampleDuration(69444);
        pts_100ns_ += 69444;

        HRESULT hr = mft_->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            drain_outputs(on_gpu_surface);
            hr = mft_->ProcessInput(0, sample.Get(), 0);
        }
        if (FAILED(hr)) return false;

        return drain_outputs(on_gpu_surface) > 0;
    }

    void shutdown() {
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        }
        mft_.Reset();
        dxgi_mgr_.Reset();
    }

private:
    bool configure_decoder(IMFTransform* mft) {
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs) {
            UINT32 async_flag = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_flag)) && async_flag) {
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            attrs->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        }

        ComPtr<ICodecAPI> capi;
        if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&capi)))) {
            VARIANT v{};
            v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
            capi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        }

        // Bind D3D11 manager so decoder outputs GPU NV12 textures directly (D3D11VA zero-copy!)
        d3d_aware_ = SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                   reinterpret_cast<ULONG_PTR>(dxgi_mgr_.Get())));

        ComPtr<IMFMediaType> in_mt;
        MFCreateMediaType(&in_mt);
        in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in_mt->SetGUID(MF_MT_SUBTYPE, (codec_ == CodecType::HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        MFSetAttributeSize(in_mt.Get(), MF_MT_FRAME_SIZE, width_, height_);
        MFSetAttributeRatio(in_mt.Get(), MF_MT_FRAME_RATE, 144, 1);
        in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (FAILED(mft->SetInputType(0, in_mt.Get(), 0))) return false;

        if (!select_nv12_output_type(mft)) return false;

        MFT_OUTPUT_STREAM_INFO osi{};
        mft->GetOutputStreamInfo(0, &osi);
        provides_samples_ = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        out_cb_size_ = osi.cbSize ? osi.cbSize : (width_ * height_ * 3 / 2);

        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    bool select_nv12_output_type(IMFTransform* mft) {
        for (DWORD i = 0; i < 32; ++i) {
            ComPtr<IMFMediaType> out_mt;
            if (FAILED(mft->GetOutputAvailableType(0, i, &out_mt))) break;
            GUID sub{};
            out_mt->GetGUID(MF_MT_SUBTYPE, &sub);
            if (sub == MFVideoFormat_NV12) {
                if (SUCCEEDED(mft->SetOutputType(0, out_mt.Get(), 0))) {
                    MFT_OUTPUT_STREAM_INFO osi{};
                    mft->GetOutputStreamInfo(0, &osi);
                    provides_samples_ = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
                    out_cb_size_ = osi.cbSize ? osi.cbSize : (width_ * height_ * 3 / 2);
                    return true;
                }
            }
        }
        return false;
    }

    template <typename Fn>
    int drain_outputs(Fn&& on_gpu_surface) {
        int produced = 0;
        for (int loop = 0; loop < 8; ++loop) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            ComPtr<IMFSample> sys_sample;
            if (!provides_samples_) {
                MFCreateSample(&sys_sample);
                ComPtr<IMFMediaBuffer> b;
                MFCreateMemoryBuffer(out_cb_size_, &b);
                sys_sample->AddBuffer(b.Get());
                odb.pSample = sys_sample.Get();
            }

            DWORD status = 0;
            HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);
            if (odb.pEvents) odb.pEvents->Release();

            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                select_nv12_output_type(mft_.Get());
                if (provides_samples_ && odb.pSample) odb.pSample->Release();
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr) || !odb.pSample) {
                if (provides_samples_ && odb.pSample) odb.pSample->Release();
                break;
            }

            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(odb.pSample->GetBufferByIndex(0, &buf))) {
                ComPtr<IMFDXGIBuffer> dxgi_buf;
                if (SUCCEEDED(buf.As(&dxgi_buf))) {
                    ComPtr<ID3D11Texture2D> tex;
                    UINT sub_idx = 0;
                    dxgi_buf->GetSubresourceIndex(&sub_idx);
                    if (SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&tex)))) {
                        on_gpu_surface(tex.Get(), sub_idx, nullptr, 0);
                        ++produced;
                    }
                } else {
                    // Fallback if software MFT decoded into system memory NV12
                    BYTE* raw = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(buf->Lock(&raw, nullptr, &len))) {
                        on_gpu_surface(nullptr, 0, raw, len);
                        buf->Unlock();
                        ++produced;
                    }
                }
            }

            if (provides_samples_ && odb.pSample) odb.pSample->Release();
        }
        return produced;
    }

    CodecType codec_ = CodecType::HEVC;
    uint32_t width_ = 0, height_ = 0;
    bool d3d_aware_ = false;
    bool provides_samples_ = false;
    DWORD out_cb_size_ = 0;
    LONGLONG pts_100ns_ = 0;

    ComPtr<IMFDXGIDeviceManager> dxgi_mgr_;
    ComPtr<IMFTransform> mft_;
};

} // namespace oss
