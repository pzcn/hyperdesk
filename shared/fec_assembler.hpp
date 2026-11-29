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
        if (hdr->shard_size == 0 || pkt_len < sizeof(VideoShardHeader) + hdr->shard_size)
            return false;
        if (hdr->group_count == 0 || hdr->group_count > 64 || hdr->group_idx >= hdr->group_count)
            return false;
        if (hdr->data_shards_k == 0 ||
            static_cast<size_t>(hdr->data_shards_k) + hdr->parity_shards_m > GF256RS::kMaxTotalShards)
            return false;
        if (hdr->total_frame_bytes == 0 || hdr->group_data_bytes == 0 ||
            static_cast<uint64_t>(hdr->group_offset_bytes) + hdr->group_data_bytes > hdr->total_frame_bytes)
            return false;
        if (hdr->group_data_bytes > static_cast<uint32_t>(hdr->data_shards_k) * hdr->shard_size)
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
            slot.group_count = hdr->group_count;
            slot.groups.resize(hdr->group_count);
            slot.frame_buf.resize(hdr->total_frame_bytes);
        }
        if (hdr->group_count != slot.group_count || hdr->total_frame_bytes != slot.frame_buf.size()) {
            return false;
        }

        auto& g = slot.groups[hdr->group_idx];
        if (g.completed) {
            ++win_received_shards_;
            return false;
        }
        if (!g.initialized) {
            g.initialized = true;
            g.k = hdr->data_shards_k;
            g.m = hdr->parity_shards_m;
            g.shard_size = hdr->shard_size;
            g.group_offset_bytes = hdr->group_offset_bytes;
            g.group_data_bytes = hdr->group_data_bytes;
            uint16_t total = g.k + g.m;
            g.present.assign(total, false);
            g.storage.assign(static_cast<size_t>(total) * g.shard_size, 0);
            win_expected_shards_ += total;
        }

        uint16_t idx = hdr->shard_index;
        uint16_t total = g.k + g.m;
        if (idx >= total || hdr->shard_size != g.shard_size || g.present[idx]) return false;

        g.present[idx] = true;
        ++win_received_shards_;
        if (idx < g.k) ++g.present_data_count;
        else ++g.present_parity_count;

        std::memcpy(g.storage.data() + static_cast<size_t>(idx) * g.shard_size,
                    pkt + sizeof(VideoShardHeader), g.shard_size);

        if (g.present_data_count + g.present_parity_count < g.k) {
            if (idx >= g.k && !g.nack_sent) {
                uint16_t needed = g.k - (g.present_data_count + g.present_parity_count);
                if (needed <= 8) {
                    ShardNackMsg nack{};
                    nack.hdr.kind = static_cast<uint8_t>(PacketKind::ShardNack);
                    nack.frame_id = hdr->frame_id;
                    nack.group_idx = hdr->group_idx;
                    for (uint16_t i = 0; i < g.k && nack.count < 8; ++i) {
                        if (!g.present[i]) nack.missing_indices[nack.count++] = i;
                    }
                    if (nack.count > 0) {
                        pending_nack_ = nack;
                        has_pending_nack_ = true;
                        g.nack_sent = true;
                    }
                }
            }
            evict_old_slots(hdr->frame_id);
            return false;
        }

        if (g.present_data_count < g.k) {
            std::vector<uint8_t*> ptrs(total);
            for (uint16_t i = 0; i < total; ++i) {
                ptrs[i] = g.storage.data() + static_cast<size_t>(i) * g.shard_size;
            }
            if (!GF256RS::instance().reconstruct_data(ptrs, g.present, g.k, g.m, g.shard_size)) {
                ++win_incomplete_frames_;
                if (now_us - last_pli_req_us_ > 300000ULL) {
                    need_pli_ = true;
                    last_pli_req_us_ = now_us;
                }
                pending_.erase(hdr->frame_id);
                return false;
            }
            slot.any_fec_recovered = true;
        }

        std::memcpy(slot.frame_buf.data() + g.group_offset_bytes, g.storage.data(), g.group_data_bytes);
        g.completed = true;
        std::vector<uint8_t>().swap(g.storage);
        ++slot.completed_groups;

        if (slot.completed_groups < slot.group_count) {
            return false;
        }

        if (slot.any_fec_recovered) {
            ++win_fec_recovered_frames_;
            ++total_fec_recovered_frames_;
        }

        if (has_completed_any_ && hdr->frame_id > last_completed_frame_id_ + 1 && !slot.meta.is_keyframe) {
            ++win_incomplete_frames_;
            if (now_us - last_pli_req_us_ > 300000ULL) {
                need_pli_ = true;
                last_pli_req_us_ = now_us;
            }
        }

        out_frame.frame_id = hdr->frame_id;
        out_frame.codec = static_cast<CodecType>(slot.meta.codec);
        out_frame.is_keyframe = slot.meta.is_keyframe != 0;
        out_frame.fec_recovered = slot.any_fec_recovered;
        out_frame.fec_suppressed = slot.meta.fec_suppressed != 0;
        out_frame.width = slot.meta.width;
        out_frame.height = slot.meta.height;
        out_frame.capture_qpc_us = slot.meta.capture_qpc_us;
        out_frame.encode_done_qpc_us = slot.meta.encode_done_qpc_us;
        out_frame.send_qpc_us = slot.meta.send_qpc_us;
        out_frame.complete_qpc_us = now_us;
        out_frame.cursor_x = slot.meta.cursor_x;
        out_frame.cursor_y = slot.meta.cursor_y;
        out_frame.bitstream = std::move(slot.frame_buf);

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
    struct GroupSlot {
        bool initialized = false;
        bool completed = false;
        bool nack_sent = false;
        uint16_t k = 0;
        uint16_t m = 0;
        uint16_t shard_size = 0;
        uint32_t group_offset_bytes = 0;
        uint32_t group_data_bytes = 0;
        uint16_t present_data_count = 0;
        uint16_t present_parity_count = 0;
        std::vector<bool> present;
        std::vector<uint8_t> storage;
    };

    struct FrameSlot {
        bool initialized = false;
        bool any_fec_recovered = false;
        uint64_t first_seen_us = 0;
        VideoShardHeader meta{};
        uint8_t group_count = 1;
        uint8_t completed_groups = 0;
        std::vector<GroupSlot> groups;
        std::vector<uint8_t> frame_buf;
    };

    void evict_old_slots(uint32_t newest_id) {
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (newest_id - it->first > 12) {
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

// Deterministic multi-group RS-FEC self-test:
// Splits a 1.25 MB IDR keyframe into 5 MTU-safe RS-FEC groups (shard_size = 1320), drops up to M_g
// data+parity shards per group across an interleaved arrival order, and checks bit-exact reassembly.
inline bool multigroup_fec_selftest() {
    const uint32_t total_bytes = 1250000;
    std::vector<uint8_t> orig(total_bytes);
    uint32_t rng = 0x9E3779B9U;
    for (uint32_t i = 0; i < total_bytes; ++i) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        orig[i] = static_cast<uint8_t>(rng);
    }

    const uint16_t shard_size = static_cast<uint16_t>(kMaxShardPayload);
    const uint32_t total_k = (total_bytes + shard_size - 1) / shard_size;
    const uint8_t group_count = static_cast<uint8_t>((total_k + kMaxFecGroupDataShards - 1) / kMaxFecGroupDataShards);
    if (group_count != 5) return false;

    std::vector<std::vector<uint8_t>> packets;
    for (uint8_t g = 0; g < group_count; ++g) {
        uint32_t start_shard = (total_k * g) / group_count;
        uint32_t end_shard = (total_k * (g + 1)) / group_count;
        uint16_t kg = static_cast<uint16_t>(end_shard - start_shard);
        uint16_t mg = static_cast<uint16_t>((kg * 18 + 99) / 100);
        uint32_t goff = start_shard * shard_size;
        uint32_t gend = std::min<uint32_t>(total_bytes, end_shard * shard_size);
        uint32_t gbytes = gend - goff;

        std::vector<uint8_t> storage(static_cast<size_t>(kg + mg) * shard_size, 0);
        std::vector<uint8_t*> dptrs(kg), pptrs(mg);
        for (uint16_t i = 0; i < kg; ++i) {
            dptrs[i] = storage.data() + static_cast<size_t>(i) * shard_size;
            uint32_t copy_off = goff + static_cast<uint32_t>(i) * shard_size;
            uint32_t copy_len = (copy_off < gend) ? std::min<uint32_t>(shard_size, gend - copy_off) : 0;
            if (copy_len) std::memcpy(dptrs[i], orig.data() + copy_off, copy_len);
        }
        for (uint16_t p = 0; p < mg; ++p) pptrs[p] = storage.data() + static_cast<size_t>(kg + p) * shard_size;
        GF256RS::instance().encode_parity(dptrs.data(), kg, pptrs.data(), mg, shard_size);

        uint16_t total_g = kg + mg;
        // Drop M_g deterministic shards per group (mix of data and parity shards)
        for (uint16_t s = 0; s < total_g; ++s) {
            if (sizeof(VideoShardHeader) + shard_size > 1420) return false;
            bool drop = (mg > 0 && ((s % 7 == 1) || (s == kg && mg > 1)));
            // Cap drops per group to mg strictly
            static thread_local uint16_t dropped_in_group = 0;
            if (s == 0) dropped_in_group = 0;
            if (drop && dropped_in_group < mg) {
                ++dropped_in_group;
                continue;
            }
            std::vector<uint8_t> pkt(sizeof(VideoShardHeader) + shard_size);
            auto* hdr = reinterpret_cast<VideoShardHeader*>(pkt.data());
            *hdr = VideoShardHeader{};
            hdr->codec = static_cast<uint8_t>(CodecType::HEVC);
            hdr->is_keyframe = 1;
            hdr->frame_id = 42;
            hdr->shard_index = s;
            hdr->data_shards_k = kg;
            hdr->parity_shards_m = mg;
            hdr->shard_size = shard_size;
            hdr->width = 3024;
            hdr->height = 1890;
            hdr->group_idx = g;
            hdr->group_count = group_count;
            hdr->total_frame_bytes = total_bytes;
            hdr->group_offset_bytes = goff;
            hdr->group_data_bytes = gbytes;
            hdr->payload_bytes = shard_size;
            std::memcpy(pkt.data() + sizeof(VideoShardHeader), storage.data() + static_cast<size_t>(s) * shard_size, shard_size);
            packets.push_back(std::move(pkt));
        }
    }

    // Reverse arrival order across groups to also exercise out-of-order reassembly
    std::reverse(packets.begin(), packets.end());

    VideoFrameAssembler assembler;
    ReassembledVideoFrame out;
    bool completed = false;
    uint64_t t = 100000;
    for (const auto& p : packets) {
        t += 50;
        if (assembler.push_shard(p.data(), p.size(), t, out)) {
            completed = true;
            break;
        }
    }
    if (!completed || !out.fec_recovered || out.bitstream != orig) return false;
    return true;
}

} // namespace oss
