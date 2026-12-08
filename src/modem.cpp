#include "modem.h"
#include "fec.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace sac {

namespace {
constexpr double PI = 3.14159265358979323846;
constexpr double TWO_PI = 2.0 * PI;

// Smooth raised-cosine (Tukey) envelope in [0, 1]
inline float tukey_env(double t_sec, double total_sec, double ramp_sec) {
    if (t_sec < 0.0 || t_sec >= total_sec) return 0.0f;
    if (t_sec < ramp_sec) {
        return static_cast<float>(0.5 * (1.0 - std::cos(PI * t_sec / ramp_sec)));
    }
    double tail = total_sec - t_sec;
    if (tail < ramp_sec) {
        return static_cast<float>(0.5 * (1.0 - std::cos(PI * tail / ramp_sec)));
    }
    return 1.0f;
}

// Design a 2nd-order Butterworth biquad low-pass section
void design_biquad_lpf(double fs, double fc, double q,
                       double& b0, double& b1, double& b2, double& a1, double& a2) {
    double w0 = TWO_PI * fc / fs;
    double cw = std::cos(w0);
    double sw = std::sin(w0);
    double alpha = sw / (2.0 * q);
    double a0 = 1.0 + alpha;
    b0 = ((1.0 - cw) * 0.5) / a0;
    b1 = (1.0 - cw) / a0;
    b2 = ((1.0 - cw) * 0.5) / a0;
    a1 = (-2.0 * cw) / a0;
    a2 = (1.0 - alpha) / a0;
}

inline float lin_to_db(float power) {
    return 10.0f * std::log10(std::max(power, 1e-12f));
}
} // namespace

BandSpec get_band_spec(FrequencyBand band) {
    switch (band) {
        case FrequencyBand::HighUltrasonic:
            return {band, "High Ultrasonic (18.7-20.2 kHz)", 18700.0f, 19450.0f, 20200.0f};
        case FrequencyBand::CompatHigh:
            return {band, "Compat High (16.5-18.0 kHz)", 16500.0f, 17250.0f, 18000.0f};
        case FrequencyBand::AudibleTest:
            return {band, "Audible Test (2.0-3.5 kHz)", 2000.0f, 2750.0f, 3500.0f};
        case FrequencyBand::NearUltrasonic:
        default:
            return {FrequencyBand::NearUltrasonic, "Near-Ultrasonic (18.0-19.5 kHz)", 18000.0f, 18750.0f, 19500.0f};
    }
}

// ============================================================================
// Downconverter (Real Fs -> 4000 Hz Complex Baseband)
// ============================================================================
void AcousticModem::Downconverter::configure(int sr, double fc) {
    if (sr <= 0) sr = 48000;
    if (sr == last_sr && std::abs(fc - last_fc) < 0.01) return;
    last_sr = sr;
    last_fc = fc;

    // 4th-order Butterworth LPF at 1050 Hz (two cascaded biquads with Q1=0.5412, Q2=1.3066)
    double cutoff = std::min(1050.0, sr * 0.42);
    design_biquad_lpf(sr, cutoff, 0.54119610, lpf_i1.b0, lpf_i1.b1, lpf_i1.b2, lpf_i1.a1, lpf_i1.a2);
    design_biquad_lpf(sr, cutoff, 1.30656296, lpf_i2.b0, lpf_i2.b1, lpf_i2.b2, lpf_i2.a1, lpf_i2.a2);
    lpf_q1 = lpf_i1;
    lpf_q2 = lpf_i2;
    reset();
}

void AcousticModem::Downconverter::reset() {
    phase = 0.0;
    frac_acc = 0.0;
    prev_filtered = {0.0f, 0.0f};
    lpf_i1.reset();
    lpf_i2.reset();
    lpf_q1.reset();
    lpf_q2.reset();
}

void AcousticModem::Downconverter::process(const float* in, size_t count, int sr, double fc,
                                           std::vector<cfloat>& out_bb) {
    configure(sr, fc);
    out_bb.clear();
    if (count == 0) return;

    const double dphase = TWO_PI * fc / static_cast<double>(sr);
    const double step_in_per_bb = static_cast<double>(sr) / static_cast<double>(BASEBAND_SR);
    out_bb.reserve(static_cast<size_t>(count / step_in_per_bb) + 4);

    for (size_t n = 0; n < count; ++n) {
        double x = static_cast<double>(in[n]);
        // Mix by 2 * e^{-j * phase} so unit-amplitude passband cosine maps to unit-amplitude baseband
        double mix_i = 2.0 * x * std::cos(phase);
        double mix_q = -2.0 * x * std::sin(phase);

        phase += dphase;
        if (phase >= TWO_PI) phase -= TWO_PI;

        double fi = lpf_i2.process(lpf_i1.process(mix_i));
        double fq = lpf_q2.process(lpf_q1.process(mix_q));
        cfloat cur(static_cast<float>(fi), static_cast<float>(fq));

        // Emit interpolated baseband sample whenever frac_acc crosses threshold
        while (frac_acc < 1.0) {
            float alpha = static_cast<float>(frac_acc);
            cfloat interp = prev_filtered * (1.0f - alpha) + cur * alpha;
            out_bb.push_back(interp);
            frac_acc += step_in_per_bb;
        }
        frac_acc -= 1.0;
        prev_filtered = cur;
    }
}

// ============================================================================
// AcousticModem Implementation
// ============================================================================
AcousticModem::AcousticModem(const ModemConfig& cfg) : cfg_(cfg) {
    Golay24::init();
    ReedSolomon::init();
    init_chirp_templates();
    reset_rx();
}

void AcousticModem::set_config(const ModemConfig& cfg) {
    bool band_changed = (cfg.band != cfg_.band);
    cfg_ = cfg;
    if (band_changed) {
        reset_rx();
    }
}

