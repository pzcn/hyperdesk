#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../shared/protocol.hpp"
#include "time_util.hpp"
#include "../shared/annexb_filter.hpp"
#include "../shared/gf256_fec.hpp"
#include "../shared/holosplit_codec.hpp"
#include "super_screen.hpp"
#include "gpu_capture.hpp"
#include "hw_codec.hpp"
#include "net_transport.hpp"
#include "holosplit_host.hpp"
#include "audio_capture.hpp"
#include "d3d_viewer.hpp"
#include "input_injector.hpp"

namespace oss {

static std::atomic<bool> g_running{true};

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_running = false;
        return TRUE;
    }
    return FALSE;
}

struct CliOptions {
    std::string mode; // "host", "viewer", "selftest"
    std::string connect_ip = "127.0.0.1";
    uint16_t port = kDefaultPort;
    uint32_t display_idx = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 144;
    uint32_t bitrate_mbps = 80;
    uint32_t ceiling_mbps = 92;
    bool prefer_hevc = true;
    EncoderPreset preset = EncoderPreset::Balanced;
    bool allow_superscreen = false;
    bool enable_holosplit = false;
    SuperScreenMode ss_mode = SuperScreenMode::Off;
    bool headless = false;
    bool static_scene = false;
    bool no_decode = false;
    uint32_t duration_sec = 0;
    double drop_sim_ratio = 0.0; // Simulated UDP packet drop rate for testing RS-FEC + Pearson CC
    std::string stop_event_name;
};

inline double percentile_ms(std::vector<double> vals, double q) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    size_t idx = static_cast<size_t>(q * static_cast<double>(vals.size() - 1));
    return vals[std::min(idx, vals.size() - 1)];
}

void print_local_lan_ips(uint16_t port) {
    char host[256]{};
    if (gethostname(host, sizeof(host)) == 0) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host, nullptr, &hints, &res) == 0) {
            std::printf("[Host] Listening on UDP port %u. Connect from any LAN PC using:\n", port);
            for (auto* p = res; p; p = p->ai_next) {
                char ip[INET_ADDRSTRLEN]{};
                auto* sin = reinterpret_cast<sockaddr_in*>(p->ai_addr);
                inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
                std::printf("       oss.exe viewer --connect %s --port %u --fps 144 --bitrate 80\n", ip, port);
            }
            freeaddrinfo(res);
        }
    }
}

