#include "../src/modem.h"
#include "../src/protocol.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace sac;

// Tiny CLI helper for C++ <-> JS interop verification:
//   interop_helper encode <band> <profile> <nick> <body> <out.f32>
//   interop_helper decode <band> <in.f32>
int main(int argc, char** argv) {
    if (argc < 4) return 2;
    std::string mode = argv[1];
    int band_i = std::atoi(argv[2]);

    ModemConfig cfg;
    cfg.band = static_cast<FrequencyBand>(band_i);
    cfg.aec_enabled = false;
    AcousticModem modem(cfg);

    if (mode == "encode" && argc >= 7) {
        int prof_i = std::atoi(argv[3]);
        ChatPacket pkt;
        pkt.type = PacketType::Chat;
        pkt.node_id = 0x5A1C;
        pkt.msg_id = static_cast<uint16_t>(100 + prof_i);
        pkt.nickname = argv[4];
        pkt.body = argv[5];

        auto wav = modem.modulate(pkt, 48000, static_cast<FecProfile>(prof_i), 0.65f);
        std::ofstream f(argv[6], std::ios::binary);
        f.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size() * sizeof(float)));
        return f.good() ? 0 : 1;
    }

    if (mode == "decode" && argc >= 4) {
        std::ifstream f(argv[3], std::ios::binary | std::ios::ate);
        if (!f) return 1;
        auto sz = f.tellg();
        f.seekg(0);
        std::vector<float> audio(static_cast<size_t>(sz) / sizeof(float));
        f.read(reinterpret_cast<char*>(audio.data()), sz);

        // Pad silence around audio and feed in 10ms chunks
        std::vector<float> full(12000, 0.0f);
        full.insert(full.end(), audio.begin(), audio.end());
        full.insert(full.end(), 24000, 0.0f);

        int found = 0;
        for (size_t i = 0; i < full.size(); i += 480) {
            size_t n = std::min<size_t>(480, full.size() - i);
            modem.process_rx(full.data() + i, n, 48000, [&](const DecodedPacket& dp) {
                std::printf("OK|%s|%s|%d|%.1f|%d\n",
                            dp.packet.nickname.c_str(),
                            dp.packet.body.c_str(),
                            static_cast<int>(dp.profile),
                            dp.snr_db,
                            dp.rs_corrected_bytes);
                ++found;
            });
        }
        return found > 0 ? 0 : 1;
    }

    return 2;
}