void AcousticModem::reset_rx() {
    rx_ddc_.reset();
    tx_ddc_.reset();
    bb_ring_.fill({0.0f, 0.0f});
    bb_echo_pwr_.fill(0.0f);
    bb_write_idx_ = 0;
    aec_tx_ring_.fill({0.0f, 0.0f});
    aec_tx_write_ = 0;
    aec_w_.fill({0.0f, 0.0f});
    aec_delay_locked_ = false;
    aec_adapt_count_ = 0;
    aec_delay_search_cooldown_ = 0;
    up_peaks_.clear();
    last_lock_idx_ = 0;
    last_busy_idx_ = 0;
    rx_ = ActiveRx{};
    telemetry_.rx_state = RxState::Idle;
    telemetry_.rx_progress = 0.0f;
    telemetry_.tone_levels.fill(0.0f);
    telemetry_.channel_busy = false;
    noise_floor_lin_ = 1e-7f;
    last_spec_idx_ = 0;
}

void AcousticModem::init_chirp_templates() {
    // 120 ms chirp spanning -750 Hz to +750 Hz at 4000 Hz baseband
    chirp_up_conj_.resize(CHIRP_LEN);
    chirp_down_conj_.resize(CHIRP_LEN);

    const double T = static_cast<double>(CHIRP_LEN) / BASEBAND_SR; // 0.12 s
    const double B = 1500.0;
    const double mu = B / T; // 12500 Hz/s
    const double ramp = 0.005;

    double energy_u = 0.0;
    double energy_d = 0.0;

    for (size_t m = 0; m < CHIRP_LEN; ++m) {
        double t = static_cast<double>(m) / BASEBAND_SR;
        float w = tukey_env(t, T, ramp);

        double phi_u = TWO_PI * (-0.5 * B * t + 0.5 * mu * t * t);
        double phi_d = TWO_PI * ( 0.5 * B * t - 0.5 * mu * t * t);

        // Store complex conjugate for matched-filter correlation
        cfloat u(w * static_cast<float>(std::cos(phi_u)),
                 -w * static_cast<float>(std::sin(phi_u)));
        cfloat d(w * static_cast<float>(std::cos(phi_d)),
                 -w * static_cast<float>(std::sin(phi_d)));
        chirp_up_conj_[m] = u;
        chirp_down_conj_[m] = d;
        energy_u += std::norm(u);
        energy_d += std::norm(d);
    }

    float inv_u = static_cast<float>(1.0 / std::sqrt(energy_u));
    float inv_d = static_cast<float>(1.0 / std::sqrt(energy_d));
    for (size_t m = 0; m < CHIRP_LEN; ++m) {
        chirp_up_conj_[m] *= inv_u;
        chirp_down_conj_[m] *= inv_d;
    }
}

float AcousticModem::estimate_duration_sec(size_t frame_bytes, FecProfile profile) {
    FecParams fp = get_fec_params(profile);
    size_t rs_bytes = frame_bytes + fp.rs_parity;
    size_t coded_bits = ConvCodeK7::coded_bit_count(rs_bytes, fp.punctured_2_3);
    size_t payload_syms = (coded_bits + 3) / 4;
    float sym_sec = fp.long_symbols ? 0.040f : 0.020f;
    return 0.280f + (12 + payload_syms) * sym_sec + 0.030f;
}

