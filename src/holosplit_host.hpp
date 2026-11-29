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
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "../shared/protocol.hpp"
#include "../shared/holosplit_codec.hpp"
#include "gpu_capture.hpp"
#include "net_transport.hpp"
#include "time_util.hpp"

namespace oss {

// Background HoloSplit Orthogonal Decomposition + Cursor-Foveated Lossless Tile Solidifier.
// Decoupled from video FPS & full-frame staging copies:
//   - Input is GPU-computed 64-bit tile hashes (~45 KB/frame) + regional staging BGRA only for newly static tiles.
//   - Worker continuously feeds PacedFecSender independently of Zero-Hertz 2 FPS video throttling.
//   - Retries lost/dropped tiles reliably using Receiver HoloStateAck tokens + 90ms in-flight window.
class HoloSplitHostEngine {
public:
    ~HoloSplitHostEngine() { stop(); }

    void start(uint32_t width, uint32_t height, uint32_t session_id, PacedFecSender* sender, const sockaddr_in& peer) {
        stop();
        {
            std::lock_guard<std::mutex> lk(mu_);
            width_ = width;
            height_ = height;
            session_id_ = session_id;
            cols_ = static_cast<uint16_t>((width + kHoloTileSize - 1) / kHoloTileSize);
            rows_ = static_cast<uint16_t>((height + kHoloTileSize - 1) / kHoloTileSize);
            sender_ = sender;
            peer_ = peer;

            size_t total = static_cast<size_t>(cols_) * rows_;
            prev_hashes_.assign(total, 0);
            static_streak_.assign(total, 0);
            tile_ver_.assign(total, 0);
            snapshot_hash_.assign(total, 0);
            confirmed_.assign(total, 0);
            in_flight_until_us_.assign(total, 0);
            snapshot_stride_ = static_cast<size_t>(width) * 4;
            snapshot_bgra_.assign(static_cast<size_t>(height) * snapshot_stride_, 0);
            holo_seq_ = 0;
            has_settling_ = false;
            initial_dispatched_ = false;
            next_readback_box_ = HoloReadbackBox{};
            force_resend_mask_ = false;
            last_mask_send_us_ = 0;
            cursor_x_ = static_cast<int32_t>(width / 2);
            cursor_y_ = static_cast<int32_t>(height / 2);
            solidified_count_.store(0, std::memory_order_relaxed);
        }
        running_ = true;
        worker_ = std::thread([this]() { worker_loop(); });
    }

