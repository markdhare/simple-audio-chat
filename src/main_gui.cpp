#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>

#include "audio_wasapi.h"
#include "config.h"
#include "modem.h"
#include "protocol.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <deque>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace sac;

// Control IDs
enum CtrlId : int {
    ID_EDIT_NICK = 1001,
    ID_COMBO_BAND,
    ID_COMBO_FEC,
    ID_SLIDER_VOL,
    ID_STATIC_VOL,
    ID_CHK_AEC,
    ID_CHK_LOOPBACK,
    ID_BTN_PING,
    ID_BTN_CLEAR,
    ID_BTN_RECONNECT,
    ID_EDIT_CHAT,
    ID_LIST_PEERS,
    ID_SPECTRUM,
    ID_EDIT_INPUT,
    ID_BTN_SEND,
    ID_STATUSBAR
};

constexpr UINT WM_APP_NEW_PACKET = WM_APP + 1;
constexpr UINT WM_APP_AUDIO_ERR  = WM_APP + 2;
constexpr UINT TIMER_UI_ID       = 1;

// UTF-8 <-> UTF-16 helpers
std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                  nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        s.data(), len, nullptr, nullptr);
    return s;
}

std::string get_window_utf8(HWND h) {
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    GetWindowTextW(h, w.data(), len + 1);
    return wide_to_utf8(w);
}

uint64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string current_time_str() {
    std::time_t t = std::time(nullptr);
    std::tm tm_local{};
    localtime_s(&tm_local, &t);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
                  tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec);
    return buf;
}

struct PendingTx {
    ChatPacket pkt;
    FecProfile profile = FecProfile::MaxReliable;
};

struct AppState {
    HWND hwnd = nullptr;
    HFONT font_ui = nullptr;
    HFONT font_chat = nullptr;
    HFONT font_small = nullptr;

    // Controls
    HWND h_lbl_nick = nullptr;
    HWND h_edit_nick = nullptr;
    HWND h_lbl_band = nullptr;
    HWND h_combo_band = nullptr;
    HWND h_lbl_fec = nullptr;
    HWND h_combo_fec = nullptr;
    HWND h_lbl_vol = nullptr;
    HWND h_slider_vol = nullptr;
    HWND h_static_vol = nullptr;
    HWND h_chk_aec = nullptr;
    HWND h_chk_loopback = nullptr;
    HWND h_btn_ping = nullptr;
    HWND h_btn_clear = nullptr;
    HWND h_btn_reconnect = nullptr;
    HWND h_edit_chat = nullptr;
    HWND h_lbl_peers = nullptr;
    HWND h_list_peers = nullptr;
    HWND h_spectrum = nullptr;
    HWND h_edit_input = nullptr;
    HWND h_btn_send = nullptr;
    HWND h_status = nullptr;

    WNDPROC orig_input_proc = nullptr;

    // App logic
    AppConfig cfg;
    uint16_t node_id = 0;
    uint16_t next_msg_id = 1;
    std::mt19937 rng{std::random_device{}()};

    std::mutex modem_mtx;
    AcousticModem modem;
    WasapiFullDuplexAudio audio;

    std::mutex ui_mtx;
    std::deque<DecodedPacket> rx_queue;
    std::deque<std::string> audio_errors;

    std::deque<PendingTx> tx_queue;
    uint64_t csma_backoff_until_ms = 0;
    bool csma_waiting = false;
    uint64_t last_tx_or_presence_ms = 0;
    uint64_t tx_packets_sent = 0;

    PacketDeduplicator dedup;
    PeerTable peers;
    std::vector<std::string> input_history;
    int history_pos = -1;

    // Cached telemetry for spectrum painter
    ModemTelemetry last_tel;
    bool last_tx_active = false;
    float last_tx_prog = 0.0f;

    int dpi = 96;
    int sc(int px) const { return MulDiv(px, dpi, 96); }
};

AppState* g_app = nullptr;

void append_chat_line(AppState* app, const std::string& line) {
    if (!app || !app->h_edit_chat) return;
    std::string full = "[" + current_time_str() + "] " + line + "\r\n";
    std::wstring w = utf8_to_wide(full);

    // Keep chat log bounded to ~200 KB to remain snappy indefinitely
    int text_len = GetWindowTextLengthW(app->h_edit_chat);
    if (text_len > 150000) {
        SendMessageW(app->h_edit_chat, EM_SETSEL, 0, 50000);
        SendMessageW(app->h_edit_chat, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(L""));
        text_len = GetWindowTextLengthW(app->h_edit_chat);
    }

    SendMessageW(app->h_edit_chat, EM_SETSEL, text_len, text_len);
    SendMessageW(app->h_edit_chat, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(w.c_str()));
    SendMessageW(app->h_edit_chat, EM_SCROLLCARET, 0, 0);
}

void sync_config_to_modem(AppState* app) {
    ModemConfig mcfg;
    mcfg.band = app->cfg.band;
    mcfg.tx_profile = app->cfg.fec_profile;
    mcfg.tx_gain = app->cfg.tx_gain;
    // In Loopback Self-Test mode, disable AEC so our own speaker comes through the air to our mic!
    mcfg.aec_enabled = app->cfg.aec_enabled && !app->cfg.loopback_test;

    std::lock_guard<std::mutex> lk(app->modem_mtx);
    app->modem.set_config(mcfg);
}

