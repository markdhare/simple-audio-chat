#include "config.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <fstream>
#include <sstream>

namespace sac {

namespace {

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::string default_username() {
    wchar_t buf[128] = {};
    DWORD len = 128;
    if (GetUserNameW(buf, &len) && len > 1) {
        std::string u = wide_to_utf8(std::wstring(buf, len - 1));
        if (!u.empty()) return truncate_utf8(u, MAX_NICK_BYTES);
    }
    return "User";
}

bool dir_is_writable(const std::wstring& dir) {
    std::wstring probe = dir + L"\\.sac_write_test.tmp";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                           nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    return false;
}

} // namespace

std::wstring get_config_path() {
    wchar_t exe_path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
        std::wstring p(exe_path);
        size_t slash = p.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            std::wstring exe_dir = p.substr(0, slash);
            if (dir_is_writable(exe_dir)) {
                return exe_dir + L"\\simple-audio-chat.ini";
            }
        }
    }

    // Fallback to %APPDATA%\simple-audio-chat\simple-audio-chat.ini (non-admin)
    wchar_t appdata[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) {
        std::wstring dir = std::wstring(appdata) + L"\\simple-audio-chat";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\simple-audio-chat.ini";
    }
    return L"simple-audio-chat.ini";
}

AppConfig load_config() {
    AppConfig cfg;
    cfg.nickname = default_username();

    std::wstring path = get_config_path();
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return cfg;

    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
        if (s.empty() || s[0] == '#' || s[0] == ';' || s[0] == '[') continue;
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string k = s.substr(0, eq);
        std::string v = s.substr(eq + 1);

        if (k == "nickname" && !v.empty()) {
            cfg.nickname = truncate_utf8(v, MAX_NICK_BYTES);
        } else if (k == "band") {
            int b = std::atoi(v.c_str());
            if (b >= 0 && b <= 3) cfg.band = static_cast<FrequencyBand>(b);
        } else if (k == "fec_profile") {
            int p = std::atoi(v.c_str());
            if (p >= 0 && p <= 2) cfg.fec_profile = static_cast<FecProfile>(p);
        } else if (k == "tx_gain") {
            float g = static_cast<float>(std::atof(v.c_str()));
            cfg.tx_gain = std::clamp(g, 0.05f, 0.95f);
        } else if (k == "aec_enabled") {
            cfg.aec_enabled = (v == "1" || v == "true");
        } else if (k == "loopback_test") {
            cfg.loopback_test = (v == "1" || v == "true");
        } else if (k == "auto_presence") {
            cfg.auto_presence = (v == "1" || v == "true");
        }
    }
    std::fclose(f);
    return cfg;
}

bool save_config(const AppConfig& cfg) {
    std::wstring path = get_config_path();
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;

    std::fprintf(f, "[simple-audio-chat]\r\n");
    std::fprintf(f, "nickname=%s\r\n", truncate_utf8(cfg.nickname, MAX_NICK_BYTES).c_str());
    std::fprintf(f, "band=%d\r\n", static_cast<int>(cfg.band));
    std::fprintf(f, "fec_profile=%d\r\n", static_cast<int>(cfg.fec_profile));
    std::fprintf(f, "tx_gain=%.2f\r\n", std::clamp(cfg.tx_gain, 0.05f, 0.95f));
    std::fprintf(f, "aec_enabled=%d\r\n", cfg.aec_enabled ? 1 : 0);
    std::fprintf(f, "loopback_test=%d\r\n", cfg.loopback_test ? 1 : 0);
    std::fprintf(f, "auto_presence=%d\r\n", cfg.auto_presence ? 1 : 0);
    std::fclose(f);
    return true;
}

} // namespace sac