// ============================================================================
// Modulator (TX)
// ============================================================================
std::vector<float> AcousticModem::modulate(const ChatPacket& pkt,
                                           int sample_rate,
                                           FecProfile profile,
                                           float gain) const {
    if (sample_rate <= 0) sample_rate = 48000;
    gain = std::clamp(gain, 0.01f, 0.98f);

    BandSpec band = get_band_spec(cfg_.band);
    FecParams fp = get_fec_params(profile);

    // 1. Serialize application frame (already includes CRC-16)
    std::vector<uint8_t> frame = serialize_packet(pkt);
    if (frame.size() < MIN_FRAME_BYTES || frame.size() > MAX_FRAME_BYTES) {
        return {};
    }

    // 2. Build 3-byte PHY Header -> 2x Golay(24,12) = 48 coded bits -> 12 symbols
    uint8_t hdr[3];
    hdr[0] = static_cast<uint8_t>(frame.size());
    hdr[1] = static_cast<uint8_t>(((PROTOCOL_VERSION & 0x0F) << 4) |
                                  ((static_cast<uint8_t>(profile) & 0x03) << 2));
    hdr[2] = crc8(hdr, 2);

    uint16_t w0 = static_cast<uint16_t>((static_cast<uint16_t>(hdr[0]) << 4) | (hdr[1] >> 4));
    uint16_t w1 = static_cast<uint16_t>((static_cast<uint16_t>(hdr[1] & 0x0F) << 8) | hdr[2]);
    uint32_t g0 = Golay24::encode(w0);
    uint32_t g1 = Golay24::encode(w1);

    uint8_t hdr_raw48[48];
    for (int i = 0; i < 24; ++i) {
        hdr_raw48[i]      = static_cast<uint8_t>((g0 >> (23 - i)) & 1u);
        hdr_raw48[24 + i] = static_cast<uint8_t>((g1 >> (23 - i)) & 1u);
    }

    // Interleave header 48 bits across 12 symbols (4 rows x 12 cols)
    std::vector<uint8_t> all_tones;
    all_tones.reserve(512);
    for (size_t s = 0; s < 12; ++s) {
        uint8_t nibble = 0;
        for (int b = 0; b < 4; ++b) {
            nibble = static_cast<uint8_t>((nibble << 1) | hdr_raw48[b * 12 + s]);
        }
        uint8_t tone = static_cast<uint8_t>((to_gray4(nibble) + prng_hop_nibble(s)) & 0x0F);
        all_tones.push_back(tone);
    }

    // 3. Outer FEC: Reed-Solomon over GF(2^8)
    std::vector<uint8_t> rs_block = ReedSolomon::encode(frame, fp.rs_parity);

    // 4. Inner FEC: K=7 Convolutional Code
    std::vector<uint8_t> conv_bits = ConvCodeK7::encode(rs_block, fp.punctured_2_3);

    // Pad to multiple of 4 bits for 16-FSK symbols
    while (conv_bits.size() % 4 != 0) {
        conv_bits.push_back(0);
    }

    // 5. Bit-level Block Interleaver
    std::vector<uint8_t> interleaved = interleave_bits(conv_bits);

    // 6. Map 4-bit nibbles -> Gray code -> hopped 16-FSK tone indices
    size_t payload_syms = interleaved.size() / 4;
    for (size_t p = 0; p < payload_syms; ++p) {
        uint8_t nibble = static_cast<uint8_t>((interleaved[p * 4 + 0] << 3) |
                                              (interleaved[p * 4 + 1] << 2) |
                                              (interleaved[p * 4 + 2] << 1) |
                                              (interleaved[p * 4 + 3]));
        uint8_t tone = static_cast<uint8_t>((to_gray4(nibble) + prng_hop_nibble(12 + p)) & 0x0F);
        all_tones.push_back(tone);
    }

    // 7. Synthesize audio waveform at `sample_rate`
    const double fs = static_cast<double>(sample_rate);
    const double chirp_sec = 0.120;
    const double gap_sec = 0.020;
    const double sym_sec = fp.long_symbols ? 0.040 : 0.020;
    const double sym_ramp = fp.long_symbols ? 0.006 : 0.004;
    const double tail_sec = 0.030;

    const size_t n_chirp = static_cast<size_t>(std::llround(chirp_sec * fs));
    const size_t n_gap = static_cast<size_t>(std::llround(gap_sec * fs));
    const size_t n_sym = static_cast<size_t>(std::llround(sym_sec * fs));
    const size_t n_tail = static_cast<size_t>(std::llround(tail_sec * fs));

    std::vector<float> audio;
    audio.reserve(2 * n_chirp + 2 * n_gap + all_tones.size() * n_sym + n_tail);

    auto append_chirp = [&](bool up) {
        const double B = 1500.0;
        const double mu = B / chirp_sec;
        const double fc = static_cast<double>(band.f_center_hz);
        for (size_t i = 0; i < n_chirp; ++i) {
            double t = static_cast<double>(i) / fs;
            float w = tukey_env(t, chirp_sec, 0.005);
            double phi = up ? TWO_PI * ((fc - 0.5 * B) * t + 0.5 * mu * t * t)
                            : TWO_PI * ((fc + 0.5 * B) * t - 0.5 * mu * t * t);
            audio.push_back(gain * w * static_cast<float>(std::cos(phi)));
        }
    };

    // Chirp 1: always Up-Chirp
    append_chirp(true);
    audio.insert(audio.end(), n_gap, 0.0f);

    // Chirp 2: Down-Chirp for standard 20ms symbols, Up-Chirp for UltraRobust 40ms symbols
    append_chirp(fp.long_symbols);
    audio.insert(audio.end(), n_gap, 0.0f);

    // Synthesize every 16-FSK symbol with smooth raised-cosine envelope (zero audible clicks)
    for (uint8_t tone : all_tones) {
        double freq = static_cast<double>(band.f_start_hz) + static_cast<double>(tone) * TONE_SPACING_HZ;
        for (size_t i = 0; i < n_sym; ++i) {
            double t = static_cast<double>(i) / fs;
            float w = tukey_env(t, sym_sec, sym_ramp);
            audio.push_back(gain * w * static_cast<float>(std::cos(TWO_PI * freq * t)));
        }
    }

    audio.insert(audio.end(), n_tail, 0.0f);
    return audio;
}

// ============================================================================
// Full-Duplex TX Reference Feed & Adaptive Baseband NLMS Echo Canceller
// ============================================================================
void AcousticModem::feed_tx_reference(const float* samples, size_t count, int tx_sample_rate) {
    if (!samples || count == 0) return;
    BandSpec band = get_band_spec(cfg_.band);
    std::vector<cfloat> tx_bb;
    tx_ddc_.process(samples, count, tx_sample_rate, band.f_center_hz, tx_bb);

    for (const auto& s : tx_bb) {
        aec_tx_ring_[aec_tx_write_ & (AEC_TX_HIST - 1)] = s;
        ++aec_tx_write_;
    }
}

