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
    using TileReadyCallback = std::function<void(uint16_t tx, uint16_t ty, uint16_t tw, uint16_t th,
                                                 const uint8_t* bgra_ptr, size_t stride)>;
    using MaskCallback = std::function<void(uint16_t cols, uint16_t rows, const uint8_t* tile_state)>;

    void configure(uint32_t width, uint32_t height, TileReadyCallback on_tile = nullptr, MaskCallback on_mask = nullptr) {
        width_ = width;
        height_ = height;
        cols_ = static_cast<uint16_t>((width + kHoloTileSize - 1) / kHoloTileSize);
        rows_ = static_cast<uint16_t>((height + kHoloTileSize - 1) / kHoloTileSize);
        atlas_stride_ = static_cast<size_t>(width) * 4;
        atlas_bgra_.assign(static_cast<size_t>(height) * atlas_stride_, 0);
        tile_state_.assign(static_cast<size_t>(cols_) * rows_, 0);
        tile_hashes_.assign(static_cast<size_t>(cols_) * rows_, 0);
        pending_frags_.clear();
        valid_tiles_ = 0;
        on_tile_ = std::move(on_tile);
        on_mask_ = std::move(on_mask);
    }

    bool handle_packet(const uint8_t* pkt, size_t len) {
        if (len < sizeof(HoloTileMaskHeader)) return false;
        const uint32_t magic = *reinterpret_cast<const uint32_t*>(pkt);
        if (magic != kMagicHolo) return false;
        const uint8_t kind = pkt[4];

        if (kind == static_cast<uint8_t>(PacketKind::HoloTileMask)) {
            const auto* mh = reinterpret_cast<const HoloTileMaskHeader*>(pkt);
            if (mh->cols != cols_ || mh->rows != rows_) return false;
            if (len < sizeof(HoloTileMaskHeader) + mh->mask_bytes) return false;
            const uint8_t* bits = pkt + sizeof(HoloTileMaskHeader);

            bool state_changed = false;
            size_t total = static_cast<size_t>(cols_) * rows_;
            for (size_t idx = 0; idx < total; ++idx) {
                bool is_moving = ((bits[idx >> 3] >> (idx & 7)) & 1) != 0;
                if (is_moving && tile_state_[idx] != 0) {
                    tile_state_[idx] = 0;
                    tile_hashes_[idx] = 0;
                    if (valid_tiles_ > 0) --valid_tiles_;
                    state_changed = true;
                }
            }
            if (state_changed && on_mask_) {
                on_mask_(cols_, rows_, tile_state_.data());
            }
            return true;
        }

        if (kind == static_cast<uint8_t>(PacketKind::HoloLosslessTile) &&
            len >= sizeof(HoloLosslessTileHeader)) {
            const auto* th = reinterpret_cast<const HoloLosslessTileHeader*>(pkt);
            if (th->tile_x >= cols_ || th->tile_y >= rows_ || th->frag_count == 0 ||
                th->frag_idx >= th->frag_count || th->total_comp_bytes > kHoloTileSize * kHoloTileSize * 3 + 16) {
                return false;
            }
            if (len < sizeof(HoloLosslessTileHeader) + th->frag_payload_bytes) return false;

            const uint8_t* payload = pkt + sizeof(HoloLosslessTileHeader);
            std::vector<uint8_t> assembled;
            const uint8_t* comp_ptr = payload;
            size_t comp_len = th->frag_payload_bytes;

            if (th->frag_count > 1) {
                uint64_t key = (static_cast<uint64_t>(th->tile_y) << 32) |
                               (static_cast<uint64_t>(th->tile_x) << 16) |
                               static_cast<uint64_t>(th->frame_id & 0xFFFF);
                auto& pf = pending_frags_[key];
                if (pf.hash != th->tile_hash64) {
                    pf.hash = th->tile_hash64;
                    pf.received_mask = 0;
                    pf.buf.assign(th->total_comp_bytes, 0);
                }
                size_t off = static_cast<size_t>(th->frag_idx) * kHoloMaxFragBytes;
                if (off + th->frag_payload_bytes > pf.buf.size()) return false;
                std::memcpy(pf.buf.data() + off, payload, th->frag_payload_bytes);
                pf.received_mask |= (1U << th->frag_idx);

                uint32_t full_mask = (1U << th->frag_count) - 1U;
                if (pf.received_mask != full_mask) {
                    if (pending_frags_.size() > 256) pending_frags_.clear();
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

            size_t idx = static_cast<size_t>(th->tile_y) * cols_ + th->tile_x;
            if (tile_state_[idx] == 0) ++valid_tiles_;
            tile_state_[idx] = 1;
            tile_hashes_[idx] = th->tile_hash64;
            ++total_tiles_decoded_;

            if (on_tile_) {
                on_tile_(th->tile_x, th->tile_y, th->tile_w, th->tile_h, dst, atlas_stride_);
            }
            if (on_mask_) {
                on_mask_(cols_, rows_, tile_state_.data());
            }
            return true;
        }
        return false;
    }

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
        uint32_t received_mask = 0;
        std::vector<uint8_t> buf;
    };

    uint32_t width_ = 0, height_ = 0;
    uint16_t cols_ = 0, rows_ = 0;
    size_t atlas_stride_ = 0;
    std::vector<uint8_t> atlas_bgra_;
    std::vector<uint8_t> tile_state_;
    std::vector<uint64_t> tile_hashes_;
    std::unordered_map<uint64_t, PendingFrags> pending_frags_;
    size_t valid_tiles_ = 0;
    uint64_t total_tiles_decoded_ = 0;
    TileReadyCallback on_tile_;
    MaskCallback on_mask_;
};

// Deterministic bit-exact verification across IDE UI text, smooth gradients, and high-entropy random noise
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
                    // Sharp syntax-colored IDE text pattern
                    bool glyph = ((x % 6) < 4) && ((y % 12) >= 2 && (y % 12) <= 9) && (((x + y * 3) % 5) != 0);
                    src[off + 0] = glyph ? 240 : 30;
                    src[off + 1] = glyph ? 180 : 30;
                    src[off + 2] = glyph ? 60 : 32;
                } else if (mode == 1) {
                    // Smooth gradient
                    src[off + 0] = static_cast<uint8_t>(x * 7);
                    src[off + 1] = static_cast<uint8_t>(y * 8);
                    src[off + 2] = static_cast<uint8_t>((x + y) * 4);
                } else {
                    // High-entropy noise forcing raw fallback path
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

    return test_case(32, 32, 0) && test_case(32, 32, 1) && test_case(32, 32, 2) && test_case(24, 18, 0);
}

} // namespace oss