int run_host(const CliOptions& opt, std::atomic<bool>* ready_flag = nullptr) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ScopedMmcss mmcss(L"Games");

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        std::printf("[Host] Failed to create UDP socket.\n");
        return 1;
    }

    // Set non-blocking mode for low-latency control polling alongside frame loop
    u_long nonblock = 1;
    ioctlsocket(sock, FIONBIO, &nonblock);
    int rcvbuf = 4 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(opt.port);
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(sock, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR) {
        std::printf("[Host] Failed to bind UDP port %u (error %d).\n", opt.port, WSAGetLastError());
        closesocket(sock);
        return 1;
    }

    print_local_lan_ips(opt.port);
    if (ready_flag) *ready_flag = true;

    SuperScreenManager super_screen;
    GpuDesktopCapturer capturer;
    HwVideoEncoder encoder;
    PearsonBurstCongestionController cc;
    PacedFecSender sender;
    HoloSplitHostEngine holo_host;
    WasapiAudioStreamer audio_streamer;
    sender.configureSocket(sock, 88000);

    // LAN Auto-Discovery Beacon thread (so MBP14 Mac client discovers this PC automatically!)
    std::atomic<bool> beacon_run{true};
    std::thread beacon_thread([&]() {
        SOCKET bs = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (bs == INVALID_SOCKET) return;
        BOOL bcast = TRUE;
        setsockopt(bs, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(kDiscoveryPort);
        dst.sin_addr.s_addr = INADDR_BROADCAST;

        LanBeaconMsg msg{};
        msg.allow_superscreen = opt.allow_superscreen ? 1 : 0;
        msg.stream_port = opt.port;
        auto disp = SuperScreenManager::query_primary_display();
        msg.native_width = static_cast<uint16_t>(disp.width);
        msg.native_height = static_cast<uint16_t>(disp.height);
        msg.native_hz = static_cast<uint16_t>(disp.hz);
        gethostname(msg.host_name, sizeof(msg.host_name) - 1);
        std::snprintf(msg.gpu_name, sizeof(msg.gpu_name), "AMD Radeon RX 7800 XT (HEVC HW)");

        while (beacon_run && g_running) {
            sendto(bs, reinterpret_cast<const char*>(&msg), sizeof(msg), 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            for (int i = 0; i < 20 && beacon_run && g_running; ++i) Sleep(100);
        }
        closesocket(bs);
    });

    bool has_viewer = false;
    sockaddr_in viewer_addr{};
    uint64_t last_viewer_seen_us = 0;
    uint32_t active_fps = opt.fps;
    uint32_t frame_id = 1;
    HighResTimer frame_timer;
    uint64_t next_frame_deadline_us = qpc_us();

    uint64_t stat_last_us = qpc_us();
    uint32_t stat_frames = 0;
    uint64_t stat_bytes = 0;
    double stat_cap_ms_sum = 0.0;
    double stat_enc_ms_sum = 0.0;

    uint32_t next_session_seq = 1;
    uint32_t active_ceiling_kbps = 92000;
    bool holosplit_session_active = false;
    uint64_t session_start_us = 0;
    uint64_t last_active_us = 0;
    uint64_t last_idle_emit_us = 0;
    int static_converge_left = 0;
    bool idr_pending = true;
    uint64_t last_idr_sent_us = 0;
    double last_idr_wire_ms = 25.0;
    std::vector<double> host_post_warmup_enc_ms;

    uint8_t ctrl_buf[2048];
    uint64_t start_us = qpc_us();
    HANDLE stop_evt = nullptr;
    if (!opt.stop_event_name.empty()) {
        stop_evt = OpenEventA(SYNCHRONIZE, FALSE, opt.stop_event_name.c_str());
    }

    while (g_running) {
        if (stop_evt && WaitForSingleObject(stop_evt, 0) == WAIT_OBJECT_0) {
            std::printf("[Host] Stop signal received, shutting down cleanly...\n");
            break;
        }
        if (opt.duration_sec > 0 && (qpc_us() - start_us) > opt.duration_sec * 1000000ULL + 1500000ULL) {
            break;
        }

        // 1. Poll incoming Viewer control/feedback/input datagrams
        for (;;) {
            sockaddr_in from{};
            int from_len = sizeof(from);
            int n = recvfrom(sock, reinterpret_cast<char*>(ctrl_buf), sizeof(ctrl_buf), 0,
                             reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n <= 0) break;
            if (n < static_cast<int>(sizeof(ControlHeader))) continue;

            const auto* ch = reinterpret_cast<const ControlHeader*>(ctrl_buf);
            if (ch->magic != kMagicControl) continue;

            auto kind = static_cast<PacketKind>(ch->kind);
            if (kind == PacketKind::ViewerHello && n >= static_cast<int>(sizeof(ViewerHelloMsg))) {
                const auto* hello = reinterpret_cast<const ViewerHelloMsg*>(ctrl_buf);
                // Ignore duplicate handshake retries from same viewer while already streaming
                if (has_viewer && from.sin_addr.s_addr == viewer_addr.sin_addr.s_addr &&
                    from.sin_port == viewer_addr.sin_port && (qpc_us() - last_viewer_seen_us) < 1000000ULL) {
                    continue;
                }
                viewer_addr = from;
                last_viewer_seen_us = qpc_us();

                char peer_ip[INET_ADDRSTRLEN]{};
                inet_ntop(AF_INET, &from.sin_addr, peer_ip, sizeof(peer_ip));
                std::printf("[Host] Viewer connected from %s:%u (req %ux%u @ %uHz, %u kbps, SuperScreen=%u)\n",
                            peer_ip, ntohs(from.sin_port),
                            hello->requested_width, hello->requested_height,
                            hello->requested_fps, hello->requested_bitrate_kbps,
                            hello->super_screen_mode);

                SuperScreenManager::ensure_any_display_active();
                bool ss_applied = false;
                auto req_ss = static_cast<SuperScreenMode>(hello->super_screen_mode);
                if (opt.allow_superscreen && req_ss != SuperScreenMode::Off) {
                    ss_applied = super_screen.apply(req_ss, hello->requested_width,
                                                    hello->requested_height, hello->requested_fps);
                } else {
                    super_screen.restore();
                }

                uint32_t target_w = opt.width ? opt.width : 0;
                uint32_t target_h = opt.height ? opt.height : 0;
                if (target_w == 0 && target_h == 0 && !ss_applied &&
                    hello->requested_width > 0 && hello->requested_height > 0 && opt.mode != "selftest") {
                    auto disp = SuperScreenManager::query_primary_display();
                    if (disp.width > 0 && disp.height > 0 &&
                        (disp.width > hello->requested_width || disp.height > hello->requested_height)) {
                        double scale = std::min(static_cast<double>(hello->requested_width) / disp.width,
                                                static_cast<double>(hello->requested_height) / disp.height);
                        target_w = std::max(64U, static_cast<uint32_t>(disp.width * scale) & ~1U);
                        target_h = std::max(64U, static_cast<uint32_t>(disp.height * scale) & ~1U);
                        std::printf("[Host] GPU scaling %ux%u -> %ux%u (fit requested %ux%u, aspect preserved)\n",
                                    disp.width, disp.height, target_w, target_h,
                                    hello->requested_width, hello->requested_height);
                    }
                }
                active_fps = hello->requested_fps ? hello->requested_fps : opt.fps;
                uint32_t req_kbps = hello->requested_bitrate_kbps
                                        ? hello->requested_bitrate_kbps
                                        : (opt.bitrate_mbps * 1000);
                uint32_t ceiling_kbps = hello->link_ceiling_kbps ? hello->link_ceiling_kbps : (opt.ceiling_mbps * 1000);
                active_ceiling_kbps = ceiling_kbps;
                sender.set_link_ceiling_kbps(ceiling_kbps);
                // Keep video bitrate <= 78% of wire ceiling so RS-FEC + headers + optional HoloSplit fit cleanly
                req_kbps = std::min(req_kbps, (ceiling_kbps * 78U) / 100U);

                encoder.shutdown();
                capturer.set_static_synthetic(opt.static_scene);
                const wchar_t* pref_dev = super_screen.active_device_name().empty()
                                              ? nullptr
                                              : super_screen.active_device_name().c_str();
                if (!capturer.init(opt.display_idx, target_w, target_h, opt.mode == "selftest", pref_dev)) {
                    std::printf("[Host] Failed to initialize GPU desktop capturer.\n");
                    continue;
                }
                bool use_hevc = opt.prefer_hevc && (hello->prefer_hevc != 0);
                EncoderPreset enc_preset = (hello->encoder_preset <= 2)
                                               ? static_cast<EncoderPreset>(hello->encoder_preset)
                                               : opt.preset;
                if (!encoder.init(capturer.device(), capturer.width(), capturer.height(),
                                  active_fps, req_kbps, use_hevc, enc_preset)) {
                    std::printf("[Host] Failed to initialize GPU video encoder.\n");
                    continue;
                }

                cc.init(req_kbps, 8000, ceiling_kbps);
                encoder.force_keyframe();
                idr_pending = true;
                last_idr_sent_us = 0;
                last_idr_wire_ms = 25.0;
                host_post_warmup_enc_ms.clear();
                uint32_t session_id = static_cast<uint32_t>(qpc_us() & 0xFFFFFFFFULL) ^ (next_session_seq++ * 0x9E3779B9U);
                if (session_id == 0) session_id = 1;
                holosplit_session_active = opt.enable_holosplit || (hello->enable_holosplit != 0) || opt.static_scene;
                if (holosplit_session_active) {
                    holo_host.start(capturer.width(), capturer.height(), session_id, &sender, viewer_addr);
                } else {
                    holo_host.stop();
                }
                session_start_us = qpc_us();
                last_active_us = 0;
                last_idle_emit_us = 0;
                static_converge_left = 0;
                has_viewer = true;
                next_frame_deadline_us = session_start_us;

                if (hello->enable_audio && opt.mode != "selftest") {
                    audio_streamer.start(sock, viewer_addr);
                } else {
                    audio_streamer.stop();
                }

                HostWelcomeMsg welcome{};
                welcome.hdr.kind = static_cast<uint8_t>(PacketKind::HostWelcome);
                welcome.hdr.send_qpc_us = qpc_us();
                welcome.actual_width = capturer.width();
                welcome.actual_height = capturer.height();
                welcome.actual_fps = active_fps;
                welcome.actual_bitrate_kbps = encoder.current_bitrate_kbps();
                welcome.codec = static_cast<uint8_t>(encoder.codec());
                welcome.super_screen_active = ss_applied ? 1 : 0;
                welcome.audio_active = (hello->enable_audio && opt.mode != "selftest") ? 1 : 0;
                welcome.holosplit_active = holosplit_session_active ? 1 : 0;
                welcome.session_id = session_id;

                // Send welcome 3x for instant UDP reliability
                for (int r = 0; r < 3; ++r) {
                    sendto(sock, reinterpret_cast<const char*>(&welcome), sizeof(welcome), 0,
                           reinterpret_cast<const sockaddr*>(&viewer_addr), sizeof(viewer_addr));
                }
            } else if (has_viewer) {
                last_viewer_seen_us = qpc_us();
                if (kind == PacketKind::RequestKeyframe) {
                    uint64_t cooldown_us = static_cast<uint64_t>(std::max(200.0, last_idr_wire_ms * 2.5) * 1000.0);
                    if (!idr_pending && (last_viewer_seen_us - last_idr_sent_us) >= cooldown_us) {
                        encoder.force_keyframe();
                        idr_pending = true;
                    }
                } else if (kind == PacketKind::ShardNack && n >= static_cast<int>(sizeof(ShardNackMsg))) {
                    const auto* nack = reinterpret_cast<const ShardNackMsg*>(ctrl_buf);
                    sender.retransmit_shards(*nack, viewer_addr);
                } else if (kind == PacketKind::HoloStateAck && n >= static_cast<int>(sizeof(HoloStateAckHeader))) {
                    const auto* ack = reinterpret_cast<const HoloStateAckHeader*>(ctrl_buf);
                    size_t need = sizeof(HoloStateAckHeader) + static_cast<size_t>(ack->tile_count) * sizeof(uint16_t);
                    if (static_cast<size_t>(n) >= need) {
                        const uint16_t* tokens = reinterpret_cast<const uint16_t*>(ctrl_buf + sizeof(HoloStateAckHeader));
                        holo_host.on_state_ack(ack, tokens);
                    }
                } else if (kind == PacketKind::TransportFeedback && n >= static_cast<int>(sizeof(TransportFeedbackMsg))) {
                    const auto* fb = reinterpret_cast<const TransportFeedbackMsg*>(ctrl_buf);
                    cc.on_feedback(*fb);
                    encoder.set_bitrate_kbps(cc.target_bitrate_kbps());
                } else if (kind == PacketKind::InputEvent && n >= static_cast<int>(sizeof(InputEventMsg))) {
                    const auto* ie = reinterpret_cast<const InputEventMsg*>(ctrl_buf);
                    RECT cap_rect = capturer.desktop_rect();
                    InputInjector::inject(*ie, (cap_rect.right > cap_rect.left) ? &cap_rect : nullptr);
                } else if (kind == PacketKind::ViewerGoodbye) {
                    std::printf("[Host] Viewer disconnected cleanly.\n");
                    has_viewer = false;
                    holo_host.stop();
                    audio_streamer.stop();
                    encoder.shutdown();
                    capturer.shutdown();
                    super_screen.restore();
                }
            }
        }

        if (!has_viewer) {
            Sleep(5);
            continue;
        }

        // Auto-disconnect & restore SuperScreen if Viewer vanishes for > 5 seconds
        if (qpc_us() - last_viewer_seen_us > 5000000ULL) {
            std::printf("[Host] Viewer timed out; restoring Host display.\n");
            has_viewer = false;
            holo_host.stop();
            audio_streamer.stop();
            encoder.shutdown();
            capturer.shutdown();
            super_screen.restore();
            continue;
        }

        // 2. High-precision 144Hz/240Hz Frame Cadence Tick
        frame_timer.sleep_until_us(next_frame_deadline_us);
        uint64_t interval_us = 1000000ULL / std::max<uint32_t>(active_fps, 1);
        uint64_t now_us = qpc_us();
        if (now_us > next_frame_deadline_us + interval_us * 2) {
            next_frame_deadline_us = now_us + interval_us;
        } else {
            next_frame_deadline_us += interval_us;
        }

        // 3. Zero-Copy GPU Capture + optional DXGI Damage/MoveRect HoloSplit
        uint64_t t0 = qpc_us();
        CapturedGpuFrame cap{};
        if (!capturer.capture_frame(cap, 0)) continue;

        if (holosplit_session_active) {
            holo_host.on_frame_damage(cap);
            capturer.poll_and_request_holo_bgra(
                holo_host.consume_readback_box_request(),
                [&](const uint8_t* staged_bgra, uint32_t staged_pitch, const HoloReadbackBox& staged_box) {
                    holo_host.on_bgra_readback(staged_bgra, staged_pitch, staged_box);
                });
        }

        // Print host stats periodically even during Zero-Hertz idle
        auto maybe_log_host_stats = [&]() {
            uint64_t elapsed_stat_us = qpc_us() - stat_last_us;
            if (elapsed_stat_us < 1000000ULL) return;
            double sec = elapsed_stat_us / 1e6;
            double fps = stat_frames / sec;
            double enc_mbps = (stat_bytes * 8.0) / (sec * 1e6);
            double strip_mbps = (encoder.consume_stripped_filler_bytes() * 8.0) / (sec * 1e6);
            double wire_vid_mbps = (sender.consume_video_wire_bytes_sent() * 8.0) / (sec * 1e6);
            double holo_mbps = (sender.consume_holo_bytes_sent() * 8.0) / (sec * 1e6);
            double avg_cap = stat_frames ? (stat_cap_ms_sum / stat_frames) : 0.0;
            double avg_enc = stat_frames ? (stat_enc_ms_sum / stat_frames) : 0.0;
            if (holosplit_session_active) {
                std::printf("[Host] %.1f fps | Enc %.1fM (Strip %.1fM) | Wire %.2f + Holo %.2f = %.2fM (Q=%.1fms) | Cap+VP %.2fms | Enc %.2fms | HoloSplit=%.1f%% | FEC=%s\n",
                            fps, enc_mbps, strip_mbps, wire_vid_mbps, holo_mbps, wire_vid_mbps + holo_mbps,
                            sender.estimated_queue_delay_ms(), avg_cap, avg_enc,
                            holo_host.lossless_coverage_pct(), cc.fec_suppressed() ? "SUPPRESSED" : "ACTIVE");
            } else {
                std::printf("[Host] %.1f fps | Enc %.1fM (Strip %.1fM) | Wire %.2fM (Q=%.1fms) | Cap+VP %.2fms | Enc %.2fms | HoloSplit=OFF | FEC=%s\n",
                            fps, enc_mbps, strip_mbps, wire_vid_mbps,
                            sender.estimated_queue_delay_ms(), avg_cap, avg_enc,
                            cc.fec_suppressed() ? "SUPPRESSED" : "ACTIVE");
            }
            stat_last_us = qpc_us();
            stat_frames = 0;
            stat_bytes = 0;
            stat_cap_ms_sum = 0.0;
            stat_enc_ms_sum = 0.0;
        };

        // Zero-Hertz Static Screen Adaptive FPS (in live host mode):
        // Emits 4 convergence frames uniformly across the full screen on settle, then drops to 2 FPS keepalive;
        // wakes in 0ms back to full 120Hz/144Hz the instant any desktop pixel updates!
        if (opt.mode != "selftest") {
            if (cap.is_new_desktop_frame) {
                last_active_us = t0;
                static_converge_left = holosplit_session_active ? 2 : 4;
            } else if (last_active_us != 0 && (t0 - last_active_us) > 120000ULL) {
                if (static_converge_left > 0) {
                    --static_converge_left;
                } else if ((t0 - last_idle_emit_us) < 500000ULL) {
                    maybe_log_host_stats();
                    continue; // Zero-Hertz idle: 2 FPS video keepalive
                } else {
                    last_idle_emit_us = t0;
                }
            }
        }

        // Zero-backlog pre-encode admission guard: never encode a new P-frame if Pacer still holds an unstarted frame
        const double q_ms = sender.estimated_queue_delay_ms();
        const size_t q_frames = sender.queued_video_frames();
        cc.on_pacer_queue_delay(q_ms, qpc_us());
        encoder.set_bitrate_kbps(cc.target_bitrate_kbps());
        if ((q_frames >= 1 || q_ms > 10.0) && !idr_pending) {
            maybe_log_host_stats();
            continue;
        }
        uint64_t t1 = qpc_us();

        // 4. Zero-Copy GPU Hardware Encode (HEVC / H.264) + In-Place Filler NALU Stripping
        EncodedBitStream bs;
        if (!encoder.encode_texture(cap.nv12_tex, bs) || bs.data.empty()) continue;
        uint64_t t2 = qpc_us();

        if (bs.is_keyframe) {
            idr_pending = false;
            last_idr_sent_us = t2;
            last_idr_wire_ms = (static_cast<double>(bs.data.size()) * 8.0 * 1.18) /
                               std::max<double>(1.0, static_cast<double>(active_ceiling_kbps));
        }
        if ((t2 - session_start_us) >= 1000000ULL) {
            host_post_warmup_enc_ms.push_back((t2 - t1) / 1000.0);
        }

        // 5. AVX2 GF(256) Multi-Group MTU-Safe RS-FEC + Micro-Burst Pacer UDP Transmission
        uint32_t cur_fid = frame_id++;
        sender.send_frame(viewer_addr, cur_fid, encoder.codec(), bs.is_keyframe,
                          static_cast<uint16_t>(cap.width), static_cast<uint16_t>(cap.height),
                          t0, t2, cap.cursor_x, cap.cursor_y,
                          bs.data.data(), bs.data.size(), cc, active_fps);

        ++stat_frames;
        stat_bytes += bs.data.size();
        stat_cap_ms_sum += (t1 - t0) / 1000.0;
        stat_enc_ms_sum += (t2 - t1) / 1000.0;
        maybe_log_host_stats();
    }

    if (!host_post_warmup_enc_ms.empty()) {
        std::printf("[Host Summary] Post-warmup Encode P50=%.2f ms | P95=%.2f ms (%zu frames)\n",
                    percentile_ms(host_post_warmup_enc_ms, 0.50),
                    percentile_ms(host_post_warmup_enc_ms, 0.95),
                    host_post_warmup_enc_ms.size());
    }

    beacon_run = false;
    if (beacon_thread.joinable()) beacon_thread.join();
    holo_host.stop();
    audio_streamer.stop();
    sender.stop();
    if (stop_evt) CloseHandle(stop_evt);
    super_screen.restore();
    encoder.shutdown();
    closesocket(sock);
    CoUninitialize();
    return 0;
}

int run_viewer(const CliOptions& opt) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ScopedMmcss mmcss(L"Games");

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) return 1;

    u_long nonblock = 1;
    ioctlsocket(sock, FIONBIO, &nonblock);
    int rcvbuf = 16 * 1024 * 1024; // 16 MB receive socket buffer for zero OS drop at 100+ Mbps
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));

    sockaddr_in host_addr{};
    host_addr.sin_family = AF_INET;
    host_addr.sin_port = htons(opt.port);
    if (inet_pton(AF_INET, opt.connect_ip.c_str(), &host_addr.sin_addr) != 1) {
        std::printf("[Viewer] Invalid Host IP: %s\n", opt.connect_ip.c_str());
        closesocket(sock);
        return 1;
    }

    auto local_disp = SuperScreenManager::query_primary_display();
    ViewerHelloMsg hello{};
    hello.hdr.kind = static_cast<uint8_t>(PacketKind::ViewerHello);
    hello.requested_width = opt.width ? opt.width : local_disp.width;
    hello.requested_height = opt.height ? opt.height : local_disp.height;
    hello.requested_fps = opt.fps ? opt.fps : local_disp.hz;
    hello.requested_bitrate_kbps = opt.bitrate_mbps * 1000;
    hello.link_ceiling_kbps = opt.ceiling_mbps * 1000;
    hello.prefer_hevc = opt.prefer_hevc ? 1 : 0;
    hello.super_screen_mode = static_cast<uint8_t>(opt.ss_mode);
    hello.encoder_preset = static_cast<uint8_t>(opt.preset);
    hello.enable_holosplit = (opt.enable_holosplit || opt.static_scene) ? 1 : 0;

    std::printf("[Viewer] Connecting to %s:%u (requesting %ux%u @ %uHz, %u Mbps)...\n",
                opt.connect_ip.c_str(), opt.port,
                hello.requested_width, hello.requested_height,
                hello.requested_fps, opt.bitrate_mbps);

    HostWelcomeMsg welcome{};
    bool connected = false;
    uint64_t wait_start_us = qpc_us();
    uint8_t pkt_buf[16384];

    while (g_running && !connected) {
        hello.hdr.send_qpc_us = qpc_us();
        sendto(sock, reinterpret_cast<const char*>(&hello), sizeof(hello), 0,
               reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));

        for (int wait_ms = 0; wait_ms < 200 && !connected; wait_ms += 5) {
            Sleep(5);
            int n = recvfrom(sock, reinterpret_cast<char*>(pkt_buf), sizeof(pkt_buf), 0, nullptr, nullptr);
            if (n >= static_cast<int>(sizeof(HostWelcomeMsg))) {
                const auto* ch = reinterpret_cast<const ControlHeader*>(pkt_buf);
                if (ch->magic == kMagicControl && ch->kind == static_cast<uint8_t>(PacketKind::HostWelcome)) {
                    welcome = *reinterpret_cast<const HostWelcomeMsg*>(pkt_buf);
                    connected = true;
                }
            }
        }
        if (opt.duration_sec > 0 && (qpc_us() - wait_start_us) > 5000000ULL) {
            std::printf("[Viewer] Handshake timed out.\n");
            closesocket(sock);
            return 1;
        }
    }
    if (!connected) {
        closesocket(sock);
        return 0;
    }

    auto stream_codec = static_cast<CodecType>(welcome.codec);
    std::printf("[Viewer] Connected! Stream: %ux%u @ %uHz | Codec: %s | SuperScreen=%s\n",
                welcome.actual_width, welcome.actual_height, welcome.actual_fps,
                stream_codec == CodecType::HEVC ? "HEVC (H.265)" : "H.264",
                welcome.super_screen_active ? "ACTIVE" : "Native");

    bool is_loopback = (opt.connect_ip == "127.0.0.1" || opt.connect_ip == "localhost");
    uint16_t ctrl_seq = 1;

    D3D11LowLatencyViewer renderer;
    if (!renderer.init(welcome.actual_width, welcome.actual_height, opt.headless,
                       [&](const InputEventMsg& ev_in) {
                           InputEventMsg ev = ev_in;
                           ev.hdr.seq = ctrl_seq++;
                           ev.hdr.send_qpc_us = qpc_us();
                           // Send critical button/key transitions 2x for 0-RTT input loss resilience
                           int copies = (ev.input_kind == static_cast<uint8_t>(InputKind::MouseMoveAbs)) ? 1 : 2;
                           for (int c = 0; c < copies; ++c) {
                               sendto(sock, reinterpret_cast<const char*>(&ev), sizeof(ev), 0,
                                      reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));
                           }
                       },
                       !is_loopback)) {
        std::printf("[Viewer] Failed to initialize D3D11 renderer.\n");
        closesocket(sock);
        return 1;
    }

    HwVideoDecoder decoder;
    bool decode_enabled = !opt.no_decode;
    if (decode_enabled && !decoder.init(renderer.device(), stream_codec, welcome.actual_width, welcome.actual_height)) {
        if (opt.headless) {
            std::printf("[Viewer] Decoder MFT unavailable in headless mode; switching to reassembly-only timing.\n");
            decode_enabled = false;
        } else {
            std::printf("[Viewer] Failed to initialize hardware video decoder.\n");
            closesocket(sock);
            return 1;
        }
    }

    // Request immediate IDR keyframe now that decoder is ready
    ControlHeader pli{};
    pli.kind = static_cast<uint8_t>(PacketKind::RequestKeyframe);
    pli.seq = ctrl_seq++;
    pli.send_qpc_us = qpc_us();
    sendto(sock, reinterpret_cast<const char*>(&pli), sizeof(pli), 0,
           reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));

    VideoFrameAssembler assembler;
    HoloSplitReceiver holo_recv;
    const bool viewer_holo_active = (welcome.holosplit_active != 0);
    renderer.reset_holo_atlas();
    if (viewer_holo_active) {
        holo_recv.configure(welcome.actual_width, welcome.actual_height, welcome.session_id,
                            [&](uint32_t px, uint32_t py, uint32_t pw, uint32_t ph, const uint8_t* bgra, size_t stride) {
                                renderer.upload_holo_region(px, py, pw, ph, bgra, stride);
                            });
    }
    std::mt19937 rng(42);
    std::uniform_real_distribution<double> uni(0.0, 1.0);

    uint64_t stream_start_us = qpc_us();
    uint64_t last_fb_us = stream_start_us;
    uint64_t last_holo_ack_us = stream_start_us;
    uint64_t last_stat_us = stream_start_us;

    uint32_t stat_decoded_frames = 0;
    uint64_t stat_recv_bytes = 0;
    double stat_dec_ms_sum = 0.0;
    double stat_e2e_ms_sum = 0.0;
    uint64_t total_decoded_frames = 0;
    uint64_t total_sim_dropped_shards = 0;
    uint32_t decoder_stall_count = 0;
    uint64_t last_decoder_pli_us = 0;

    std::vector<double> viewer_post_warmup_cap_to_reasm_ms;
    std::vector<double> viewer_post_warmup_e2e_ms;
    uint64_t post_warmup_frames = 0;
    uint64_t post_warmup_start_us = stream_start_us + 1000000ULL;
    uint64_t post_warmup_end_us = post_warmup_start_us;
    double holo_t50_s = -1.0, holo_t90_s = -1.0, holo_t100_s = -1.0;

    while (g_running && renderer.pump_messages()) {
        uint64_t now_us = qpc_us();
        if (opt.duration_sec > 0 && (now_us - stream_start_us) >= opt.duration_sec * 1000000ULL) {
            break;
        }

        // Drain all arrived UDP shards in tight batch (unlimited up to 2048/turn so 120Hz + HoloSplit never backs up)
        bool got_any_pkt = false;
        for (int burst = 0; burst < 2048; ++burst) {
            int n = recvfrom(sock, reinterpret_cast<char*>(pkt_buf), sizeof(pkt_buf), 0, nullptr, nullptr);
            if (n <= 0) break;
            got_any_pkt = true;

            if (opt.drop_sim_ratio > 0.0 && n >= 4) {
                uint32_t magic = *reinterpret_cast<const uint32_t*>(pkt_buf);
                if (magic == kMagicHolo && uni(rng) < opt.drop_sim_ratio) {
                    ++total_sim_dropped_shards;
                    continue;
                }
                if (magic == kMagicVideo && n >= static_cast<int>(sizeof(VideoShardHeader))) {
                    const auto* vh = reinterpret_cast<const VideoShardHeader*>(pkt_buf);
                    if (!vh->is_keyframe && uni(rng) < opt.drop_sim_ratio) {
                        ++total_sim_dropped_shards;
                        continue;
                    }
                }
            }

            if (n >= 4 && *reinterpret_cast<const uint32_t*>(pkt_buf) == kMagicHolo) {
                if (viewer_holo_active && holo_recv.handle_packet(pkt_buf, static_cast<size_t>(n))) {
                    double cov = holo_recv.lossless_coverage_pct();
                    double dt_s = (qpc_us() - stream_start_us) / 1e6;
                    if (holo_t50_s < 0.0 && cov >= 50.0) holo_t50_s = dt_s;
                    if (holo_t90_s < 0.0 && cov >= 90.0) holo_t90_s = dt_s;
                    if (holo_t100_s < 0.0 && cov >= 99.9) holo_t100_s = dt_s;
                }
                continue;
            }

            auto handle_decoded_frame = [&](const ReassembledVideoFrame& frame) {
                uint64_t dec_t0 = qpc_us();
                bool presented = false;
                if (decode_enabled) {
                    decoder.decode(frame.bitstream.data(), frame.bitstream.size(),
                                   [&](ID3D11Texture2D* tex, UINT sub_idx, const uint8_t* raw_nv12, size_t raw_len) {
                                       renderer.present_nv12(tex, sub_idx, raw_nv12, raw_len,
                                                             viewer_holo_active ? &holo_recv : nullptr);
                                       presented = true;
                                   });
                } else {
                    presented = true;
                }
                uint64_t dec_t1 = qpc_us();

                if (presented) {
                    decoder_stall_count = 0;
                    ++stat_decoded_frames;
                    ++total_decoded_frames;
                    stat_recv_bytes += frame.bitstream.size();
                    stat_dec_ms_sum += (dec_t1 - dec_t0) / 1000.0;
                    if (is_loopback && dec_t1 >= frame.capture_qpc_us) {
                        stat_e2e_ms_sum += (dec_t1 - frame.capture_qpc_us) / 1000.0;
                    }
                    if (dec_t1 >= post_warmup_start_us) {
                        ++post_warmup_frames;
                        post_warmup_end_us = dec_t1;
                        if (is_loopback && frame.complete_qpc_us >= frame.capture_qpc_us) {
                            viewer_post_warmup_cap_to_reasm_ms.push_back(
                                (frame.complete_qpc_us - frame.capture_qpc_us) / 1000.0);
                        }
                        if (is_loopback && dec_t1 >= frame.capture_qpc_us) {
                            viewer_post_warmup_e2e_ms.push_back((dec_t1 - frame.capture_qpc_us) / 1000.0);
                        }
                    }
                } else if (++decoder_stall_count >= 12 && (dec_t1 - last_decoder_pli_us > 350000ULL)) {
                    decoder_stall_count = 0;
                    last_decoder_pli_us = dec_t1;
                    pli.seq = ctrl_seq++;
                    pli.send_qpc_us = dec_t1;
                    sendto(sock, reinterpret_cast<const char*>(&pli), sizeof(pli), 0,
                           reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));
                }
            };

            ReassembledVideoFrame frame;
            if (assembler.push_shard(pkt_buf, static_cast<size_t>(n), qpc_us(), frame)) {
                handle_decoded_frame(frame);
                ReassembledVideoFrame extra;
                while (assembler.pop_ready_frame(qpc_us(), extra)) {
                    handle_decoded_frame(extra);
                }
            }
        }

        // Flush any reorder-window frames whose 12ms wait expired cleanly (or trigger PLI if timed out)
        {
            ReassembledVideoFrame extra;
            while (assembler.pop_ready_frame(qpc_us(), extra)) {
                uint64_t dec_t0 = qpc_us();
                bool presented = false;
                if (decode_enabled) {
                    decoder.decode(extra.bitstream.data(), extra.bitstream.size(),
                                   [&](ID3D11Texture2D* tex, UINT sub_idx, const uint8_t* raw_nv12, size_t raw_len) {
                                       renderer.present_nv12(tex, sub_idx, raw_nv12, raw_len,
                                                             viewer_holo_active ? &holo_recv : nullptr);
                                       presented = true;
                                   });
                } else {
                    presented = true;
                }
                uint64_t dec_t1 = qpc_us();
                if (presented) {
                    decoder_stall_count = 0;
                    ++stat_decoded_frames;
                    ++total_decoded_frames;
                    stat_recv_bytes += extra.bitstream.size();
                    stat_dec_ms_sum += (dec_t1 - dec_t0) / 1000.0;
                    if (is_loopback && dec_t1 >= extra.capture_qpc_us) {
                        stat_e2e_ms_sum += (dec_t1 - extra.capture_qpc_us) / 1000.0;
                    }
                    if (dec_t1 >= post_warmup_start_us) {
                        ++post_warmup_frames;
                        post_warmup_end_us = dec_t1;
                        if (is_loopback && extra.complete_qpc_us >= extra.capture_qpc_us) {
                            viewer_post_warmup_cap_to_reasm_ms.push_back(
                                (extra.complete_qpc_us - extra.capture_qpc_us) / 1000.0);
                        }
                        if (is_loopback && dec_t1 >= extra.capture_qpc_us) {
                            viewer_post_warmup_e2e_ms.push_back((dec_t1 - extra.capture_qpc_us) / 1000.0);
                        }
                    }
                }
            }
        }

        ShardNackMsg nack{};
        if (assembler.consume_pending_nack(nack)) {
            nack.hdr.seq = ctrl_seq++;
            nack.hdr.send_qpc_us = qpc_us();
            sendto(sock, reinterpret_cast<const char*>(&nack), sizeof(nack), 0,
                   reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));
        }

        if (assembler.consume_pli_needed()) {
            pli.seq = ctrl_seq++;
            pli.send_qpc_us = qpc_us();
            sendto(sock, reinterpret_cast<const char*>(&pli), sizeof(pli), 0,
                   reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));
        }

        // Send periodic HoloSplit state ACK every 40ms only when HoloSplit is active
        now_us = qpc_us();
        if (viewer_holo_active && (now_us - last_holo_ack_us >= 40000ULL)) {
            std::vector<std::vector<uint8_t>> ack_pkts;
            holo_recv.build_state_acks([&]() { return ctrl_seq++; }, now_us, ack_pkts);
            for (const auto& apkt : ack_pkts) {
                sendto(sock, reinterpret_cast<const char*>(apkt.data()), static_cast<int>(apkt.size()), 0,
                       reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));
            }
            last_holo_ack_us = now_us;
        }

        // Send periodic TransportFeedback every 100ms for Pearson Link Pressure + Burst-AIMD
        if (now_us - last_fb_us >= 100000ULL) {
            auto fb = assembler.build_and_reset_feedback(ctrl_seq++, now_us);
            sendto(sock, reinterpret_cast<const char*>(&fb), sizeof(fb), 0,
                   reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));
            last_fb_us = now_us;
        }

        // Print & HUD update every 1 second
        if (now_us - last_stat_us >= 1000000ULL) {
            double sec = (now_us - last_stat_us) / 1e6;
            double fps = stat_decoded_frames / sec;
            double mbps = (stat_recv_bytes * 8.0) / (sec * 1e6);
            double avg_dec_ms = stat_decoded_frames ? (stat_dec_ms_sum / stat_decoded_frames) : 0.0;
            double avg_e2e_ms = (is_loopback && stat_decoded_frames) ? (stat_e2e_ms_sum / stat_decoded_frames) : 0.0;

            if (is_loopback) {
                std::printf("[Viewer] %.1f fps | %.2f Mbps | Dec+Present %.2fms | True E2E %.2fms | HoloSplit Lossless=%.1f%% (%llu tiles) | RS-FEC=%llu (Drops=%llu)\n",
                            fps, mbps, avg_dec_ms, avg_e2e_ms,
                            holo_recv.lossless_coverage_pct(),
                            static_cast<unsigned long long>(holo_recv.total_tiles_decoded()),
                            static_cast<unsigned long long>(assembler.total_fec_recovered()),
                            static_cast<unsigned long long>(total_sim_dropped_shards));
            } else {
                std::printf("[Viewer] %.1f fps | %.2f Mbps | Dec+Present %.2fms | HoloSplit Lossless=%.1f%% | RS-FEC=%llu | Jitter=%.2fms\n",
                            fps, mbps, avg_dec_ms,
                            holo_recv.lossless_coverage_pct(),
                            static_cast<unsigned long long>(assembler.total_fec_recovered()),
                            assembler.jitter_ms());
            }

            wchar_t hud[256];
            swprintf_s(hud, L"OpenSuperScreen [%ux%u %s] %.1f FPS | %.1f Mbps | HoloSplit Lossless: %.1f%% | Dec %.2fms%s | [F8 Input:%s] [F11 Fullscreen]",
                       welcome.actual_width, welcome.actual_height,
                       stream_codec == CodecType::HEVC ? L"HEVC" : L"H264",
                       fps, mbps, holo_recv.lossless_coverage_pct(), avg_dec_ms,
                       is_loopback ? (L" | E2E " + std::to_wstring(avg_e2e_ms).substr(0, 4) + L"ms").c_str() : L"",
                       renderer.input_enabled() ? L"ON" : L"OFF");
            renderer.set_title_hud(hud);

            last_stat_us = now_us;
            stat_decoded_frames = 0;
            stat_recv_bytes = 0;
            stat_dec_ms_sum = 0.0;
            stat_e2e_ms_sum = 0.0;
        }

        if (!got_any_pkt) {
            // Yield lightly (<0.5ms) without hurting 144Hz arrival responsiveness
            SwitchToThread();
            Sleep(0);
        }
    }

    ControlHeader bye{};
    bye.kind = static_cast<uint8_t>(PacketKind::ViewerGoodbye);
    bye.seq = ctrl_seq++;
    bye.send_qpc_us = qpc_us();
    sendto(sock, reinterpret_cast<const char*>(&bye), sizeof(bye), 0,
           reinterpret_cast<const sockaddr*>(&host_addr), sizeof(host_addr));

    std::printf("[Viewer] Session finished. Total decoded frames=%llu, RS-FEC recovered=%llu, HoloSplit lossless coverage=%.1f%% (%llu tiles)\n",
                static_cast<unsigned long long>(total_decoded_frames),
                static_cast<unsigned long long>(assembler.total_fec_recovered()),
                holo_recv.lossless_coverage_pct(),
                static_cast<unsigned long long>(holo_recv.total_tiles_decoded()));
    if (post_warmup_frames > 0 && post_warmup_end_us > post_warmup_start_us) {
        double pw_sec = (post_warmup_end_us - post_warmup_start_us) / 1e6;
        double pw_fps = post_warmup_frames / pw_sec;
        std::printf("[Viewer Summary] Post-warmup FPS=%.1f | Cap->Reassemble P50=%.2f / P95=%.2f ms | E2E P50=%.2f / P95=%.2f ms | HoloSplit t50=%.2fs t90=%.2fs t100=%.2fs\n",
                    pw_fps,
                    percentile_ms(viewer_post_warmup_cap_to_reasm_ms, 0.50),
                    percentile_ms(viewer_post_warmup_cap_to_reasm_ms, 0.95),
                    percentile_ms(viewer_post_warmup_e2e_ms, 0.50),
                    percentile_ms(viewer_post_warmup_e2e_ms, 0.95),
                    holo_t50_s, holo_t90_s, holo_t100_s);
    }

    decoder.shutdown();
    closesocket(sock);
    CoUninitialize();
    return (total_decoded_frames > 0) ? 0 : 2;
}