AcousticModem::cfloat AcousticModem::apply_aec(cfloat rx_z, size_t remaining_in_chunk) {
    if (!cfg_.aec_enabled || aec_tx_write_ < AEC_TAPS + remaining_in_chunk + 32) {
        return rx_z;
    }

    uint64_t tx_now = aec_tx_write_ - remaining_in_chunk;

    // Check if TX has recent non-zero energy in the last ~350 ms (1400 bb samples)
    float recent_tx_pwr = 0.0f;
    size_t check_len = std::min<uint64_t>(tx_now, 1400);
    for (size_t i = 0; i < check_len; i += 8) {
        recent_tx_pwr += std::norm(aec_tx_ring_[(tx_now - 1 - i) & (AEC_TX_HIST - 1)]);
    }
    if (recent_tx_pwr < 1e-6f) {
        // TX is silent: freeze adaptation, pass RX untouched!
        aec_delay_locked_ = false;
        return rx_z;
    }

    // Estimate acoustic round-trip delay once per TX burst using cross-correlation
    if (!aec_delay_locked_ && aec_delay_search_cooldown_ <= 0 && bb_write_idx_ >= 128) {
        // Coarse search lags from 0 (0ms) to 800 (200ms) in steps of 4 samples over 64-sample window
        int best_lag = aec_delay_;
        float best_corr = 0.0f;
        for (int lag = 0; lag <= 800; lag += 4) {
            if (static_cast<uint64_t>(lag + 64) >= tx_now) break;
            cfloat acc(0.0f, 0.0f);
            float p_rx = 1e-9f, p_tx = 1e-9f;
            for (int k = 0; k < 64; k += 2) {
                cfloat r = bb_ring_[(bb_write_idx_ - 1 - k) & BB_RING_MASK];
                cfloat x = aec_tx_ring_[(tx_now - 1 - lag - k) & (AEC_TX_HIST - 1)];
                acc += r * std::conj(x);
                p_rx += std::norm(r);
                p_tx += std::norm(x);
            }
            float norm_c = std::abs(acc) / std::sqrt(p_rx * p_tx);
            if (norm_c > best_corr) {
                best_corr = norm_c;
                best_lag = lag;
            }
        }
        // Refine to 1-sample accuracy around best_lag and compute exact one-shot complex gain
        if (best_corr > 0.30f) {
            int fine_lag = best_lag;
            cfloat fine_gain(0.0f, 0.0f);
            float fine_corr = 0.0f;
            for (int lag = std::max(0, best_lag - 4); lag <= best_lag + 4; ++lag) {
                if (static_cast<uint64_t>(lag + 64) >= tx_now) break;
                cfloat acc(0.0f, 0.0f);
                float p_rx = 1e-9f, p_tx = 1e-9f;
                for (int k = 0; k < 64; ++k) {
                    cfloat r = bb_ring_[(bb_write_idx_ - 1 - k) & BB_RING_MASK];
                    // Account for 1-sample offset: bb_ring_[bb_write_idx_-1] is sample (i-1),
                    // whereas tx_now-1 is sample (i), so subtract 1 from tx_now!
                    cfloat x = aec_tx_ring_[(tx_now - 2 - lag - k) & (AEC_TX_HIST - 1)];
                    acc += r * std::conj(x);
                    p_rx += std::norm(r);
                    p_tx += std::norm(x);
                }
                float norm_c = std::abs(acc) / std::sqrt(p_rx * p_tx);
                if (norm_c > fine_corr) {
                    fine_corr = norm_c;
                    fine_lag = lag;
                    fine_gain = acc / p_tx;
                }
            }
            int center = static_cast<int>(AEC_TAPS / 2);
            aec_delay_ = std::max(0, fine_lag - center);
            aec_w_.fill({0.0f, 0.0f});
            int init_tap = fine_lag - aec_delay_;
            if (init_tap >= 0 && init_tap < static_cast<int>(AEC_TAPS)) {
                // y = conj(w) * x => w = conj(fine_gain) gives instant broadband cancellation!
                aec_w_[init_tap] = std::conj(fine_gain);
            }
            aec_delay_locked_ = true;
            aec_adapt_count_ = 0;
            telemetry_.aec_locked = true;
            telemetry_.aec_delay_samples = fine_lag;
        } else {
            aec_delay_search_cooldown_ = 40; // retry in 10ms
        }
    }
    if (aec_delay_search_cooldown_ > 0) --aec_delay_search_cooldown_;

    if (!aec_delay_locked_) {
        return rx_z;
    }

    if (tx_now < static_cast<uint64_t>(aec_delay_) + AEC_TAPS + 1) {
        return rx_z;
    }

    // Complex NLMS filter prediction: y = sum_{k=0}^{TAPS-1} conj(w[k]) * x[n - delay - k]
    cfloat y(0.0f, 0.0f);
    float x_pwr = 1e-4f;
    for (size_t k = 0; k < AEC_TAPS; ++k) {
        uint64_t idx = tx_now - 1 - static_cast<uint64_t>(aec_delay_) - k;
        cfloat xk = aec_tx_ring_[idx & (AEC_TX_HIST - 1)];
        y += std::conj(aec_w_[k]) * xk;
        x_pwr += std::norm(xk);
    }

    cfloat err = rx_z - y;

    // Double-talk-safe stability guard: only reset if filter weights themselves diverge wildly
    // (never compare |err| to |rx_z|, since destructive interference during double-talk makes |rx_z| tiny!)
    if (std::norm(y) > 25.0f * x_pwr + 1.0f) {
        aec_w_.fill({0.0f, 0.0f});
        return rx_z;
    }

    // Fast initial convergence during preamble chirp, then gentle steady-state for double-talk resilience.
    // Freeze adaptation whenever double-talk is detected (|err|^2 > -14 dB of |y|^2 after convergence).
    float mu = (aec_adapt_count_ < 600) ? 0.45f : 0.015f;
    bool freeze_double_talk = (aec_adapt_count_ >= 600) && (std::norm(err) > 0.04f * std::norm(y) + 1e-5f);
    ++aec_adapt_count_;
    if (!freeze_double_talk) {
        float step = mu / x_pwr;
        cfloat err_conj = std::conj(err);
        for (size_t k = 0; k < AEC_TAPS; ++k) {
            uint64_t idx = tx_now - 1 - static_cast<uint64_t>(aec_delay_) - k;
            cfloat xk = aec_tx_ring_[idx & (AEC_TX_HIST - 1)];
            aec_w_[k] = aec_w_[k] * 0.99995f + xk * (step * err_conj);
        }
    }

    // Track Echo Return Loss Enhancement (ERLE) smoothed
    float erle_inst = lin_to_db((std::norm(rx_z) + 1e-9f) / (std::norm(err) + 1e-9f));
    telemetry_.aec_erle_db = telemetry_.aec_erle_db * 0.99f + std::clamp(erle_inst, 0.0f, 40.0f) * 0.01f;

    // Record subtracted echo power so CFAR chirp detector ignores tiny -30dB self-echo residuals
    bb_echo_pwr_[bb_write_idx_ & BB_RING_MASK] = std::norm(y);

    return err;
}

