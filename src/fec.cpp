#include "fec.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>

namespace sac {

// ============================================================================
// CRCs
// ============================================================================
uint8_t crc8(const uint8_t* data, size_t len) {
    // CRC-8/SMBUS polynomial 0x07
    uint8_t crc = 0x00;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x80) ? static_cast<uint8_t>((crc << 1) ^ 0x07)
                               : static_cast<uint8_t>(crc << 1);
        }
    }
    return crc;
}

uint16_t crc16_ccitt(const uint8_t* data, size_t len) {
    // CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                                 : static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

// ============================================================================
// Extended Binary Golay (24, 12) Code
// Cyclic Golay(23,12) generator polynomial: g(x) = x^11 + x^9 + x^7 + x^6 + x^5 + x + 1 (0xAE3)
// Extended with 1 overall even parity bit => d_min = 8.
// ============================================================================
namespace {
std::array<uint32_t, 4096> g_golay_table{};
std::once_flag g_golay_once;

uint32_t compute_golay24(uint16_t data12) {
    uint32_t d = static_cast<uint32_t>(data12 & 0x0FFF);
    uint32_t rem = d << 11;
    constexpr uint32_t poly = 0xAE3u; // degree 11
    for (int bit = 22; bit >= 11; --bit) {
        if (rem & (1u << bit)) {
            rem ^= (poly << (bit - 11));
        }
    }
    uint32_t code23 = (d << 11) | (rem & 0x7FFu);
    uint32_t parity = static_cast<uint32_t>(__builtin_popcount(code23) & 1);
    return (code23 << 1) | parity;
}
} // namespace

void Golay24::init() {
    std::call_once(g_golay_once, []() {
        for (uint16_t i = 0; i < 4096; ++i) {
            g_golay_table[i] = compute_golay24(i);
        }
    });
}

uint32_t Golay24::encode(uint16_t data12) {
    init();
    return g_golay_table[data12 & 0x0FFF];
}

uint16_t Golay24::decode_soft(const float* llr24, float* out_metric) {
    init();
    // Exact Maximum-Likelihood soft-decision decoder across all 4096 codewords.
    // Bit i of codeword is (code >> (23 - i)) & 1, matching MSB-first serialization.
    // Precompute byte-wise partial dot products for blazing speed (3 tables of 256 floats).
    float t0[256], t1[256], t2[256];
    for (int v = 0; v < 256; ++v) {
        float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f;
        for (int b = 0; b < 8; ++b) {
            float sign = ((v >> (7 - b)) & 1) ? 1.0f : -1.0f;
            s0 += sign * llr24[b];
            s1 += sign * llr24[8 + b];
            s2 += sign * llr24[16 + b];
        }
        t0[v] = s0;
        t1[v] = s1;
        t2[v] = s2;
    }

    float best_score = -std::numeric_limits<float>::infinity();
    uint16_t best_word = 0;
    for (uint16_t i = 0; i < 4096; ++i) {
        uint32_t c = g_golay_table[i];
        float score = t0[(c >> 16) & 0xFF] + t1[(c >> 8) & 0xFF] + t2[c & 0xFF];
        if (score > best_score) {
            best_score = score;
            best_word = i;
        }
    }
    if (out_metric) *out_metric = best_score;
    return best_word;
}

uint16_t Golay24::decode_hard(uint32_t code24) {
    float llr[24];
    for (int i = 0; i < 24; ++i) {
        llr[i] = ((code24 >> (23 - i)) & 1u) ? 1.0f : -1.0f;
    }
    return decode_soft(llr, nullptr);
}

// ============================================================================
// Reed-Solomon over GF(2^8)
// ============================================================================
namespace {
std::array<uint8_t, 512> g_gf_exp{};
std::array<uint8_t, 256> g_gf_log{};
std::once_flag g_rs_once;

inline uint8_t gf_mul(uint8_t a, uint8_t b) {
    if (a == 0 || b == 0) return 0;
    return g_gf_exp[static_cast<int>(g_gf_log[a]) + static_cast<int>(g_gf_log[b])];
}

inline uint8_t gf_div(uint8_t a, uint8_t b) {
    if (a == 0) return 0;
    int diff = static_cast<int>(g_gf_log[a]) - static_cast<int>(g_gf_log[b]);
    if (diff < 0) diff += 255;
    return g_gf_exp[diff];
}

inline uint8_t gf_inv(uint8_t a) {
    return g_gf_exp[255 - g_gf_log[a]];
}

// Generator polynomial g(x) = prod_{i=0}^{P-1} (x - alpha^i)
// Stored high-degree first: gen[0] = 1 (coeff of x^P), gen[P] = constant term.
std::vector<uint8_t> rs_generator_poly(size_t parity_len) {
    std::vector<uint8_t> g = {1};
    for (size_t i = 0; i < parity_len; ++i) {
        uint8_t root = g_gf_exp[i];
        std::vector<uint8_t> next(g.size() + 1, 0);
        for (size_t j = 0; j < g.size(); ++j) {
            next[j] ^= g[j];
            next[j + 1] ^= gf_mul(g[j], root);
        }
        g.swap(next);
    }
    return g;
}
} // namespace

void ReedSolomon::init() {
    std::call_once(g_rs_once, []() {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            g_gf_exp[i] = static_cast<uint8_t>(x);
            g_gf_log[x] = static_cast<uint8_t>(i);
            x <<= 1;
            if (x & 0x100) {
                x ^= 0x11D;
            }
        }
        for (int i = 255; i < 512; ++i) {
            g_gf_exp[i] = g_gf_exp[i - 255];
        }
        g_gf_log[0] = 0;
    });
}

