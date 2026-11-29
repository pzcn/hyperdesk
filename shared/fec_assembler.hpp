#pragma once
// Platform-independent Zero-RTT GF(2^8) RS-FEC Video Frame Assembler (shared by Windows & macOS)

#include <cstdint>
#include <cstring>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include "protocol.hpp"
#include "gf256_fec.hpp"

namespace oss {

struct ReassembledVideoFrame {
    uint32_t frame_id = 0;
    CodecType codec = CodecType::HEVC;
    bool is_keyframe = false;
    bool fec_recovered = false;
    bool fec_suppressed = false;
    uint16_t width = 0, height = 0;
    uint64_t capture_qpc_us = 0;
    uint64_t encode_done_qpc_us = 0;
    uint64_t send_qpc_us = 0;
    uint64_t complete_qpc_us = 0;
    int32_t cursor_x = -1, cursor_y = -1;
    std::vector<uint8_t> bitstream;
};

class VideoFrameAssembler {
public:
    bool push_shard(const uint8_t* pkt, size_t pkt_len, uint64_t now_us, ReassembledVideoFrame& out_frame) {
        if (pkt_len < sizeof(VideoShardHeader)) return false;
        const auto* hdr = reinterpret_cast<const VideoShardHeader*>(pkt);
        if (hdr->magic != kMagicVideo || hdr->kind != static_cast<uint8_t>(PacketKind::VideoShard))
            return false;
        if (pkt_len < sizeof(VideoShardHeader) + hdr->shard_size)
            return false;

        if (has_completed_any_ && hdr->frame_id == last_completed_frame_id_) {
            ++win_received_shards_;
            return false;
        }
        if (has_completed_any_ && static_cast<int32_t>(hdr->frame_id - last_completed_frame_id_) < 0) {
            return false;
        }

        last_echo_host_qpc_us_ = hdr->send_qpc_us;
        if (prev_recv_us_ != 0 && hdr->send_qpc_us >= prev_send_us_) {
            int64_t transit_delta = static_cast<int64_t>(now_us - prev_recv_us_) -
                                    static_cast<int64_t>(hdr->send_qpc_us - prev_send_us_);
            double d = static_cast<double>(transit_delta < 0 ? -transit_delta : transit_delta);
            jitter_us_ += (d - jitter_us_) / 16.0;
        }
        prev_recv_us_ = now_us;
        prev_send_us_ = hdr->send_qpc_us;

        auto& slot = pending_[hdr->frame_id];
        if (!slot.initialized) {
            slot.initialized = true;
            slot.first_seen_us = now_us;
            slot.meta = *hdr;
            uint16_t total = hdr->data_shards_k + hdr->parity_shards_m;
            slot.present.assign(total, false);
            slot.storage.assign(static_cast<size_t>(total) * hdr->shard_size, 0);
            win_expected_shards_ += total;
        }

        uint16_t idx = hdr->shard_index;
        uint16_t total = slot.meta.data_shards_k + slot.meta.parity_shards_m;
        if (idx >= total || slot.present[idx]) return false;

        slot.present[idx] = true;
        ++win_received_shards_;
        if (idx < slot.meta.data_shards_k) ++slot.present_data_count;
        else ++slot.present_parity_count;

        std::memcpy(slot.storage.data() + static_cast<size_t>(idx) * slot.meta.shard_size,
                    pkt + sizeof(VideoShardHeader), slot.meta.shard_size);

        if (slot.present_data_count + slot.present_parity_count < slot.meta.data_shards_k) {
            // If we already saw the tail parity shards (idx >= K) but still have fewer than K total shards,
            // burst loss exceeded M -> immediately queue a selective Micro-NACK for the missing data shards!
            if (idx >= slot.meta.data_shards_k && !slot.nack_sent) {
                uint16_t needed = slot.meta.data_shards_k - (slot.present_data_count + slot.present_parity_count);
                if (needed <= 8) {
                    ShardNackMsg nack{};
                    nack.hdr.kind = static_cast<uint8_t>(PacketKind::ShardNack);
                    nack.frame_id = hdr->frame_id;
                    for (uint16_t i = 0; i < slot.meta.data_shards_k && nack.count < 8; ++i) {
                        if (!slot.present[i]) nack.missing_indices[nack.count++] = i;
                    }
                    if (nack.count > 0) {
                        pending_nack_ = nack;
                        has_pending_nack_ = true;
                        slot.nack_sent = true;
                    }
                }
            }
            evict_old_slots(hdr->frame_id);
            return false;
        }

        bool used_fec = false;
        if (slot.present_data_count < slot.meta.data_shards_k) {
            std::vector<uint8_t*> ptrs(total);
            for (uint16_t i = 0; i < total; ++i) {
                ptrs[i] = slot.storage.data() + static_cast<size_t>(i) * slot.meta.shard_size;
            }
            if (!GF256RS::instance().reconstruct_data(
                    ptrs, slot.present, slot.meta.data_shards_k, slot.meta.parity_shards_m, slot.meta.shard_size)) {
                ++win_incomplete_frames_;
                if (now_us - last_pli_req_us_ > 300000ULL) {
                    need_pli_ = true;
                    last_pli_req_us_ = now_us;
                }
                pending_.erase(hdr->frame_id);
                return false;
            }
            used_fec = true;
            ++win_fec_recovered_frames_;
            ++total_fec_recovered_frames_;
        }

        if (has_completed_any_ && hdr->frame_id > last_completed_frame_id_ + 1 && !hdr->is_keyframe) {
            ++win_incomplete_frames_;
            if (now_us - last_pli_req_us_ > 300000ULL) {
                need_pli_ = true;
                last_pli_req_us_ = now_us;
            }
        }

        out_frame.frame_id = hdr->frame_id;
        out_frame.codec = static_cast<CodecType>(slot.meta.codec);
        out_frame.is_keyframe = slot.meta.is_keyframe != 0;
        out_frame.fec_recovered = used_fec;
        out_frame.fec_suppressed = slot.meta.fec_suppressed != 0;
        out_frame.width = slot.meta.width;
        out_frame.height = slot.meta.height;
        out_frame.capture_qpc_us = slot.meta.capture_qpc_us;
        out_frame.encode_done_qpc_us = slot.meta.encode_done_qpc_us;
        out_frame.send_qpc_us = slot.meta.send_qpc_us;
        out_frame.complete_qpc_us = now_us;
        out_frame.cursor_x = slot.meta.cursor_x;
        out_frame.cursor_y = slot.meta.cursor_y;

        out_frame.bitstream.resize(slot.meta.total_frame_bytes);
        std::memcpy(out_frame.bitstream.data(), slot.storage.data(), slot.meta.total_frame_bytes);

        if (out_frame.is_keyframe) need_pli_ = false;
        has_completed_any_ = true;
        last_completed_frame_id_ = hdr->frame_id;

        for (auto it = pending_.begin(); it != pending_.end();) {
            if (static_cast<int32_t>(it->first - last_completed_frame_id_) <= 0) {
                if (it->first != hdr->frame_id) ++win_incomplete_frames_;
                it = pending_.erase(it);
            } else {
                ++it;
            }
        }
        return true;
    }