void refresh_peer_list(AppState* app) {
    uint64_t t = now_ms();
    app->peers.prune_stale(t, 180000);
    auto list = app->peers.list();

    SendMessageW(app->h_list_peers, WM_SETREDRAW, FALSE, 0);
    SendMessageW(app->h_list_peers, LB_RESETCONTENT, 0, 0);

    // First entry: local user
    char self_buf[96];
    std::snprintf(self_buf, sizeof(self_buf), "* %s (you, #%04X)",
                  app->cfg.nickname.c_str(), app->node_id);
    std::wstring wself = utf8_to_wide(self_buf);
    SendMessageW(app->h_list_peers, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wself.c_str()));

    for (const auto& p : list) {
        if (p.node_id == app->node_id && !app->cfg.loopback_test) continue;
        uint64_t age_s = (t >= p.last_seen_ms) ? ((t - p.last_seen_ms) / 1000) : 0;
        char buf[128];
        std::snprintf(buf, sizeof(buf), "  %s  (%.0fdB, %llus)",
                      p.nickname.c_str(), p.last_snr_db, static_cast<unsigned long long>(age_s));
        std::wstring wp = utf8_to_wide(buf);
        SendMessageW(app->h_list_peers, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wp.c_str()));
    }

    SendMessageW(app->h_list_peers, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(app->h_list_peers, nullptr, FALSE);

    char hdr[64];
    std::snprintf(hdr, sizeof(hdr), "Room Peers (%zu online)", list.size() + 1);
    SetWindowTextW(app->h_lbl_peers, utf8_to_wide(hdr).c_str());
}

void update_status_bar(AppState* app) {
    if (!app->h_status) return;
    auto ainfo = app->audio.info();

    char p0[160], p1[160], p2[160];
    if (ainfo.render_ok) {
        std::snprintf(p0, sizeof(p0), "Out: %s (%.1f kHz%s)",
                      ainfo.render_name.c_str(), ainfo.render_sample_rate / 1000.0,
                      ainfo.render_raw ? ", RAW" : "");
    } else {
        std::snprintf(p0, sizeof(p0), "Out: [Disconnected]");
    }
    if (ainfo.capture_ok) {
        std::snprintf(p1, sizeof(p1), "In: %s (%.1f kHz%s)",
                      ainfo.capture_name.c_str(), ainfo.capture_sample_rate / 1000.0,
                      ainfo.capture_raw ? ", RAW" : "");
    } else {
        std::snprintf(p1, sizeof(p1), "In: [Disconnected]");
    }
    std::snprintf(p2, sizeof(p2), "RX: %llu | TX: %llu | RS Fixed: %lluB | Q: %zu",
                  static_cast<unsigned long long>(app->last_tel.packets_decoded),
                  static_cast<unsigned long long>(app->tx_packets_sent),
                  static_cast<unsigned long long>(app->last_tel.total_rs_bytes_fixed),
                  app->tx_queue.size());

    SendMessageW(app->h_status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(utf8_to_wide(p0).c_str()));
    SendMessageW(app->h_status, SB_SETTEXTW, 1, reinterpret_cast<LPARAM>(utf8_to_wide(p1).c_str()));
    SendMessageW(app->h_status, SB_SETTEXTW, 2, reinterpret_cast<LPARAM>(utf8_to_wide(p2).c_str()));
}

void queue_tx_packet(AppState* app, const ChatPacket& pkt, bool random_initial_delay = false) {
    PendingTx item;
    item.pkt = pkt;
    item.profile = app->cfg.fec_profile;
    app->tx_queue.push_back(std::move(item));
    if (random_initial_delay) {
        std::uniform_int_distribution<uint64_t> dist(350, 1400);
        uint64_t target = now_ms() + dist(app->rng);
        if (target > app->csma_backoff_until_ms) {
            app->csma_backoff_until_ms = target;
        }
    }
}

void send_user_message(AppState* app) {
    std::string text = get_window_utf8(app->h_edit_input);
    // Trim trailing/leading whitespace
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) {
        text.pop_back();
    }
    if (text.empty()) return;

    // Refresh nickname from edit box
    std::string nick = get_window_utf8(app->h_edit_nick);
    while (!nick.empty() && nick.back() == ' ') nick.pop_back();
    if (nick.empty()) nick = "User";
    app->cfg.nickname = truncate_utf8(nick, MAX_NICK_BYTES);

    // Record in input history
    if (app->input_history.empty() || app->input_history.back() != text) {
        app->input_history.push_back(text);
        if (app->input_history.size() > 50) app->input_history.erase(app->input_history.begin());
    }
    app->history_pos = -1;
    SetWindowTextW(app->h_edit_input, L"");

    auto ainfo = app->audio.info();
    if (!ainfo.render_ok) {
        append_chat_line(app, "* Cannot send: no default audio output device connected.");
        return;
    }

    auto pkts = make_chat_packets(app->node_id, app->next_msg_id, app->cfg.nickname, text);
    for (const auto& p : pkts) {
        app->dedup.mark_own_sent(p.node_id, p.msg_id, p.frag_index);
        queue_tx_packet(app, p, false);
    }

    if (pkts.size() == 1) {
        append_chat_line(app, app->cfg.nickname + " (you): " + text);
    } else {
        char buf[64];
        std::snprintf(buf, sizeof(buf), " (queued in %zu packets)", pkts.size());
        append_chat_line(app, app->cfg.nickname + " (you): " + text + buf);
    }
    app->last_tx_or_presence_ms = now_ms();
}

void send_ping_room(AppState* app) {
    std::string nick = get_window_utf8(app->h_edit_nick);
    if (!nick.empty()) app->cfg.nickname = truncate_utf8(nick, MAX_NICK_BYTES);

    ChatPacket p;
    p.type = PacketType::Ping;
    p.node_id = app->node_id;
    p.msg_id = app->next_msg_id++;
    p.nickname = app->cfg.nickname;
    p.body = "ping";
    app->dedup.mark_own_sent(p.node_id, p.msg_id, 0);
    queue_tx_packet(app, p, false);
    append_chat_line(app, "* Sending room PING on " + std::string(get_band_spec(app->cfg.band).name) + "...");
    app->last_tx_or_presence_ms = now_ms();
}