    void stop() {
        running_ = false;
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    bool needs_gpu_dispatch(bool is_new_desktop_frame) const {
        if (!running_) return false;
        std::lock_guard<std::mutex> lk(mu_);
        return is_new_desktop_frame || !initial_dispatched_ || has_settling_ || next_readback_box_.active;
    }

    HoloReadbackBox pending_readback_box() const {
        if (!running_) return HoloReadbackBox{};
        std::lock_guard<std::mutex> lk(mu_);
        return next_readback_box_;
    }

    // Consumes GPU Compute tile hashes (~45 KB) and optional regional BGRA pixel readback
    void on_gpu_readback(const uint64_t* hashes, uint16_t cols, uint16_t rows,
                         const uint8_t* staged_bgra, uint32_t staged_pitch,
                         const HoloReadbackBox& staged_box,
                         int32_t cursor_x, int32_t cursor_y) {
        if (!running_ || !hashes || cols != cols_ || rows != rows_) return;

        const size_t total = static_cast<size_t>(cols_) * rows_;
        const uint16_t mask_bytes = static_cast<uint16_t>((total + 7) / 8);
        std::vector<uint8_t> mask_pkt(sizeof(HoloTileMaskHeader) + mask_bytes, 0);

        bool send_mask = false;
        bool mask_dirty = false;
        bool wake_worker = false;

        {
            std::lock_guard<std::mutex> lk(mu_);
            initial_dispatched_ = true;
            if (cursor_x >= 0) cursor_x_ = cursor_x;
            if (cursor_y >= 0) cursor_y_ = cursor_y;

            const uint32_t mask_ver = ++holo_seq_;
            auto* mh = reinterpret_cast<HoloTileMaskHeader*>(mask_pkt.data());
            *mh = HoloTileMaskHeader{};
            mh->cols = cols_;
            mh->rows = rows_;
            mh->mask_bytes = mask_bytes;
            mh->frame_id = mask_ver;
            mh->session_id = session_id_;
            uint8_t* bits = mask_pkt.data() + sizeof(HoloTileMaskHeader);

            bool has_settling = false;
            HoloReadbackBox new_box{};
            size_t solid_cnt = 0;

            for (uint16_t ty = 0; ty < rows_; ++ty) {
                uint32_t py = static_cast<uint32_t>(ty) * kHoloTileSize;
                uint32_t th = std::min<uint32_t>(kHoloTileSize, height_ - py);
                for (uint16_t tx = 0; tx < cols_; ++tx) {
                    uint32_t px = static_cast<uint32_t>(tx) * kHoloTileSize;
                    uint32_t tw = std::min<uint32_t>(kHoloTileSize, width_ - px);
                    size_t idx = static_cast<size_t>(ty) * cols_ + tx;
                    uint64_t h = hashes[idx];

                    if (h != prev_hashes_[idx]) {
                        prev_hashes_[idx] = h;
                        static_streak_[idx] = 0;
                        if (tile_ver_[idx] != 0) mask_dirty = true;
                        tile_ver_[idx] = 0;
                        snapshot_hash_[idx] = 0;
                        confirmed_[idx] = 0;
                        in_flight_until_us_[idx] = 0;
                        bits[idx >> 3] |= static_cast<uint8_t>(1U << (idx & 7));
                        has_settling = true;
                    } else {
                        if (static_streak_[idx] < 255) ++static_streak_[idx];
                        if (static_streak_[idx] < 3) {
                            bits[idx >> 3] |= static_cast<uint8_t>(1U << (idx & 7));
                            has_settling = true;
                        } else {
                            if (tile_ver_[idx] == 0) {
                                tile_ver_[idx] = ++holo_seq_; // Strictly > mask_ver
                            }
                            if (snapshot_hash_[idx] != h) {
                                bool inside_staged = staged_bgra && staged_box.active &&
                                                     px >= staged_box.left && (px + tw) <= staged_box.right &&
                                                     py >= staged_box.top && (py + th) <= staged_box.bottom;
                                if (inside_staged) {
                                    for (uint32_t r = 0; r < th; ++r) {
                                        const uint8_t* src_row = staged_bgra +
                                            static_cast<size_t>(py + r) * staged_pitch + static_cast<size_t>(px) * 4;
                                        uint8_t* dst_row = snapshot_bgra_.data() +
                                            static_cast<size_t>(py + r) * snapshot_stride_ + static_cast<size_t>(px) * 4;
                                        std::memcpy(dst_row, src_row, static_cast<size_t>(tw) * 4);
                                    }
                                    snapshot_hash_[idx] = h;
                                } else {
                                    if (!new_box.active) {
                                        new_box = { true, px, py, px + tw, py + th };
                                    } else {
                                        new_box.left = std::min(new_box.left, px);
                                        new_box.top = std::min(new_box.top, py);
                                        new_box.right = std::max(new_box.right, px + tw);
                                        new_box.bottom = std::max(new_box.bottom, py + th);
                                    }
                                }
                            }
                            if (confirmed_[idx]) {
                                ++solid_cnt;
                            } else if (snapshot_hash_[idx] == h) {
                                wake_worker = true;
                            }
                        }
                    }
                }
            }

            has_settling_ = has_settling;
            next_readback_box_ = new_box;
            solidified_count_.store(solid_cnt, std::memory_order_relaxed);

            uint64_t now_us = qpc_us();
            if (mask_dirty || (force_resend_mask_ && (now_us - last_mask_send_us_) > 30000ULL)) {
                send_mask = true;
                force_resend_mask_ = false;
                last_mask_send_us_ = now_us;
            }
        }

        if (send_mask && sender_) {
            if (mask_dirty) {
                std::vector<uint8_t> copy = mask_pkt;
                sender_->enqueue_holo_packet(peer_, std::move(copy), true);
            }
            sender_->enqueue_holo_packet(peer_, std::move(mask_pkt), true);
        }
        if (wake_worker) cv_.notify_one();
    }

    void on_state_ack(const HoloStateAckHeader* hdr, const uint16_t* tokens) {
        if (!running_ || !hdr || !tokens) return;
        if (hdr->session_id != session_id_ || hdr->cols != cols_ || hdr->rows != rows_) return;
        const size_t total = static_cast<size_t>(cols_) * rows_;
        if (hdr->start_tile_idx >= total) return;
        const size_t count = std::min<size_t>(hdr->tile_count, total - hdr->start_tile_idx);

        bool need_wake = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t i = 0; i < count; ++i) {
                size_t idx = static_cast<size_t>(hdr->start_tile_idx) + i;
                uint16_t exp = holo_ver_token16(tile_ver_[idx]);
                if (exp != 0 && tokens[i] == exp) {
                    confirmed_[idx] = 1;
                } else if (exp == 0 && tokens[i] != 0) {
                    force_resend_mask_ = true;
                } else if (exp != 0 && tokens[i] != exp) {
                    confirmed_[idx] = 0;
                    need_wake = true;
                }
            }
            size_t solid_cnt = 0;
            for (size_t idx = 0; idx < total; ++idx) {
                if (confirmed_[idx]) ++solid_cnt;
            }
            solidified_count_.store(solid_cnt, std::memory_order_relaxed);
        }
        if (need_wake) cv_.notify_one();
    }

