#include "audio_wasapi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sac {

namespace {

// Explicit GUID definitions to guarantee zero missing symbols under MinGW static linking
const CLSID kCLSID_MMDeviceEnumerator =
    {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIID_IMMDeviceEnumerator =
    {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID kIID_IAudioClient =
    {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const IID kIID_IAudioClient2 =
    {0x726778CD, 0xF60A, 0x4EDA, {0x82, 0xDE, 0xE4, 0x76, 0x10, 0xCD, 0x78, 0xAA}};
const IID kIID_IAudioRenderClient =
    {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
const IID kIID_IAudioCaptureClient =
    {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
const GUID kSubformat_IEEE_FLOAT =
    {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubformat_PCM =
    {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

const PROPERTYKEY kPKEY_Device_FriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14
};

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len - 1, nullptr, nullptr);
    return out;
}

std::string get_device_friendly_name(IMMDevice* dev) {
    if (!dev) return "Unknown Device";
    IPropertyStore* store = nullptr;
    std::string name = "Default Audio Device";
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(store->GetValue(kPKEY_Device_FriendlyName, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                name = wide_to_utf8(pv.pwszVal);
            }
            PropVariantClear(&pv);
        }
        store->Release();
    }
    return name;
}

enum class SampleFmt { Float32, Pcm16, Pcm32, Unknown };

SampleFmt classify_format(const WAVEFORMATEX* wf) {
    if (!wf) return SampleFmt::Unknown;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) {
        return SampleFmt::Float32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        if (wf->wBitsPerSample == 16) return SampleFmt::Pcm16;
        if (wf->wBitsPerSample == 32) return SampleFmt::Pcm32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (std::memcmp(&wfe->SubFormat, &kSubformat_IEEE_FLOAT, sizeof(GUID)) == 0 &&
            wf->wBitsPerSample == 32) {
            return SampleFmt::Float32;
        }
        if (std::memcmp(&wfe->SubFormat, &kSubformat_PCM, sizeof(GUID)) == 0) {
            if (wf->wBitsPerSample == 16) return SampleFmt::Pcm16;
            if (wf->wBitsPerSample == 32) return SampleFmt::Pcm32;
        }
    }
    return SampleFmt::Unknown;
}

// Activate and initialize a shared-mode WASAPI client, requesting AUDCLNT_STREAMOPTIONS_RAW
// first to bypass Windows Audio Enhancements / mic noise suppression APOs, with automatic
// fallback to standard shared mode if the driver does not support RAW mode.
bool open_shared_audio_client(IMMDevice* device,
                              REFERENCE_TIME hns_dur,
                              IAudioClient** out_client,
                              WAVEFORMATEX** out_wf,
                              HANDLE* out_evt,
                              bool* out_use_event,
                              bool* out_raw) {
    *out_client = nullptr;
    *out_wf = nullptr;
    *out_evt = nullptr;
    *out_use_event = false;
    *out_raw = false;

    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool try_raw = (attempt == 0);
        IAudioClient* client = nullptr;
        WAVEFORMATEX* wf = nullptr;
        HANDLE evt = nullptr;
        bool raw_ok = false;

        if (try_raw) {
            IAudioClient2* client2 = nullptr;
            HRESULT hr = device->Activate(kIID_IAudioClient2, CLSCTX_ALL, nullptr,
                                          reinterpret_cast<void**>(&client2));
            if (FAILED(hr) || !client2) {
                continue; // Retry without RAW
            }
            AudioClientProperties props{};
            props.cbSize = sizeof(AudioClientProperties);
            props.bIsOffload = FALSE;
            props.eCategory = AudioCategory_Other;
            props.Options = AUDCLNT_STREAMOPTIONS_RAW;
            hr = client2->SetClientProperties(&props);
            if (FAILED(hr)) {
                client2->Release();
                continue; // Driver does not support RAW mode -> fallback cleanly
            }
            client = client2;
            raw_ok = true;
        } else {
            HRESULT hr = device->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr,
                                          reinterpret_cast<void**>(&client));
            if (FAILED(hr) || !client) {
                return false;
            }
        }

        HRESULT hr = client->GetMixFormat(&wf);
        if (FAILED(hr) || !wf || classify_format(wf) == SampleFmt::Unknown) {
            if (wf) CoTaskMemFree(wf);
            client->Release();
            if (try_raw) continue;
            return false;
        }

        evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                hns_dur, 0, wf, nullptr);
        bool use_event = SUCCEEDED(hr);
        if (!use_event) {
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, hns_dur, 0, wf, nullptr);
        }
        if (FAILED(hr)) {
            if (evt) CloseHandle(evt);
            CoTaskMemFree(wf);
            client->Release();
            if (try_raw) continue;
            return false;
        }