void start_audio_engine(AppState* app) {
    app->audio.stop();
    {
        std::lock_guard<std::mutex> lk(app->modem_mtx);
        app->modem.reset_rx();
    }
    sync_config_to_modem(app);

    bool ok = app->audio.start(
        // RX capture callback
        [app](const float* samples, size_t count, int sr) {
            std::lock_guard<std::mutex> lk(app->modem_mtx);
            app->modem.process_rx(samples, count, sr, [app](const DecodedPacket& dp) {
                {
                    std::lock_guard<std::mutex> ulk(app->ui_mtx);
                    app->rx_queue.push_back(dp);
                }
                if (app->hwnd) {
                    PostMessageW(app->hwnd, WM_APP_NEW_PACKET, 0, 0);
                }
            });
        },
        // TX reference callback (for Full-Duplex NLMS AEC)
        [app](const float* samples, size_t count, int sr) {
            std::lock_guard<std::mutex> lk(app->modem_mtx);
            app->modem.feed_tx_reference(samples, count, sr);
        },
        // Audio error / device disconnect callback
        [app](const std::string& err) {
            {
                std::lock_guard<std::mutex> ulk(app->ui_mtx);
                app->audio_errors.push_back(err);
            }
            if (app->hwnd) {
                PostMessageW(app->hwnd, WM_APP_AUDIO_ERR, 0, 0);
            }
        });

    auto ainfo = app->audio.info();
    if (ok && ainfo.render_ok && ainfo.capture_ok) {
        char msg[320];
        std::snprintf(msg, sizeof(msg),
                      "* Full-duplex audio active | Out: %s (%.1f kHz%s) | In: %s (%.1f kHz%s)",
                      ainfo.render_name.c_str(), ainfo.render_sample_rate / 1000.0,
                      ainfo.render_raw ? ", RAW" : "",
                      ainfo.capture_name.c_str(), ainfo.capture_sample_rate / 1000.0,
                      ainfo.capture_raw ? ", RAW" : "");
        append_chat_line(app, msg);

        if (!ainfo.capture_raw) {
            append_chat_line(app,
                "* Note: Mic driver did not accept WASAPI RAW mode; if ultrasonic RX is weak, "
                "disable Microphone Audio Enhancements in Windows Sound Settings.");
        }

        if ((ainfo.render_sample_rate < 44100 || ainfo.capture_sample_rate < 44100) &&
            app->cfg.band != FrequencyBand::AudibleTest) {
            append_chat_line(app,
                "* WARNING: Audio hardware sample rate is below 44.1 kHz (e.g., Bluetooth Hands-Free). "
                "Near-ultrasonic tones require >= 44.1 kHz. Switch to 'Audible Test' band or a 48 kHz mic/speaker.");
        }
    } else {
        std::string err = ainfo.error_msg.empty() ? "Could not open both default audio input and output." : ainfo.error_msg;
        append_chat_line(app, "* Audio warning: " + err);
    }
    update_status_bar(app);
}

void handle_incoming_packets(AppState* app) {
    std::deque<DecodedPacket> batch;
    {
        std::lock_guard<std::mutex> lk(app->ui_mtx);
        batch.swap(app->rx_queue);
    }

    uint64_t t = now_ms();
    for (const auto& dp : batch) {
        const auto& p = dp.packet;
        bool is_self = (p.node_id == app->node_id) || app->dedup.is_own_sent(p.node_id, p.msg_id, p.frag_index);

        if (is_self && !app->cfg.loopback_test) {
            // Silently ignore own acoustic echo in normal multi-user operation
            continue;
        }

        if (!is_self && app->dedup.check_and_mark(p.node_id, p.msg_id, p.frag_index)) {
            continue; // Duplicate packet
        }

        app->peers.update(p.node_id, p.nickname, dp.snr_db, t);

        char meta[96];
        if (dp.rs_corrected_bytes > 0) {
            std::snprintf(meta, sizeof(meta), "  [SNR %.0fdB, RS fixed %dB]",
                          dp.snr_db, dp.rs_corrected_bytes);
        } else {
            std::snprintf(meta, sizeof(meta), "  [SNR %.0fdB]", dp.snr_db);
        }

        std::string tag = is_self ? " [LOOPBACK OK]" : "";
        std::string frag_prefix;
        if (p.frag_total > 1) {
            char fb[16];
            std::snprintf(fb, sizeof(fb), "[%u/%u] ", p.frag_index + 1, p.frag_total);
            frag_prefix = fb;
        }

        switch (p.type) {
            case PacketType::Chat:
                append_chat_line(app, p.nickname + tag + ": " + frag_prefix + p.body + meta);
                break;
            case PacketType::Presence:
                append_chat_line(app, "* " + p.nickname + tag + " is in the room" + meta);
                break;
            case PacketType::Leave:
                app->peers.remove(p.node_id);
                append_chat_line(app, "* " + p.nickname + " left the room.");
                break;
            case PacketType::Ping:
                append_chat_line(app, "* PING from " + p.nickname + tag + meta);
                if (!is_self) {
                    // Auto-reply PONG with random CSMA backoff so multiple peers don't collide
                    ChatPacket pong;
                    pong.type = PacketType::Pong;
                    pong.node_id = app->node_id;
                    pong.msg_id = app->next_msg_id++;
                    pong.nickname = app->cfg.nickname;
                    pong.body = "pong";
                    app->dedup.mark_own_sent(pong.node_id, pong.msg_id, 0);
                    queue_tx_packet(app, pong, true);
                }
                break;
            case PacketType::Pong:
                append_chat_line(app, "* PONG from " + p.nickname + tag + meta);
                break;
        }
    }

    refresh_peer_list(app);
    update_status_bar(app);
}