// ============================================================================
// Demodulator RX Pipeline
// ============================================================================
bool AcousticModem::get_bb_sample(uint64_t abs_idx, cfloat& out) const {
    if (abs_idx >= bb_write_idx_) return false;
    if (bb_write_idx_ - abs_idx >= BB_RING_SIZE) return false;
    out = bb_ring_[abs_idx & BB_RING_MASK];
    return true;
}

void AcousticModem::process_rx(const float* samples,
                               size_t count,
                               int rx_sample_rate,
                               const PacketCallback& cb) {
    if (!samples || count == 0) return;

    // Track fullband input RMS
    for (size_t i = 0; i < count; ++i) {
        rx_input_sq_accum_ += static_cast<double>(samples[i]) * static_cast<double>(samples[i]);
        ++rx_input_sq_count_;
    }
    if (rx_input_sq_count_ >= 960) {
        float mean_sq = static_cast<float>(rx_input_sq_accum_ / rx_input_sq_count_);
        telemetry_.input_rms_db = lin_to_db(mean_sq);
        rx_input_sq_accum_ = 0.0;
        rx_input_sq_count_ = 0;
    }

    BandSpec band = get_band_spec(cfg_.band);
    std::vector<cfloat> bb_chunk;
    rx_ddc_.process(samples, count, rx_sample_rate, band.f_center_hz, bb_chunk);

    for (size_t i = 0; i < bb_chunk.size(); ++i) {
        size_t rem = bb_chunk.size() - 1 - i;
        bb_echo_pwr_[bb_write_idx_ & BB_RING_MASK] = 0.0f;
        cfloat z = apply_aec(bb_chunk[i], rem);
        process_baseband_sample(z);

        // Periodic spectrum & CSMA update every 80 samples (20 ms)
        if (bb_write_idx_ - last_spec_idx_ >= 80) {
            last_spec_idx_ = bb_write_idx_;
            update_spectrum_and_csma();
        }

        // Dual-chirp preamble detection when Idle (stride 2 samples = 0.5ms)
        if (!rx_.active && (bb_write_idx_ & 1u) == 0) {
            run_chirp_detector();
        }

        // Step active packet symbol demodulation
        if (rx_.active) {
            step_active_rx(cb);
        }
    }
}

void AcousticModem::process_baseband_sample(cfloat z) {
    bb_ring_[bb_write_idx_ & BB_RING_MASK] = z;
    ++bb_write_idx_;
}

void AcousticModem::update_spectrum_and_csma() {
    if (bb_write_idx_ < 40) return;
    uint64_t start = bb_write_idx_ - 40;

    float total_pwr = 0.0f;
    std::array<float, NUM_TONES> mags{};
    float max_mag = 1e-6f;

    // 40-sample (10ms) exact DFT at the 16 baseband tones (-750 .. +750 Hz, step 100 Hz)
    for (int k = 0; k < NUM_TONES; ++k) {
        float fk = -750.0f + k * TONE_SPACING_HZ;
        double dphi = -TWO_PI * fk / BASEBAND_SR;
        double re = 0.0, im = 0.0;
        double c = 1.0, s = 0.0;
        double dc = std::cos(dphi), ds = std::sin(dphi);
        for (int n = 0; n < 40; ++n) {
            cfloat z = bb_ring_[(start + n) & BB_RING_MASK];
            re += z.real() * c - z.imag() * s;
            im += z.real() * s + z.imag() * c;
            double nc = c * dc - s * ds;
            double ns = s * dc + c * ds;
            c = nc;
            s = ns;
        }
        float mag = static_cast<float>(std::sqrt(re * re + im * im) / 40.0);
        mags[k] = mag;
        total_pwr += mag * mag;
        if (mag > max_mag) max_mag = mag;
    }

    // Update ultrasonic band RMS and slow noise-floor tracker
    telemetry_.band_rms_db = lin_to_db(total_pwr);

    // Track noise floor gently when below or near current estimate
    if (total_pwr < noise_floor_lin_) {
        noise_floor_lin_ = noise_floor_lin_ * 0.90f + total_pwr * 0.10f;
    } else if (!rx_.active) {
        noise_floor_lin_ = noise_floor_lin_ * 0.995f + total_pwr * 0.005f;
    }
    noise_floor_lin_ = std::max(noise_floor_lin_, 1e-10f);
    telemetry_.noise_floor_db = lin_to_db(noise_floor_lin_);

    float snr_db = telemetry_.band_rms_db - telemetry_.noise_floor_db;
    telemetry_.current_snr_db = std::max(0.0f, snr_db);

    // CSMA Carrier Sense: busy if actively receiving OR ultrasonic SNR > 8 dB
    if (rx_.active || snr_db > 8.0f) {
        last_busy_idx_ = bb_write_idx_;
    }
    telemetry_.channel_busy = rx_.active || (bb_write_idx_ - last_busy_idx_ < 1000); // 250ms hangover

    // Smooth visual spectrum bars in [0..1] on a dB scale relative to noise floor
    float ref_db = telemetry_.noise_floor_db + 3.0f;
    for (int k = 0; k < NUM_TONES; ++k) {
        float tone_db = lin_to_db(mags[k] * mags[k]);
        float norm = std::clamp((tone_db - ref_db) / 36.0f, 0.0f, 1.0f);
        float prev = telemetry_.tone_levels[k];
        telemetry_.tone_levels[k] = (norm > prev) ? (prev * 0.25f + norm * 0.75f)
                                                  : (prev * 0.80f + norm * 0.20f);
    }
}

