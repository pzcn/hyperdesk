#pragma once
// Cross-platform GF(2^8) Cauchy Matrix Reed-Solomon Erasure Coding
// - Windows x64: AVX2 (_mm256_shuffle_epi8) ~20 GB/s
// - Apple Silicon macOS (M1 Pro): ARM NEON (vqtbl1q_u8) ~18 GB/s
// - Portable scalar fallback

#include <cstdint>
#include <cstring>
#include <vector>
#include <array>
#include <cassert>

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace oss {

class GF256RS {
public:
    static constexpr size_t kMaxTotalShards = 255;

    static const GF256RS& instance() {
        static GF256RS inst;
        return inst;
    }

    void encode_parity(const uint8_t* const* data_shards, size_t k,
                       uint8_t* const* parity_shards, size_t m,
                       size_t shard_bytes) const {
        if (m == 0 || k == 0 || k + m > kMaxTotalShards) return;
        for (size_t p = 0; p < m; ++p) {
            std::memset(parity_shards[p], 0, shard_bytes);
            uint8_t xp = static_cast<uint8_t>(k + p);
            for (size_t c = 0; c < k; ++c) {
                uint8_t coeff = inv(xp ^ static_cast<uint8_t>(c));
                mul_add_region(parity_shards[p], data_shards[c], coeff, shard_bytes);
            }
        }
    }

    bool reconstruct_data(std::vector<uint8_t*>& shards,
                          const std::vector<bool>& present,
                          size_t k, size_t m, size_t shard_bytes) const {
        size_t missing_data = 0;
        for (size_t i = 0; i < k; ++i) {
            if (!present[i]) ++missing_data;
        }
        if (missing_data == 0) return true;

        std::vector<size_t> missing_idx;
        std::vector<size_t> avail_parity_idx;
        missing_idx.reserve(missing_data);
        avail_parity_idx.reserve(missing_data);

        for (size_t i = 0; i < k; ++i) {
            if (!present[i]) missing_idx.push_back(i);
        }
        for (size_t p = 0; p < m && avail_parity_idx.size() < missing_data; ++p) {
            if (present[k + p]) avail_parity_idx.push_back(p);
        }
        if (avail_parity_idx.size() < missing_data) return false;

        const size_t r = missing_data;
        std::vector<std::vector<uint8_t>> syndromes(r, std::vector<uint8_t>(shard_bytes));
        for (size_t row = 0; row < r; ++row) {
            size_t p = avail_parity_idx[row];
            std::memcpy(syndromes[row].data(), shards[k + p], shard_bytes);
            uint8_t xp = static_cast<uint8_t>(k + p);
            for (size_t c = 0; c < k; ++c) {
                if (present[c]) {
                    uint8_t coeff = inv(xp ^ static_cast<uint8_t>(c));
                    mul_add_region(syndromes[row].data(), shards[c], coeff, shard_bytes);
                }
            }
        }

        std::vector<uint8_t> mat(r * r * 2, 0);
        for (size_t row = 0; row < r; ++row) {
            uint8_t xp = static_cast<uint8_t>(k + avail_parity_idx[row]);
            for (size_t col = 0; col < r; ++col) {
                mat[row * (2 * r) + col] = inv(xp ^ static_cast<uint8_t>(missing_idx[col]));
            }
            mat[row * (2 * r) + (r + row)] = 1;
        }

        for (size_t col = 0; col < r; ++col) {
            size_t pivot = col;
            while (pivot < r && mat[pivot * (2 * r) + col] == 0) ++pivot;
            if (pivot == r) return false;
            if (pivot != col) {
                for (size_t j = 0; j < 2 * r; ++j) {
                    std::swap(mat[col * (2 * r) + j], mat[pivot * (2 * r) + j]);
                }
            }
            uint8_t diag_inv = inv(mat[col * (2 * r) + col]);
            for (size_t j = 0; j < 2 * r; ++j) {
                mat[col * (2 * r) + j] = mul(mat[col * (2 * r) + j], diag_inv);
            }
            for (size_t row = 0; row < r; ++row) {
                if (row != col) {
                    uint8_t factor = mat[row * (2 * r) + col];
                    if (factor != 0) {
                        for (size_t j = 0; j < 2 * r; ++j) {
                            mat[row * (2 * r) + j] ^= mul(factor, mat[col * (2 * r) + j]);
                        }
                    }
                }
            }
        }

        for (size_t row = 0; row < r; ++row) {
            uint8_t* dst = shards[missing_idx[row]];
            std::memset(dst, 0, shard_bytes);
            for (size_t j = 0; j < r; ++j) {
                uint8_t coeff = mat[row * (2 * r) + (r + j)];
                mul_add_region(dst, syndromes[j].data(), coeff, shard_bytes);
            }
        }
        return true;
    }

private:
    std::array<uint8_t, 512> exp_{};
    std::array<uint8_t, 256> log_{};
    alignas(32) uint8_t mul_lo_[256][16]{};
    alignas(32) uint8_t mul_hi_[256][16]{};

    GF256RS() {
        uint16_t x = 1;
        for (int i = 0; i < 255; ++i) {
            exp_[i] = static_cast<uint8_t>(x);
            exp_[i + 255] = static_cast<uint8_t>(x);
            log_[x] = static_cast<uint8_t>(i);
            x <<= 1;
            if (x & 0x100) x ^= 0x11D;
        }
        log_[0] = 0;
        exp_[510] = exp_[0];
        exp_[511] = exp_[1];

        for (int c = 0; c < 256; ++c) {
            for (int nib = 0; nib < 16; ++nib) {
                mul_lo_[c][nib] = raw_mul(static_cast<uint8_t>(c), static_cast<uint8_t>(nib));
                mul_hi_[c][nib] = raw_mul(static_cast<uint8_t>(c), static_cast<uint8_t>(nib << 4));
            }
        }
    }

    uint8_t raw_mul(uint8_t a, uint8_t b) const {
        if (a == 0 || b == 0) return 0;
        return exp_[static_cast<size_t>(log_[a]) + static_cast<size_t>(log_[b])];
    }

    uint8_t mul(uint8_t a, uint8_t b) const { return raw_mul(a, b); }
    uint8_t inv(uint8_t a) const { assert(a != 0); return exp_[255 - log_[a]]; }

    void mul_add_region(uint8_t* dst, const uint8_t* src, uint8_t coeff, size_t len) const {
        if (coeff == 0) return;
        size_t i = 0;
        if (coeff == 1) {
#if defined(__AVX2__)
            for (; i + 32 <= len; i += 32) {
                __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + i));
                __m256i s = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), _mm256_xor_si256(d, s));
            }
