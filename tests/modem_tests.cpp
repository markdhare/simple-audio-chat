#include "../src/fec.h"
#include "../src/modem.h"
#include "../src/protocol.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <vector>

using namespace sac;

namespace {

int g_failures = 0;

void check(bool cond, const char* name) {
    if (cond) {
        std::printf("[PASS] %s\n", name);
    } else {
        std::printf("[FAIL] %s\n", name);
        ++g_failures;
    }
}

// Feed audio into modem in realistic 10ms chunks (with leading/trailing silence)
std::vector<DecodedPacket> run_channel(AcousticModem& rx_modem,
                                       const std::vector<float>& rx_audio,
                                       int rx_sr) {
    std::vector<DecodedPacket> decoded;
    // Prepend 250ms silence and append 350ms silence
    std::vector<float> full;
    full.insert(full.end(), rx_sr / 4, 0.0f);
    full.insert(full.end(), rx_audio.begin(), rx_audio.end());
    full.insert(full.end(), rx_sr / 2, 0.0f);

    const size_t chunk = static_cast<size_t>(rx_sr / 100); // 10ms chunks
    for (size_t i = 0; i < full.size(); i += chunk) {
        size_t n = std::min(chunk, full.size() - i);
        rx_modem.process_rx(full.data() + i, n, rx_sr, [&](const DecodedPacket& dp) {
            decoded.push_back(dp);
        });
    }
    return decoded;
}

// Add fullband AWGN at given fullband SNR (dB relative to signal active RMS)
std::vector<float> add_awgn(const std::vector<float>& sig, float fullband_snr_db, uint32_t seed) {
    double sig_sq = 0.0;
    for (float x : sig) sig_sq += static_cast<double>(x) * x;
    double sig_rms = std::sqrt(sig_sq / std::max<size_t>(1, sig.size()));
    double noise_rms = sig_rms * std::pow(10.0, -fullband_snr_db / 20.0);

    std::mt19937 rng(seed);
    std::normal_distribution<double> dist(0.0, noise_rms);
    std::vector<float> out = sig;
    for (float& x : out) {
        x = static_cast<float>(x + dist(rng));
    }
    return out;
}

// Linearly resample signal by ratio `out_sr / in_sr` (also simulates clock drift!)
std::vector<float> resample_linear(const std::vector<float>& in, double ratio) {
    size_t out_len = static_cast<size_t>(in.size() * ratio);
    std::vector<float> out(out_len, 0.0f);
    for (size_t i = 0; i < out_len; ++i) {
        double src = i / ratio;
        size_t idx = static_cast<size_t>(src);
        double frac = src - idx;
        if (idx + 1 < in.size()) {
            out[i] = static_cast<float>(in[idx] * (1.0 - frac) + in[idx + 1] * frac);
        } else if (idx < in.size()) {
            out[i] = in[idx];
        }
    }
    return out;
}

// Apply a sharp biquad notch filter (simulates room standing-wave acoustic null)
void apply_notch(std::vector<float>& sig, double fs, double f0, double Q) {
    constexpr double TWO_PI = 6.28318530717958647692;
    double w0 = TWO_PI * f0 / fs;
    double cw = std::cos(w0);
    double alpha = std::sin(w0) / (2.0 * Q);
    double a0 = 1.0 + alpha;
    double b0 = 1.0 / a0;
    double b1 = -2.0 * cw / a0;
    double b2 = 1.0 / a0;
    double a1 = -2.0 * cw / a0;
    double a2 = (1.0 - alpha) / a0;
    double z1 = 0, z2 = 0;
    for (float& s : sig) {
        double x = s;
        double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        s = static_cast<float>(y);
    }
}

void test_golay() {
    Golay24::init();
    int min_weight = 99;
    for (uint16_t w = 1; w < 4096; ++w) {
        uint32_t c = Golay24::encode(w);
        int wt = __builtin_popcount(c);
        if (wt < min_weight) min_weight = wt;
    }
    check(min_weight == 8, "Golay(24,12) exhaustive minimum Hamming distance == 8");

    // Verify 3-bit hard error correction across 200 random words
    std::mt19937 rng(42);
    bool all_ok = true;
    for (int t = 0; t < 200; ++t) {
        uint16_t msg = static_cast<uint16_t>(rng() & 0x0FFF);
        uint32_t cw = Golay24::encode(msg);
        // Flip 3 distinct bits
        int b1 = rng() % 24;
        int b2 = (b1 + 1 + (rng() % 22)) % 24;
        int b3 = (b2 + 1 + (rng() % 21)) % 24;
        if (b3 == b1) b3 = (b3 + 1) % 24;
        cw ^= (1u << b1) ^ (1u << b2) ^ (1u << b3);
        if (Golay24::decode_hard(cw) != msg) all_ok = false;
    }
    check(all_ok, "Golay(24,12) corrects arbitrary 3-bit errors");
}

void test_reed_solomon() {
    ReedSolomon::init();
    std::mt19937 rng(1234);

    for (size_t parity : {12u, 16u, 32u}) {
        bool ok = true;
        for (int trial = 0; trial < 30; ++trial) {
            size_t k = 15 + (rng() % 120);
            std::vector<uint8_t> data(k);
            for (auto& b : data) b = static_cast<uint8_t>(rng() & 0xFF);

            auto cw = ReedSolomon::encode(data, parity);
            auto corrupted = cw;

            // Corrupt exact max correctable bytes = parity / 2
            size_t n_err = parity / 2;
            std::vector<size_t> pos;
            while (pos.size() < n_err) {
                size_t p = rng() % corrupted.size();
                if (std::find(pos.begin(), pos.end(), p) == pos.end()) {
                    pos.push_back(p);
                    uint8_t delta = static_cast<uint8_t>(1 + (rng() % 255));
                    corrupted[p] ^= delta;
                }
            }

            int fixed = 0;
            bool dec = ReedSolomon::decode(corrupted, parity, fixed);
            if (!dec || fixed != static_cast<int>(n_err) || corrupted != cw) {
                ok = false;
                break;
            }
        }
        char label[128];
        std::snprintf(label, sizeof(label), "Reed-Solomon GF(256) parity=%zu corrects %zu byte errors",
                      parity, parity / 2);
        check(ok, label);
    }
}

void test_viterbi() {
    std::mt19937 rng(777);

    // 1. Standalone Soft-Viterbi at ~9.5% raw BER (Rate-1/2) and ~6% raw BER (Rate-2/3)
    for (bool punc : {false, true}) {
        std::vector<uint8_t> msg(64);
        for (auto& b : msg) b = static_cast<uint8_t>(rng() & 0xFF);

        auto bits = ConvCodeK7::encode(msg, punc);
        std::vector<float> llrs(bits.size());
        float sigma = punc ? 0.65f : 0.76f;
        std::normal_distribution<float> nd(0.0f, sigma);
        for (size_t i = 0; i < bits.size(); ++i) {
            llrs[i] = (bits[i] ? 1.0f : -1.0f) + nd(rng);
        }
        auto dec = ConvCodeK7::decode_soft(llrs, msg.size(), punc);
        check(dec == msg, punc ? "ConvCodeK7 Rate-2/3 Soft-Viterbi recovery"
                               : "ConvCodeK7 Rate-1/2 Soft-Viterbi recovery (~9.5% raw BER)");
    }

    // 2. Concatenated RS-16 + Rate-1/2 Soft-Viterbi at ~12% raw BER (beyond standalone Viterbi!)
    {
        std::vector<uint8_t> msg(64);
        for (auto& b : msg) b = static_cast<uint8_t>(rng() & 0xFF);
        auto rs = ReedSolomon::encode(msg, 16);
        auto bits = ConvCodeK7::encode(rs, false);
        auto intl = interleave_bits(bits);
        std::normal_distribution<float> nd(0.0f, 0.86f); // ~12.2% raw bit errors!
        std::vector<float> llrs(intl.size());
        for (size_t i = 0; i < intl.size(); ++i) {
            llrs[i] = (intl[i] ? 1.0f : -1.0f) + nd(rng);
        }
        auto deintl = deinterleave_llrs(llrs);
        auto vdec = ConvCodeK7::decode_soft(deintl, rs.size(), false);
        int fixed = 0;
        bool ok = ReedSolomon::decode(vdec, 16, fixed);
        vdec.resize(msg.size());
        check(ok && vdec == msg, "Concatenated Interleaver + Rate-1/2 Viterbi + RS-16 (~12% raw BER)");
        std::printf("       -> RS outer code repaired %d residual byte(s) after Viterbi\n", fixed);
    }
}

void test_protocol_and_chunking() {
    uint16_t next_id = 100;
    std::string long_msg;
    for (int i = 0; i < 30; ++i) {
        long_msg += "Hello acoustic world! ";
    }
    auto pkts = make_chat_packets(0xBEEF, next_id, "Alice", long_msg);
    check(pkts.size() >= 4, "Long message auto-chunks cleanly");

    std::string reassembled;
    bool all_ser_ok = true;
    for (const auto& p : pkts) {
        auto bytes = serialize_packet(p);
        ChatPacket out;
        if (!deserialize_packet(bytes, out) || out.body != p.body || out.nickname != p.nickname) {
            all_ser_ok = false;
        }
        // Corrupt 1 bit and verify CRC rejects
        bytes[bytes.size() / 2] ^= 0x04;
        ChatPacket bad;
        if (deserialize_packet(bytes, bad)) {
            all_ser_ok = false;
        }
        reassembled += p.body;
    }
    check(all_ser_ok && reassembled == long_msg, "Protocol serialize/deserialize + CRC-16 + reassembly");
}

void test_clean_bands_and_profiles() {
    for (int b = 0; b < 4; ++b) {
        ModemConfig cfg;
        cfg.band = static_cast<FrequencyBand>(b);
        cfg.aec_enabled = false;
        AcousticModem tx(cfg), rx(cfg);

        for (int p = 0; p < 3; ++p) {
            FecProfile prof = static_cast<FecProfile>(p);
            ChatPacket pkt;
            pkt.type = PacketType::Chat;
            pkt.node_id = 0x1234;
            pkt.msg_id = static_cast<uint16_t>(b * 10 + p);
            pkt.nickname = "Mark";
            pkt.body = "Testing simple-audio-chat ultrasonic link!";

            auto wav = tx.modulate(pkt, 48000, prof, 0.6f);
            rx.reset_rx();
            auto res = run_channel(rx, wav, 48000);
            bool ok = (res.size() == 1 && res[0].packet.body == pkt.body &&
                       res[0].packet.nickname == pkt.nickname && res[0].profile == prof);
            if (!ok) {
                std::printf("  FAILED band=%d profile=%d count=%zu\n", b, p, res.size());
                check(false, "Clean loopback band/profile");
                return;
            }
        }
    }
    check(true, "All 4 frequency bands x 3 FEC profiles clean loopback (12/12)");
}

void test_cross_sample_rates() {
    ModemConfig cfg;
    cfg.band = FrequencyBand::NearUltrasonic;
    cfg.aec_enabled = false;
    AcousticModem tx(cfg), rx(cfg);

    ChatPacket pkt;
    pkt.type = PacketType::Chat;
    pkt.node_id = 0x4242;
    pkt.msg_id = 7;
    pkt.nickname = "Laptop44k";
    pkt.body = "44.1 kHz to 48 kHz interoperability check!";

    // TX at 44.1 kHz, simulate physical air propagation -> RX samples at 48 kHz
    auto wav44 = tx.modulate(pkt, 44100, FecProfile::MaxReliable, 0.6f);
    auto air48 = resample_linear(wav44, 48000.0 / 44100.0);
    auto res1 = run_channel(rx, air48, 48000);
    check(res1.size() == 1 && res1[0].packet.body == pkt.body, "Cross-sample-rate: 44.1 kHz TX -> 48 kHz RX");

    // TX at 48 kHz -> RX at 44.1 kHz
    rx.reset_rx();
    auto wav48 = tx.modulate(pkt, 48000, FecProfile::MaxReliable, 0.6f);
    auto air44 = resample_linear(wav48, 44100.0 / 48000.0);
    auto res2 = run_channel(rx, air44, 44100);
    check(res2.size() == 1 && res2[0].packet.body == pkt.body, "Cross-sample-rate: 48 kHz TX -> 44.1 kHz RX");
}

void test_harsh_acoustic_channels() {
    ModemConfig cfg;
    cfg.band = FrequencyBand::NearUltrasonic;
    cfg.aec_enabled = false;
    AcousticModem tx(cfg), rx(cfg);

    ChatPacket pkt;
    pkt.type = PacketType::Chat;
    pkt.node_id = 0xCAFE;
    pkt.msg_id = 99;
    pkt.nickname = "OfficePeer";
    pkt.body = "Surviving heavy noise, room reverb, notches, and desk claps!";

    auto wav = tx.modulate(pkt, 48000, FecProfile::MaxReliable, 0.6f);

    // 1. Heavy AWGN: -10 dB fullband SNR (noise RMS is 3.16x larger than signal RMS!)
    {
        rx.reset_rx();
        auto noisy = add_awgn(wav, -10.0f, 101);
        auto res = run_channel(rx, noisy, 48000);
        check(res.size() == 1 && res[0].packet.body == pkt.body,
              "Harsh AWGN: -10 dB fullband SNR (MaxReliable)");
        if (!res.empty()) {
            std::printf("       -> decoded with SNR=%.1f dB, RS fixed=%d bytes\n",
                        res[0].snr_db, res[0].rs_corrected_bytes);
        }
    }

    // 2. Extreme AWGN: -14 dB fullband SNR with UltraRobust (40ms + RS-32)
    {
        auto wav_u = tx.modulate(pkt, 48000, FecProfile::UltraRobust, 0.6f);
        rx.reset_rx();
        auto noisy = add_awgn(wav_u, -14.0f, 202);
        auto res = run_channel(rx, noisy, 48000);
        check(res.size() == 1 && res[0].packet.body == pkt.body,
              "Extreme AWGN: -14 dB fullband SNR (UltraRobust 40ms + RS-32)");
        if (!res.empty()) {
            std::printf("       -> decoded with SNR=%.1f dB, RS fixed=%d bytes\n",
                        res[0].snr_db, res[0].rs_corrected_bytes);
        }
    }

    // 3. Reverberant Office Room Multipath (5-tap echo impulse response + noise)
    {
        std::vector<float> reverb(wav.size() + 2000, 0.0f);
        struct Tap { int delay_samples; float gain; };
        Tap taps[] = {{0, 1.0f}, {120, -0.55f}, {280, 0.40f}, {540, -0.25f}, {900, 0.15f}};
        for (const auto& t : taps) {
            for (size_t i = 0; i < wav.size(); ++i) {
                reverb[i + t.delay_samples] += wav[i] * t.gain;
            }
        }
        reverb = add_awgn(reverb, -4.0f, 303);
        rx.reset_rx();
        auto res = run_channel(rx, reverb, 48000);
        check(res.size() == 1 && res[0].packet.body == pkt.body,
              "Office Multipath Reverb (19ms echo tail) + -4 dB AWGN");
    }

    // 4. Severe Standing-Wave Frequency Notches (3 dead ultrasonic tones!)
    {
        auto notched = wav;
        apply_notch(notched, 48000.0, 18300.0, 15.0);
        apply_notch(notched, 48000.0, 18800.0, 15.0);
        apply_notch(notched, 48000.0, 19200.0, 15.0);
        notched = add_awgn(notched, -4.0f, 404);
        rx.reset_rx();
        auto res = run_channel(rx, notched, 48000);
        check(res.size() == 1 && res[0].packet.body == pkt.body,
              "Standing-Wave Fading (3 deep frequency notches) + -4 dB AWGN");
    }

    // 5. Loud Burst Impulse Noise (150ms loud clap wiping out middle of packet!)
    {
        auto burst = add_awgn(wav, 0.0f, 505);
        std::mt19937 rng(999);
        std::normal_distribution<float> clap(0.0f, 2.5f); // +12 dB above signal!
        size_t mid = burst.size() / 2;
        size_t burst_len = 7200; // 150 ms (~7.5 full symbols completely obliterated!)
        for (size_t i = 0; i < burst_len && mid + i < burst.size(); ++i) {
            burst[mid + i] += clap(rng);
        }
        rx.reset_rx();
        auto res = run_channel(rx, burst, 48000);
        check(res.size() == 1 && res[0].packet.body == pkt.body,
              "Impulse Burst Noise (150ms +12 dB clap mid-packet)");
        if (!res.empty()) {
            std::printf("       -> recovered! RS fixed=%d bytes\n", res[0].rs_corrected_bytes);
        }
    }

    // 6. Clock Drift (+150 ppm sample rate mismatch between PC crystals)
    {
        auto drifted = resample_linear(wav, 1.00015); // +150 ppm
        drifted = add_awgn(drifted, -4.0f, 606);
        rx.reset_rx();
        auto res = run_channel(rx, drifted, 48000);
        check(res.size() == 1 && res[0].packet.body == pkt.body,
              "PC Crystal Clock Drift (+150 ppm) + -4 dB AWGN");
        if (!res.empty()) {
            std::printf("       -> estimated freq_offset=%.1f Hz\n", res[0].freq_offset_hz);
        }
    }
}

void test_audible_leakage() {
    ModemConfig cfg;
    cfg.band = FrequencyBand::NearUltrasonic;
    AcousticModem tx(cfg);

    ChatPacket pkt;
    pkt.type = PacketType::Chat;
    pkt.node_id = 1;
    pkt.msg_id = 1;
    pkt.nickname = "Silent";
    pkt.body = "Checking audible band spectral purity!";
    auto wav = tx.modulate(pkt, 48000, FecProfile::MaxReliable, 0.6f);

    // Measure DFT energy across 100 Hz .. 15,500 Hz vs 18,000 .. 19,500 Hz over a 4096-sample slice
    // spanning multiple symbol transitions!
    size_t start = 48000 / 2; // Right across symbol boundaries
    size_t N = 4096;
    double max_audible = 0.0;
    double max_ultra = 0.0;
    constexpr double TWO_PI = 6.28318530717958647692;

    // Apply Hann window to avoid DFT rectangular truncation artifacts
    std::vector<double> win(N);
    for (size_t n = 0; n < N; ++n) {
        double w = 0.5 * (1.0 - std::cos(TWO_PI * n / (N - 1)));
        win[n] = wav[start + n] * w;
    }

    auto bin_mag = [&](double freq_hz) {
        double re = 0.0, im = 0.0;
        double dphi = TWO_PI * freq_hz / 48000.0;
        for (size_t n = 0; n < N; ++n) {
            re += win[n] * std::cos(dphi * n);
            im -= win[n] * std::sin(dphi * n);
        }
        return std::sqrt(re * re + im * im);
    };

    for (double f = 100.0; f <= 15500.0; f += 250.0) {
        max_audible = std::max(max_audible, bin_mag(f));
    }
    for (double f = 18000.0; f <= 19500.0; f += 100.0) {
        max_ultra = std::max(max_ultra, bin_mag(f));
    }

    double leak_db = 20.0 * std::log10((max_audible + 1e-12) / (max_ultra + 1e-12));
    std::printf("       -> Audible band (0.1-15.5 kHz) max leakage: %.1f dB below ultrasonic carrier\n", leak_db);
    check(leak_db < -65.0, "Zero audible clicks (audible leakage < -65 dB)");
}

void test_full_duplex_aec() {
    ModemConfig cfg;
    cfg.band = FrequencyBand::NearUltrasonic;
    cfg.aec_enabled = true;

    AcousticModem nodeA(cfg);
    AcousticModem nodeB(cfg);

    ChatPacket pktA;
    pktA.type = PacketType::Chat;
    pktA.node_id = 0xAAAA;
    pktA.msg_id = 1;
    pktA.nickname = "NodeA";
    pktA.body = "Node A transmitting continuously while listening!";

    ChatPacket pktB;
    pktB.type = PacketType::Chat;
    pktB.node_id = 0xBBBB;
    pktB.msg_id = 2;
    pktB.nickname = "NodeB";
    pktB.body = "Full duplex message from B!";

    auto txA = nodeA.modulate(pktA, 48000, FecProfile::MaxReliable, 0.7f);
    auto txB = nodeB.modulate(pktB, 48000, FecProfile::MaxReliable, 0.6f);

    // Simulate: Node A starts transmitting at t=0.2s; its own speaker echoes into its mic
    // with 35ms acoustic delay (1680 samples) and 0.6x gain.
    // Meanwhile, Node B starts transmitting at t=0.9s (while A is STILL transmitting!) at 0.35x gain.
    // After NLMS adapts on A's echo, A should cancel its own echo and decode Node B!
    const size_t sr = 48000;
    const size_t total = sr * 8;
    std::vector<float> a_out(total, 0.0f);
    std::vector<float> a_mic(total, 0.0f);

    const size_t startA = sr / 5;          // 0.2s
    const size_t echo_delay = 1680;        // 35ms speaker->mic delay
    const size_t startB = (sr * 11) / 10;  // 1.1s (after NLMS converged on A's echo)

    for (size_t i = 0; i < txA.size() && startA + i < total; ++i) {
        a_out[startA + i] = txA[i];
        if (startA + i + echo_delay < total) {
            a_mic[startA + i + echo_delay] += 0.60f * txA[i];
        }
    }
    for (size_t i = 0; i < txB.size() && startB + i < total; ++i) {
        a_mic[startB + i] += 0.35f * txB[i];
    }

    // Stream simultaneously in 10ms full-duplex chunks!
    std::vector<DecodedPacket> rx_at_A;
    float peak_erle = 0.0f;
    const size_t chunk = sr / 100;
    for (size_t i = 0; i < total; i += chunk) {
        size_t n = std::min(chunk, total - i);
        nodeA.feed_tx_reference(a_out.data() + i, n, sr);
        nodeA.process_rx(a_mic.data() + i, n, sr, [&](const DecodedPacket& dp) {
            rx_at_A.push_back(dp);
        });
        peak_erle = std::max(peak_erle, nodeA.telemetry().aec_erle_db);
    }

    bool got_B = false;
    for (const auto& dp : rx_at_A) {
        if (dp.packet.node_id == 0xBBBB && dp.packet.body == pktB.body) {
            got_B = true;
            std::printf("       -> Full-duplex decoded Node B (SNR=%.1f dB, peak AEC ERLE=%.1f dB)\n",
                        dp.snr_db, peak_erle);
        }
    }
    check(got_B, "Full-Duplex NLMS AEC: Node A decodes quieter Node B while A is transmitting!");
}

} // namespace

int main() {
    std::printf("=== simple-audio-chat DSP, FEC & Channel Simulation Test Suite ===\n\n");
    test_golay();
    test_reed_solomon();
    test_viterbi();
    test_protocol_and_chunking();
    test_clean_bands_and_profiles();
    test_cross_sample_rates();
    test_harsh_acoustic_channels();
    test_audible_leakage();
    test_full_duplex_aec();

    std::printf("\n=== Summary: %s (%d failures) ===\n",
                g_failures == 0 ? "ALL TESTS PASSED" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