void tick_csma_and_ui(AppState* app) {
    // 1. Snapshot modem telemetry
    {
        std::lock_guard<std::mutex> lk(app->modem_mtx);
        app->last_tel = app->modem.telemetry();
    }
    app->last_tx_active = app->audio.is_transmitting();
    app->last_tx_prog = app->audio.tx_progress();

    uint64_t t = now_ms();

    // 2. Periodic polite presence beacon (every 90s if idle and not in loopback mode)
    if (app->cfg.auto_presence && !app->cfg.loopback_test &&
        app->audio.info().render_ok && app->tx_queue.empty() &&
        !app->last_tx_active && !app->last_tel.channel_busy) {
        if (t > app->last_tx_or_presence_ms + 90000) {
            ChatPacket pres;
            pres.type = PacketType::Presence;
            pres.node_id = app->node_id;
            pres.msg_id = app->next_msg_id++;
            pres.nickname = app->cfg.nickname;
            app->dedup.mark_own_sent(pres.node_id, pres.msg_id, 0);
            queue_tx_packet(app, pres, true);
            app->last_tx_or_presence_ms = t;
        }
    }

    // 3. CSMA/CA Transmit Scheduler (listen-before-talk with random backoff)
    if (!app->tx_queue.empty() && !app->last_tx_active) {
        auto ainfo = app->audio.info();
        if (ainfo.render_ok) {
            bool busy = app->last_tel.channel_busy && !app->cfg.loopback_test;
            if (busy) {
                // Channel busy: pick a fresh random backoff window once channel clears
                std::uniform_int_distribution<uint64_t> dist(250, 850);
                app->csma_backoff_until_ms = t + dist(app->rng);
                app->csma_waiting = true;
            } else if (t >= app->csma_backoff_until_ms) {
                app->csma_waiting = false;
                PendingTx next = std::move(app->tx_queue.front());
                app->tx_queue.pop_front();

                std::vector<float> wav;
                {
                    std::lock_guard<std::mutex> lk(app->modem_mtx);
                    wav = app->modem.modulate(next.pkt, ainfo.render_sample_rate,
                                              next.profile, app->cfg.tx_gain);
                }
                if (!wav.empty()) {
                    app->audio.enqueue_tx_audio(wav);
                    app->tx_packets_sent += 1;
                    // Add brief inter-frame gap before next queued chunk
                    app->csma_backoff_until_ms = t + 350;
                }
            } else {
                app->csma_waiting = true;
            }
        }
    } else {
        app->csma_waiting = false;
    }

    // 4. Repaint live 16-tone ultrasonic spectrum panel
    if (app->h_spectrum) {
        InvalidateRect(app->h_spectrum, nullptr, FALSE);
    }

    // 5. Refresh status bar & peers periodically (~1 Hz)
    static uint64_t last_slow_ui = 0;
    if (t - last_slow_ui >= 500) {
        last_slow_ui = t;
        update_status_bar(app);
        refresh_peer_list(app);
    }
}

