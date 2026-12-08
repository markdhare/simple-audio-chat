#pragma once

#include "protocol.h"

#include <array>
#include <complex>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

namespace sac {

static constexpr int NUM_TONES = 16;
static constexpr float TONE_SPACING_HZ = 100.0f;
static constexpr float BASEBAND_SR = 4000.0f;

// Frequency band presets (all span 1,500 Hz across 16 tones spaced 100 Hz apart)
enum class FrequencyBand : uint8_t {
    NearUltrasonic = 0, // 18,000 - 19,500 Hz (Default: virtually inaudible to adults, works on 44.1/48kHz)
    HighUltrasonic = 1, // 18,700 - 20,200 Hz (Higher ultrasonic, best on 48kHz hardware)
    CompatHigh     = 2, // 16,500 - 18,000 Hz (For speakers/mics with early HF roll-off)
    AudibleTest    = 3  //  2,000 -  3,500 Hz (Audible test / narrowband mic fallback)
};

struct BandSpec {
    FrequencyBand band;
    const char* name;
    float f_start_hz;
    float f_center_hz;
    float f_end_hz;
};

BandSpec get_band_spec(FrequencyBand band);

struct ModemConfig {
    FrequencyBand band = FrequencyBand::NearUltrasonic;
    FecProfile tx_profile = FecProfile::MaxReliable;
    float tx_gain = 0.60f;      // 0.05 .. 0.95 (0.60 keeps laptop speakers linear & click-free)
    bool aec_enabled = true;    // Adaptive full-duplex acoustic echo cancellation
};

enum class RxState : uint8_t {
    Idle = 0,
    ReceivingHeader = 1,
    ReceivingPayload = 2
};

struct ModemTelemetry {
    RxState rx_state = RxState::Idle;
    float rx_progress = 0.0f;          // 0..1 while receiving payload
    std::array<float, NUM_TONES> tone_levels{}; // 0..1 normalized live spectrum per tone
    float input_rms_db = -90.0f;       // Fullband input RMS (dBFS)
    float band_rms_db = -90.0f;        // Ultrasonic band RMS (dBFS)
    float noise_floor_db = -75.0f;     // Estimated ultrasonic noise floor (dBFS)
    float current_snr_db = 0.0f;
    bool channel_busy = false;         // True if carrier sensed or actively receiving
    bool aec_locked = false;
    int aec_delay_samples = 0;
    float aec_erle_db = 0.0f;          // Measured echo cancellation in dB
    uint64_t packets_decoded = 0;
    uint64_t header_failures = 0;
    uint64_t fec_failures = 0;
    uint64_t total_rs_bytes_fixed = 0;
};

// ============================================================================
// Ultrasonic 16-FSK Modulator + Demodulator + Dual-Chirp Sync + NLMS AEC
// ============================================================================
class AcousticModem {
public:
    using PacketCallback = std::function<void(const DecodedPacket&)>;

    explicit AcousticModem(const ModemConfig& cfg = ModemConfig{});

    void set_config(const ModemConfig& cfg);
    ModemConfig config() const { return cfg_; }

    // Reset RX state and filters (e.g. on audio reconnect or band switch)
    void reset_rx();

    // Modulate a ChatPacket into real mono float audio samples at `sample_rate` Hz.
    // Also returns the exact duration in milliseconds.
    std::vector<float> modulate(const ChatPacket& pkt,
                                int sample_rate,
                                FecProfile profile,
                                float gain) const;

    // Feed real-time TX audio samples (what is currently being played to speakers)
    // so the full-duplex NLMS echo canceller knows our own speaker reference.
    void feed_tx_reference(const float* samples, size_t count, int tx_sample_rate);

    // Feed real-time RX microphone mono float samples at `rx_sample_rate` Hz.
    // Decoded packets are delivered synchronously via `cb`.
    void process_rx(const float* samples,
                    size_t count,
                    int rx_sample_rate,
                    const PacketCallback& cb);

    // Current modem telemetry snapshot
    ModemTelemetry telemetry() const { return telemetry_; }

    // Helper: estimate TX duration in seconds for a packet
    static float estimate_duration_sec(size_t frame_bytes, FecProfile profile);

private:
    using cfloat = std::complex<float>;

    struct Biquad {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        double z1 = 0, z2 = 0;
        void reset() { z1 = z2 = 0; }
        inline double process(double x) {
            double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
    };

