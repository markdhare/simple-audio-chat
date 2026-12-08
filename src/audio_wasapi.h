#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sac {

struct AudioDeviceInfo {
    bool render_ok = false;
    bool capture_ok = false;
    bool render_raw = false;
    bool capture_raw = false;
    std::string render_name;
    std::string capture_name;
    int render_sample_rate = 0;
    int capture_sample_rate = 0;
    int render_channels = 0;
    int capture_channels = 0;
    std::string error_msg;
};

// Full-duplex Windows WASAPI Shared-Mode audio engine using default input & output devices.
class WasapiFullDuplexAudio {
public:
    using RxCallback = std::function<void(const float* mono_samples, size_t count, int sample_rate)>;
    using TxRefCallback = std::function<void(const float* mono_samples, size_t count, int sample_rate)>;
    using ErrorCallback = std::function<void(const std::string& msg)>;

    WasapiFullDuplexAudio();
    ~WasapiFullDuplexAudio();

    WasapiFullDuplexAudio(const WasapiFullDuplexAudio&) = delete;
    WasapiFullDuplexAudio& operator=(const WasapiFullDuplexAudio&) = delete;

    // Open Windows default output + default input in full-duplex shared mode
    bool start(RxCallback on_rx, TxRefCallback on_tx_ref, ErrorCallback on_error = nullptr);
    void stop();

    bool is_running() const { return running_.load(); }
    AudioDeviceInfo info() const;

    // Enqueue mono float samples (at render_sample_rate) for continuous playback
    void enqueue_tx_audio(const std::vector<float>& samples);
    void clear_tx_audio();
    bool is_transmitting() const;
    float tx_progress() const; // 0..1 progress of current TX burst

private:
    void render_loop();
    void capture_loop();

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};

    RxCallback on_rx_;
    TxRefCallback on_tx_ref_;
    ErrorCallback on_error_;

    mutable std::mutex info_mtx_;
    AudioDeviceInfo info_;

    mutable std::mutex tx_mtx_;
    std::vector<float> tx_buf_;
    size_t tx_read_pos_ = 0;
    std::atomic<bool> tx_active_{false};

    std::thread render_thread_;
    std::thread capture_thread_;

    // Sync startup
    std::atomic<int> init_stage_{0};
};

} // namespace sac
