#pragma once
// Portable C++20 HoloSplit Reversible Lossless RGB 4:4:4 Tile Codec & Receiver State
// No OS headers (<windows.h> etc.) allowed here — compiled by both MSVC x64 and macOS Clang ARM64.
//
// Pipeline per 32x32 BGRA tile:
//   1. Fast 64-bit tile hash (row-strided FNV-1a/Wyhash-mix)
//   2. Modular Sub-Green reversible color transform: (G, uint8_t(R - G), uint8_t(B - G)) -> MSE = 0
//   3. Planar JPEG-LS Median Edge Detector (MED) spatial prediction on each plane
//   4. Fast byte-level RLE + LZ77 packer with 0x00 raw fallback (worst-case size <= tw*th*3 + 1)

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <vector>
#include "protocol.hpp"

namespace oss {

inline uint64_t hash_tile_bgra(const uint8_t* bgra_base, size_t stride, uint32_t tw, uint32_t th) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint32_t y = 0; y < th; ++y) {
        const uint8_t* row = bgra_base + static_cast<size_t>(y) * stride;
        uint32_t x = 0;
        for (; x + 1 < tw; x += 2) {
            uint64_t v = 0;
            std::memcpy(&v, row + static_cast<size_t>(x) * 4, 8);
            // Mask off alpha byte (byte 3 and byte 7) so desktop alpha noise doesn't cause false motion
            v &= 0x00FFFFFF00FFFFFFULL;
            h ^= v;
            h *= 0x100000001b3ULL;
        }
        if (x < tw) {
            uint32_t v = 0;
            std::memcpy(&v, row + static_cast<size_t>(x) * 4, 4);
            v &= 0x00FFFFFFU;
            h ^= v;
            h *= 0x100000001b3ULL;
        }
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

namespace detail {

inline uint8_t med_predict(uint8_t a, uint8_t b, uint8_t c) {
    int min_ab = a < b ? a : b;
    int max_ab = a > b ? a : b;
    if (c >= max_ab) return static_cast<uint8_t>(min_ab);
    if (c <= min_ab) return static_cast<uint8_t>(max_ab);
    return static_cast<uint8_t>(a + b - c);
}

// Fast byte RLE+LZ77 token stream:
// Token byte `hdr`:
//   - 0x00..0x7E (len = hdr + 1, 1..127): literal run of `len` bytes
//   - 0x7F: RLE zero run: next 2 bytes = uint16_t run_len (1..65535) of 0x00 (common in UI/code MED residuals!)
//   - 0x80..0xBF (len = (hdr & 0x3F) + 2, 2..65): RLE repeat of single following byte
//   - 0xC0..0xFF (len = (hdr & 0x3F) + 3, 3..66): LZ77 back-reference, followed by 1-byte dist-1 (1..256)
inline void fast_rle_lz_pack(const uint8_t* src, size_t n, std::vector<uint8_t>& dst) {
    dst.clear();
    dst.reserve(n + 16);
    dst.push_back(0x01); // 0x01 = compressed

    size_t i = 0;
    std::vector<uint8_t> lit;
    lit.reserve(127);

    auto flush_lit = [&]() {
        if (lit.empty()) return;
        size_t pos = 0;
        while (pos < lit.size()) {
            size_t chunk = std::min<size_t>(127, lit.size() - pos);
            dst.push_back(static_cast<uint8_t>(chunk - 1));
            dst.insert(dst.end(), lit.begin() + static_cast<ptrdiff_t>(pos),
                       lit.begin() + static_cast<ptrdiff_t>(pos + chunk));
            pos += chunk;
        }
        lit.clear();
    };

    while (i < n) {
        // 1. Check zero run (very dense in MED residuals of UI/text!)
        if (src[i] == 0) {
            size_t run = 1;
            while (i + run < n && src[i + run] == 0 && run < 65535) ++run;
            if (run >= 3) {
                flush_lit();
                dst.push_back(0x7F);
                dst.push_back(static_cast<uint8_t>(run & 0xFF));
                dst.push_back(static_cast<uint8_t>((run >> 8) & 0xFF));
                i += run;
                continue;
            }
        }

        // 2. Check non-zero byte RLE
        {
            size_t run = 1;
            uint8_t val = src[i];
            while (i + run < n && src[i + run] == val && run < 65) ++run;
            if (run >= 3) {
                flush_lit();
                dst.push_back(static_cast<uint8_t>(0x80 | (run - 2)));
                dst.push_back(val);
                i += run;
                continue;
            }
        }

        // 3. Check short LZ77 back-reference (window 1..256, matches row-stride repeats at dist=32/64/96!)
        size_t best_len = 0;
        size_t best_dist = 0;
        if (i >= 1 && i + 3 <= n) {
            size_t max_dist = std::min<size_t>(256, i);
            size_t max_len = std::min<size_t>(66, n - i);
            // Probe stride-aligned and recent offsets for ultra-fast O(1) match finding
            static constexpr size_t kProbeOffsets[] = {32, 64, 96, 16, 8, 4, 3, 2, 1};
            for (size_t d : kProbeOffsets) {
                if (d > max_dist) continue;
                if (src[i] == src[i - d] && src[i + 1] == src[i + 1 - d] && src[i + 2] == src[i + 2 - d]) {
                    size_t l = 3;
                    while (l < max_len && src[i + l] == src[i + l - d]) ++l;
                    if (l > best_len) {
                        best_len = l;
                        best_dist = d;
                        if (best_len >= 32) break;
                    }
                }
            }
        }
        if (best_len >= 3) {
            flush_lit();
            dst.push_back(static_cast<uint8_t>(0xC0 | (best_len - 3)));
            dst.push_back(static_cast<uint8_t>(best_dist - 1));
            i += best_len;
            continue;
        }

        lit.push_back(src[i++]);
        if (lit.size() == 127) flush_lit();
    }
    flush_lit();

    // Raw uncompressed fallback if entropy is uncompressible noise
    if (dst.size() >= n + 1) {
        dst.resize(n + 1);
        dst[0] = 0x00; // 0x00 = raw uncompressed
        std::memcpy(dst.data() + 1, src, n);
    }
}

inline bool fast_rle_lz_unpack(const uint8_t* comp, size_t comp_len, uint8_t* dst, size_t expected_n) {
    if (comp_len < 1) return false;
    if (comp[0] == 0x00) {
        if (comp_len != expected_n + 1) return false;
        std::memcpy(dst, comp + 1, expected_n);
        return true;
    }
    if (comp[0] != 0x01) return false;

    size_t in_pos = 1;
    size_t out_pos = 0;
    while (in_pos < comp_len) {
        uint8_t hdr = comp[in_pos++];
        if (hdr < 0x7F) {
            size_t len = static_cast<size_t>(hdr) + 1;
            if (in_pos + len > comp_len || out_pos + len > expected_n) return false;
            std::memcpy(dst + out_pos, comp + in_pos, len);
            in_pos += len;
            out_pos += len;
        } else if (hdr == 0x7F) {
            if (in_pos + 2 > comp_len) return false;
            size_t len = static_cast<size_t>(comp[in_pos]) | (static_cast<size_t>(comp[in_pos + 1]) << 8);
            in_pos += 2;
            if (len == 0 || out_pos + len > expected_n) return false;
            std::memset(dst + out_pos, 0, len);
            out_pos += len;
        } else if (hdr < 0xC0) {
            size_t len = static_cast<size_t>(hdr & 0x3F) + 2;
            if (in_pos + 1 > comp_len || out_pos + len > expected_n) return false;
            uint8_t val = comp[in_pos++];
            std::memset(dst + out_pos, val, len);
            out_pos += len;
        } else {
            size_t len = static_cast<size_t>(hdr & 0x3F) + 3;
            if (in_pos + 1 > comp_len) return false;
            size_t dist = static_cast<size_t>(comp[in_pos++]) + 1;
            if (dist > out_pos || out_pos + len > expected_n) return false;
            for (size_t k = 0; k < len; ++k) {
                dst[out_pos + k] = dst[out_pos + k - dist];
            }
            out_pos += len;
        }
    }
    return out_pos == expected_n;
}

} // namespace detail

inline void encode_tile_lossless_bgra(const uint8_t* bgra_base, size_t stride,
                                      uint32_t tw, uint32_t th,
                                      std::vector<uint8_t>& out_comp) {
    const size_t pix_cnt = static_cast<size_t>(tw) * th;
    std::vector<uint8_t> planes(pix_cnt * 3);
    std::vector<uint8_t> resid(pix_cnt * 3);

    uint8_t* pG  = planes.data();
    uint8_t* pDr = planes.data() + pix_cnt;
    uint8_t* pDb = planes.data() + pix_cnt * 2;

    // 1. Modular Sub-Green Reversible Color Transform (0 bit expansion, MSE = 0)
    for (uint32_t y = 0; y < th; ++y) {
        const uint8_t* row = bgra_base + static_cast<size_t>(y) * stride;
        size_t base = static_cast<size_t>(y) * tw;
        for (uint32_t x = 0; x < tw; ++x) {
            uint8_t b = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t r = row[x * 4 + 2];
            pG[base + x]  = g;
            pDr[base + x] = static_cast<uint8_t>(r - g);
            pDb[base + x] = static_cast<uint8_t>(b - g);
        }
    }

    // 2. Planar MED Predictor on G, dR, dB planes
    for (size_t p = 0; p < 3; ++p) {
        const uint8_t* src = planes.data() + p * pix_cnt;
        uint8_t* dst = resid.data() + p * pix_cnt;
        for (uint32_t y = 0; y < th; ++y) {
            size_t row_off = static_cast<size_t>(y) * tw;
            for (uint32_t x = 0; x < tw; ++x) {
                uint8_t a = (x > 0) ? src[row_off + x - 1] : 0;
                uint8_t b = (y > 0) ? src[row_off - tw + x] : 0;
                uint8_t c = (x > 0 && y > 0) ? src[row_off - tw + x - 1] : 0;
                uint8_t pred = detail::med_predict(a, b, c);
                dst[row_off + x] = static_cast<uint8_t>(src[row_off + x] - pred);
            }
        }
    }

    // 3. Fast RLE + LZ77 packing with automatic 0x00 raw fallback
    detail::fast_rle_lz_pack(resid.data(), resid.size(), out_comp);
}

inline bool decode_tile_lossless_bgra(const uint8_t* comp, size_t comp_len,
                                      uint32_t tw, uint32_t th,
                                      uint8_t* dst_bgra_base, size_t dst_stride) {
    if (tw == 0 || th == 0 || tw > kHoloTileSize || th > kHoloTileSize) return false;
    const size_t pix_cnt = static_cast<size_t>(tw) * th;
    std::vector<uint8_t> resid(pix_cnt * 3);
    if (!detail::fast_rle_lz_unpack(comp, comp_len, resid.data(), resid.size())) {
        return false;
    }

    std::vector<uint8_t> planes(pix_cnt * 3);
    for (size_t p = 0; p < 3; ++p) {
        const uint8_t* src = resid.data() + p * pix_cnt;
        uint8_t* dst = planes.data() + p * pix_cnt;
        for (uint32_t y = 0; y < th; ++y) {
            size_t row_off = static_cast<size_t>(y) * tw;
            for (uint32_t x = 0; x < tw; ++x) {
                uint8_t a = (x > 0) ? dst[row_off + x - 1] : 0;
                uint8_t b = (y > 0) ? dst[row_off - tw + x] : 0;
                uint8_t c = (x > 0 && y > 0) ? dst[row_off - tw + x - 1] : 0;
                uint8_t pred = detail::med_predict(a, b, c);
                dst[row_off + x] = static_cast<uint8_t>(src[row_off + x] + pred);
            }
        }
    }

    const uint8_t* pG  = planes.data();
    const uint8_t* pDr = planes.data() + pix_cnt;
    const uint8_t* pDb = planes.data() + pix_cnt * 2;
    for (uint32_t y = 0; y < th; ++y) {
        uint8_t* row = dst_bgra_base + static_cast<size_t>(y) * dst_stride;
        size_t base = static_cast<size_t>(y) * tw;
        for (uint32_t x = 0; x < tw; ++x) {
            uint8_t g = pG[base + x];
            row[x * 4 + 0] = static_cast<uint8_t>(pDb[base + x] + g); // B
            row[x * 4 + 1] = g;                                       // G
            row[x * 4 + 2] = static_cast<uint8_t>(pDr[base + x] + g); // R
            row[x * 4 + 3] = 0xFF;                                    // A
        }
    }
    return true;
}

// Cross-platform HoloSplit receiver state:
// Tracks moving vs static tiles (`tile_state_`: 1 = valid lossless RGB 4:4:4 in atlas, 0 = moving HEVC+CfL)
class HoloSplitReceiver {
public:
    using TileReadyCallback = std::function<void(uint32_t px, uint32_t py, uint32_t pw, uint32_t ph,
                                                 const uint8_t* bgra_ptr, size_t stride)>;
    using MaskCallback = std::function<void(uint16_t cols, uint16_t rows, const uint8_t* tile_state)>;

    void reset() {
        width_ = 0;
        height_ = 0;
        cols_ = 0;
        rows_ = 0;
        session_id_ = 0;
        last_move_frame_id_ = 0;
        atlas_stride_ = 0;
        atlas_bgra_.clear();
        tile_state_.clear();
        tile_hashes_.clear();
        min_valid_frame_id_.clear();
        applied_frame_id_.clear();
        pending_frags_.clear();
        valid_tiles_ = 0;
        total_tiles_decoded_ = 0;
    }

    void configure(uint32_t width, uint32_t height, uint32_t session_id,
                   TileReadyCallback on_tile = nullptr, MaskCallback on_mask = nullptr) {
        width_ = width;
        height_ = height;
        session_id_ = session_id;
        last_move_frame_id_ = 0;
        cols_ = static_cast<uint16_t>((width + kHoloTileSize - 1) / kHoloTileSize);
        rows_ = static_cast<uint16_t>((height + kHoloTileSize - 1) / kHoloTileSize);
        atlas_stride_ = static_cast<size_t>(width) * 4;
        atlas_bgra_.assign(static_cast<size_t>(height) * atlas_stride_, 0);
        size_t total = static_cast<size_t>(cols_) * rows_;
        tile_state_.assign(total, 0);
        tile_hashes_.assign(total, 0);
        min_valid_frame_id_.assign(total, 0);
        applied_frame_id_.assign(total, 0);
        pending_frags_.clear();
        valid_tiles_ = 0;
        total_tiles_decoded_ = 0;
        on_tile_ = std::move(on_tile);
        on_mask_ = std::move(on_mask);
    }

    bool handle_packet(const uint8_t* pkt, size_t len) {
        if (session_id_ == 0 || len < 5) return false;
        uint32_t magic = 0;
        std::memcpy(&magic, pkt, sizeof(magic));
        if (magic != kMagicHolo) return false;
        const uint8_t kind = pkt[4];

        if (kind == static_cast<uint8_t>(PacketKind::HoloTileMask) &&
            len >= sizeof(HoloTileMaskHeader)) {
            const auto* mh = reinterpret_cast<const HoloTileMaskHeader*>(pkt);
            if (mh->session_id != session_id_ || mh->cols != cols_ || mh->rows != rows_) return false;
            if (len < sizeof(HoloTileMaskHeader) + mh->mask_bytes) return false;
            const uint8_t* bits = pkt + sizeof(HoloTileMaskHeader);

            bool state_changed = false;
            size_t total = static_cast<size_t>(cols_) * rows_;
            if (mh->mask_bytes < (total + 7) / 8) return false;
            for (size_t idx = 0; idx < total; ++idx) {
                bool is_moving = ((bits[idx >> 3] >> (idx & 7)) & 1) != 0;
                if (is_moving) {
                    if (mh->frame_id > min_valid_frame_id_[idx]) {
                        min_valid_frame_id_[idx] = mh->frame_id;
                    }
                    if (tile_state_[idx] != 0 && applied_frame_id_[idx] <= min_valid_frame_id_[idx]) {
                        tile_state_[idx] = 0;
                        tile_hashes_[idx] = 0;
                        if (valid_tiles_ > 0) --valid_tiles_;
                        state_changed = true;
                    }
                }
            }
            if (state_changed && on_mask_) {
                on_mask_(cols_, rows_, tile_state_.data());
            }
            return true;
        }

        if (kind == static_cast<uint8_t>(PacketKind::HoloMoveCopy) &&
            len >= sizeof(HoloMoveCopyHeader)) {
            const auto* mc = reinterpret_cast<const HoloMoveCopyHeader*>(pkt);
            if (mc->session_id != session_id_ || mc->frame_id == 0 ||
                mc->width == 0 || mc->height == 0) {
                return false;
            }
            if (static_cast<uint32_t>(mc->src_x) + mc->width > width_ ||
                static_cast<uint32_t>(mc->src_y) + mc->height > height_ ||
                static_cast<uint32_t>(mc->dst_x) + mc->width > width_ ||
                static_cast<uint32_t>(mc->dst_y) + mc->height > height_) {
                return false;
            }
            if (mc->frame_id <= last_move_frame_id_) {
                return true;
            }
            last_move_frame_id_ = mc->frame_id;

            const size_t row_bytes = static_cast<size_t>(mc->width) * 4;
            std::vector<uint8_t> tmp(static_cast<size_t>(mc->height) * row_bytes);
            for (uint32_t r = 0; r < mc->height; ++r) {
                const uint8_t* src_row = atlas_bgra_.data() +
                    static_cast<size_t>(mc->src_y + r) * atlas_stride_ + static_cast<size_t>(mc->src_x) * 4;
                std::memcpy(tmp.data() + static_cast<size_t>(r) * row_bytes, src_row, row_bytes);
            }
            for (uint32_t r = 0; r < mc->height; ++r) {
                uint8_t* dst_row = atlas_bgra_.data() +
                    static_cast<size_t>(mc->dst_y + r) * atlas_stride_ + static_cast<size_t>(mc->dst_x) * 4;
                std::memcpy(dst_row, tmp.data() + static_cast<size_t>(r) * row_bytes, row_bytes);
            }

            const std::vector<uint8_t> old_state = tile_state_;
            const int32_t dx = static_cast<int32_t>(mc->dst_x) - static_cast<int32_t>(mc->src_x);
            const int32_t dy = static_cast<int32_t>(mc->dst_y) - static_cast<int32_t>(mc->src_y);

            const uint16_t tx0 = static_cast<uint16_t>(mc->dst_x / kHoloTileSize);
            const uint16_t tx1 = static_cast<uint16_t>((mc->dst_x + mc->width - 1) / kHoloTileSize);
            const uint16_t ty0 = static_cast<uint16_t>(mc->dst_y / kHoloTileSize);
            const uint16_t ty1 = static_cast<uint16_t>((mc->dst_y + mc->height - 1) / kHoloTileSize);

            for (uint16_t ty = ty0; ty <= ty1; ++ty) {
                uint32_t py = static_cast<uint32_t>(ty) * kHoloTileSize;
                uint32_t th = std::min<uint32_t>(kHoloTileSize, height_ - py);
                for (uint16_t tx = tx0; tx <= tx1; ++tx) {
                    uint32_t px = static_cast<uint32_t>(tx) * kHoloTileSize;
                    uint32_t tw = std::min<uint32_t>(kHoloTileSize, width_ - px);
                    size_t idx = static_cast<size_t>(ty) * cols_ + tx;
                    if (applied_frame_id_[idx] > mc->frame_id) continue;

                    bool fully_inside = (px >= mc->dst_x) && (px + tw <= static_cast<uint32_t>(mc->dst_x) + mc->width) &&
                                        (py >= mc->dst_y) && (py + th <= static_cast<uint32_t>(mc->dst_y) + mc->height);
                    bool src_ok = fully_inside && (mc->frame_id > min_valid_frame_id_[idx]);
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
                                if (old_state[static_cast<size_t>(sy) * cols_ + sx] != 1) {
                                    src_ok = false;
                                    break;
                                }
                            }
                        }
                    }

                    if (src_ok) {
                        if (tile_state_[idx] == 0) ++valid_tiles_;
                        tile_state_[idx] = 1;
                        applied_frame_id_[idx] = mc->frame_id;
                        const uint8_t* tptr = atlas_bgra_.data() + static_cast<size_t>(py) * atlas_stride_ + static_cast<size_t>(px) * 4;
                        tile_hashes_[idx] = hash_tile_bgra(tptr, atlas_stride_, tw, th);
                    } else {
                        if (mc->frame_id > min_valid_frame_id_[idx]) {
                            min_valid_frame_id_[idx] = mc->frame_id;
                        }
                        if (tile_state_[idx] != 0) {
                            tile_state_[idx] = 0;
                            tile_hashes_[idx] = 0;
                            if (valid_tiles_ > 0) --valid_tiles_;
                        }
                    }
                }
            }

            if (on_tile_) {
                const uint8_t* dst_base = atlas_bgra_.data() +
                    static_cast<size_t>(mc->dst_y) * atlas_stride_ + static_cast<size_t>(mc->dst_x) * 4;
                on_tile_(mc->dst_x, mc->dst_y, mc->width, mc->height, dst_base, atlas_stride_);
            }
            if (on_mask_) {
                on_mask_(cols_, rows_, tile_state_.data());
            }
            return true;
        }

        if (kind == static_cast<uint8_t>(PacketKind::HoloLosslessTile) &&
            len >= sizeof(HoloLosslessTileHeader)) {
            const auto* th = reinterpret_cast<const HoloLosslessTileHeader*>(pkt);
            if (th->session_id != session_id_) return false;
            if (th->tile_x >= cols_ || th->tile_y >= rows_ || th->frag_count == 0 ||
                th->frag_idx >= th->frag_count || th->total_comp_bytes > kHoloTileSize * kHoloTileSize * 3 + 16) {
                return false;
            }
            if (len < sizeof(HoloLosslessTileHeader) + th->frag_payload_bytes) return false;

            size_t idx = static_cast<size_t>(th->tile_y) * cols_ + th->tile_x;
            if (th->frame_id == 0 || th->frame_id <= min_valid_frame_id_[idx] ||
                th->frame_id <= applied_frame_id_[idx]) {
                return false;
            }

            const uint8_t* payload = pkt + sizeof(HoloLosslessTileHeader);
            std::vector<uint8_t> assembled;
            const uint8_t* comp_ptr = payload;
            size_t comp_len = th->frag_payload_bytes;

            if (th->frag_count > 1) {
                if (th->frag_count > 32) return false;
                uint64_t key = (static_cast<uint64_t>(th->tile_y) << 48) |
                               (static_cast<uint64_t>(th->tile_x) << 32) |
                               static_cast<uint64_t>(th->frame_id);
                if (pending_frags_.size() > 512) pending_frags_.clear();
                auto& pf = pending_frags_[key];
                if (pf.hash != th->tile_hash64 || pf.frame_id != th->frame_id) {
                    pf.hash = th->tile_hash64;
                    pf.frame_id = th->frame_id;
                    pf.received_mask = 0;
                    pf.buf.assign(th->total_comp_bytes, 0);
                }
                size_t off = static_cast<size_t>(th->frag_idx) * kHoloMaxFragBytes;
                if (off + th->frag_payload_bytes > pf.buf.size()) return false;
                std::memcpy(pf.buf.data() + off, payload, th->frag_payload_bytes);
                pf.received_mask |= (1U << th->frag_idx);

                uint32_t full_mask = (th->frag_count == 32) ? 0xFFFFFFFFU : ((1U << th->frag_count) - 1U);
                if (pf.received_mask != full_mask) {
                    return true;
                }
                assembled = std::move(pf.buf);
                pending_frags_.erase(key);
                comp_ptr = assembled.data();
                comp_len = assembled.size();
            } else if (comp_len != th->total_comp_bytes) {
                return false;
            }

            uint32_t px = static_cast<uint32_t>(th->tile_x) * kHoloTileSize;
            uint32_t py = static_cast<uint32_t>(th->tile_y) * kHoloTileSize;
            if (px + th->tile_w > width_ || py + th->tile_h > height_) return false;

            uint8_t* dst = atlas_bgra_.data() + static_cast<size_t>(py) * atlas_stride_ + static_cast<size_t>(px) * 4;
            if (!decode_tile_lossless_bgra(comp_ptr, comp_len, th->tile_w, th->tile_h, dst, atlas_stride_)) {
                return false;
            }

            if (tile_state_[idx] == 0) ++valid_tiles_;
            tile_state_[idx] = 1;
            tile_hashes_[idx] = th->tile_hash64;
            applied_frame_id_[idx] = th->frame_id;
            ++total_tiles_decoded_;

            if (on_tile_) {
                on_tile_(px, py, th->tile_w, th->tile_h, dst, atlas_stride_);
            }
            if (on_mask_) {
                on_mask_(cols_, rows_, tile_state_.data());
            }
            return true;
        }
        return false;
    }

    template <typename SeqFn>
    void build_state_acks(SeqFn&& next_seq, uint64_t send_qpc_us, std::vector<std::vector<uint8_t>>& out_pkts) const {
        out_pkts.clear();
        if (session_id_ == 0 || cols_ == 0 || rows_ == 0) return;
        const size_t total = static_cast<size_t>(cols_) * rows_;
        for (size_t start = 0; start < total; start += kHoloMaxAckTilesPerPkt) {
            uint16_t cnt = static_cast<uint16_t>(std::min<size_t>(kHoloMaxAckTilesPerPkt, total - start));
            std::vector<uint8_t> pkt(sizeof(HoloStateAckHeader) + static_cast<size_t>(cnt) * sizeof(uint16_t));
            auto* hdr = reinterpret_cast<HoloStateAckHeader*>(pkt.data());
            *hdr = HoloStateAckHeader{};
            hdr->hdr.kind = static_cast<uint8_t>(PacketKind::HoloStateAck);
            hdr->hdr.seq = next_seq();
            hdr->hdr.send_qpc_us = send_qpc_us;
            hdr->session_id = session_id_;
            hdr->cols = cols_;
            hdr->rows = rows_;
            hdr->start_tile_idx = static_cast<uint16_t>(start);
            hdr->tile_count = cnt;
            uint16_t* tokens = reinterpret_cast<uint16_t*>(pkt.data() + sizeof(HoloStateAckHeader));
            for (uint16_t i = 0; i < cnt; ++i) {
                size_t idx = start + i;
                tokens[i] = tile_state_[idx] ? holo_ver_token16(applied_frame_id_[idx]) : 0;
            }
            out_pkts.push_back(std::move(pkt));
        }
    }

    uint32_t session_id() const { return session_id_; }

    double lossless_coverage_pct() const {
        size_t total = static_cast<size_t>(cols_) * rows_;
        return total ? (100.0 * static_cast<double>(valid_tiles_) / static_cast<double>(total)) : 0.0;
    }

    uint64_t total_tiles_decoded() const { return total_tiles_decoded_; }
    uint16_t cols() const { return cols_; }
    uint16_t rows() const { return rows_; }
    const uint8_t* tile_state_data() const { return tile_state_.data(); }
    const uint8_t* atlas_data() const { return atlas_bgra_.data(); }
    size_t atlas_stride() const { return atlas_stride_; }

