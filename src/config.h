#pragma once

#include "modem.h"
#include "protocol.h"

#include <string>

namespace sac {

struct AppConfig {
    std::string nickname;
    FrequencyBand band = FrequencyBand::NearUltrasonic;
    FecProfile fec_profile = FecProfile::MaxReliable;
    float tx_gain = 0.60f;
    bool aec_enabled = true;
    bool loopback_test = false;
    bool auto_presence = true;
};

// Returns path to INI config (next to .exe if writable, else %APPDATA%\simple-audio-chat\config.ini)
std::wstring get_config_path();

// Load settings (fills sensible defaults like Windows username if missing)
AppConfig load_config();

// Save settings non-destructively (no admin privileges required)
bool save_config(const AppConfig& cfg);

} // namespace sac