std::vector<uint8_t> ReedSolomon::encode(const std::vector<uint8_t>& data, size_t parity_len) {
    init();
    if (parity_len == 0) return data;
    auto gen = rs_generator_poly(parity_len);
    std::vector<uint8_t> parity(parity_len, 0);

    for (uint8_t byte : data) {
        uint8_t fb = byte ^ parity[0];
        for (size_t j = 0; j + 1 < parity_len; ++j) {
            parity[j] = parity[j + 1] ^ gf_mul(gen[j + 1], fb);
        }
        parity[parity_len - 1] = gf_mul(gen[parity_len], fb);
    }

    std::vector<uint8_t> out;
    out.reserve(data.size() + parity_len);
    out.insert(out.end(), data.begin(), data.end());
    out.insert(out.end(), parity.begin(), parity.end());
    return out;
}

bool ReedSolomon::decode(std::vector<uint8_t>& cw, size_t parity_len, int& corrected_bytes) {
    init();
    corrected_bytes = 0;
    const size_t n = cw.size();
    if (parity_len == 0) return true;
    if (n <= parity_len || n > 255) return false;

    // 1. Syndromes S[j] = C(alpha^j) for j = 0..parity_len-1
    std::vector<uint8_t> S(parity_len, 0);
    bool any_nonzero = false;
    for (size_t j = 0; j < parity_len; ++j) {
        uint8_t alpha_j = g_gf_exp[j];
        uint8_t val = 0;
        for (size_t i = 0; i < n; ++i) {
            val = gf_mul(val, alpha_j) ^ cw[i];
        }
        S[j] = val;
        if (val != 0) any_nonzero = true;
    }
    if (!any_nonzero) return true; // Clean codeword!

    // 2. Berlekamp-Massey algorithm -> Error locator Lambda(x) = 1 + L1*x + ...
    std::vector<uint8_t> C(parity_len + 1, 0);
    std::vector<uint8_t> B(parity_len + 1, 0);
    C[0] = 1;
    B[0] = 1;
    size_t L = 0;
    size_t m = 1;
    uint8_t b = 1;

    for (size_t step = 0; step < parity_len; ++step) {
        uint8_t d = S[step];
        for (size_t i = 1; i <= L; ++i) {
            d ^= gf_mul(C[i], S[step - i]);
        }
        if (d == 0) {
            ++m;
        } else {
            std::vector<uint8_t> T = C;
            uint8_t coef = gf_div(d, b);
            for (size_t i = 0; i + m <= parity_len; ++i) {
                C[i + m] ^= gf_mul(coef, B[i]);
            }
            if (2 * L <= step) {
                L = step + 1 - L;
                B.swap(T);
                b = d;
                m = 1;
            } else {
                ++m;
            }
        }
    }

    if (L == 0 || L > parity_len / 2) {
        return false; // Uncorrectable
    }

    // 3. Chien search for roots X_k^{-1} = alpha^{-p} where p = n - 1 - idx
    std::vector<size_t> err_idx;
    std::vector<uint8_t> err_x;
    std::vector<uint8_t> err_xinv;
    err_idx.reserve(L);
    err_x.reserve(L);
    err_xinv.reserve(L);

    for (size_t idx = 0; idx < n; ++idx) {
        size_t p = n - 1 - idx;
        uint8_t x_inv = g_gf_exp[(255 - p) % 255];
        // Evaluate Lambda(x_inv) = sum_{i=0}^{L} C[i] * x_inv^i
        uint8_t sum = C[0];
        uint8_t xpow = 1;
        for (size_t i = 1; i <= L; ++i) {
            xpow = gf_mul(xpow, x_inv);
            sum ^= gf_mul(C[i], xpow);
        }
        if (sum == 0) {
            err_idx.push_back(idx);
            err_x.push_back(g_gf_exp[p]);
            err_xinv.push_back(x_inv);
        }
    }

    if (err_idx.size() != L) {
        return false; // Not all roots lie within codeword length
    }

    // 4. Error evaluator polynomial Omega(x) = S(x) * Lambda(x) mod x^{parity_len}
    std::vector<uint8_t> omega(parity_len, 0);
    for (size_t i = 0; i < parity_len; ++i) {
        uint8_t acc = 0;
        for (size_t j = 0; j <= L && j <= i; ++j) {
            acc ^= gf_mul(C[j], S[i - j]);
        }
        omega[i] = acc;
    }

    // 5. Forney formula: e_k = X_k * Omega(X_k^{-1}) / Lambda'(X_k^{-1})
    std::vector<uint8_t> candidate = cw;
    for (size_t k = 0; k < L; ++k) {
        uint8_t x_inv = err_xinv[k];
        // Evaluate Omega(x_inv)
        uint8_t num = 0;
        uint8_t xpow = 1;
        for (size_t i = 0; i < parity_len; ++i) {
            num ^= gf_mul(omega[i], xpow);
            xpow = gf_mul(xpow, x_inv);
        }
        // Formal derivative Lambda'(x_inv) in char 2: sum_{odd i} C[i] * x_inv^{i-1}
        uint8_t den = 0;
        uint8_t xpow2 = 1;
        uint8_t x_inv2 = gf_mul(x_inv, x_inv);
        for (size_t i = 1; i <= L; i += 2) {
            den ^= gf_mul(C[i], xpow2);
            xpow2 = gf_mul(xpow2, x_inv2);
        }
        if (den == 0) return false;
        uint8_t err_val = gf_div(gf_mul(err_x[k], num), den);
        candidate[err_idx[k]] ^= err_val;
    }

    // 6. Re-verify all syndromes == 0 on corrected codeword
    for (size_t j = 0; j < parity_len; ++j) {
        uint8_t alpha_j = g_gf_exp[j];
        uint8_t val = 0;
        for (size_t i = 0; i < n; ++i) {
            val = gf_mul(val, alpha_j) ^ candidate[i];
        }
        if (val != 0) return false;
    }

    cw.swap(candidate);
    corrected_bytes = static_cast<int>(L);
    return true;
}