// ============================================================================
// Custom Double-Buffered Live 16-Tone Ultrasonic Spectrum & Status Visualizer
// ============================================================================
LRESULT CALLBACK SpectrumWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;

        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
        HGDIOBJ old_bmp = SelectObject(mem, bmp);

        // Dark telemetry card background
        HBRUSH bg = CreateSolidBrush(RGB(20, 24, 33));
        FillRect(mem, &rc, bg);
        DeleteObject(bg);

        // Subtle border
        HPEN border_pen = CreatePen(PS_SOLID, 1, RGB(52, 62, 82));
        HGDIOBJ old_pen = SelectObject(mem, border_pen);
        HGDIOBJ old_br = SelectObject(mem, GetStockObject(NULL_BRUSH));
        Rectangle(mem, 0, 0, w, h);
        SelectObject(mem, old_br);
        SelectObject(mem, old_pen);
        DeleteObject(border_pen);

        if (g_app) {
            SetBkMode(mem, TRANSPARENT);
            HGDIOBJ old_font = SelectObject(mem, g_app->font_small);

            BandSpec bspec = get_band_spec(g_app->cfg.band);
            char title[96];
            std::snprintf(title, sizeof(title), "%.1f-%.1f kHz LIVE 16-FSK BAND",
                          bspec.f_start_hz / 1000.0f, bspec.f_end_hz / 1000.0f);
            SetTextColor(mem, RGB(160, 185, 215));
            RECT rt = {8, 6, w - 8, 24};
            DrawTextW(mem, utf8_to_wide(title).c_str(), -1, &rt, DT_LEFT | DT_SINGLELINE);

            // Draw 16 frequency tone bars
            int bar_top = 26;
            int bar_bottom = std::max(bar_top + 20, h - 54);
            int bar_h = bar_bottom - bar_top;
            int pad_x = 10;
            int usable_w = std::max(16, w - 2 * pad_x);
            int step_w = usable_w / NUM_TONES;
            int bar_w = std::max(3, step_w - 3);

            // Grid baseline
            HPEN grid_pen = CreatePen(PS_SOLID, 1, RGB(38, 46, 62));
            SelectObject(mem, grid_pen);
            MoveToEx(mem, pad_x, bar_bottom, nullptr);
            LineTo(mem, w - pad_x, bar_bottom);
            MoveToEx(mem, pad_x, bar_top + bar_h / 2, nullptr);
            LineTo(mem, w - pad_x, bar_top + bar_h / 2);
            DeleteObject(grid_pen);

            for (int k = 0; k < NUM_TONES; ++k) {
                float lvl = std::clamp(g_app->last_tel.tone_levels[k], 0.0f, 1.0f);
                int bh = static_cast<int>(lvl * bar_h);
                int x0 = pad_x + k * step_w;
                RECT rb = {x0, bar_bottom - std::max(2, bh), x0 + bar_w, bar_bottom};

                COLORREF col = RGB(45, 175, 160);
                if (g_app->last_tx_active) {
                    col = RGB(240, 165, 55);
                } else if (g_app->last_tel.rx_state != RxState::Idle) {
                    col = (lvl > 0.55f) ? RGB(85, 240, 195) : RGB(55, 160, 210);
                } else if (lvl > 0.65f) {
                    col = RGB(100, 235, 165);
                }
                HBRUSH br = CreateSolidBrush(col);
                FillRect(mem, &rb, br);
                DeleteObject(br);
            }

            // Progress bar (RX or TX)
            int prog_y = bar_bottom + 6;
            RECT rprog_bg = {pad_x, prog_y, w - pad_x, prog_y + 7};
            HBRUSH pbg = CreateSolidBrush(RGB(35, 42, 56));
            FillRect(mem, &rprog_bg, pbg);
            DeleteObject(pbg);

            float prog = 0.0f;
            COLORREF pcol = RGB(60, 180, 140);
            const char* state_str = "IDLE (Listening)";
            if (g_app->last_tx_active) {
                prog = g_app->last_tx_prog;
                pcol = RGB(240, 165, 55);
                state_str = "TRANSMITTING (Full-Duplex)";
            } else if (g_app->last_tel.rx_state == RxState::ReceivingHeader) {
                prog = 0.10f;
                pcol = RGB(80, 210, 250);
                state_str = "RX SYNC (Decoding Header)";
            } else if (g_app->last_tel.rx_state == RxState::ReceivingPayload) {
                prog = g_app->last_tel.rx_progress;
                pcol = RGB(75, 235, 165);
                state_str = "RECEIVING PACKET";
            } else if (g_app->csma_waiting) {
                pcol = RGB(220, 190, 70);
                state_str = "TX WAITING (CSMA Backoff)";
            } else if (g_app->last_tel.channel_busy) {
                state_str = "CHANNEL BUSY";
            }

            if (prog > 0.0f) {
                int pw = static_cast<int>(std::clamp(prog, 0.0f, 1.0f) * (w - 2 * pad_x));
                RECT rpf = {pad_x, prog_y, pad_x + pw, prog_y + 7};
                HBRUSH pfg = CreateSolidBrush(pcol);
                FillRect(mem, &rpf, pfg);
                DeleteObject(pfg);
            }

            // Status lines
            SetTextColor(mem, pcol);
            RECT rs1 = {pad_x, prog_y + 11, w - pad_x, prog_y + 27};
            DrawTextW(mem, utf8_to_wide(state_str).c_str(), -1, &rs1, DT_LEFT | DT_SINGLELINE);

            char info_line[128];
            std::snprintf(info_line, sizeof(info_line),
                          "Band: %.0fdB | Floor: %.0fdB | SNR: %.0fdB",
                          g_app->last_tel.band_rms_db,
                          g_app->last_tel.noise_floor_db,
                          g_app->last_tel.current_snr_db);
            SetTextColor(mem, RGB(150, 165, 185));
            RECT rs2 = {pad_x, prog_y + 28, w - pad_x, h - 4};
            DrawTextW(mem, utf8_to_wide(info_line).c_str(), -1, &rs2, DT_LEFT | DT_SINGLELINE);

            SelectObject(mem, old_font);
        }

        BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old_bmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Subclass input box so Enter sends message cleanly and Up/Down recall history
LRESULT CALLBACK InputEditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_KEYDOWN && g_app) {
        if (wp == VK_RETURN) {
            send_user_message(g_app);
            return 0;
        }
        if (wp == VK_UP && !g_app->input_history.empty()) {
            if (g_app->history_pos < 0) {
                g_app->history_pos = static_cast<int>(g_app->input_history.size()) - 1;
            } else if (g_app->history_pos > 0) {
                g_app->history_pos -= 1;
            }
            std::wstring w = utf8_to_wide(g_app->input_history[g_app->history_pos]);
            SetWindowTextW(hwnd, w.c_str());
            SendMessageW(hwnd, EM_SETSEL, w.size(), w.size());
            return 0;
        }
        if (wp == VK_DOWN && !g_app->input_history.empty() && g_app->history_pos >= 0) {
            if (g_app->history_pos + 1 < static_cast<int>(g_app->input_history.size())) {
                g_app->history_pos += 1;
                std::wstring w = utf8_to_wide(g_app->input_history[g_app->history_pos]);
                SetWindowTextW(hwnd, w.c_str());
                SendMessageW(hwnd, EM_SETSEL, w.size(), w.size());
            } else {
                g_app->history_pos = -1;
                SetWindowTextW(hwnd, L"");
            }
            return 0;
        }
    }
    if (msg == WM_CHAR && wp == VK_RETURN) {
        return 0; // Suppress system ding on Enter
    }
    return CallWindowProcW(g_app->orig_input_proc, hwnd, msg, wp, lp);
}

