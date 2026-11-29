#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cstdint>
#include <cmath>
#include <vector>
#include <deque>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include "../shared/protocol.hpp"
#include "../shared/gf256_fec.hpp"
#include "../shared/fec_assembler.hpp"
#include "time_util.hpp"

namespace oss {

// Replicates UU Remote's `pearson_pressure_channel` + `aimd_burst_size_control` + `fec_suppression`
class PearsonBurstCongestionController {
public:
    void init(uint32_t target_kbps, uint32_t min_kbps = 8000, uint32_t max_kbps = 85000) {
        current_kbps_ = std::min(target_kbps, max_kbps);
        base_target_kbps_ = current_kbps_;
        min_kbps_ = std::min(min_kbps, current_kbps_);
        max_kbps_ = max_kbps;
    }

    struct SampleGroup {
        double sent_shards = 0.0;
        double loss_ratio = 0.0;
    };

    void on_feedback(const TransportFeedbackMsg& fb) {
        if (fb.window_expected_shards == 0) return;
        uint32_t lost = (fb.window_expected_shards > fb.window_received_shards)
                            ? (fb.window_expected_shards - fb.window_received_shards) : 0;
        double loss_ratio = static_cast<double>(lost) / static_cast<double>(fb.window_expected_shards);

        history_.push_back({static_cast<double>(fb.window_expected_shards), loss_ratio});
        if (history_.size() > 16) history_.pop_front();

        pearson_r_ = compute_pearson_r();
        last_loss_ratio_ = loss_ratio;

        // Separate random Wi-Fi drops (low Pearson r) from true 100Mbps queue buildup (high Pearson r or jitter)
        bool true_congestion = (loss_ratio > 0.025 && pearson_r_ >= 0.35) ||
                               (loss_ratio > 0.10) ||
                               (fb.arrival_jitter_us > 6000);

        if (true_congestion) {
            ++overuse_streak_;
            clear_streak_ = 0;
            current_kbps_ = std::max(min_kbps_, static_cast<uint32_t>(current_kbps_ * 0.85));
            if (overuse_streak_ >= 2) fec_suppressed_ = true;
        } else {
            overuse_streak_ = 0;
            ++clear_streak_;
            if (clear_streak_ >= 4) fec_suppressed_ = false;
            if (loss_ratio < 0.01 && current_kbps_ < base_target_kbps_) {
                uint32_t step = std::max<uint32_t>(1000, (base_target_kbps_ - current_kbps_) / 8);
                current_kbps_ = std::min(base_target_kbps_, current_kbps_ + step);
            }
        }
    }

    void on_pacer_queue_delay(double queue_ms, uint64_t now_us) {
        if (queue_ms > 18.0) {
            if (now_us - last_q_adj_us_ >= 25000ULL) {
                double factor = (queue_ms > 32.0) ? 0.82 : 0.90;
                current_kbps_ = std::max(min_kbps_, static_cast<uint32_t>(current_kbps_ * factor));
                if (queue_ms > 28.0) fec_suppressed_ = true;
                low_q_streak_ = 0;
                last_q_adj_us_ = now_us;
            }
        } else if (queue_ms < 7.0 && last_loss_ratio_ < 0.01) {
            if (now_us - last_q_adj_us_ >= 60000ULL) {
                if (++low_q_streak_ >= 3) fec_suppressed_ = false;
                if (current_kbps_ < base_target_kbps_) {
                    uint32_t step = std::max<uint32_t>(800, (base_target_kbps_ - current_kbps_) / 12);
                    current_kbps_ = std::min(base_target_kbps_, current_kbps_ + step);
                }
                last_q_adj_us_ = now_us;
            }
        }
    }

    uint16_t compute_parity_shards(uint16_t k, bool is_keyframe) const {
        if (k == 0) return 0;
        if (fec_suppressed_ && !is_keyframe) return 0;
        double ratio = is_keyframe ? 0.18 : (last_loss_ratio_ > 0.005 ? 0.14 : 0.09);
        uint16_t m = static_cast<uint16_t>(std::ceil(k * ratio));
        m = std::max<uint16_t>(1, m);
        if (static_cast<size_t>(k) + m > GF256RS::kMaxTotalShards) {
            m = static_cast<uint16_t>(GF256RS::kMaxTotalShards - k);
        }
        return m;
    }

