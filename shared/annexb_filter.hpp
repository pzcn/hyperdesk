#pragma once
// Portable C++20 Annex-B NALU Filler Stripper (shared by Host & self-tests; no OS headers)
// Strips HEVC FD_NUT (type 38) and H.264 Filler Data (type 12) in-place before RS-FEC/pacing.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#include "protocol.hpp"

namespace oss {

namespace detail {

inline size_t find_annexb_start_code(const uint8_t* data, size_t len, size_t from, size_t& sc_len) {
    for (size_t i = from; i + 3 <= len; ++i) {
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                sc_len = 3;
                return i;
            }
            if (i + 3 < len && data[i + 2] == 0 && data[i + 3] == 1) {
                sc_len = 4;
                return i;
            }
        }
    }
    sc_len = 0;
    return len;
}

inline bool is_filler_nalu_header(uint8_t hdr0, CodecType codec) {
    if (codec == CodecType::HEVC) {
        if ((hdr0 & 0x80U) != 0) return false;
        uint8_t ntype = (hdr0 >> 1) & 0x3FU;
        return ntype == 38U; // FD_NUT
    } else {
        if ((hdr0 & 0x80U) != 0) return false;
        uint8_t ntype = hdr0 & 0x1FU;
        return ntype == 12U; // Filler data
    }
}

} // namespace detail

// Removes all filler NALUs in-place from an Annex-B HEVC/H.264 access unit.
// Zero-allocation fast path: returns 0 without modifying `bitstream` when no filler is present.
inline size_t strip_annexb_filler_nalus(std::vector<uint8_t>& bitstream, CodecType codec) {
    const size_t n = bitstream.size();
    if (n < 5) return 0;

    const uint8_t* data = bitstream.data();
    size_t sc_len = 0;
    size_t sc_pos = detail::find_annexb_start_code(data, n, 0, sc_len);
    if (sc_pos >= n) return 0;

    bool has_filler = false;
    bool has_non_filler = false;

    size_t probe_pos = sc_pos;
    size_t probe_sc_len = sc_len;
    while (probe_pos < n) {
        size_t nalu_start = probe_pos + probe_sc_len;
        if (nalu_start < n && detail::is_filler_nalu_header(data[nalu_start], codec)) {
            has_filler = true;
        } else {
            has_non_filler = true;
        }
        size_t next_sc_len = 0;
        probe_pos = detail::find_annexb_start_code(data, n, nalu_start, next_sc_len);
        probe_sc_len = next_sc_len;
    }

    if (!has_filler || !has_non_filler) return 0;

    uint8_t* mut = bitstream.data();
    size_t out_len = 0;
    size_t removed = 0;
    size_t pos = sc_pos;

    while (pos < n) {
        size_t nalu_start = pos + sc_len;
        size_t next_sc_len = 0;
        size_t next_pos = detail::find_annexb_start_code(data, n, nalu_start, next_sc_len);
        size_t span_len = next_pos - pos;

        bool is_filler = (nalu_start < n) && detail::is_filler_nalu_header(data[nalu_start], codec);
        if (is_filler) {
            removed += span_len;
        } else {
            if (out_len != pos) {
                std::memmove(mut + out_len, mut + pos, span_len);
            }
            out_len += span_len;
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }

    if (out_len > 0) {
        bitstream.resize(out_len);
        return removed;
    }
    return 0;
}

inline bool annexb_filler_strip_selftest() {
    // 1. HEVC mixed 4-byte & 3-byte start codes: VPS(32), SPS(33), PPS(34), IDR(19), FD_NUT(38), TRAIL_R(1), FD_NUT(38)
    std::vector<uint8_t> hevc = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0xAA, 0xBB,             // VPS (type 32: 0x40 >> 1 = 32)
        0x00, 0x00, 0x01,       0x42, 0x01, 0xCC,                   // SPS (type 33)
        0x00, 0x00, 0x00, 0x01, 0x4C, 0x01, 0xFF, 0xFF, 0xFF, 0x80, // FD_NUT (type 38: 0x4C >> 1 = 38)
        0x00, 0x00, 0x01,       0x26, 0x01, 0x11, 0x22,             // IDR_W_RADL (type 19: 0x26 >> 1 = 19)
        0x00, 0x00, 0x01,       0x4C, 0x01, 0xFF, 0x80,             // FD_NUT (3-byte SC)
        0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0x33, 0x44              // TRAIL_R (type 1)
    };
    const std::vector<uint8_t> expected_hevc = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0xAA, 0xBB,
        0x00, 0x00, 0x01,       0x42, 0x01, 0xCC,
        0x00, 0x00, 0x01,       0x26, 0x01, 0x11, 0x22,
        0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0x33, 0x44
    };
    size_t rem_hevc = strip_annexb_filler_nalus(hevc, CodecType::HEVC);
    if (rem_hevc != 17 || hevc != expected_hevc) return false;
    // Fast-path idempotency check
    if (strip_annexb_filler_nalus(hevc, CodecType::HEVC) != 0 || hevc != expected_hevc) return false;

    // 2. H.264 mixed: SPS(7), PPS(8), Filler(12), IDR(5), Filler(12)
    std::vector<uint8_t> h264 = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1F,
        0x00, 0x00, 0x01,       0x68, 0xCE, 0x3C,
        0x00, 0x00, 0x01,       0x0C, 0xFF, 0xFF, 0x80, // Filler type 12
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21,
        0x00, 0x00, 0x00, 0x01, 0x0C, 0xFF, 0x80        // Filler type 12
    };
    const std::vector<uint8_t> expected_h264 = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1F,
        0x00, 0x00, 0x01,       0x68, 0xCE, 0x3C,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21
    };
    size_t rem_h264 = strip_annexb_filler_nalus(h264, CodecType::H264);
    if (rem_h264 != 14 || h264 != expected_h264) return false;

    return true;
}

} // namespace oss