#elif defined(__ARM_NEON) || defined(__aarch64__)
            for (; i + 16 <= len; i += 16) {
                uint8x16_t d = vld1q_u8(dst + i);
                uint8x16_t s = vld1q_u8(src + i);
                vst1q_u8(dst + i, veorq_u8(d, s));
            }
#endif
            for (; i < len; ++i) dst[i] ^= src[i];
            return;
        }

#if defined(__AVX2__)
        __m256i tbl_lo = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(mul_lo_[coeff])));
        __m256i tbl_hi = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(mul_hi_[coeff])));
        __m256i mask_0f = _mm256_set1_epi8(0x0F);
        for (; i + 32 <= len; i += 32) {
            __m256i s = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
            __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + i));
            __m256i lo = _mm256_and_si256(s, mask_0f);
            __m256i hi = _mm256_and_si256(_mm256_srli_epi16(s, 4), mask_0f);
            __m256i prod = _mm256_xor_si256(_mm256_shuffle_epi8(tbl_lo, lo), _mm256_shuffle_epi8(tbl_hi, hi));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), _mm256_xor_si256(d, prod));
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        uint8x16_t tbl_lo = vld1q_u8(mul_lo_[coeff]);
        uint8x16_t tbl_hi = vld1q_u8(mul_hi_[coeff]);
        uint8x16_t mask_0f = vdupq_n_u8(0x0F);
        for (; i + 16 <= len; i += 16) {
            uint8x16_t s = vld1q_u8(src + i);
            uint8x16_t d = vld1q_u8(dst + i);
            uint8x16_t lo = vandq_u8(s, mask_0f);
            uint8x16_t hi = vshrq_n_u8(s, 4);
            uint8x16_t prod = veorq_u8(vqtbl1q_u8(tbl_lo, lo), vqtbl1q_u8(tbl_hi, hi));
            vst1q_u8(dst + i, veorq_u8(d, prod));
        }
#endif
        for (; i < len; ++i) {
            uint8_t v = src[i];
            dst[i] ^= mul_lo_[coeff][v & 0x0F] ^ mul_hi_[coeff][v >> 4];
        }
    }
};

} // namespace oss
