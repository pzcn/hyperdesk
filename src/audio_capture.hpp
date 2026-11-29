#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>
#include <atomic>
#include <thread>
#include <vector>
#include <cstdio>
#include <cstring>
#include "../shared/protocol.hpp"
#include "time_util.hpp"

namespace oss {

using Microsoft::WRL::ComPtr;

// Zero-latency Windows WASAPI Loopback -> 48kHz 16-bit Stereo PCM UDP streamer (1.536 Mbps, 0ms codec lag)
class WasapiAudioStreamer {
public:
    ~WasapiAudioStreamer() { stop(); }

    void start(SOCKET sock, const sockaddr_in& peer) {
        stop();
        sock_ = sock;
        peer_ = peer;
        running_ = true;
        worker_ = std::thread([this]() { run_loop(); });
    }

    void stop() {
        running_ = false;
        if (worker_.joinable()) worker_.join();
    }

private:
    void run_loop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ScopedMmcss mmcss(L"Pro Audio");

        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            CoUninitialize();
            return;
        }

        ComPtr<IMMDevice> dev;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) {
            CoUninitialize();
            return;
        }

        ComPtr<IAudioClient> client;
        if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())))) {
            CoUninitialize();
            return;
        }

        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = kAudioChannels;
        wf.nSamplesPerSec = kAudioSampleRate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = wf.nChannels * (wf.wBitsPerSample / 8);
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;

        // AUTOCONVERTPCM + SRC_DEFAULT_QUALITY lets Windows Audio Engine convert any speaker format to 48kHz/16-bit stereo!
        DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 200000, 0, &wf, nullptr);
        if (FAILED(hr)) {
            std::printf("[Audio] WASAPI Loopback init failed: 0x%08lX\n", hr);
            CoUninitialize();
            return;
        }

        ComPtr<IAudioCaptureClient> cap;
        if (FAILED(client->GetService(IID_PPV_ARGS(&cap))) || FAILED(client->Start())) {
            CoUninitialize();
            return;
        }

        std::printf("[Audio] WASAPI Loopback streaming 48kHz 16-bit stereo lossless PCM (1.54 Mbps, 0ms codec delay)\n");

        const size_t chunk_bytes = static_cast<size_t>(kAudioFrameSamples) * wf.nBlockAlign; // 960 bytes (5ms)
        std::vector<uint8_t> accum;
        accum.reserve(chunk_bytes * 4);
        std::vector<uint8_t> pkt(sizeof(AudioPcmHeader) + chunk_bytes);
        uint32_t seq = 1;

        while (running_) {
            UINT32 next_frames = 0;
            bool got_any = false;
            while (SUCCEEDED(cap->GetNextPacketSize(&next_frames)) && next_frames > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD buf_flags = 0;
                if (SUCCEEDED(cap->GetBuffer(&data, &frames, &buf_flags, nullptr, nullptr))) {
                    size_t bytes = static_cast<size_t>(frames) * wf.nBlockAlign;
                    size_t old = accum.size();
                    accum.resize(old + bytes);
                    if (buf_flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        std::memset(accum.data() + old, 0, bytes);
                    } else if (data) {
                        std::memcpy(accum.data() + old, data, bytes);
                    }
                    cap->ReleaseBuffer(frames);
                    got_any = true;
                }
            }

            while (accum.size() >= chunk_bytes) {
                auto* hdr = reinterpret_cast<AudioPcmHeader*>(pkt.data());
                *hdr = AudioPcmHeader{};
                hdr->seq = seq++;
                hdr->send_qpc_us = qpc_us();
                std::memcpy(pkt.data() + sizeof(AudioPcmHeader), accum.data(), chunk_bytes);

                sendto(sock_, reinterpret_cast<const char*>(pkt.data()),
                       static_cast<int>(pkt.size()), 0,
                       reinterpret_cast<const sockaddr*>(&peer_), sizeof(peer_));

                accum.erase(accum.begin(), accum.begin() + static_cast<ptrdiff_t>(chunk_bytes));
            }

            if (!got_any) Sleep(2);
        }

        client->Stop();
        CoUninitialize();
    }

    SOCKET sock_ = INVALID_SOCKET;
    sockaddr_in peer_{};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace oss