void AcousticModem::run_chirp_detector() {
    // Need enough samples for chirp + 10-sample local-peak confirmation lookahead
    constexpr size_t LOOKAHEAD = 10;
    if (bb_write_idx_ < CHIRP_LEN + LOOKAHEAD + 16) return;
    if (bb_write_idx_ < last_lock_idx_ + 400) return;

    const uint64_t cand_start = bb_write_idx_ - CHIRP_LEN - LOOKAHEAD;

    // Compute normalized CFAR correlation for Up-Chirp and Down-Chirp at `start_idx`
    auto eval_chirp = [&](uint64_t start_idx, bool up) -> float {
        const auto& tmpl = up ? chirp_up_conj_ : chirp_down_conj_;
        cfloat acc(0.0f, 0.0f);
        float pwr = 1e-10f;
        for (size_t m = 0; m < CHIRP_LEN; ++m) {
            size_t slot = (start_idx + m) & BB_RING_MASK;
            cfloat z = bb_ring_[slot];
            acc += z * tmpl[m];
            // Include 4% (-14 dB) of any actively cancelled echo power in denominator
            // so -30 dB self-echo residual cannot false-trigger CFAR in quiet rooms.
            pwr += std::norm(z) + 0.04f * bb_echo_pwr_[slot];
        }
        return std::abs(acc) / std::sqrt(pwr);
    };

    float score_u = eval_chirp(cand_start, true);
    float score_d = eval_chirp(cand_start, false);

    constexpr float CHIRP_THRESH = 0.25f;

    // Prune old Chirp 1 peaks older than 170ms (680 samples)
    while (!up_peaks_.empty() && cand_start > up_peaks_.front().sample_idx + 680) {
        up_peaks_.pop_front();
    }

    // Helper: check if `cand_start` is a confirmed local maximum within ±8 samples (refined to 1-sample accuracy)
    auto refine_peak = [&](bool up, float coarse_score, uint64_t& exact_idx, float& exact_score) -> bool {
        float best_s = coarse_score;
        uint64_t best_i = cand_start;
        for (int off = -8; off <= 8; ++off) {
            if (off == 0) continue;
            uint64_t idx = static_cast<uint64_t>(static_cast<int64_t>(cand_start) + off);
            float s = eval_chirp(idx, up);
            if (s > best_s) {
                best_s = s;
                best_i = idx;
            }
        }
        // Only accept when the true peak is within 1 sample of cand_start (prevents duplicate triggers)
        if (std::abs(static_cast<int64_t>(best_i) - static_cast<int64_t>(cand_start)) <= 1) {
            exact_idx = best_i;
            exact_score = best_s;
            return true;
        }
        return false;
    };

    // 1. Check if this is a Chirp 2 (Down-Chirp for Standard 20ms, or Up-Chirp for UltraRobust 40ms)
    //    matching an earlier Chirp 1 Up-Chirp ~140ms (560 samples) ago!
    auto try_match_chirp2 = [&](uint64_t peak2_idx, float peak2_score, bool is_long_mode) -> bool {
        // Expected Chirp 1 start = peak2_idx - 560, allow ±28 samples (±7ms = ±43 Hz freq offset!)
        const ChirpPeak* best_c1 = nullptr;
        float best_combined = 0.0f;
        for (const auto& p1 : up_peaks_) {
            int64_t diff = static_cast<int64_t>(peak2_idx) - static_cast<int64_t>(p1.sample_idx) -
                           static_cast<int64_t>(CHIRP_SPACING);
            int64_t max_tol = is_long_mode ? 8 : 28;
            if (std::abs(diff) <= max_tol) {
                float comb = p1.score + peak2_score;
                if (comb > best_combined) {
                    best_combined = comb;
                    best_c1 = &p1;
                }
            }
        }
        if (!best_c1 || best_combined < 0.56f) return false;

        // Compute exact timing and frequency offset!
        int64_t n1 = static_cast<int64_t>(best_c1->sample_idx);
        int64_t n2 = static_cast<int64_t>(peak2_idx);
        double n1_true = 0.0;
        float freq_offset = 0.0f;

        if (!is_long_mode) {
            // Up + Down chirp: average cancels frequency offset, difference measures it!
            n1_true = 0.5 * (static_cast<double>(n1) + static_cast<double>(n2 - static_cast<int64_t>(CHIRP_SPACING)));
            double dn = static_cast<double>(n2 - n1 - static_cast<int64_t>(CHIRP_SPACING));
            // mu = 12500 Hz/s, Fbb = 4000 Hz => df = dn * 12500 / (2 * 4000)
            freq_offset = static_cast<float>(dn * 12500.0 / (2.0 * BASEBAND_SR));
            freq_offset = std::clamp(freq_offset, -45.0f, 45.0f);
        } else {
            // Up + Up chirp
            n1_true = 0.5 * (static_cast<double>(n1) + static_cast<double>(n2 - static_cast<int64_t>(CHIRP_SPACING)));
            freq_offset = 0.0f;
        }

        // Lock onto packet!
        rx_ = ActiveRx{};
        rx_.active = true;
        rx_.long_symbols = is_long_mode;
        rx_.header_decoded = false;
        rx_.sym0_idx = static_cast<uint64_t>(std::llround(n1_true)) + PREAMBLE_TOTAL;
        rx_.freq_offset_hz = freq_offset;
        rx_.header_llrs.reserve(48);
        last_lock_idx_ = peak2_idx;
        up_peaks_.clear();

        telemetry_.rx_state = RxState::ReceivingHeader;
        telemetry_.rx_progress = 0.0f;
        return true;
    };

    if (score_d > CHIRP_THRESH && !up_peaks_.empty()) {
        uint64_t exact_i = 0;
        float exact_s = 0.0f;
        if (refine_peak(false, score_d, exact_i, exact_s)) {
            if (try_match_chirp2(exact_i, exact_s, false)) {
                return;
            }
        }
    }

    if (score_u > CHIRP_THRESH) {
        uint64_t exact_i = 0;
        float exact_s = 0.0f;
        if (refine_peak(true, score_u, exact_i, exact_s)) {
            // First check if this Up-Chirp is Chirp 2 of an UltraRobust (Up+Up) preamble!
            if (!up_peaks_.empty() && try_match_chirp2(exact_i, exact_s, true)) {
                return;
            }
            // Otherwise record as a candidate Chirp 1 (deduplicate nearby peaks within 16 samples)
            if (!up_peaks_.empty() && exact_i <= up_peaks_.back().sample_idx + 16) {
                if (exact_s > up_peaks_.back().score) {
                    up_peaks_.back() = {exact_i, exact_s};
                }
            } else {
                up_peaks_.push_back({exact_i, exact_s});
            }
        }
    }
}