void layout_controls(AppState* app, int cw, int ch) {
    if (!app || !app->h_edit_chat) return;
    int m = app->sc(8);
    int row_h = app->sc(24);
    int y1 = m;
    int y2 = y1 + row_h + app->sc(6);

    // Row 1: Nickname | Band | FEC Profile
    int x = m;
    MoveWindow(app->h_lbl_nick, x, y1 + app->sc(4), app->sc(62), row_h, TRUE); x += app->sc(64);
    MoveWindow(app->h_edit_nick, x, y1, app->sc(125), row_h, TRUE); x += app->sc(133);

    MoveWindow(app->h_lbl_band, x, y1 + app->sc(4), app->sc(38), row_h, TRUE); x += app->sc(40);
    MoveWindow(app->h_combo_band, x, y1, app->sc(215), app->sc(140), TRUE); x += app->sc(223);

    MoveWindow(app->h_lbl_fec, x, y1 + app->sc(4), app->sc(34), row_h, TRUE); x += app->sc(36);
    int fec_w = std::max(app->sc(160), cw - x - m);
    MoveWindow(app->h_combo_fec, x, y1, fec_w, app->sc(120), TRUE);

    // Row 2: TX Vol slider | AEC | Loopback | Ping | Clear | Reconnect
    x = m;
    MoveWindow(app->h_lbl_vol, x, y2 + app->sc(4), app->sc(46), row_h, TRUE); x += app->sc(48);
    MoveWindow(app->h_slider_vol, x, y2, app->sc(105), row_h, TRUE); x += app->sc(107);
    MoveWindow(app->h_static_vol, x, y2 + app->sc(4), app->sc(36), row_h, TRUE); x += app->sc(40);

    MoveWindow(app->h_chk_aec, x, y2 + app->sc(2), app->sc(118), row_h, TRUE); x += app->sc(122);
    MoveWindow(app->h_chk_loopback, x, y2 + app->sc(2), app->sc(132), row_h, TRUE); x += app->sc(138);

    MoveWindow(app->h_btn_ping, x, y2, app->sc(82), row_h, TRUE); x += app->sc(88);
    MoveWindow(app->h_btn_clear, x, y2, app->sc(60), row_h, TRUE); x += app->sc(66);
    MoveWindow(app->h_btn_reconnect, x, y2, app->sc(110), row_h, TRUE);

    // Status bar
    SendMessageW(app->h_status, WM_SIZE, 0, 0);
    RECT sr{};
    GetWindowRect(app->h_status, &sr);
    int status_h = sr.bottom - sr.top;
    int parts[3] = {cw * 38 / 100, cw * 74 / 100, -1};
    SendMessageW(app->h_status, SB_SETPARTS, 3, reinterpret_cast<LPARAM>(parts));

    // Bottom composer row
    int input_h = app->sc(28);
    int input_y = ch - status_h - m - input_h;
    int send_w = app->sc(84);
    MoveWindow(app->h_edit_input, m, input_y, std::max(100, cw - 3 * m - send_w), input_h, TRUE);
    MoveWindow(app->h_btn_send, cw - m - send_w, input_y, send_w, input_h, TRUE);

    // Main middle split: Chat Log (left) + Peers & Spectrum (right)
    int main_y = y2 + row_h + app->sc(8);
    int main_h = std::max(120, input_y - main_y - m);
    int side_w = std::clamp(cw * 30 / 100, app->sc(230), app->sc(310));
    int chat_w = std::max(200, cw - 3 * m - side_w);

    MoveWindow(app->h_edit_chat, m, main_y, chat_w, main_h, TRUE);

    int side_x = m + chat_w + m;
    int lbl_h = app->sc(18);
    int spec_h = std::clamp(main_h * 44 / 100, app->sc(145), app->sc(200));
    int peers_h = std::max(app->sc(60), main_h - spec_h - lbl_h - app->sc(8));

    MoveWindow(app->h_lbl_peers, side_x, main_y, side_w, lbl_h, TRUE);
    MoveWindow(app->h_list_peers, side_x, main_y + lbl_h + 2, side_w, peers_h, TRUE);
    MoveWindow(app->h_spectrum, side_x, main_y + lbl_h + peers_h + app->sc(8), side_w, spec_h, TRUE);
}