    double lossless_coverage_pct() const {
        size_t total = static_cast<size_t>(cols_) * rows_;
        return total ? (100.0 * static_cast<double>(solidified_count_.load(std::memory_order_relaxed)) / static_cast<double>(total)) : 0.0;
    }

private:
    struct TileWorkItem {
        uint16_t tx = 0, ty = 0;
        uint32_t dist2 = 0;
        uint32_t ver = 0;
        uint64_t hash = 0;
        uint32_t px = 0, py = 0, tw = 0, th = 0;
        std::vector<uint8_t> bgra;
    };

    void worker_loop() {
        std::vector<uint8_t> comp;
        while (running_) {
            std::vector<TileWorkItem> batch;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(2), [&]() { return !running_; });
                if (!running_) break;

                if (sender_ && sender_->idle_lossless_queue_size() < 384 && width_ > 0 && height_ > 0) {
                    const uint64_t now_us = qpc_us();
                    struct Cand {
                        uint16_t tx, ty;
                        uint32_t dist2;
                    };
                    std::vector<Cand> cands;
                    cands.reserve(512);

                    for (uint16_t ty = 0; ty < rows_; ++ty) {
                        uint32_t py = static_cast<uint32_t>(ty) * kHoloTileSize;
                        uint32_t th = std::min<uint32_t>(kHoloTileSize, height_ - py);
                        for (uint16_t tx = 0; tx < cols_; ++tx) {
                            size_t idx = static_cast<size_t>(ty) * cols_ + tx;
                            if (tile_ver_[idx] != 0 &&
                                snapshot_hash_[idx] == prev_hashes_[idx] &&
                                !confirmed_[idx] &&
                                now_us >= in_flight_until_us_[idx]) {
                                uint32_t px = static_cast<uint32_t>(tx) * kHoloTileSize;
                                uint32_t tw = std::min<uint32_t>(kHoloTileSize, width_ - px);
                                int32_t dx = static_cast<int32_t>(px + tw / 2) - cursor_x_;
                                int32_t dy = static_cast<int32_t>(py + th / 2) - cursor_y_;
                                cands.push_back({ tx, ty, static_cast<uint32_t>(dx * dx + dy * dy) });
                            }
                        }
                    }

                    std::sort(cands.begin(), cands.end(),
                              [](const Cand& a, const Cand& b) { return a.dist2 < b.dist2; });

                    const size_t limit = std::min<size_t>(cands.size(), 64);
                    batch.reserve(limit);
                    for (size_t i = 0; i < limit; ++i) {
                        uint16_t tx = cands[i].tx;
                        uint16_t ty = cands[i].ty;
                        size_t idx = static_cast<size_t>(ty) * cols_ + tx;
                        TileWorkItem item;
                        item.tx = tx;
                        item.ty = ty;
                        item.ver = tile_ver_[idx];
                        item.hash = prev_hashes_[idx];
                        item.px = static_cast<uint32_t>(tx) * kHoloTileSize;
                        item.py = static_cast<uint32_t>(ty) * kHoloTileSize;
                        item.tw = std::min<uint32_t>(kHoloTileSize, width_ - item.px);
                        item.th = std::min<uint32_t>(kHoloTileSize, height_ - item.py);
                        item.bgra.resize(static_cast<size_t>(item.tw) * item.th * 4);
                        for (uint32_t r = 0; r < item.th; ++r) {
                            const uint8_t* src_row = snapshot_bgra_.data() +
                                static_cast<size_t>(item.py + r) * snapshot_stride_ + static_cast<size_t>(item.px) * 4;
                            std::memcpy(item.bgra.data() + static_cast<size_t>(r) * item.tw * 4,
                                        src_row, static_cast<size_t>(item.tw) * 4);
                        }
                        in_flight_until_us_[idx] = now_us + 90000ULL;
                        batch.push_back(std::move(item));
                    }
                }
            }