        if (use_event) {
            client->SetEventHandle(evt);
        }

        *out_client = client;
        *out_wf = wf;
        *out_evt = evt;
        *out_use_event = use_event;
        *out_raw = raw_ok;
        return true;
    }
    return false;
}

} // namespace

WasapiFullDuplexAudio::WasapiFullDuplexAudio() = default;

WasapiFullDuplexAudio::~WasapiFullDuplexAudio() {
    stop();
}

AudioDeviceInfo WasapiFullDuplexAudio::info() const {
    std::lock_guard<std::mutex> lk(info_mtx_);
    return info_;
}

bool WasapiFullDuplexAudio::start(RxCallback on_rx, TxRefCallback on_tx_ref, ErrorCallback on_error) {
    stop();
    on_rx_ = std::move(on_rx);
    on_tx_ref_ = std::move(on_tx_ref);
    on_error_ = std::move(on_error);

    {
        std::lock_guard<std::mutex> lk(info_mtx_);
        info_ = AudioDeviceInfo{};
    }

    stop_requested_.store(false);
    running_.store(true);
    init_stage_.store(0);

    render_thread_ = std::thread(&WasapiFullDuplexAudio::render_loop, this);
    capture_thread_ = std::thread(&WasapiFullDuplexAudio::capture_loop, this);

    // Wait up to 2 seconds for both WASAPI endpoints to initialize
    for (int i = 0; i < 200; ++i) {
        if (init_stage_.load() >= 2) break;
        Sleep(10);
    }

    auto st = info();
    return st.render_ok || st.capture_ok;
}

void WasapiFullDuplexAudio::stop() {
    stop_requested_.store(true);
    if (render_thread_.joinable()) render_thread_.join();
    if (capture_thread_.joinable()) capture_thread_.join();
    running_.store(false);
    tx_active_.store(false);
}

void WasapiFullDuplexAudio::enqueue_tx_audio(const std::vector<float>& samples) {
    if (samples.empty()) return;
    std::lock_guard<std::mutex> lk(tx_mtx_);
    if (tx_read_pos_ >= tx_buf_.size()) {
        tx_buf_ = samples;
        tx_read_pos_ = 0;
    } else {
        // Compact consumed prefix and append
        if (tx_read_pos_ > 0) {
            tx_buf_.erase(tx_buf_.begin(), tx_buf_.begin() + static_cast<std::ptrdiff_t>(tx_read_pos_));
            tx_read_pos_ = 0;
        }
        tx_buf_.insert(tx_buf_.end(), samples.begin(), samples.end());
    }
    tx_active_.store(true);
}

void WasapiFullDuplexAudio::clear_tx_audio() {
    std::lock_guard<std::mutex> lk(tx_mtx_);
    tx_buf_.clear();
    tx_read_pos_ = 0;
    tx_active_.store(false);
}

bool WasapiFullDuplexAudio::is_transmitting() const {
    return tx_active_.load();
}

float WasapiFullDuplexAudio::tx_progress() const {
    std::lock_guard<std::mutex> lk(tx_mtx_);
    if (tx_buf_.empty() || tx_read_pos_ >= tx_buf_.size()) return 0.0f;
    return static_cast<float>(tx_read_pos_) / static_cast<float>(tx_buf_.size());
}