// ============================================================================
// Convolutional Code K=7 (64 states) + Soft-Decision Viterbi
// G0 = 0171 (0x79), G1 = 0133 (0x5B)
// ============================================================================
namespace {
constexpr uint8_t CONV_G0 = 0x79; // 1111001
constexpr uint8_t CONV_G1 = 0x5B; // 1011011
constexpr int CONV_STATES = 64;

inline uint8_t parity7(uint8_t x) {
    return static_cast<uint8_t>(__builtin_popcount(x & 0x7F) & 1);
}
} // namespace

size_t ConvCodeK7::coded_bit_count(size_t byte_len, bool punctured_2_3) {
    size_t info_bits = byte_len * 8 + 6; // +6 zero tail flush bits
    if (!punctured_2_3) {
        return info_bits * 2;
    }
    // Rate 2/3 puncture pattern per 2 info bits: keep (c0, c1) of bit 0, keep (c0) of bit 1 => 3 bits per pair
    size_t pairs = info_bits / 2;
    size_t rem = info_bits % 2;
    return pairs * 3 + rem * 2;
}

std::vector<uint8_t> ConvCodeK7::encode(const std::vector<uint8_t>& bytes, bool punctured_2_3) {
    const size_t info_bits = bytes.size() * 8 + 6;
    std::vector<uint8_t> out;
    out.reserve(coded_bit_count(bytes.size(), punctured_2_3));

    uint8_t state = 0; // holds previous 6 bits in bits [5..0]
    for (size_t i = 0; i < info_bits; ++i) {
        uint8_t bit = 0;
        if (i < bytes.size() * 8) {
            bit = (bytes[i / 8] >> (7 - (i % 8))) & 1u;
        }
        uint8_t reg = static_cast<uint8_t>(((state << 1) | bit) & 0x7F);
        uint8_t c0 = parity7(reg & CONV_G0);
        uint8_t c1 = parity7(reg & CONV_G1);
        state = reg & 0x3F;

        out.push_back(c0);
        if (!punctured_2_3 || (i % 2 == 0)) {
            out.push_back(c1);
        }
    }
    return out;
}