            if (batch.empty() || !sender_) continue;

            for (size_t bi = 0; bi < batch.size() && running_; ++bi) {
                const auto& item = batch[bi];
                encode_tile_lossless_bgra(item.bgra.data(), static_cast<size_t>(item.tw) * 4,
                                          item.tw, item.th, comp);
                uint8_t frag_count = static_cast<uint8_t>((comp.size() + kHoloMaxFragBytes - 1) / kHoloMaxFragBytes);
                std::vector<std::vector<uint8_t>> frags;
                frags.reserve(frag_count);
                for (uint8_t fi = 0; fi < frag_count; ++fi) {
                    size_t off = static_cast<size_t>(fi) * kHoloMaxFragBytes;
                    uint16_t flen = static_cast<uint16_t>(std::min(kHoloMaxFragBytes, comp.size() - off));
                    std::vector<uint8_t> pkt(sizeof(HoloLosslessTileHeader) + flen);
                    auto* thdr = reinterpret_cast<HoloLosslessTileHeader*>(pkt.data());
                    *thdr = HoloLosslessTileHeader{};
                    thdr->frag_idx = fi;
                    thdr->frag_count = frag_count;
                    thdr->frame_id = item.ver;
                    thdr->session_id = session_id_;
                    thdr->tile_x = item.tx;
                    thdr->tile_y = item.ty;
                    thdr->tile_w = static_cast<uint16_t>(item.tw);
                    thdr->tile_h = static_cast<uint16_t>(item.th);
                    thdr->total_comp_bytes = static_cast<uint16_t>(comp.size());
                    thdr->frag_payload_bytes = flen;
                    thdr->tile_hash64 = item.hash;
                    std::memcpy(pkt.data() + sizeof(HoloLosslessTileHeader), comp.data() + off, flen);
                    frags.push_back(std::move(pkt));
                }

                if (!sender_->enqueue_holo_tile_frags(peer_, frags)) {
                    std::lock_guard<std::mutex> lk(mu_);
                    for (size_t ri = bi; ri < batch.size(); ++ri) {
                        size_t idx = static_cast<size_t>(batch[ri].ty) * cols_ + batch[ri].tx;
                        if (tile_ver_[idx] == batch[ri].ver) {
                            in_flight_until_us_[idx] = 0;
                        }
                    }
                    break;
                }
            }
        }
    }

    uint32_t width_ = 0, height_ = 0;
    uint32_t session_id_ = 0;
    uint16_t cols_ = 0, rows_ = 0;
    PacedFecSender* sender_ = nullptr;
    sockaddr_in peer_{};

    std::vector<uint64_t> prev_hashes_;
    std::vector<uint8_t> static_streak_;
    std::vector<uint32_t> tile_ver_;
    std::vector<uint64_t> snapshot_hash_;
    std::vector<uint8_t> confirmed_;
    std::vector<uint64_t> in_flight_until_us_;
    std::vector<uint8_t> snapshot_bgra_;
    size_t snapshot_stride_ = 0;
    uint32_t holo_seq_ = 0;
    bool has_settling_ = false;
    bool initial_dispatched_ = false;
    bool force_resend_mask_ = false;
    uint64_t last_mask_send_us_ = 0;
    HoloReadbackBox next_readback_box_{};
    int32_t cursor_x_ = 0, cursor_y_ = 0;
    std::atomic<size_t> solidified_count_{0};

    std::atomic<bool> running_{false};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
};

} // namespace oss