void create_gui_controls(AppState* app, HWND hwnd) {
    HINSTANCE hinst = GetModuleHandleW(nullptr);

    auto make_font = [&](const wchar_t* face, int pt, int weight = FW_NORMAL) {
        return CreateFontW(-MulDiv(pt, app->dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
    };

    app->font_ui = make_font(L"Segoe UI", 9);
    app->font_chat = make_font(L"Consolas", 10);
    app->font_small = make_font(L"Segoe UI", 8, FW_SEMIBOLD);

    auto set_ui_font = [&](HWND h) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(app->font_ui), TRUE);
    };

    // Row 1
    app->h_lbl_nick = CreateWindowW(L"STATIC", L"Nickname:", WS_CHILD | WS_VISIBLE,
                                    0, 0, 0, 0, hwnd, nullptr, hinst, nullptr);
    app->h_edit_nick = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT",
                                       utf8_to_wide(app->cfg.nickname).c_str(),
                                       WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                       0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_EDIT_NICK), hinst, nullptr);
    SendMessageW(app->h_edit_nick, EM_SETLIMITTEXT, MAX_NICK_BYTES, 0);

    app->h_lbl_band = CreateWindowW(L"STATIC", L"Band:", WS_CHILD | WS_VISIBLE,
                                    0, 0, 0, 0, hwnd, nullptr, hinst, nullptr);
    app->h_combo_band = CreateWindowW(L"COMBOBOX", L"",
                                      WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                      0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_COMBO_BAND), hinst, nullptr);
    for (int b = 0; b < 4; ++b) {
        auto bs = get_band_spec(static_cast<FrequencyBand>(b));
        SendMessageW(app->h_combo_band, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(utf8_to_wide(bs.name).c_str()));
    }
    SendMessageW(app->h_combo_band, CB_SETCURSEL, static_cast<WPARAM>(app->cfg.band), 0);

    app->h_lbl_fec = CreateWindowW(L"STATIC", L"FEC:", WS_CHILD | WS_VISIBLE,
                                   0, 0, 0, 0, hwnd, nullptr, hinst, nullptr);
    app->h_combo_fec = CreateWindowW(L"COMBOBOX", L"",
                                     WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                     0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_COMBO_FEC), hinst, nullptr);
    for (int p = 0; p < 3; ++p) {
        SendMessageW(app->h_combo_fec, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(utf8_to_wide(fec_profile_name(static_cast<FecProfile>(p))).c_str()));
    }
    SendMessageW(app->h_combo_fec, CB_SETCURSEL, static_cast<WPARAM>(app->cfg.fec_profile), 0);

    // Row 2
    app->h_lbl_vol = CreateWindowW(L"STATIC", L"TX Vol:", WS_CHILD | WS_VISIBLE,
                                   0, 0, 0, 0, hwnd, nullptr, hinst, nullptr);
    app->h_slider_vol = CreateWindowW(TRACKBAR_CLASSW, L"",
                                      WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS,
                                      0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_SLIDER_VOL), hinst, nullptr);
    SendMessageW(app->h_slider_vol, TBM_SETRANGE, TRUE, MAKELPARAM(10, 95));
    int vol_pct = static_cast<int>(std::lround(app->cfg.tx_gain * 100.0f));
    SendMessageW(app->h_slider_vol, TBM_SETPOS, TRUE, vol_pct);

    char vbuf[16];
    std::snprintf(vbuf, sizeof(vbuf), "%d%%", vol_pct);
    app->h_static_vol = CreateWindowW(L"STATIC", utf8_to_wide(vbuf).c_str(), WS_CHILD | WS_VISIBLE,
                                      0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_STATIC_VOL), hinst, nullptr);

    app->h_chk_aec = CreateWindowW(L"BUTTON", L"Full-Duplex AEC",
                                   WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                   0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_CHK_AEC), hinst, nullptr);
    SendMessageW(app->h_chk_aec, BM_SETCHECK, app->cfg.aec_enabled ? BST_CHECKED : BST_UNCHECKED, 0);

    app->h_chk_loopback = CreateWindowW(L"BUTTON", L"Loopback Self-Test",
                                        WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                        0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_CHK_LOOPBACK), hinst, nullptr);
    SendMessageW(app->h_chk_loopback, BM_SETCHECK, app->cfg.loopback_test ? BST_CHECKED : BST_UNCHECKED, 0);

    app->h_btn_ping = CreateWindowW(L"BUTTON", L"Ping Room", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                    0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_BTN_PING), hinst, nullptr);
    app->h_btn_clear = CreateWindowW(L"BUTTON", L"Clear", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                     0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_BTN_CLEAR), hinst, nullptr);
    app->h_btn_reconnect = CreateWindowW(L"BUTTON", L"Reconnect Audio", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                         0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_BTN_RECONNECT), hinst, nullptr);

    // Main chat log
    app->h_edit_chat = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                       WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                       0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_EDIT_CHAT), hinst, nullptr);
    SendMessageW(app->h_edit_chat, WM_SETFONT, reinterpret_cast<WPARAM>(app->font_chat), TRUE);

    // Peers sidebar + live spectrum
    app->h_lbl_peers = CreateWindowW(L"STATIC", L"Room Peers (1 online)", WS_CHILD | WS_VISIBLE,
                                     0, 0, 0, 0, hwnd, nullptr, hinst, nullptr);
    app->h_list_peers = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                        WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOINTEGRALHEIGHT,
                                        0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_LIST_PEERS), hinst, nullptr);

    app->h_spectrum = CreateWindowW(L"SAC_Spectrum", L"", WS_CHILD | WS_VISIBLE,
                                    0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_SPECTRUM), hinst, nullptr);

    // Bottom message input + Send button
    app->h_edit_input = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                        0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_EDIT_INPUT), hinst, nullptr);
    SendMessageW(app->h_edit_input, EM_SETLIMITTEXT, 1024, 0);
    app->orig_input_proc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(app->h_edit_input, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(InputEditProc)));

    app->h_btn_send = CreateWindowW(L"BUTTON", L"Send", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                    0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_BTN_SEND), hinst, nullptr);

    app->h_status = CreateWindowW(STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
                                  0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(ID_STATUSBAR), hinst, nullptr);

    HWND ui_ctrls[] = {
        app->h_lbl_nick, app->h_edit_nick, app->h_lbl_band, app->h_combo_band,
        app->h_lbl_fec, app->h_combo_fec, app->h_lbl_vol, app->h_static_vol,
        app->h_chk_aec, app->h_chk_loopback, app->h_btn_ping, app->h_btn_clear,
        app->h_btn_reconnect, app->h_lbl_peers, app->h_list_peers,
        app->h_edit_input, app->h_btn_send, app->h_status
    };
    for (HWND h : ui_ctrls) set_ui_font(h);
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    AppState* app = g_app;

    switch (msg) {
        case WM_CREATE: {
            app->hwnd = hwnd;
            HDC hdc = GetDC(hwnd);
            app->dpi = GetDeviceCaps(hdc, LOGPIXELSX);
            ReleaseDC(hwnd, hdc);

            create_gui_controls(app, hwnd);

            RECT rc;
            GetClientRect(hwnd, &rc);
            layout_controls(app, rc.right - rc.left, rc.bottom - rc.top);

            append_chat_line(app, "=== simple-audio-chat v1.0 (Near-Ultrasonic 16-FSK + Concatenated FEC) ===");
            append_chat_line(app, "* Default band: " + std::string(get_band_spec(app->cfg.band).name) +
                                  " | FEC: " + fec_profile_name(app->cfg.fec_profile));
            append_chat_line(app, "* Tip: On a single PC, check 'Loopback Self-Test' to test your speaker -> air -> mic path.");

            start_audio_engine(app);
            refresh_peer_list(app);
            SetTimer(hwnd, TIMER_UI_ID, 50, nullptr);
            SetFocus(app->h_edit_input);
            return 0;
        }

        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                layout_controls(app, LOWORD(lp), HIWORD(lp));
            }
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = app ? app->sc(760) : 760;
            mmi->ptMinTrackSize.y = app ? app->sc(460) : 460;
            return 0;
        }

        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(lp) == app->h_slider_vol) {
                int pos = static_cast<int>(SendMessageW(app->h_slider_vol, TBM_GETPOS, 0, 0));
                app->cfg.tx_gain = std::clamp(pos / 100.0f, 0.10f, 0.95f);
                char buf[16];
                std::snprintf(buf, sizeof(buf), "%d%%", pos);
                SetWindowTextW(app->h_static_vol, utf8_to_wide(buf).c_str());
                sync_config_to_modem(app);
            }
            return 0;

        case WM_COMMAND: {
            int id = LOWORD(wp);
            int code = HIWORD(wp);

            if (id == ID_BTN_SEND && code == BN_CLICKED) {
                send_user_message(app);
                SetFocus(app->h_edit_input);
            } else if (id == ID_BTN_PING && code == BN_CLICKED) {
                send_ping_room(app);
                SetFocus(app->h_edit_input);
            } else if (id == ID_BTN_CLEAR && code == BN_CLICKED) {
                SetWindowTextW(app->h_edit_chat, L"");
            } else if (id == ID_BTN_RECONNECT && code == BN_CLICKED) {
                append_chat_line(app, "* Reconnecting Windows default audio devices...");
                start_audio_engine(app);
            } else if (id == ID_COMBO_BAND && code == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(app->h_combo_band, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel <= 3) {
                    app->cfg.band = static_cast<FrequencyBand>(sel);
                    sync_config_to_modem(app);
                    append_chat_line(app, "* Switched frequency band to: " +
                                          std::string(get_band_spec(app->cfg.band).name));
                }
            } else if (id == ID_COMBO_FEC && code == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(app->h_combo_fec, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel <= 2) {
                    app->cfg.fec_profile = static_cast<FecProfile>(sel);
                    sync_config_to_modem(app);
                    append_chat_line(app, "* Switched TX FEC profile to: " +
                                          std::string(fec_profile_name(app->cfg.fec_profile)) +
                                          " (receivers auto-detect all profiles)");
                }
            } else if (id == ID_CHK_AEC && code == BN_CLICKED) {
                app->cfg.aec_enabled = (SendMessageW(app->h_chk_aec, BM_GETCHECK, 0, 0) == BST_CHECKED);
                sync_config_to_modem(app);
                append_chat_line(app, app->cfg.aec_enabled
                                          ? "* Full-Duplex Acoustic Echo Cancellation enabled."
                                          : "* Full-Duplex Acoustic Echo Cancellation disabled.");
            } else if (id == ID_CHK_LOOPBACK && code == BN_CLICKED) {
                app->cfg.loopback_test = (SendMessageW(app->h_chk_loopback, BM_GETCHECK, 0, 0) == BST_CHECKED);
                sync_config_to_modem(app);
                append_chat_line(app, app->cfg.loopback_test
                                          ? "* Loopback Self-Test ON: AEC paused so you can hear & decode your own speaker via your mic."
                                          : "* Loopback Self-Test OFF: Normal multi-user room mode restored.");
            } else if (id == ID_EDIT_NICK && code == EN_KILLFOCUS) {
                std::string nick = get_window_utf8(app->h_edit_nick);
                if (!nick.empty()) {
                    app->cfg.nickname = truncate_utf8(nick, MAX_NICK_BYTES);
                    refresh_peer_list(app);
                }
            }
            return 0;
        }

        case WM_TIMER:
            if (wp == TIMER_UI_ID) {
                tick_csma_and_ui(app);
            }
            return 0;

        case WM_APP_NEW_PACKET:
            handle_incoming_packets(app);
            return 0;

        case WM_APP_AUDIO_ERR: {
            std::deque<std::string> errs;
            {
                std::lock_guard<std::mutex> lk(app->ui_mtx);
                errs.swap(app->audio_errors);
            }
            for (const auto& e : errs) {
                append_chat_line(app, "* Audio event: " + e + " (click 'Reconnect Audio' to rebind).");
            }
            update_status_bar(app);
            return 0;
        }

        case WM_CLOSE: {
            KillTimer(hwnd, TIMER_UI_ID);
            std::string nick = get_window_utf8(app->h_edit_nick);
            if (!nick.empty()) app->cfg.nickname = truncate_utf8(nick, MAX_NICK_BYTES);
            save_config(app->cfg);
            app->audio.stop();
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY:
            if (app->font_ui) DeleteObject(app->font_ui);
            if (app->font_chat) DeleteObject(app->font_chat);
            if (app->font_small) DeleteObject(app->font_small);
            PostQuitMessage(0);
            return 0;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);

    AppState app;
    g_app = &app;
    app.cfg = load_config();

    std::uniform_int_distribution<uint16_t> id_dist(0x1000, 0xFFFE);
    app.node_id = id_dist(app.rng);
    app.next_msg_id = static_cast<uint16_t>(id_dist(app.rng));
    app.last_tx_or_presence_ms = now_ms() - 84000; // First polite presence ~6s after startup

    // Register custom live spectrum child window class
    WNDCLASSW sc{};
    sc.lpfnWndProc = SpectrumWndProc;
    sc.hInstance = hInstance;
    sc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    sc.lpszClassName = L"SAC_Spectrum";
    RegisterClassW(&sc);

    // Register main window class
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"SimpleAudioChatMainWnd";
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0,
        L"SimpleAudioChatMainWnd",
        L"simple-audio-chat — Near-Ultrasonic Multi-User Audio Chat Room",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 920, 600,
        nullptr, nullptr, hInstance, nullptr);

    if (!hwnd) return 1;

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}