void AcousticModem::demodulate_symbol(uint64_t sym_start_idx,
                                      size_t sym_index,
                                      bool long_sym,
                                      float freq_offset_hz,
                                      float& timing_adjust,
                                      float out_llr4[4],
                                      float& out_snr_linear) {
    const int int_len = long_sym ? 80 : 40;   // 20ms or 10ms exact orthogonal window
    const int int_off = long_sym ? 40 : 20;   // Centered in flat region

    int adj_int = static_cast<int>(std::llround(timing_adjust));
    int64_t win_start = static_cast<int64_t>(sym_start_idx) + int_off + adj_int;

    auto eval_16_tones = [&](int64_t w_start, std::array<float, NUM_TONES>& amps) {
        for (int k = 0; k < NUM_TONES; ++k) {
            double fk = -750.0 + k * TONE_SPACING_HZ + static_cast<double>(freq_offset_hz);
            double dphi = -TWO_PI * fk / BASEBAND_SR;
            double dc = std::cos(dphi), ds = std::sin(dphi);
            double c = 1.0, s = 0.0;
            double re = 0.0, im = 0.0;
            for (int n = 0; n < int_len; ++n) {
                cfloat z(0.0f, 0.0f);
                if (w_start + n >= 0) {
                    get_bb_sample(static_cast<uint64_t>(w_start + n), z);
                }
                re += z.real() * c - z.imag() * s;
                im += z.real() * s + z.imag() * c;
                double nc = c * dc - s * ds;
                double ns = s * dc + c * ds;
                c = nc;
                s = ns;
            }
            amps[k] = static_cast<float>(std::sqrt(re * re + im * im) / int_len);
        }
    };

    std::array<float, NUM_TONES> tone_amps{};
    eval_16_tones(win_start, tone_amps);

    // Find winning tone & noise floor across the other 15 tones
    int best_k = 0;
    float best_a = tone_amps[0];
    float sum_sq_all = 0.0f;
    for (int k = 0; k < NUM_TONES; ++k) {
        sum_sq_all += tone_amps[k] * tone_amps[k];
        if (tone_amps[k] > best_a) {
            best_a = tone_amps[k];
            best_k = k;
        }
    }
    float noise_sq = std::max((sum_sq_all - best_a * best_a) / 15.0f, 1e-12f);
    float sig_sq = std::max(best_a * best_a - noise_sq, 0.0f);
    out_snr_linear = sig_sq / noise_sq;

    // Gentle early/late timing tracker on reasonably strong symbols (handles ±300ppm clock drift!)
    if (out_snr_linear > 4.0f) {
        auto eval_single_tone = [&](int64_t w_start, int k) -> float {
            double fk = -750.0 + k * TONE_SPACING_HZ + static_cast<double>(freq_offset_hz);
            double dphi = -TWO_PI * fk / BASEBAND_SR;
            double dc = std::cos(dphi), ds = std::sin(dphi);
            double c = 1.0, s = 0.0;
            double re = 0.0, im = 0.0;
            for (int n = 0; n < int_len; ++n) {
                cfloat z(0.0f, 0.0f);
                if (w_start + n >= 0) {
                    get_bb_sample(static_cast<uint64_t>(w_start + n), z);
                }
                re += z.real() * c - z.imag() * s;
                im += z.real() * s + z.imag() * c;
                double nc = c * dc - s * ds;
                double ns = s * dc + c * ds;
                c = nc;
                s = ns;
            }
            return static_cast<float>(std::sqrt(re * re + im * im));
        };
        float e_early = eval_single_tone(win_start - 4, best_k);
        float e_late  = eval_single_tone(win_start + 4, best_k);
        float err = (e_late - e_early) / (e_late + e_early + 1e-9f);
        timing_adjust = std::clamp(timing_adjust + 0.15f * err, -16.0f, 16.0f);
    }

    // Un-hop and un-Gray map tone amplitudes to 4-bit nibble likelihoods M[0..15]
    uint8_t hop = prng_hop_nibble(sym_index);
    float norm_scale = 1.0f / std::sqrt(sum_sq_all / NUM_TONES + 1e-12f);

    float M[16];
    for (uint8_t nibble = 0; nibble < 16; ++nibble) {
        uint8_t tone = static_cast<uint8_t>((to_gray4(nibble) + hop) & 0x0F);
        // Normalized amplitude gives stable soft LLRs across huge dynamic range (-50 to -3 dBFS)
        M[nibble] = tone_amps[tone] * norm_scale;
    }

    // Max-log-MAP soft bit LLRs for bits 3 (MSB) down to 0 (LSB)
    for (int b = 0; b < 4; ++b) {
        int bit_shift = 3 - b;
        float max1 = -1e9f;
        float max0 = -1e9f;
        for (int nibble = 0; nibble < 16; ++nibble) {
            if ((nibble >> bit_shift) & 1) {
                if (M[nibble] > max1) max1 = M[nibble];
            } else {
                if (M[nibble] > max0) max0 = M[nibble];
            }
        }
        out_llr4[b] = max1 - max0;
    }
}

