#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "../shared/protocol.hpp"
#include "../shared/holosplit_codec.hpp"
#include "net_transport.hpp"

namespace oss {

// Background HoloSplit Orthogonal Decomposition + Cursor-Foveated Lossless Tile Solidifier.
// Decoupled onto its own worker thread so 120Hz GPU Capture+Encode is NEVER blocked!
class HoloSplitHostEngine {
public:
    ~HoloSplitHostEngine() { stop(); }

    void start(uint32_t width, uint32_t height, PacedFecSender* sender, const sockaddr_in& peer) {
        stop();
        width_ = width;
        height_ = height;
        cols_ = static_cast<uint16_t>((width + kHoloTileSize - 1) / kHoloTileSize);
        rows_ = static_cast<uint16_t>((height + kHoloTileSize - 1) / kHoloTileSize);
        sender_ = sender;
        peer_ = peer;

        size_t total = static_cast<size_t>(cols_) * rows_;
        prev_hashes_.assign(total, 0);
        static_streak_.assign(total, 0);
        sent_hash_.assign(total, 0);
        solidified_count_ = 0;
        has_job_ = false;
        running_ = true;
        worker_ = std::thread([this]() { worker_loop(); });
    }

    void stop() {
        running_ = false;
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    // Non-blocking submit from Capture thread: copies mapped staging BGRA only when worker is free
    void try_submit_frame(const uint8_t* bgra_ptr, uint32_t stride, uint32_t w, uint32_t h,
                          uint32_t frame_id, int32_t cursor_x, int32_t cursor_y) {
        if (!running_ || w != width_ || h != height_) return;
        if (busy_.load(std::memory_order_acquire)) return;

        std::lock_guard<std::mutex> lk(mu_);
        if (has_job_) return;
        job_stride_ = static_cast<size_t>(w) * 4;
        job_bgra_.resize(static_cast<size_t>(h) * job_stride_);
        if (stride == job_stride_) {
            std::memcpy(job_bgra_.data(), bgra_ptr, job_bgra_.size());
        } else {
            for (uint32_t y = 0; y < h; ++y) {
                std::memcpy(job_bgra_.data() + static_cast<size_t>(y) * job_stride_,
                            bgra_ptr + static_cast<size_t>(y) * stride, job_stride_);
            }
        }
        job_frame_id_ = frame_id;
        job_cursor_x_ = cursor_x >= 0 ? cursor_x : static_cast<int32_t>(w / 2);
        job_cursor_y_ = cursor_y >= 0 ? cursor_y : static_cast<int32_t>(h / 2);
        has_job_ = true;
        busy_.store(true, std::memory_order_release);
        cv_.notify_one();
    }

    double lossless_coverage_pct() const {
        size_t total = static_cast<size_t>(cols_) * rows_;
        return total ? (100.0 * static_cast<double>(solidified_count_.load(std::memory_order_relaxed)) / static_cast<double>(total)) : 0.0;
    }

private:
    struct TileCandidate {
        uint16_t tx = 0, ty = 0;
        uint32_t dist2 = 0;
        uint64_t hash = 0;
    };

    void worker_loop() {
        while (running_) {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&]() { return !running_ || has_job_; });
            if (!running_) break;

            uint32_t fid = job_frame_id_;
            int32_t cx = job_cursor_x_;
            int32_t cy = job_cursor_y_;
            work_bgra_.swap(job_bgra_);
            size_t stride = job_stride_;
            has_job_ = false;
            lk.unlock();

            process_frame(work_bgra_.data(), stride, fid, cx, cy);
            busy_.store(false, std::memory_order_release);
        }
    }