// ============================================================================
// WASAPI Shared-Mode Render Thread (Default Output Device)
// ============================================================================
void WasapiFullDuplexAudio::render_loop() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_inited = SUCCEEDED(hr);

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    WAVEFORMATEX* wf = nullptr;
    HANDLE evt = nullptr;

    auto cleanup = [&]() {
        if (client) client->Stop();
        if (evt) CloseHandle(evt);
        if (wf) CoTaskMemFree(wf);
        if (render) render->Release();
        if (client) client->Release();
        if (device) device->Release();
        if (enumerator) enumerator->Release();
        if (com_inited) CoUninitialize();
    };

    hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                          kIID_IMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) {
        {
            std::lock_guard<std::mutex> lk(info_mtx_);
            info_.error_msg = "Failed to create WASAPI device enumerator";
        }
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) {
        {
            std::lock_guard<std::mutex> lk(info_mtx_);
            info_.error_msg = "No default audio output device found";
        }
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    std::string dev_name = get_device_friendly_name(device);

    // 40 ms shared-mode buffer; request RAW mode to bypass Windows speaker EQ/enhancements
    REFERENCE_TIME hns_dur = 400000; // 40 ms in 100ns units
    bool use_event = false;
    bool raw_mode = false;
    if (!open_shared_audio_client(device, hns_dur, &client, &wf, &evt, &use_event, &raw_mode)) {
        {
            std::lock_guard<std::mutex> lk(info_mtx_);
            info_.error_msg = "Failed to initialize output audio stream";
        }
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    SampleFmt fmt = classify_format(wf);
    int sr = static_cast<int>(wf->nSamplesPerSec);
    int ch = static_cast<int>(wf->nChannels);

    UINT32 buf_frames = 0;
    client->GetBufferSize(&buf_frames);

    hr = client->GetService(kIID_IAudioRenderClient, reinterpret_cast<void**>(&render));
    if (FAILED(hr) || !render) {
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    // Pre-fill silence and start stream
    BYTE* data = nullptr;
    if (SUCCEEDED(render->GetBuffer(buf_frames, &data)) && data) {
        render->ReleaseBuffer(buf_frames, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    hr = client->Start();
    if (FAILED(hr)) {
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    {
        std::lock_guard<std::mutex> lk(info_mtx_);
        info_.render_ok = true;
        info_.render_raw = raw_mode;
        info_.render_name = dev_name;
        info_.render_sample_rate = sr;
        info_.render_channels = ch;
    }
    init_stage_.fetch_add(1);

    DWORD task_idx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

    std::vector<float> mono_chunk;
    mono_chunk.reserve(buf_frames);

    while (!stop_requested_.load()) {
        if (use_event) {
            WaitForSingleObject(evt, 50);
        } else {
            Sleep(10);
        }
        if (stop_requested_.load()) break;

        UINT32 padding = 0;
        hr = client->GetCurrentPadding(&padding);
        if (FAILED(hr)) {
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED && on_error_) {
                on_error_("Default output device changed or disconnected");
            }
            break;
        }

        UINT32 avail = (buf_frames > padding) ? (buf_frames - padding) : 0;
        if (avail == 0) continue;

        hr = render->GetBuffer(avail, &data);
        if (FAILED(hr) || !data) continue;

        mono_chunk.assign(avail, 0.0f);
        bool had_audio = false;

        {
            std::lock_guard<std::mutex> lk(tx_mtx_);
            if (tx_read_pos_ < tx_buf_.size()) {
                size_t to_copy = std::min<size_t>(avail, tx_buf_.size() - tx_read_pos_);
                std::memcpy(mono_chunk.data(), tx_buf_.data() + tx_read_pos_, to_copy * sizeof(float));
                tx_read_pos_ += to_copy;
                had_audio = true;
                if (tx_read_pos_ >= tx_buf_.size()) {
                    tx_buf_.clear();
                    tx_read_pos_ = 0;
                    tx_active_.store(false);
                }
            } else {
                tx_active_.store(false);
            }
        }

        // Write mono_chunk to all channels in the device's native mix format
        if (!had_audio) {
            render->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
        } else {
            if (fmt == SampleFmt::Float32) {
                auto* out = reinterpret_cast<float*>(data);
                for (UINT32 i = 0; i < avail; ++i) {
                    float s = std::clamp(mono_chunk[i], -1.0f, 1.0f);
                    for (int c = 0; c < ch; ++c) out[i * ch + c] = s;
                }
            } else if (fmt == SampleFmt::Pcm16) {
                auto* out = reinterpret_cast<int16_t*>(data);
                for (UINT32 i = 0; i < avail; ++i) {
                    float s = std::clamp(mono_chunk[i], -1.0f, 1.0f);
                    int16_t v = static_cast<int16_t>(std::lrint(s * 32767.0f));
                    for (int c = 0; c < ch; ++c) out[i * ch + c] = v;
                }
            } else if (fmt == SampleFmt::Pcm32) {
                auto* out = reinterpret_cast<int32_t*>(data);
                for (UINT32 i = 0; i < avail; ++i) {
                    float s = std::clamp(mono_chunk[i], -1.0f, 1.0f);
                    int32_t v = static_cast<int32_t>(std::llround(s * 2147483647.0));
                    for (int c = 0; c < ch; ++c) out[i * ch + c] = v;
                }
            }
            render->ReleaseBuffer(avail, 0);
        }

        // Always feed TX reference (including silence) so AEC tracks TX timeline continuously
        if (on_tx_ref_) {
            on_tx_ref_(mono_chunk.data(), avail, sr);
        }
    }

    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    cleanup();
}

// ============================================================================
// WASAPI Shared-Mode Capture Thread (Default Input Device)
// ============================================================================
void WasapiFullDuplexAudio::capture_loop() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_inited = SUCCEEDED(hr);

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* capture = nullptr;
    WAVEFORMATEX* wf = nullptr;
    HANDLE evt = nullptr;

    auto cleanup = [&]() {
        if (client) client->Stop();
        if (evt) CloseHandle(evt);
        if (wf) CoTaskMemFree(wf);
        if (capture) capture->Release();
        if (client) client->Release();
        if (device) device->Release();
        if (enumerator) enumerator->Release();
        if (com_inited) CoUninitialize();
    };

    hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                          kIID_IMMDeviceEnumerator, reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) {
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
    if (FAILED(hr) || !device) {
        {
            std::lock_guard<std::mutex> lk(info_mtx_);
            if (info_.error_msg.empty()) info_.error_msg = "No default microphone input device found";
        }
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    std::string dev_name = get_device_friendly_name(device);

    // 40 ms shared-mode buffer; request RAW mode to bypass Windows mic noise suppression / APOs
    REFERENCE_TIME hns_dur = 400000; // 40 ms
    bool use_event = false;
    bool raw_mode = false;
    if (!open_shared_audio_client(device, hns_dur, &client, &wf, &evt, &use_event, &raw_mode)) {
        {
            std::lock_guard<std::mutex> lk(info_mtx_);
            if (info_.error_msg.empty()) info_.error_msg = "Failed to initialize microphone stream";
        }
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    SampleFmt fmt = classify_format(wf);
    int sr = static_cast<int>(wf->nSamplesPerSec);
    int ch = static_cast<int>(wf->nChannels);

    hr = client->GetService(kIID_IAudioCaptureClient, reinterpret_cast<void**>(&capture));
    if (FAILED(hr) || !capture) {
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    hr = client->Start();
    if (FAILED(hr)) {
        init_stage_.fetch_add(1);
        cleanup();
        return;
    }

    {
        std::lock_guard<std::mutex> lk(info_mtx_);
        info_.capture_ok = true;
        info_.capture_raw = raw_mode;
        info_.capture_name = dev_name;
        info_.capture_sample_rate = sr;
        info_.capture_channels = ch;
    }
    init_stage_.fetch_add(1);

    DWORD task_idx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

    std::vector<float> mono_buf;
    mono_buf.reserve(2048);

    while (!stop_requested_.load()) {
        if (use_event) {
            WaitForSingleObject(evt, 50);
        } else {
            Sleep(10);
        }
        if (stop_requested_.load()) break;

        UINT32 packet_len = 0;
        hr = capture->GetNextPacketSize(&packet_len);
        if (FAILED(hr)) {
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED && on_error_) {
                on_error_("Default microphone changed or disconnected");
            }
            break;
        }

        while (packet_len > 0 && !stop_requested_.load()) {
            BYTE* data = nullptr;
            UINT32 num_frames = 0;
            DWORD flags = 0;
            hr = capture->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) break;

            mono_buf.resize(num_frames);
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                std::fill(mono_buf.begin(), mono_buf.end(), 0.0f);
            } else {
                const float inv_ch = 1.0f / static_cast<float>(std::max(1, ch));
                if (fmt == SampleFmt::Float32) {
                    const auto* in = reinterpret_cast<const float*>(data);
                    for (UINT32 i = 0; i < num_frames; ++i) {
                        float sum = 0.0f;
                        for (int c = 0; c < ch; ++c) sum += in[i * ch + c];
                        mono_buf[i] = sum * inv_ch;
                    }
                } else if (fmt == SampleFmt::Pcm16) {
                    const auto* in = reinterpret_cast<const int16_t*>(data);
                    for (UINT32 i = 0; i < num_frames; ++i) {
                        float sum = 0.0f;
                        for (int c = 0; c < ch; ++c) sum += static_cast<float>(in[i * ch + c]) / 32768.0f;
                        mono_buf[i] = sum * inv_ch;
                    }
                } else if (fmt == SampleFmt::Pcm32) {
                    const auto* in = reinterpret_cast<const int32_t*>(data);
                    for (UINT32 i = 0; i < num_frames; ++i) {
                        float sum = 0.0f;
                        for (int c = 0; c < ch; ++c) sum += static_cast<float>(in[i * ch + c]) / 2147483648.0f;
                        mono_buf[i] = sum * inv_ch;
                    }
                } else {
                    std::fill(mono_buf.begin(), mono_buf.end(), 0.0f);
                }
            }

            capture->ReleaseBuffer(num_frames);

            if (on_rx_ && num_frames > 0) {
                on_rx_(mono_buf.data(), num_frames, sr);
            }

            hr = capture->GetNextPacketSize(&packet_len);
            if (FAILED(hr)) break;
        }
    }

    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    cleanup();
}

} // namespace sac
