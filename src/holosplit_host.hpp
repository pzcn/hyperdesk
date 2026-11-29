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
// DXGI Dirty/Move Rect driven:
//   - Zero per-frame full-screen hashing or full-frame BGRA readback during steady state or heavy motion.
//   - On DXGI MoveRect (1:1), shifts confirmed snapshot pixels & emits HoloMoveCopy for instant scroll reuse.
//   - Pauses BGRA readback automatically during heavy motion (>= 30% screen damage).
//   - Requests regional BGRA readback ONLY when damaged tiles settle for >= 3 frames, then feeds
//     PacedFecSender from its snapshot continuously at 2ms cadence independently of Zero-Hertz 2 FPS throttling.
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
            damaged_settling_.assign(total, 1);
            last_dirty_gen_.assign(total, 1);
            tile_ver_.assign(total, 0);
            snapshot_hash_.assign(total, 0);
            confirmed_.assign(total, 0);
            in_flight_until_us_.assign(total, 0);
            snapshot_stride_ = static_cast<size_t>(width) * 4;
            snapshot_bgra_.assign(static_cast<size_t>(height) * snapshot_stride_, 0);
            holo_seq_ = 0;
            damage_gen_ = 1;
            high_motion_until_us_ = 0;
            readback_in_flight_ = false;
            readback_in_flight_since_us_ = 0;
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

    HoloReadbackBox consume_readback_box_request() {
        if (!running_) return HoloReadbackBox{};
        std::lock_guard<std::mutex> lk(mu_);
        uint64_t now_us = qpc_us();
        if (readback_in_flight_ && (now_us - readback_in_flight_since_us_) < 30000ULL) {
            return HoloReadbackBox{};
        }
        if (!next_readback_box_.active || now_us < high_motion_until_us_) {
            return HoloReadbackBox{};
        }
        readback_in_flight_ = true;
        readback_in_flight_since_us_ = now_us;
        return next_readback_box_;
    }

    void on_bgra_readback(const uint8_t* staged_bgra, uint32_t staged_pitch, const HoloReadbackBox& box) {
        if (!running_) return;
        bool wake_worker = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            readback_in_flight_ = false;
            next_readback_box_ = HoloReadbackBox{};
            if (staged_bgra && box.active && box.left < box.right && box.top < box.bottom) {
                uint16_t tx0 = static_cast<uint16_t>(std::min<uint32_t>(box.left / kHoloTileSize, cols_ ? cols_ - 1 : 0));
                uint16_t ty0 = static_cast<uint16_t>(std::min<uint32_t>(box.top / kHoloTileSize, rows_ ? rows_ - 1 : 0));
                uint16_t tx1 = static_cast<uint16_t>(std::min<uint32_t>((box.right - 1) / kHoloTileSize, cols_ ? cols_ - 1 : 0));
                uint16_t ty1 = static_cast<uint16_t>(std::min<uint32_t>((box.bottom - 1) / kHoloTileSize, rows_ ? rows_ - 1 : 0));

                for (uint16_t ty = ty0; ty <= ty1; ++ty) {
                    uint32_t py = static_cast<uint32_t>(ty) * kHoloTileSize;
                    uint32_t th = std::min<uint32_t>(kHoloTileSize, height_ - py);
                    for (uint16_t tx = tx0; tx <= tx1; ++tx) {
                        uint32_t px = static_cast<uint32_t>(tx) * kHoloTileSize;
                        uint32_t tw = std::min<uint32_t>(kHoloTileSize, width_ - px);
                        size_t idx = static_cast<size_t>(ty) * cols_ + tx;

                        if (!damaged_settling_[idx] || static_streak_[idx] < 3 || last_dirty_gen_[idx] > box.req_gen) {
                            continue;
                        }
                        if (px < box.left || (px + tw) > box.right || py < box.top || (py + th) > box.bottom) {
                            continue;
                        }

                        for (uint32_t r = 0; r < th; ++r) {
                            const uint8_t* src_row = staged_bgra +
                                static_cast<size_t>(py + r) * staged_pitch + static_cast<size_t>(px) * 4;
                            uint8_t* dst_row = snapshot_bgra_.data() +
                                static_cast<size_t>(py + r) * snapshot_stride_ + static_cast<size_t>(px) * 4;
                            std::memcpy(dst_row, src_row, static_cast<size_t>(tw) * 4);
                        }
                        const uint8_t* snap_tile = snapshot_bgra_.data() +
                            static_cast<size_t>(py) * snapshot_stride_ + static_cast<size_t>(px) * 4;
                        uint64_t h = hash_tile_bgra(snap_tile, snapshot_stride_, tw, th);
                        prev_hashes_[idx] = h;
                        snapshot_hash_[idx] = h;
                        damaged_settling_[idx] = 0;
                        if (tile_ver_[idx] == 0) tile_ver_[idx] = ++holo_seq_;
                        confirmed_[idx] = 0;
                        in_flight_until_us_[idx] = 0;
                        wake_worker = true;
                    }
                }
            }
        }
        if (wake_worker) cv_.notify_one();
    }

    void on_frame_damage(const CapturedGpuFrame& cap) {
        if (!running_) return;
        const size_t total = static_cast<size_t>(cols_) * rows_;
        if (total == 0) return;

        const uint16_t mask_bytes = static_cast<uint16_t>((total + 7) / 8);
        std::vector<uint8_t> mask_pkt(sizeof(HoloTileMaskHeader) + mask_bytes, 0);
        std::vector<HoloMoveCopyHeader> move_cmds;

        bool send_mask = false;
        bool mask_dirty = false;

        {
            std::lock_guard<std::mutex> lk(mu_);
            const uint64_t now_us = qpc_us();
            const uint64_t gen = ++damage_gen_;
            if (cap.cursor_x >= 0) cursor_x_ = cap.cursor_x;
            if (cap.cursor_y >= 0) cursor_y_ = cap.cursor_y;

            auto mark_tile_dirty = [&](size_t idx) {
                if (tile_ver_[idx] != 0) mask_dirty = true;
                damaged_settling_[idx] = 1;
                static_streak_[idx] = 0;
                last_dirty_gen_[idx] = gen;
                tile_ver_[idx] = 0;
                snapshot_hash_[idx] = 0;
                confirmed_[idx] = 0;
                in_flight_until_us_[idx] = 0;
            };

            size_t newly_dirtied_cnt = 0;

            if (cap.is_new_desktop_frame) {
                if (!cap.has_damage_rects) {
                    for (size_t idx = 0; idx < total; ++idx) {
                        mark_tile_dirty(idx);
                    }
                    newly_dirtied_cnt = total;
                } else {
                    if (cap.is_unscaled_1to1 && !cap.move_rects.empty()) {
                        for (const auto& mr : cap.move_rects) {
                            LONG mw = mr.dst.right - mr.dst.left;
                            LONG mh = mr.dst.bottom - mr.dst.top;
                            if (mw <= 0 || mh <= 0) continue;
                            if (mr.src_x < 0 || mr.src_y < 0 ||
                                mr.src_x + mw > static_cast<LONG>(width_) ||
                                mr.src_y + mh > static_cast<LONG>(height_) ||
                                mr.dst.right > static_cast<LONG>(width_) ||
                                mr.dst.bottom > static_cast<LONG>(height_)) {
                                continue;
                            }

                            const uint32_t move_ver = ++holo_seq_;
                            const size_t row_bytes = static_cast<size_t>(mw) * 4;
                            std::vector<uint8_t> tmp(static_cast<size_t>(mh) * row_bytes);
                            for (LONG r = 0; r < mh; ++r) {
                                const uint8_t* src_row = snapshot_bgra_.data() +
                                    static_cast<size_t>(mr.src_y + r) * snapshot_stride_ +
                                    static_cast<size_t>(mr.src_x) * 4;
                                std::memcpy(tmp.data() + static_cast<size_t>(r) * row_bytes, src_row, row_bytes);
                            }
                            for (LONG r = 0; r < mh; ++r) {
                                uint8_t* dst_row = snapshot_bgra_.data() +
                                    static_cast<size_t>(mr.dst.top + r) * snapshot_stride_ +
                                    static_cast<size_t>(mr.dst.left) * 4;
                                std::memcpy(dst_row, tmp.data() + static_cast<size_t>(r) * row_bytes, row_bytes);
                            }

                            const std::vector<uint8_t> old_conf = confirmed_;
                            const int32_t dx = static_cast<int32_t>(mr.dst.left) - mr.src_x;
                            const int32_t dy = static_cast<int32_t>(mr.dst.top) - mr.src_y;

                            uint16_t tx0 = static_cast<uint16_t>(mr.dst.left / kHoloTileSize);
                            uint16_t tx1 = static_cast<uint16_t>((mr.dst.right - 1) / kHoloTileSize);
                            uint16_t ty0 = static_cast<uint16_t>(mr.dst.top / kHoloTileSize);
                            uint16_t ty1 = static_cast<uint16_t>((mr.dst.bottom - 1) / kHoloTileSize);

                            for (uint16_t ty = ty0; ty <= ty1; ++ty) {
                                uint32_t py = static_cast<uint32_t>(ty) * kHoloTileSize;
                                uint32_t th = std::min<uint32_t>(kHoloTileSize, height_ - py);
                                for (uint16_t tx = tx0; tx <= tx1; ++tx) {
                                    uint32_t px = static_cast<uint32_t>(tx) * kHoloTileSize;
                                    uint32_t tw = std::min<uint32_t>(kHoloTileSize, width_ - px);
                                    size_t idx = static_cast<size_t>(ty) * cols_ + tx;

                                    bool inside = (static_cast<LONG>(px) >= mr.dst.left) &&
                                                  (static_cast<LONG>(px + tw) <= mr.dst.right) &&
                                                  (static_cast<LONG>(py) >= mr.dst.top) &&
                                                  (static_cast<LONG>(py + th) <= mr.dst.bottom);
                                    bool src_ok = inside;
                                    if (src_ok) {
                                        int32_t sx0 = static_cast<int32_t>(px) - dx;
                                        int32_t sy0 = static_cast<int32_t>(py) - dy;
                                        int32_t sx1 = sx0 + static_cast<int32_t>(tw);
                                        int32_t sy1 = sy0 + static_cast<int32_t>(th);
                                        uint16_t stx0 = static_cast<uint16_t>(sx0 / kHoloTileSize);
                                        uint16_t stx1 = static_cast<uint16_t>((sx1 - 1) / kHoloTileSize);
                                        uint16_t sty0 = static_cast<uint16_t>(sy0 / kHoloTileSize);
                                        uint16_t sty1 = static_cast<uint16_t>((sy1 - 1) / kHoloTileSize);
                                        for (uint16_t sy = sty0; sy <= sty1 && src_ok; ++sy) {
                                            for (uint16_t sx = stx0; sx <= stx1; ++sx) {
                                                if (!old_conf[static_cast<size_t>(sy) * cols_ + sx]) {
                                                    src_ok = false;
                                                    break;
                                                }
                                            }
                                        }
                                    }

                                    if (src_ok) {
                                        const uint8_t* tptr = snapshot_bgra_.data() +
                                            static_cast<size_t>(py) * snapshot_stride_ + static_cast<size_t>(px) * 4;
                                        uint64_t h = hash_tile_bgra(tptr, snapshot_stride_, tw, th);
                                        prev_hashes_[idx] = h;
                                        snapshot_hash_[idx] = h;
                                        damaged_settling_[idx] = 0;
                                        static_streak_[idx] = 3;
                                        tile_ver_[idx] = move_ver;
                                        in_flight_until_us_[idx] = now_us + 95000ULL;
                                    } else {
                                        mark_tile_dirty(idx);
                                        ++newly_dirtied_cnt;
                                    }
                                }
                            }

                            HoloMoveCopyHeader cmd{};
                            cmd.src_x = static_cast<uint16_t>(mr.src_x);
                            cmd.src_y = static_cast<uint16_t>(mr.src_y);
                            cmd.dst_x = static_cast<uint16_t>(mr.dst.left);
                            cmd.dst_y = static_cast<uint16_t>(mr.dst.top);
                            cmd.width = static_cast<uint16_t>(mw);
                            cmd.height = static_cast<uint16_t>(mh);
                            cmd.frame_id = move_ver;
                            cmd.session_id = session_id_;
                            move_cmds.push_back(cmd);
                        }
                    }

                    for (const auto& dr : cap.dirty_rects) {
                        LONG l = std::clamp<LONG>(dr.left, 0, static_cast<LONG>(width_));
                        LONG t = std::clamp<LONG>(dr.top, 0, static_cast<LONG>(height_));
                        LONG r = std::clamp<LONG>(dr.right, 0, static_cast<LONG>(width_));
                        LONG b = std::clamp<LONG>(dr.bottom, 0, static_cast<LONG>(height_));
                        if (l >= r || t >= b) continue;

                        uint16_t tx0 = static_cast<uint16_t>(l / kHoloTileSize);
                        uint16_t tx1 = static_cast<uint16_t>((r - 1) / kHoloTileSize);
                        uint16_t ty0 = static_cast<uint16_t>(t / kHoloTileSize);
                        uint16_t ty1 = static_cast<uint16_t>((b - 1) / kHoloTileSize);
                        for (uint16_t ty = ty0; ty <= ty1; ++ty) {
                            for (uint16_t tx = tx0; tx <= tx1; ++tx) {
                                size_t idx = static_cast<size_t>(ty) * cols_ + tx;
                                if (last_dirty_gen_[idx] != gen) {
                                    mark_tile_dirty(idx);
                                    ++newly_dirtied_cnt;
                                }
                            }
                        }
                    }
                }

                if (newly_dirtied_cnt >= (total * 30U) / 100U && gen > 1) {
                    high_motion_until_us_ = now_us + 45000ULL;
                }
            }

            const uint32_t mask_ver = ++holo_seq_;
            auto* mh = reinterpret_cast<HoloTileMaskHeader*>(mask_pkt.data());
            *mh = HoloTileMaskHeader{};
            mh->cols = cols_;
            mh->rows = rows_;
            mh->mask_bytes = mask_bytes;
            mh->frame_id = mask_ver;
            mh->session_id = session_id_;
            uint8_t* bits = mask_pkt.data() + sizeof(HoloTileMaskHeader);

            HoloReadbackBox new_box{};
            new_box.req_gen = gen;
            size_t solid_cnt = 0;

            for (uint16_t ty = 0; ty < rows_; ++ty) {
                uint32_t py = static_cast<uint32_t>(ty) * kHoloTileSize;
                uint32_t th = std::min<uint32_t>(kHoloTileSize, height_ - py);
                for (uint16_t tx = 0; tx < cols_; ++tx) {
                    uint32_t px = static_cast<uint32_t>(tx) * kHoloTileSize;
                    uint32_t tw = std::min<uint32_t>(kHoloTileSize, width_ - px);
                    size_t idx = static_cast<size_t>(ty) * cols_ + tx;

                    if (damaged_settling_[idx]) {
                        if (last_dirty_gen_[idx] < gen && static_streak_[idx] < 255) {
                            ++static_streak_[idx];
                        }
                        bits[idx >> 3] |= static_cast<uint8_t>(1U << (idx & 7));
                        if (static_streak_[idx] >= 3 && now_us >= high_motion_until_us_) {
                            if (!new_box.active) {
                                new_box.active = true;
                                new_box.left = px;
                                new_box.top = py;
                                new_box.right = px + tw;
                                new_box.bottom = py + th;
                            } else {
                                new_box.left = std::min(new_box.left, px);
                                new_box.top = std::min(new_box.top, py);
                                new_box.right = std::max(new_box.right, px + tw);
                                new_box.bottom = std::max(new_box.bottom, py + th);
                            }
                        }
                    } else if (confirmed_[idx]) {
                        ++solid_cnt;
                    }
                }
            }

            if (now_us >= high_motion_until_us_ &&
                (!readback_in_flight_ || (now_us - readback_in_flight_since_us_) >= 30000ULL)) {
                next_readback_box_ = new_box;
            }
            solidified_count_.store(solid_cnt, std::memory_order_relaxed);

            if (mask_dirty || (force_resend_mask_ && (now_us - last_mask_send_us_) > 30000ULL)) {
                send_mask = true;
                force_resend_mask_ = false;
                last_mask_send_us_ = now_us;
            }
        }

        if (sender_) {
            for (const auto& cmd : move_cmds) {
                for (int rep = 0; rep < 2; ++rep) {
                    std::vector<uint8_t> mpkt(sizeof(HoloMoveCopyHeader));
                    std::memcpy(mpkt.data(), &cmd, sizeof(HoloMoveCopyHeader));
                    sender_->enqueue_holo_packet(peer_, std::move(mpkt), true);
                }
            }
            if (send_mask) {
                if (mask_dirty) {
                    std::vector<uint8_t> copy = mask_pkt;
                    sender_->enqueue_holo_packet(peer_, std::move(copy), true);
                }
                sender_->enqueue_holo_packet(peer_, std::move(mask_pkt), true);
            }
        }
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

                if (sender_ && sender_->idle_lossless_queue_size() < 512 && width_ > 0 && height_ > 0) {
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
                                !damaged_settling_[idx] &&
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

                    const size_t limit = std::min<size_t>(cands.size(), 128);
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
    std::vector<uint8_t> damaged_settling_;
    std::vector<uint64_t> last_dirty_gen_;
    std::vector<uint32_t> tile_ver_;
    std::vector<uint64_t> snapshot_hash_;
    std::vector<uint8_t> confirmed_;
    std::vector<uint64_t> in_flight_until_us_;
    std::vector<uint8_t> snapshot_bgra_;
    size_t snapshot_stride_ = 0;
    uint32_t holo_seq_ = 0;
    uint64_t damage_gen_ = 1;
    uint64_t high_motion_until_us_ = 0;
    bool readback_in_flight_ = false;
    uint64_t readback_in_flight_since_us_ = 0;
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