    struct Downconverter {
        int last_sr = 0;
        double last_fc = 0.0;
        double phase = 0.0;
        double frac_acc = 0.0;
        cfloat prev_filtered{0.0f, 0.0f};
        Biquad lpf_i1, lpf_i2;
        Biquad lpf_q1, lpf_q2;

        void configure(int sr, double fc);
        void reset();
        void process(const float* in, size_t count, int sr, double fc, std::vector<cfloat>& out_bb);
    };

    struct ChirpPeak {
        uint64_t sample_idx = 0;
        float score = 0.0f;
    };

    struct ActiveRx {
        bool active = false;
        bool long_symbols = false; // false=20ms, true=40ms
        bool header_decoded = false;
        uint64_t sym0_idx = 0;     // Baseband sample index of Symbol 0 start
        float freq_offset_hz = 0.0f;
        float timing_adjust = 0.0f; // Fine sample adjustment from early/late tracker

        // Header parameters once decoded
        uint8_t payload_len = 0;
        FecProfile profile = FecProfile::MaxReliable;
        size_t total_payload_syms = 0;

        // Decoded header/payload soft LLRs
        std::vector<float> header_llrs;
        std::vector<float> payload_llrs;
        size_t symbols_collected = 0;
        float snr_sum = 0.0f;
        int snr_count = 0;
    };

    void init_chirp_templates();
    void process_baseband_sample(cfloat z);
    cfloat apply_aec(cfloat rx_z, size_t remaining_in_chunk);
    void update_spectrum_and_csma();
    void run_chirp_detector();
    void step_active_rx(const PacketCallback& cb);
    void demodulate_symbol(uint64_t sym_start_idx,
                           size_t sym_index,
                           bool long_sym,
                           float freq_offset_hz,
                           float& timing_adjust,
                           float out_llr4[4],
                           float& out_snr_linear);
    bool decode_phy_header();
    bool decode_phy_payload(DecodedPacket& out_pkt);

    // Access baseband sample at absolute sample index `abs_idx` from ring buffer
    bool get_bb_sample(uint64_t abs_idx, cfloat& out) const;

    ModemConfig cfg_;
    ModemTelemetry telemetry_;

    Downconverter rx_ddc_;
    Downconverter tx_ddc_;

    // Precomputed 480-sample (120ms) baseband chirp templates (unit energy)
    static constexpr size_t CHIRP_LEN = 480;     // 120 ms at 4 kHz
    static constexpr size_t CHIRP_GAP = 80;      //  20 ms at 4 kHz
    static constexpr size_t CHIRP_SPACING = 560; // 140 ms (chirp1 start -> chirp2 start)
    static constexpr size_t PREAMBLE_TOTAL = 1120; // 280 ms (chirp1 start -> symbol 0 start)

    std::vector<cfloat> chirp_up_conj_;
    std::vector<cfloat> chirp_down_conj_;

    // Rolling baseband RX ring buffer (power of 2, 16384 samples = ~4.1 seconds)
    static constexpr size_t BB_RING_SIZE = 16384;
    static constexpr size_t BB_RING_MASK = BB_RING_SIZE - 1;
    std::array<cfloat, BB_RING_SIZE> bb_ring_{};
    std::array<float, BB_RING_SIZE> bb_echo_pwr_{}; // Subtracted AEC echo power per sample (for residual suppression)
    uint64_t bb_write_idx_ = 0;

    // Adaptive NLMS Acoustic Echo Canceller (baseband)
    static constexpr size_t AEC_TX_HIST = 2048; // 512 ms history at 4 kHz
    static constexpr size_t AEC_TAPS = 5;       // Focused fractional-delay filter around locked lag (broadband flat!)
    std::array<cfloat, AEC_TX_HIST> aec_tx_ring_{};
    uint64_t aec_tx_write_ = 0;
    std::array<cfloat, AEC_TAPS> aec_w_{};
    int aec_delay_ = 120; // ~30 ms initial guess, refined on burst
    bool aec_delay_locked_ = false;
    uint64_t aec_adapt_count_ = 0;
    int aec_delay_search_cooldown_ = 0;

    // Chirp detector state
    std::deque<ChirpPeak> up_peaks_;
    uint64_t last_lock_idx_ = 0;
    uint64_t last_busy_idx_ = 0;

    // Active packet reception
    ActiveRx rx_;

    // Spectrum & energy tracking
    double rx_input_sq_accum_ = 0.0;
    size_t rx_input_sq_count_ = 0;
    uint64_t last_spec_idx_ = 0;
    float noise_floor_lin_ = 1e-7f;
};

} // namespace sac