    uint32_t target_bitrate_kbps() const { return current_kbps_; }
    double pearson_r() const { return pearson_r_; }
    bool fec_suppressed() const { return fec_suppressed_; }

private:
    double compute_pearson_r() const {
        if (history_.size() < 4) return 0.0;
        double sum_x = 0, sum_y = 0;
        for (const auto& s : history_) { sum_x += s.sent_shards; sum_y += s.loss_ratio; }
        double n = static_cast<double>(history_.size());
        double mx = sum_x / n, my = sum_y / n;
        double num = 0, dx2 = 0, dy2 = 0;
        for (const auto& s : history_) {
            double dx = s.sent_shards - mx, dy = s.loss_ratio - my;
            num += dx * dy; dx2 += dx * dx; dy2 += dy * dy;
        }
        double denom = std::sqrt(dx2 * dy2);
        return (denom > 1e-9) ? (num / denom) : 0.0;
    }

    uint32_t current_kbps_ = 70000;
    uint32_t base_target_kbps_ = 70000;
    uint32_t min_kbps_ = 8000;
    uint32_t max_kbps_ = 85000;
    double pearson_r_ = 0.0;
    double last_loss_ratio_ = 0.0;
    int overuse_streak_ = 0;
    int clear_streak_ = 0;
    int low_q_streak_ = 0;
    uint64_t last_q_adj_us_ = 0;
    bool fec_suppressed_ = false;
    std::deque<SampleGroup> history_;
};

// Asynchronous Wire-rate-capped Micro-Burst Pacer (mirrors WebRTC TaskQueuePacedSender2):
// Runs on its own MMCSS thread so GPU encoding Frame N+1 overlaps 100% with 88Mbps-paced UDP TX of Frame N!
class PacedFecSender {
public:
    ~PacedFecSender() { stop(); }