    void process_frame(const uint8_t* bgra, size_t stride, uint32_t fid, int32_t cx, int32_t cy) {
        const size_t total = static_cast<size_t>(cols_) * rows_;
        const uint16_t mask_bytes = static_cast<uint16_t>((total + 7) / 8);

        std::vector<uint8_t> mask_pkt(sizeof(HoloTileMaskHeader) + mask_bytes, 0);
        auto* mh = reinterpret_cast<HoloTileMaskHeader*>(mask_pkt.data());
        *mh = HoloTileMaskHeader{};
        mh->cols = cols_;
        mh->rows = rows_;
        mh->mask_bytes = mask_bytes;
        mh->frame_id = fid;
        uint8_t* bits = mask_pkt.data() + sizeof(HoloTileMaskHeader);

        std::vector<TileCandidate> candidates;
        candidates.reserve(256);
        bool mask_dirty = false;
        size_t solid_cnt = 0;

        for (uint16_t ty = 0; ty < rows_; ++ty) {
            uint32_t py = static_cast<uint32_t>(ty) * kHoloTileSize;
            uint32_t th = std::min<uint32_t>(kHoloTileSize, height_ - py);
            for (uint16_t tx = 0; tx < cols_; ++tx) {
                uint32_t px = static_cast<uint32_t>(tx) * kHoloTileSize;
                uint32_t tw = std::min<uint32_t>(kHoloTileSize, width_ - px);
                size_t idx = static_cast<size_t>(ty) * cols_ + tx;

                const uint8_t* tile_ptr = bgra + static_cast<size_t>(py) * stride + static_cast<size_t>(px) * 4;
                uint64_t h = hash_tile_bgra(tile_ptr, stride, tw, th);

                if (h != prev_hashes_[idx]) {
                    prev_hashes_[idx] = h;
                    static_streak_[idx] = 0;
                    if (sent_hash_[idx] != 0) {
                        sent_hash_[idx] = 0;
                        mask_dirty = true;
                    }
                    bits[idx >> 3] |= static_cast<uint8_t>(1U << (idx & 7));
                } else {
                    if (static_streak_[idx] < 255) ++static_streak_[idx];
                    if (sent_hash_[idx] == h) {
                        ++solid_cnt;
                    } else {
                        bits[idx >> 3] |= static_cast<uint8_t>(1U << (idx & 7));
                        // Static for >= 3 frames -> eligible for cursor-foveated lossless solidification!
                        if (static_streak_[idx] >= 3) {
                            int32_t dx = static_cast<int32_t>(px + tw / 2) - cx;
                            int32_t dy = static_cast<int32_t>(py + th / 2) - cy;
                            uint32_t d2 = static_cast<uint32_t>(dx * dx + dy * dy);
                            candidates.push_back({tx, ty, d2, h});
                        }
                    }
                }
            }
        }

        solidified_count_.store(solid_cnt, std::memory_order_relaxed);
        if (mask_dirty && sender_) {
            sender_->enqueue_holo_packet(peer_, std::move(mask_pkt), true);
        }

        if (candidates.empty() || !sender_) return;
        // Don't overfill idle queue; let Pacer harvest exact free wire slots smoothly
        if (sender_->idle_lossless_queue_size() >= 120) return;

        // Cursor-foveated wavefront sort: closest to gaze/cursor solidifies first (< 15ms!)
        std::sort(candidates.begin(), candidates.end(),
                  [](const TileCandidate& a, const TileCandidate& b) { return a.dist2 < b.dist2; });

        std::vector<uint8_t> comp;
        size_t pushed_frags = 0;
        const size_t max_frags_this_pass = 96;

        for (const auto& c : candidates) {
            if (pushed_frags >= max_frags_this_pass) break;
            uint32_t px = static_cast<uint32_t>(c.tx) * kHoloTileSize;
            uint32_t py = static_cast<uint32_t>(c.ty) * kHoloTileSize;
            uint32_t tw = std::min<uint32_t>(kHoloTileSize, width_ - px);
            uint32_t th = std::min<uint32_t>(kHoloTileSize, height_ - py);
            const uint8_t* tile_ptr = bgra + static_cast<size_t>(py) * stride + static_cast<size_t>(px) * 4;

            encode_tile_lossless_bgra(tile_ptr, stride, tw, th, comp);

            uint8_t frag_count = static_cast<uint8_t>((comp.size() + kHoloMaxFragBytes - 1) / kHoloMaxFragBytes);
            for (uint8_t fi = 0; fi < frag_count; ++fi) {
                size_t off = static_cast<size_t>(fi) * kHoloMaxFragBytes;
                uint16_t flen = static_cast<uint16_t>(std::min(kHoloMaxFragBytes, comp.size() - off));

                std::vector<uint8_t> pkt(sizeof(HoloLosslessTileHeader) + flen);
                auto* thdr = reinterpret_cast<HoloLosslessTileHeader*>(pkt.data());
                *thdr = HoloLosslessTileHeader{};
                thdr->frag_idx = fi;
                thdr->frag_count = frag_count;
                thdr->frame_id = fid;
                thdr->tile_x = c.tx;
                thdr->tile_y = c.ty;
                thdr->tile_w = static_cast<uint16_t>(tw);
                thdr->tile_h = static_cast<uint16_t>(th);
                thdr->total_comp_bytes = static_cast<uint16_t>(comp.size());
                thdr->frag_payload_bytes = flen;
                thdr->tile_hash64 = c.hash;
                std::memcpy(pkt.data() + sizeof(HoloLosslessTileHeader), comp.data() + off, flen);

                sender_->enqueue_holo_packet(peer_, std::move(pkt), false);
                ++pushed_frags;
            }

            size_t idx = static_cast<size_t>(c.ty) * cols_ + c.tx;
            sent_hash_[idx] = c.hash;
        }
    }

    uint32_t width_ = 0, height_ = 0;
    uint16_t cols_ = 0, rows_ = 0;
    PacedFecSender* sender_ = nullptr;
    sockaddr_in peer_{};

    std::vector<uint64_t> prev_hashes_;
    std::vector<uint8_t> static_streak_;
    std::vector<uint64_t> sent_hash_;
    std::atomic<size_t> solidified_count_{0};

    std::atomic<bool> running_{false};
    std::atomic<bool> busy_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    bool has_job_ = false;
    std::vector<uint8_t> job_bgra_;
    std::vector<uint8_t> work_bgra_;
    size_t job_stride_ = 0;
    uint32_t job_frame_id_ = 0;
    int32_t job_cursor_x_ = 0, job_cursor_y_ = 0;
    std::thread worker_;
};

} // namespace oss