int run_selftest(CliOptions opt) {
    bool filter_ok = annexb_filler_strip_selftest();
    std::printf("[AnnexB] HEVC FD_NUT / H.264 Filler NALU strip verification: %s\n",
                filter_ok ? "PASS" : "FAIL");
    if (!filter_ok) return 1;

    bool fec_ok = multigroup_fec_selftest();
    std::printf("[RS-FEC] Multi-Group MTU-safe 1.25MB IDR recovery verification: %s\n",
                fec_ok ? "PASS" : "FAIL");
    if (!fec_ok) return 1;

    bool codec_ok = holosplit_codec_selftest();
    std::printf("[HoloSplit] Codec + Replay + HoloMoveCopy verification: %s\n",
                codec_ok ? "PASS (MSE = 0.000000, max_err = 0)" : "FAIL");
    if (!codec_ok) return 1;

    std::printf("================================================================================\n");
    std::printf(" OpenSuperScreen HoloSplit Loopback + RS-FEC Packet Loss Benchmark\n");
    std::printf(" Target: %u FPS | %u Mbps | Simulated UDP Loss: %.1f%%\n",
                opt.fps, opt.bitrate_mbps, opt.drop_sim_ratio * 100.0);
    std::printf("================================================================================\n");

    if (opt.duration_sec == 0) opt.duration_sec = 4;
    opt.connect_ip = "127.0.0.1";

    std::atomic<bool> host_ready{false};
    CliOptions host_opt = opt;
    std::thread host_thread([&]() {
        run_host(host_opt, &host_ready);
    });

    while (!host_ready && g_running) {
        Sleep(10);
    }

    CliOptions viewer_opt = opt;
    int rc = run_viewer(viewer_opt);

    g_running = false;
    if (host_thread.joinable()) host_thread.join();
    return rc;
}