void AcousticModem::step_active_rx(const PacketCallback& cb) {
    const size_t sym_len = rx_.long_symbols ? 160 : 80;
    const size_t margin = 12; // Wait slightly past end of symbol for early/late & timing adjust

    while (rx_.active) {
        uint64_t sym_start = rx_.sym0_idx + static_cast<uint64_t>(rx_.symbols_collected) * sym_len;
        if (bb_write_idx_ < sym_start + sym_len + margin) {
            break; // Need more samples
        }

        float llr4[4];
        float snr_lin = 0.0f;
        demodulate_symbol(sym_start, rx_.symbols_collected, rx_.long_symbols,
                          rx_.freq_offset_hz, rx_.timing_adjust, llr4, snr_lin);
        rx_.snr_sum += snr_lin;
        rx_.snr_count += 1;

        if (!rx_.header_decoded) {
            for (int b = 0; b < 4; ++b) rx_.header_llrs.push_back(llr4[b]);
            rx_.symbols_collected += 1;

            if (rx_.symbols_collected == 12) {
                if (!decode_phy_header()) {
                    telemetry_.header_failures += 1;
                    rx_.active = false;
                    telemetry_.rx_state = RxState::Idle;
                    telemetry_.rx_progress = 0.0f;
                    break;
                }
                rx_.header_decoded = true;
                rx_.payload_llrs.reserve(rx_.total_payload_syms * 4);
                telemetry_.rx_state = RxState::ReceivingPayload;
                telemetry_.rx_progress = 0.0f;
            }
        } else {
            for (int b = 0; b < 4; ++b) rx_.payload_llrs.push_back(llr4[b]);
            rx_.symbols_collected += 1;

            size_t payload_done = rx_.symbols_collected - 12;
            telemetry_.rx_progress = static_cast<float>(payload_done) /
                                     static_cast<float>(std::max<size_t>(1, rx_.total_payload_syms));

            if (payload_done >= rx_.total_payload_syms) {
                DecodedPacket dp;
                if (decode_phy_payload(dp)) {
                    telemetry_.packets_decoded += 1;
                    telemetry_.total_rs_bytes_fixed += static_cast<uint64_t>(dp.rs_corrected_bytes);
                    if (cb) cb(dp);
                } else {
                    telemetry_.fec_failures += 1;
                }
                rx_.active = false;
                telemetry_.rx_state = RxState::Idle;
                telemetry_.rx_progress = 0.0f;
                break;
            }
        }
    }
}

bool AcousticModem::decode_phy_header() {
    if (rx_.header_llrs.size() < 48) return false;

    // De-interleave the 4x12 header matrix back into two 24-bit Golay words
    float raw48[48];
    for (size_t s = 0; s < 12; ++s) {
        for (int b = 0; b < 4; ++b) {
            raw48[b * 12 + s] = rx_.header_llrs[s * 4 + b];
        }
    }

    uint16_t w0 = Golay24::decode_soft(raw48);
    uint16_t w1 = Golay24::decode_soft(raw48 + 24);

    uint8_t hdr[3];
    hdr[0] = static_cast<uint8_t>((w0 >> 4) & 0xFF);
    hdr[1] = static_cast<uint8_t>(((w0 & 0x0F) << 4) | ((w1 >> 8) & 0x0F));
    hdr[2] = static_cast<uint8_t>(w1 & 0xFF);

    if (crc8(hdr, 2) != hdr[2]) return false;

    uint8_t ver = (hdr[1] >> 4) & 0x0F;
    uint8_t prof_raw = (hdr[1] >> 2) & 0x03;
    if (ver != PROTOCOL_VERSION) return false;
    if (prof_raw > 2) return false;
    if (hdr[0] < MIN_FRAME_BYTES || hdr[0] > MAX_FRAME_BYTES) return false;

    rx_.payload_len = hdr[0];
    rx_.profile = static_cast<FecProfile>(prof_raw);

    FecParams fp = get_fec_params(rx_.profile);
    if (rx_.payload_len + fp.rs_parity > 255) return false;

    size_t coded_bits = ConvCodeK7::coded_bit_count(rx_.payload_len + fp.rs_parity, fp.punctured_2_3);
    rx_.total_payload_syms = (coded_bits + 3) / 4;
    return true;
}

bool AcousticModem::decode_phy_payload(DecodedPacket& out_pkt) {
    FecParams fp = get_fec_params(rx_.profile);
    const size_t rs_len = rx_.payload_len + fp.rs_parity;
    const size_t coded_bits = ConvCodeK7::coded_bit_count(rs_len, fp.punctured_2_3);
    const size_t padded_bits = rx_.total_payload_syms * 4;
    if (rx_.payload_llrs.size() < padded_bits) return false;

    // 1. De-interleave soft bit LLRs
    std::vector<float> padded_llrs(rx_.payload_llrs.begin(), rx_.payload_llrs.begin() + padded_bits);
    std::vector<float> deinterleaved = deinterleave_llrs(padded_llrs);
    deinterleaved.resize(coded_bits);

    // 2. Inner FEC: Soft-Decision 64-state Viterbi decoder
    std::vector<uint8_t> rs_block = ConvCodeK7::decode_soft(deinterleaved, rs_len, fp.punctured_2_3);

    // 3. Outer FEC: Reed-Solomon over GF(2^8)
    int rs_fixed = 0;
    if (!ReedSolomon::decode(rs_block, fp.rs_parity, rs_fixed)) {
        return false;
    }

    // Strip RS parity bytes
    rs_block.resize(rx_.payload_len);

    // 4. Verify application CRC-16 and parse frame
    ChatPacket pkt;
    if (!deserialize_packet(rs_block, pkt)) {
        return false;
    }

    out_pkt.packet = std::move(pkt);
    out_pkt.profile = rx_.profile;
    out_pkt.rs_corrected_bytes = rs_fixed;
    out_pkt.freq_offset_hz = rx_.freq_offset_hz;
    out_pkt.crc_ok = true;
    float mean_snr = (rx_.snr_count > 0) ? (rx_.snr_sum / rx_.snr_count) : 1.0f;
    // Tone-level SNR to band SNR (subtract ~10*log10(16) = 12dB or report per-tone Eb/N0 style SNR)
    out_pkt.snr_db = lin_to_db(mean_snr);
    return true;
}

} // namespace sac
