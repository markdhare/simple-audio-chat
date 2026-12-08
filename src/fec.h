#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace sac {

// ============================================================================
// CRCs
// ============================================================================
uint8_t crc8(const uint8_t* data, size_t len);
uint16_t crc16_ccitt(const uint8_t* data, size_t len);

// ============================================================================
// Extended Binary Golay (24, 12) Code — d_min = 8
// Encodes 12 info bits into 24 coded bits.
// Soft-decision Maximum Likelihood decoder over all 4096 codewords.
// ============================================================================
class Golay24 {
public:
    static void init();
    static uint32_t encode(uint16_t data12);
    // llr[0..23]: positive => bit 1 more likely, negative => bit 0 more likely.
    // Returns decoded 12-bit word; optionally outputs correlation confidence.
    static uint16_t decode_soft(const float* llr24, float* out_metric = nullptr);
    // Hard-decision decode helper.
    static uint16_t decode_hard(uint32_t code24);
};

// ============================================================================
// Reed-Solomon over GF(2^8), primitive polynomial 0x11D (x^8+x^4+x^3+x^2+1)
// Supports shortened RS(K + P, K) for any K + P <= 255 and even P in [2..64].
// Corrects up to P/2 arbitrary byte errors per codeword.
// ============================================================================
class ReedSolomon {
public:
    static void init();

    // Systematic encode: appends `parity_len` parity bytes to `data`.
    static std::vector<uint8_t> encode(const std::vector<uint8_t>& data, size_t parity_len);

    // Systematic decode in-place on codeword of length K + parity_len.
    // Returns true if valid (with 0..parity_len/2 errors corrected); false if uncorrectable.
    // `corrected_bytes` is set to the number of repaired bytes.
    static bool decode(std::vector<uint8_t>& codeword, size_t parity_len, int& corrected_bytes);
};

// ============================================================================
// Rate-1/2 (and punctured Rate-2/3) Constraint-Length K=7 Convolutional Code
// Generator polynomials: G0 = 0171 (0x79), G1 = 0133 (0x5B), d_free = 10.
// Zero-terminated (6 flush bits) for optimal Viterbi traceback.
// ============================================================================
class ConvCodeK7 {
public:
    // Encode bytes to coded bits (each uint8_t is 0 or 1).
    // If punctured_2_3 is true, uses Rate-2/3 puncturing mask [1, 1, 1, 0].
    static std::vector<uint8_t> encode(const std::vector<uint8_t>& bytes, bool punctured_2_3);

    // Expected number of coded bits for a given payload byte length.
    static size_t coded_bit_count(size_t byte_len, bool punctured_2_3);

    // Soft-decision 64-state Viterbi decoder.
    // `llrs` length must equal coded_bit_count(expected_byte_len, punctured_2_3).
    // Positive LLR => bit 1, Negative LLR => bit 0.
    static std::vector<uint8_t> decode_soft(const std::vector<float>& llrs,
                                            size_t expected_byte_len,
                                            bool punctured_2_3);
};

// ============================================================================
// Bit-level Block Interleaver + Deterministic Scrambler
// ============================================================================
std::vector<uint8_t> interleave_bits(const std::vector<uint8_t>& bits);
std::vector<float> deinterleave_llrs(const std::vector<float>& llrs);

// Deterministic PRNG byte/nibble mask for scrambling & tone hopping
uint8_t prng_hop_nibble(size_t symbol_index);

// 4-bit Gray code conversions
inline uint8_t to_gray4(uint8_t v) { return static_cast<uint8_t>((v ^ (v >> 1)) & 0x0F); }
inline uint8_t from_gray4(uint8_t g) {
    g &= 0x0F;
    uint8_t v = g;
    v ^= (v >> 2);
    v ^= (v >> 1);
    return static_cast<uint8_t>(v & 0x0F);
}

} // namespace sac