    void configureSocket(SOCKET s, uint32_t link_ceiling_kbps = 88000) {
        stop();
        sock_ = s;
        link_ceiling_kbps_ = std::max<uint32_t>(link_ceiling_kbps, 20000);
        int sndbuf = 4 * 1024 * 1024;
        setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));
        running_ = true;
        worker_ = std::thread([this]() { pacer_loop(); });
    }

    void stop() {
        running_ = false;
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        std::lock_guard<std::mutex> lk(mu_);
        queue_.clear();
        queued_video_wire_bytes_.store(0, std::memory_order_relaxed);
        idle_lossless_queue_.clear();
        idle_q_size_.store(0, std::memory_order_relaxed);
    }

    void set_link_ceiling_kbps(uint32_t ceiling_kbps) {
        if (ceiling_kbps >= 20000) link_ceiling_kbps_ = ceiling_kbps;
    }

    size_t idle_lossless_queue_size() const {
        return idle_q_size_.load(std::memory_order_relaxed);
    }

    // Lock-free estimate of current wire drain delay (pacing horizon + queued video bytes) in ms
    double estimated_queue_delay_ms() const {
        const uint64_t now = qpc_us();
        const uint64_t slot = next_wire_slot_us_.load(std::memory_order_relaxed);
        double ahead_ms = (slot > now) ? static_cast<double>(slot - now) / 1000.0 : 0.0;
        const uint64_t qbytes = queued_video_wire_bytes_.load(std::memory_order_relaxed);
        const uint32_t ceiling = std::max<uint32_t>(link_ceiling_kbps_.load(std::memory_order_relaxed), 20000U);
        double q_ms = (static_cast<double>(qbytes) * 8.0) / static_cast<double>(ceiling);
        return ahead_ms + q_ms;
    }

    // Enqueue HoloSplit control mask (high_priority=true) or lossless tile fragments (high_priority=false,
    // harvested ONLY during idle bandwidth gaps strictly under the 88Mbps wire ceiling!)
    bool enqueue_holo_packet(const sockaddr_in& peer, std::vector<uint8_t>&& pkt, bool high_priority) {
        if (pkt.empty() || sock_ == INVALID_SOCKET || !running_) return false;
        if (high_priority) {
            int sent = sendto(sock_, reinterpret_cast<const char*>(pkt.data()),
                              static_cast<int>(pkt.size()), 0,
                              reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
            return sent > 0;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (idle_lossless_queue_.size() >= 1024) return false;
            idle_lossless_queue_.push_back({peer, std::move(pkt)});
            idle_q_size_.store(idle_lossless_queue_.size(), std::memory_order_relaxed);
        }
        cv_.notify_one();
        return true;
    }

    // Atomically enqueue all fragments of a single tile so a tile never enters the wire half-dropped on queue full
    bool enqueue_holo_tile_frags(const sockaddr_in& peer, std::vector<std::vector<uint8_t>>& frags) {
        if (frags.empty() || sock_ == INVALID_SOCKET || !running_) return false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (idle_lossless_queue_.size() + frags.size() > 1024) return false;
            for (auto& f : frags) {
                idle_lossless_queue_.push_back({peer, std::move(f)});
            }
            idle_q_size_.store(idle_lossless_queue_.size(), std::memory_order_relaxed);
        }
        cv_.notify_one();
        return true;
    }

    uint64_t consume_holo_bytes_sent() {
        return holo_bytes_sent_.exchange(0, std::memory_order_relaxed);
    }

    uint64_t consume_video_wire_bytes_sent() {
        return video_wire_bytes_sent_.exchange(0, std::memory_order_relaxed);
    }

    // Sub-millisecond selective retransmission from 12-group L2 shard cache (avoids giant IDR spikes on 100Mbps LAN!)
    void retransmit_shards(const ShardNackMsg& nack, const sockaddr_in& peer) {
        if (sock_ == INVALID_SOCKET || nack.count == 0) return;
        std::lock_guard<std::mutex> lk(hist_mu_);
        for (const auto& entry : history_ring_) {
            if (entry.frame_id == nack.frame_id && entry.group_idx == nack.group_idx && entry.shard_size > 0) {
                uint16_t max_n = std::min<uint16_t>(nack.count, 8);
                for (uint16_t i = 0; i < max_n; ++i) {
                    uint16_t idx = nack.missing_indices[i];
                    if (idx < entry.total_shards) {
                        const uint8_t* pkt = entry.packets.data() + static_cast<size_t>(idx) * entry.udp_bytes;
                        sendto(sock_, reinterpret_cast<const char*>(pkt),
                               static_cast<int>(entry.udp_bytes), 0,
                               reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
                    }
                }
                break;
            }
        }
    }

    // Non-blocking enqueue from Capture+Encode thread (<0.05ms): always keeps every UDP shard <= path MTU
    // by splitting large IDR keyframes into multiple independent RS-FEC groups (k <= 200).
    void send_frame(const sockaddr_in& peer,
                    uint32_t frame_id,
                    CodecType codec,
                    bool is_keyframe,
                    uint16_t width, uint16_t height,
                    uint64_t capture_qpc_us,
                    uint64_t encode_done_qpc_us,
                    int32_t cursor_x, int32_t cursor_y,
                    const uint8_t* data, size_t total_bytes,
                    const PearsonBurstCongestionController& cc,
                    uint32_t fps) {
        if (total_bytes == 0 || sock_ == INVALID_SOCKET || !running_) return;

        QueuedFrame qf;
        qf.peer = peer;
        qf.frame_id = frame_id;
        qf.codec = codec;
        qf.is_keyframe = is_keyframe;
        qf.fec_suppressed = cc.fec_suppressed();
        qf.width = width;
        qf.height = height;
        qf.capture_qpc_us = capture_qpc_us;
        qf.encode_done_qpc_us = encode_done_qpc_us;
        qf.cursor_x = cursor_x;
        qf.cursor_y = cursor_y;
        qf.fps = fps;
        qf.data.assign(data, data + total_bytes);

        size_t shard_size = kMaxShardPayload;
        if (total_bytes < kMaxShardPayload) {
            shard_size = std::max<size_t>(64, (total_bytes + 31) & ~size_t(31));
            shard_size = std::min(shard_size, kMaxShardPayload);
        }
        qf.shard_size = static_cast<uint16_t>(shard_size);
        const size_t total_k = (total_bytes + shard_size - 1) / shard_size;
        uint8_t group_count = static_cast<uint8_t>(std::min<size_t>(
            64, (total_k + kMaxFecGroupDataShards - 1) / kMaxFecGroupDataShards));
        qf.group_count = std::max<uint8_t>(1, group_count);

        uint64_t est_wire = 0;
        const size_t udp_bytes = sizeof(VideoShardHeader) + shard_size + 46;
        for (uint8_t g = 0; g < qf.group_count; ++g) {
            size_t s0 = (total_k * g) / qf.group_count;
            size_t s1 = (total_k * (g + 1)) / qf.group_count;
            uint16_t kg = static_cast<uint16_t>(std::max<size_t>(1, s1 - s0));
            uint16_t mg = cc.compute_parity_shards(kg, is_keyframe);
            qf.group_m[g] = mg;
            est_wire += static_cast<uint64_t>(kg + mg) * udp_bytes;
        }
        qf.estimated_wire_bytes = est_wire;

        {
            std::lock_guard<std::mutex> lk(mu_);
            if (is_keyframe) {
                queue_.clear();
                queued_video_wire_bytes_.store(0, std::memory_order_relaxed);
            } else if (queue_.size() >= 6) {
                const auto& dropped = queue_.front();
                uint64_t prev = queued_video_wire_bytes_.load(std::memory_order_relaxed);
                queued_video_wire_bytes_.store(
                    prev > dropped.estimated_wire_bytes ? prev - dropped.estimated_wire_bytes : 0ULL,
                    std::memory_order_relaxed);
                queue_.pop_front();
            }
            queued_video_wire_bytes_.fetch_add(qf.estimated_wire_bytes, std::memory_order_relaxed);
            queue_.push_back(std::move(qf));
        }
        cv_.notify_one();
    }

private:
    struct QueuedFrame {
        sockaddr_in peer{};
        uint32_t frame_id = 0;
        CodecType codec = CodecType::HEVC;
        bool is_keyframe = false;
        bool fec_suppressed = false;
        uint16_t width = 0, height = 0;
        uint16_t shard_size = 0;
        uint8_t group_count = 1;
        uint16_t group_m[64]{};
        uint64_t estimated_wire_bytes = 0;
        uint64_t capture_qpc_us = 0, encode_done_qpc_us = 0;
        int32_t cursor_x = -1, cursor_y = -1;
        uint32_t fps = 120;
        std::vector<uint8_t> data;
    };

    void pacer_loop() {
        while (running_) {
            QueuedFrame qf;
            bool have_video = false;
            QueuedHoloPacket hp;
            bool have_holo = false;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&]() { return !running_ || !queue_.empty() || !idle_lossless_queue_.empty(); });
                if (!running_) break;
                if (!queue_.empty()) {
                    qf = std::move(queue_.front());
                    queue_.pop_front();
                    uint64_t prev = queued_video_wire_bytes_.load(std::memory_order_relaxed);
                    queued_video_wire_bytes_.store(
                        prev > qf.estimated_wire_bytes ? prev - qf.estimated_wire_bytes : 0ULL,
                        std::memory_order_relaxed);
                    have_video = true;
                } else if (!idle_lossless_queue_.empty()) {
                    hp = std::move(idle_lossless_queue_.front());
                    idle_lossless_queue_.pop_front();
                    idle_q_size_.store(idle_lossless_queue_.size(), std::memory_order_relaxed);
                    have_holo = true;
                }
            }
            if (have_video) {
                transmit_paced(qf);
            } else if (have_holo) {
                const size_t wire_bytes = hp.pkt.size() + 46;
                const uint32_t ceiling = link_ceiling_kbps_.load();
                const double us_per_pkt = (static_cast<double>(wire_bytes) * 8.0 * 1000.0) / static_cast<double>(ceiling);
                const uint64_t now = qpc_us();
                uint64_t slot = next_wire_slot_us_.load(std::memory_order_relaxed);
                if (slot < now) slot = now;
                if (slot > now) {
                    pacer_timer_.sleep_until_us(slot);
                }
                sendto(sock_, reinterpret_cast<const char*>(hp.pkt.data()),
                       static_cast<int>(hp.pkt.size()), 0,
                       reinterpret_cast<const sockaddr*>(&hp.peer), sizeof(hp.peer));
                holo_bytes_sent_.fetch_add(wire_bytes, std::memory_order_relaxed);
                next_wire_slot_us_.store(slot + static_cast<uint64_t>(us_per_pkt), std::memory_order_relaxed);
            }
        }
    }

    void transmit_paced(const QueuedFrame& qf) {
        const size_t total_bytes = qf.data.size();
        const size_t shard_size = qf.shard_size;
        const size_t total_k = (total_bytes + shard_size - 1) / shard_size;
        const uint8_t group_count = qf.group_count;

        const size_t udp_bytes = sizeof(VideoShardHeader) + shard_size;
        const size_t wire_bytes = udp_bytes + 46;
        const uint32_t ceiling = link_ceiling_kbps_.load();
        const double us_per_pkt = (static_cast<double>(wire_bytes) * 8.0 * 1000.0) / static_cast<double>(ceiling);

        const uint64_t now = qpc_us();
        uint64_t slot = next_wire_slot_us_.load(std::memory_order_relaxed);
        if (slot < now) slot = now;
        if (slot > now + 45000ULL) slot = now + 45000ULL;

        pkt_buf_.resize(udp_bytes);

        for (uint8_t g = 0; g < group_count && running_; ++g) {
            const size_t s0 = (total_k * g) / group_count;
            const size_t s1 = (total_k * (g + 1)) / group_count;
            const uint16_t k = static_cast<uint16_t>(std::max<size_t>(1, s1 - s0));
            const uint16_t m = qf.group_m[g];

            const uint32_t group_off = static_cast<uint32_t>(s0 * shard_size);
            const uint32_t group_end = static_cast<uint32_t>(std::min(total_bytes, s1 * shard_size));
            const uint32_t group_bytes = group_end - group_off;

            shard_storage_.assign(static_cast<size_t>(k + m) * shard_size, 0);
            data_ptrs_.resize(k);
            parity_ptrs_.resize(m);

            for (uint16_t i = 0; i < k; ++i) {
                data_ptrs_[i] = shard_storage_.data() + static_cast<size_t>(i) * shard_size;
                size_t offset = group_off + static_cast<size_t>(i) * shard_size;
                size_t copy_len = (offset < group_end) ? std::min(shard_size, static_cast<size_t>(group_end) - offset) : 0;
                if (copy_len > 0) std::memcpy(data_ptrs_[i], qf.data.data() + offset, copy_len);
            }
            for (uint16_t p = 0; p < m; ++p) {
                parity_ptrs_[p] = shard_storage_.data() + static_cast<size_t>(k + p) * shard_size;
            }
            if (m > 0) {
                GF256RS::instance().encode_parity(data_ptrs_.data(), k, parity_ptrs_.data(), m, shard_size);
            }

            const uint16_t total_shards = k + m;
            SentGroupHistory hist;
            hist.frame_id = qf.frame_id;
            hist.group_idx = g;
            hist.total_shards = total_shards;
            hist.shard_size = static_cast<uint16_t>(shard_size);
            hist.udp_bytes = udp_bytes;
            hist.packets.resize(static_cast<size_t>(total_shards) * udp_bytes);

            for (uint16_t idx = 0; idx < total_shards && running_; ++idx) {
                auto* hdr = reinterpret_cast<VideoShardHeader*>(pkt_buf_.data());
                *hdr = VideoShardHeader{};
                hdr->codec = static_cast<uint8_t>(qf.codec);
                hdr->is_keyframe = qf.is_keyframe ? 1 : 0;
                hdr->fec_suppressed = qf.fec_suppressed ? 1 : 0;
                hdr->frame_id = qf.frame_id;
                hdr->shard_index = idx;
                hdr->data_shards_k = k;
                hdr->parity_shards_m = m;
                hdr->shard_size = static_cast<uint16_t>(shard_size);
                hdr->width = qf.width;
                hdr->height = qf.height;
                hdr->group_idx = g;
                hdr->group_count = group_count;
                hdr->total_frame_bytes = static_cast<uint32_t>(total_bytes);
                hdr->group_offset_bytes = group_off;
                hdr->group_data_bytes = group_bytes;
                hdr->capture_qpc_us = qf.capture_qpc_us;
                hdr->encode_done_qpc_us = qf.encode_done_qpc_us;
                hdr->cursor_x = qf.cursor_x;
                hdr->cursor_y = qf.cursor_y;

                uint16_t valid_bytes = static_cast<uint16_t>(shard_size);
                if (idx < k) {
                    size_t rel_off = static_cast<size_t>(idx) * shard_size;
                    valid_bytes = static_cast<uint16_t>(rel_off < group_bytes ? std::min(shard_size, static_cast<size_t>(group_bytes) - rel_off) : 0);
                }
                hdr->payload_bytes = valid_bytes;

                const uint64_t t_now = qpc_us();
                if (slot > t_now + 200ULL) {
                    pacer_timer_.sleep_until_us(slot);
                }
                hdr->send_qpc_us = qpc_us();

                const uint8_t* src_shard = shard_storage_.data() + static_cast<size_t>(idx) * shard_size;
                std::memcpy(pkt_buf_.data() + sizeof(VideoShardHeader), src_shard, shard_size);
                std::memcpy(hist.packets.data() + static_cast<size_t>(idx) * udp_bytes, pkt_buf_.data(), udp_bytes);

                sendto(sock_, reinterpret_cast<const char*>(pkt_buf_.data()),
                       static_cast<int>(udp_bytes), 0,
                       reinterpret_cast<const sockaddr*>(&qf.peer), sizeof(qf.peer));

                video_wire_bytes_sent_.fetch_add(wire_bytes, std::memory_order_relaxed);
                slot += static_cast<uint64_t>(us_per_pkt);
                next_wire_slot_us_.store(slot, std::memory_order_relaxed);
            }

            {
                std::lock_guard<std::mutex> lk(hist_mu_);
                history_ring_[hist_cursor_++ % kHistoryRingCap] = std::move(hist);
            }
        }
        next_wire_slot_us_.store(slot, std::memory_order_relaxed);
    }

    struct SentGroupHistory {
        uint32_t frame_id = 0;
        uint8_t group_idx = 0;
        uint16_t total_shards = 0;
        uint16_t shard_size = 0;
        size_t udp_bytes = 0;
        std::vector<uint8_t> packets;
    };

    struct QueuedHoloPacket {
        sockaddr_in peer{};
        std::vector<uint8_t> pkt;
    };

    static constexpr size_t kHistoryRingCap = 12;
    SOCKET sock_ = INVALID_SOCKET;
    std::atomic<uint32_t> link_ceiling_kbps_{88000};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> next_wire_slot_us_{0};
    std::atomic<uint64_t> queued_video_wire_bytes_{0};
    HighResTimer pacer_timer_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<QueuedFrame> queue_;
    std::deque<QueuedHoloPacket> idle_lossless_queue_;
    std::atomic<size_t> idle_q_size_{0};
    std::atomic<uint64_t> holo_bytes_sent_{0};
    std::atomic<uint64_t> video_wire_bytes_sent_{0};
    std::thread worker_;
    std::mutex hist_mu_;
    SentGroupHistory history_ring_[kHistoryRingCap];
    size_t hist_cursor_ = 0;
    std::vector<uint8_t> shard_storage_;
    std::vector<uint8_t*> data_ptrs_;
    std::vector<uint8_t*> parity_ptrs_;
    std::vector<uint8_t> pkt_buf_;
};

} // namespace oss