void print_usage() {
    std::printf(
        "OpenSuperScreen (oss.exe) - High-Bitrate High-FPS LAN Remote Desktop\n\n"
        "Usage:\n"
        "  1. Start Host on controlled PC:\n"
        "     oss.exe host [--port 19770] [--fps 144] [--bitrate 80] [--allow-superscreen] [--h264]\n\n"
        "  2. Connect Viewer from controller PC:\n"
        "     oss.exe viewer --connect <HOST_IP> [--port 19770] [--fps 144] [--bitrate 80]\n"
        "                    [--superscreen off|match|idd] [--width W --height H] [--h264]\n\n"
        "  3. Run Local GPU + Network + RS-FEC Benchmark:\n"
        "     oss.exe selftest [--fps 144] [--bitrate 80] [--drop-sim 0.03] [--headless]\n\n"
        "Viewer Hotkeys:\n"
        "  F8   Toggle Mouse/Keyboard input forwarding (auto-OFF on 127.0.0.1, auto-ON on LAN)\n"
        "  F11  Toggle Borderless Fullscreen\n"
    );
}

} // namespace oss

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetConsoleCtrlHandler(oss::console_ctrl_handler, TRUE);

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    oss::CliOptions opt;
    if (argc < 2) {
        oss::print_usage();
        WSACleanup();
        return 0;
    }

    opt.mode = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--connect" && i + 1 < argc) opt.connect_ip = argv[++i];
        else if (a == "--port" && i + 1 < argc) opt.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        else if (a == "--display" && i + 1 < argc) opt.display_idx = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--width" && i + 1 < argc) opt.width = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--height" && i + 1 < argc) opt.height = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--fps" && i + 1 < argc) opt.fps = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--bitrate" && i + 1 < argc) opt.bitrate_mbps = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--ceiling-mbps" && i + 1 < argc) opt.ceiling_mbps = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--duration-sec" && i + 1 < argc) opt.duration_sec = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--drop-sim" && i + 1 < argc) opt.drop_sim_ratio = std::atof(argv[++i]);
        else if (a == "--h264") opt.prefer_hevc = false;
        else if (a == "--preset" && i + 1 < argc) {
            std::string p = argv[++i];
            if (p == "quality") opt.preset = oss::EncoderPreset::Quality;
            else if (p == "speed") opt.preset = oss::EncoderPreset::Speed;
            else opt.preset = oss::EncoderPreset::Balanced;
        }
        else if (a == "--allow-superscreen") opt.allow_superscreen = true;
        else if (a == "--holosplit") opt.enable_holosplit = true;
        else if (a == "--headless") opt.headless = true;
        else if (a == "--static-scene") opt.static_scene = true;
        else if (a == "--no-decode") opt.no_decode = true;
        else if (a == "--stop-event" && i + 1 < argc) opt.stop_event_name = argv[++i];
        else if (a == "--superscreen" && i + 1 < argc) {
            std::string m = argv[++i];
            if (m == "match") opt.ss_mode = oss::SuperScreenMode::MatchMode;
            else if (m == "idd") opt.ss_mode = oss::SuperScreenMode::VirtualIdd;
            else opt.ss_mode = oss::SuperScreenMode::Off;
        }
    }

    int rc = 0;
    if (opt.mode == "host") rc = oss::run_host(opt);
    else if (opt.mode == "viewer") rc = oss::run_viewer(opt);
    else if (opt.mode == "selftest") rc = oss::run_selftest(opt);
    else oss::print_usage();

    WSACleanup();
    return rc;
}