    TransportFeedbackMsg build_and_reset_feedback(uint16_t seq, uint64_t now_us) {
        TransportFeedbackMsg fb{};
        fb.hdr.kind = static_cast<uint8_t>(PacketKind::TransportFeedback);
        fb.hdr.seq = seq;
        fb.hdr.send_qpc_us = now_us;
        fb.last_frame_id = last_completed_frame_id_;
        fb.window_received_shards = win_received_shards_;
        fb.window_expected_shards = std::max(win_expected_shards_, win_received_shards_);
        fb.window_fec_recovered_frames = win_fec_recovered_frames_;
        fb.window_incomplete_frames = win_incomplete_frames_;
        fb.arrival_jitter_us = static_cast<uint32_t>(jitter_us_);
        fb.echoed_host_qpc_us = last_echo_host_qpc_us_;

        win_received_shards_ = 0;
        win_expected_shards_ = 0;
        win_fec_recovered_frames_ = 0;
        win_incomplete_frames_ = 0;
        return fb;
    }

    bool consume_pli_needed() {
        bool v = need_pli_;
        need_pli_ = false;
        return v;
    }

    bool consume_pending_nack(ShardNackMsg& out_nack) {
        if (!has_pending_nack_) return false;
        out_nack = pending_nack_;
        has_pending_nack_ = false;
        return true;
    }

    uint64_t total_fec_recovered() const { return total_fec_recovered_frames_; }
    double jitter_ms() const { return jitter_us_ / 1000.0; }

private:
    struct FrameSlot {
        bool initialized = false;
        bool nack_sent = false;
        uint64_t first_seen_us = 0;
        VideoShardHeader meta{};
        uint16_t present_data_count = 0;
        uint16_t present_parity_count = 0;
        std::vector<bool> present;
        std::vector<uint8_t> storage;
    };

    void evict_old_slots(uint32_t newest_id) {
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (newest_id - it->first > 8) {
                ++win_incomplete_frames_;
                it = pending_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::unordered_map<uint32_t, FrameSlot> pending_;
    bool has_completed_any_ = false;
    uint32_t last_completed_frame_id_ = 0;
    bool need_pli_ = false;
    bool has_pending_nack_ = false;
    ShardNackMsg pending_nack_{};
    uint32_t consec_incomplete_ = 0;
    uint32_t consec_skips_ = 0;
    uint64_t last_pli_req_us_ = 0;

    uint64_t prev_recv_us_ = 0, prev_send_us_ = 0;
    uint64_t last_echo_host_qpc_us_ = 0;
    double jitter_us_ = 0.0;

    uint32_t win_received_shards_ = 0;
    uint32_t win_expected_shards_ = 0;
    uint32_t win_fec_recovered_frames_ = 0;
    uint32_t win_incomplete_frames_ = 0;
    uint64_t total_fec_recovered_frames_ = 0;
};

} // namespace oss