std::vector<uint8_t> ConvCodeK7::decode_soft(const std::vector<float>& llrs,
                                             size_t expected_byte_len,
                                             bool punctured_2_3) {
    const size_t info_bits = expected_byte_len * 8 + 6;
    const size_t expected_coded = coded_bit_count(expected_byte_len, punctured_2_3);
    if (llrs.size() < expected_coded) {
        return std::vector<uint8_t>(expected_byte_len, 0);
    }

    // Depuncture into (llr0, llr1) pairs (0.0f for punctured erasures)
    std::vector<float> r0(info_bits, 0.0f);
    std::vector<float> r1(info_bits, 0.0f);
    size_t pos = 0;
    for (size_t i = 0; i < info_bits; ++i) {
        r0[i] = llrs[pos++];
        if (!punctured_2_3 || (i % 2 == 0)) {
            r1[i] = llrs[pos++];
        } else {
            r1[i] = 0.0f;
        }
    }

    // Precompute transition outputs for each (prev_state, input_bit)
    uint8_t out_c0[CONV_STATES][2];
    uint8_t out_c1[CONV_STATES][2];
    for (int s = 0; s < CONV_STATES; ++s) {
        for (int b = 0; b < 2; ++b) {
            uint8_t reg = static_cast<uint8_t>(((s << 1) | b) & 0x7F);
            out_c0[s][b] = parity7(reg & CONV_G0);
            out_c1[s][b] = parity7(reg & CONV_G1);
        }
    }

    constexpr float NEG_INF = -1e30f;
    std::array<float, CONV_STATES> pm_cur;
    std::array<float, CONV_STATES> pm_nxt;
    pm_cur.fill(NEG_INF);
    pm_cur[0] = 0.0f;

    // Traceback table: predecessor state (bits 0..5) and input bit (bit 6)
    std::vector<uint8_t> traceback(info_bits * CONV_STATES, 0);

    for (size_t t = 0; t < info_bits; ++t) {
        pm_nxt.fill(NEG_INF);
        const float l0 = r0[t];
        const float l1 = r1[t];
        // For the 6 tail flush bits, only input bit 0 is valid!
        const int max_b = (t >= expected_byte_len * 8) ? 1 : 2;

        for (int s = 0; s < CONV_STATES; ++s) {
            if (pm_cur[s] <= NEG_INF * 0.5f) continue;
            for (int b = 0; b < max_b; ++b) {
                int ns = ((s << 1) | b) & 0x3F;
                float bm = (out_c0[s][b] ? l0 : -l0) + (out_c1[s][b] ? l1 : -l1);
                float cand = pm_cur[s] + bm;
                if (cand > pm_nxt[ns]) {
                    pm_nxt[ns] = cand;
                    traceback[t * CONV_STATES + ns] = static_cast<uint8_t>((b << 6) | s);
                }
            }
        }
        pm_cur = pm_nxt;
    }

    // Traceback from zero-terminated final state 0
    std::vector<uint8_t> decoded_bits(info_bits, 0);
    int state = 0;
    for (size_t t = info_bits; t-- > 0;) {
        uint8_t entry = traceback[t * CONV_STATES + state];
        decoded_bits[t] = (entry >> 6) & 1u;
        state = entry & 0x3F;
    }

    std::vector<uint8_t> out(expected_byte_len, 0);
    for (size_t i = 0; i < expected_byte_len * 8; ++i) {
        if (decoded_bits[i]) {
            out[i / 8] |= static_cast<uint8_t>(1u << (7 - (i % 8)));
        }
    }
    return out;
}

// ============================================================================
// Block Interleaver & Tone Hopping PRNG
// ============================================================================
namespace {
// Build deterministic permutation map for N bits using matrix interleaver
// with rows = max(8, ceil(sqrt(N))) so adjacent coded bits land far apart across symbols.
std::vector<size_t> build_interleave_map(size_t n) {
    if (n == 0) return {};
    size_t rows = static_cast<size_t>(std::ceil(std::sqrt(static_cast<double>(n))));
    if (rows < 8) rows = std::min<size_t>(8, n);
    size_t cols = (n + rows - 1) / rows;

    std::vector<size_t> map;
    map.reserve(n);
    for (size_t c = 0; c < cols; ++c) {
        for (size_t r = 0; r < rows; ++r) {
            size_t idx = r * cols + c;
            if (idx < n) {
                map.push_back(idx);
            }
        }
    }
    return map;
}
} // namespace

std::vector<uint8_t> interleave_bits(const std::vector<uint8_t>& bits) {
    auto map = build_interleave_map(bits.size());
    std::vector<uint8_t> out(bits.size());
    for (size_t i = 0; i < bits.size(); ++i) {
        out[i] = bits[map[i]];
    }
    return out;
}

std::vector<float> deinterleave_llrs(const std::vector<float>& llrs) {
    auto map = build_interleave_map(llrs.size());
    std::vector<float> out(llrs.size());
    for (size_t i = 0; i < llrs.size(); ++i) {
        out[map[i]] = llrs[i];
    }
    return out;
}

uint8_t prng_hop_nibble(size_t symbol_index) {
    // SplitMix-style deterministic hash so every symbol hops pseudorandomly across all 16 tones.
    uint64_t x = static_cast<uint64_t>(symbol_index) + 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    x = x ^ (x >> 31);
    return static_cast<uint8_t>(x & 0x0F);
}

} // namespace sac