private:
    struct PendingFrags {
        uint64_t hash = 0;
        uint32_t frame_id = 0;
        uint32_t received_mask = 0;
        std::vector<uint8_t> buf;
    };

    uint32_t width_ = 0, height_ = 0;
    uint32_t session_id_ = 0;
    uint32_t last_move_frame_id_ = 0;
    uint16_t cols_ = 0, rows_ = 0;
    size_t atlas_stride_ = 0;
    std::vector<uint8_t> atlas_bgra_;
    std::vector<uint8_t> tile_state_;
    std::vector<uint64_t> tile_hashes_;
    std::vector<uint32_t> min_valid_frame_id_;
    std::vector<uint32_t> applied_frame_id_;
    std::unordered_map<uint64_t, PendingFrags> pending_frags_;
    size_t valid_tiles_ = 0;
    uint64_t total_tiles_decoded_ = 0;
    TileReadyCallback on_tile_;
    MaskCallback on_mask_;
};

// Deterministic bit-exact verification + out-of-order/session/ACK replay tests
inline bool holosplit_codec_selftest() {
    auto test_case = [](uint32_t tw, uint32_t th, int mode) -> bool {
        const size_t stride = static_cast<size_t>(tw) * 4;
        std::vector<uint8_t> src(stride * th, 0xFF);
        std::vector<uint8_t> dst(stride * th, 0xFF);

        uint32_t rng = 0x12345678U;
        for (uint32_t y = 0; y < th; ++y) {
            for (uint32_t x = 0; x < tw; ++x) {
                size_t off = static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
                if (mode == 0) {
                    bool glyph = ((x % 6) < 4) && ((y % 12) >= 2 && (y % 12) <= 9) && (((x + y * 3) % 5) != 0);
                    src[off + 0] = glyph ? 240 : 30;
                    src[off + 1] = glyph ? 180 : 30;
                    src[off + 2] = glyph ? 60 : 32;
                } else if (mode == 1) {
                    src[off + 0] = static_cast<uint8_t>(x * 7);
                    src[off + 1] = static_cast<uint8_t>(y * 8);
                    src[off + 2] = static_cast<uint8_t>((x + y) * 4);
                } else {
                    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                    src[off + 0] = static_cast<uint8_t>(rng);
                    src[off + 1] = static_cast<uint8_t>(rng >> 8);
                    src[off + 2] = static_cast<uint8_t>(rng >> 16);
                }
                src[off + 3] = 0xFF;
            }
        }

        std::vector<uint8_t> comp;
        encode_tile_lossless_bgra(src.data(), stride, tw, th, comp);
        if (!decode_tile_lossless_bgra(comp.data(), comp.size(), tw, th, dst.data(), stride)) return false;
        return std::memcmp(src.data(), dst.data(), src.size()) == 0;
    };

    if (!(test_case(32, 32, 0) && test_case(32, 32, 1) && test_case(32, 32, 2) && test_case(24, 18, 0))) {
        return false;
    }

    auto make_tile_pkt = [](uint32_t session_id, uint32_t frame_id, uint16_t tx, uint16_t ty, uint8_t fill_val) {
        std::vector<uint8_t> solid(32 * 32 * 4, fill_val);
        for (size_t i = 3; i < solid.size(); i += 4) solid[i] = 0xFF;
        std::vector<uint8_t> comp;
        encode_tile_lossless_bgra(solid.data(), 32 * 4, 32, 32, comp);
        std::vector<uint8_t> pkt(sizeof(HoloLosslessTileHeader) + comp.size());
        auto* th = reinterpret_cast<HoloLosslessTileHeader*>(pkt.data());
        *th = HoloLosslessTileHeader{};
        th->session_id = session_id;
        th->frame_id = frame_id;
        th->tile_x = tx;
        th->tile_y = ty;
        th->tile_w = 32;
        th->tile_h = 32;
        th->frag_idx = 0;
        th->frag_count = 1;
        th->total_comp_bytes = static_cast<uint16_t>(comp.size());
        th->frag_payload_bytes = static_cast<uint16_t>(comp.size());
        th->tile_hash64 = hash_tile_bgra(solid.data(), 32 * 4, 32, 32);
        std::memcpy(pkt.data() + sizeof(HoloLosslessTileHeader), comp.data(), comp.size());
        return pkt;
    };

    auto make_mask_pkt = [](uint32_t session_id, uint32_t frame_id, uint16_t cols, uint16_t rows, uint8_t bitmask) {
        uint16_t mb = static_cast<uint16_t>((cols * rows + 7) / 8);
        std::vector<uint8_t> pkt(sizeof(HoloTileMaskHeader) + mb, 0);
        auto* mh = reinterpret_cast<HoloTileMaskHeader*>(pkt.data());
        *mh = HoloTileMaskHeader{};
        mh->session_id = session_id;
        mh->frame_id = frame_id;
        mh->cols = cols;
        mh->rows = rows;
        mh->mask_bytes = mb;
        pkt[sizeof(HoloTileMaskHeader)] = bitmask;
        return pkt;
    };

    // 1. Out-of-order tile replay (Frame 11 mask -> Frame 12 tile(200) -> delayed Frame 10 tile(30))
    const uint32_t sid1 = 0xCAFE1234U;
    HoloSplitReceiver recv;
    recv.configure(64, 64, sid1);
    if (!recv.handle_packet(make_mask_pkt(sid1, 11, 2, 2, 0x01).data(), sizeof(HoloTileMaskHeader) + 1)) return false;
    auto t12 = make_tile_pkt(sid1, 12, 0, 0, 200);
    if (!recv.handle_packet(t12.data(), t12.size())) return false;
    if (recv.atlas_data()[0] != 200 || recv.tile_state_data()[0] != 1) return false;
    auto t10 = make_tile_pkt(sid1, 10, 0, 0, 30);
    if (recv.handle_packet(t10.data(), t10.size())) return false; // Must reject stale Frame 10!
    if (recv.atlas_data()[0] != 200) return false;

    // 2. Out-of-order mask test (Frame 15 tile(240) -> delayed Frame 14 mask stays valid -> Frame 16 mask invalidates)
    auto t15 = make_tile_pkt(sid1, 15, 0, 0, 240);
    if (!recv.handle_packet(t15.data(), t15.size())) return false;
    auto m14 = make_mask_pkt(sid1, 14, 2, 2, 0x01);
    if (!recv.handle_packet(m14.data(), m14.size())) return false;
    if (recv.tile_state_data()[0] != 1 || recv.atlas_data()[0] != 240) return false;

    // Verify ACK encoding before Frame 16 invalidates tile 0
    uint16_t seq = 1;
    std::vector<std::vector<uint8_t>> acks;
    recv.build_state_acks([&]() { return seq++; }, 12345ULL, acks);
    if (acks.size() != 1 || acks[0].size() != sizeof(HoloStateAckHeader) + 4 * sizeof(uint16_t)) return false;
    const auto* ack_tokens = reinterpret_cast<const uint16_t*>(acks[0].data() + sizeof(HoloStateAckHeader));
    if (ack_tokens[0] != holo_ver_token16(15) || ack_tokens[1] != 0) return false;

    auto m16 = make_mask_pkt(sid1, 16, 2, 2, 0x01);
    if (!recv.handle_packet(m16.data(), m16.size())) return false;
    if (recv.tile_state_data()[0] != 0 || recv.lossless_coverage_pct() != 0.0) return false;

    // 3. Session isolation & same-resolution reconnect reset
    auto t20_valid = make_tile_pkt(sid1, 20, 1, 0, 180);
    if (!recv.handle_packet(t20_valid.data(), t20_valid.size())) return false;
    if (recv.lossless_coverage_pct() <= 0.0) return false;
    const uint32_t sid2 = 0xBEEF5678U;
    auto wrong_sid = make_tile_pkt(sid2, 25, 0, 0, 99);
    if (recv.handle_packet(wrong_sid.data(), wrong_sid.size())) return false;
    recv.configure(64, 64, sid2);
    if (recv.lossless_coverage_pct() != 0.0 || recv.tile_state_data()[1] != 0) return false;
    if (recv.handle_packet(t20_valid.data(), t20_valid.size())) return false;

    // 4. DXGI HoloMoveCopy scroll reuse test (128x128 = 4x4 tiles):
    // Solidify rows 0..1 (tx=0..3, ty=0..1) -> scroll y by +32px -> scroll y by +20px (unaligned)
    const uint32_t sid3 = 0x13572468U;
    HoloSplitReceiver srecv;
    srecv.configure(128, 128, sid3);
    auto make_grad_tile_pkt = [](uint32_t sid, uint32_t fid, uint16_t tx, uint16_t ty) {
        std::vector<uint8_t> src(32 * 32 * 4, 0xFF);
        for (uint32_t y = 0; y < 32; ++y) {
            for (uint32_t x = 0; x < 32; ++x) {
                size_t off = (static_cast<size_t>(y) * 32 + x) * 4;
                src[off + 0] = static_cast<uint8_t>((tx * 32 + x) * 3);
                src[off + 1] = static_cast<uint8_t>((ty * 32 + y) * 5);
                src[off + 2] = static_cast<uint8_t>(tx * 40 + ty * 60 + 17);
            }
        }
        std::vector<uint8_t> comp;
        encode_tile_lossless_bgra(src.data(), 32 * 4, 32, 32, comp);
        std::vector<uint8_t> pkt(sizeof(HoloLosslessTileHeader) + comp.size());
        auto* th = reinterpret_cast<HoloLosslessTileHeader*>(pkt.data());
        *th = HoloLosslessTileHeader{};
        th->session_id = sid;
        th->frame_id = fid;
        th->tile_x = tx;
        th->tile_y = ty;
        th->tile_w = 32;
        th->tile_h = 32;
        th->frag_idx = 0;
        th->frag_count = 1;
        th->total_comp_bytes = static_cast<uint16_t>(comp.size());
        th->frag_payload_bytes = static_cast<uint16_t>(comp.size());
        th->tile_hash64 = hash_tile_bgra(src.data(), 32 * 4, 32, 32);
        std::memcpy(pkt.data() + sizeof(HoloLosslessTileHeader), comp.data(), comp.size());
        return pkt;
    };
    uint32_t fid = 2;
    for (uint16_t ty = 0; ty < 2; ++ty) {
        for (uint16_t tx = 0; tx < 4; ++tx) {
            auto p = make_grad_tile_pkt(sid3, fid++, tx, ty);
            if (!srecv.handle_packet(p.data(), p.size())) return false;
        }
    }
    // Tile-aligned scroll down by 32px: src=(0,0,128,64) -> dst=(0,32,128,64), all ty=1..2 should be valid
    HoloMoveCopyHeader mc1{};
    mc1.session_id = sid3;
    mc1.frame_id = 20;
    mc1.src_x = 0; mc1.src_y = 0;
    mc1.dst_x = 0; mc1.dst_y = 32;
    mc1.width = 128; mc1.height = 64;
    if (!srecv.handle_packet(reinterpret_cast<const uint8_t*>(&mc1), sizeof(mc1))) return false;
    // Check pixel (x=10, y=40) matches original (x=10, y=8)
    const uint8_t* atl = srecv.atlas_data();
    const size_t astr = srecv.atlas_stride();
    size_t moved_off = static_cast<size_t>(40) * astr + 10 * 4;
    if (atl[moved_off + 0] != static_cast<uint8_t>(10 * 3) ||
        atl[moved_off + 1] != static_cast<uint8_t>(8 * 5)) {
        return false;
    }
    // Check tile (tx=1, ty=1) and (tx=1, ty=2) are valid with ACK token == 20, while ty=0 remains valid from earlier or untouched
    if (srecv.tile_state_data()[1 * 4 + 1] != 1 || srecv.tile_state_data()[2 * 4 + 1] != 1) return false;
    std::vector<std::vector<uint8_t>> macks;
    srecv.build_state_acks([&]() { return seq++; }, 555ULL, macks);
    const auto* mtok = reinterpret_cast<const uint16_t*>(macks[0].data() + sizeof(HoloStateAckHeader));
    if (mtok[1 * 4 + 1] != holo_ver_token16(20)) return false;

    // Non-tile-aligned scroll down by 20px: src=(0,32,128,64) -> dst=(0,52,128,64).
    // Tile ty=1 spans y=[32..64), partially covered ([52..64)) -> MUST invalidate ty=1!
    // Tile ty=2 spans y=[64..96), fully inside [52..116) -> MUST stay valid and pixels must match (x=10, y=40-20=20 from earlier)!
    HoloMoveCopyHeader mc2{};
    mc2.session_id = sid3;
    mc2.frame_id = 25;
    mc2.src_x = 0; mc2.src_y = 32;
    mc2.dst_x = 0; mc2.dst_y = 52;
    mc2.width = 128; mc2.height = 64;
    if (!srecv.handle_packet(reinterpret_cast<const uint8_t*>(&mc2), sizeof(mc2))) return false;
    if (srecv.tile_state_data()[1 * 4 + 1] != 0) return false; // partial edge invalidated!
    if (srecv.tile_state_data()[2 * 4 + 1] != 1) return false; // interior tile reused!
    size_t moved_off2 = static_cast<size_t>(70) * astr + 10 * 4;
    if (atl[moved_off2 + 0] != static_cast<uint8_t>(10 * 3) ||
        atl[moved_off2 + 1] != static_cast<uint8_t>(18 * 5)) {
        return false;
    }

    return true;
}

} // namespace oss
