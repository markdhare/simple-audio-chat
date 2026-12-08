#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace sac {

static constexpr uint8_t PROTOCOL_VERSION = 1;
static constexpr size_t MAX_NICK_BYTES = 24;
static constexpr size_t MAX_BODY_BYTES = 160;
static constexpr size_t MIN_FRAME_BYTES = 10;
static constexpr size_t MAX_FRAME_BYTES = 215;

enum class PacketType : uint8_t {
    Chat     = 1,
    Presence = 2,
    Leave    = 3,
    Ping     = 4,
    Pong     = 5
};

enum class FecProfile : uint8_t {
    MaxReliable = 0, // Rate 1/2 K=7 Soft-Viterbi + RS(16 parity) + 20ms symbols
    Fast        = 1, // Rate 2/3 K=7 Soft-Viterbi + RS(12 parity) + 20ms symbols
    UltraRobust = 2  // Rate 1/2 K=7 Soft-Viterbi + RS(32 parity) + 40ms symbols
};

struct FecParams {
    size_t rs_parity;
    bool punctured_2_3;
    bool long_symbols; // false = 20ms, true = 40ms
};

FecParams get_fec_params(FecProfile profile);
const char* fec_profile_name(FecProfile profile);

struct ChatPacket {
    PacketType type = PacketType::Chat;
    uint16_t node_id = 0;
    uint16_t msg_id = 0;
    uint8_t frag_index = 0; // 0-based
    uint8_t frag_total = 1; // 1..16
    std::string nickname;
    std::string body;
};

struct DecodedPacket {
    ChatPacket packet;
    FecProfile profile = FecProfile::MaxReliable;
    float snr_db = 0.0f;
    float freq_offset_hz = 0.0f;
    int rs_corrected_bytes = 0;
    bool crc_ok = false;
};

// Serialize/deserialize application frame (including CRC-16)
std::vector<uint8_t> serialize_packet(const ChatPacket& pkt);
bool deserialize_packet(const std::vector<uint8_t>& bytes, ChatPacket& out_pkt);

// Split a long UTF-8 message into valid ChatPacket chunks without cutting UTF-8 codepoints
std::vector<ChatPacket> make_chat_packets(uint16_t node_id,
                                          uint16_t& next_msg_id,
                                          const std::string& nickname,
                                          const std::string& message);

// UTF-8 safe truncation to max byte count
std::string truncate_utf8(const std::string& s, size_t max_bytes);

// Deduplication ring buffer for (node_id, msg_id, frag_index)
class PacketDeduplicator {
public:
    explicit PacketDeduplicator(size_t max_entries = 256) : max_entries_(max_entries) {}
    // Returns true if already seen; otherwise records it and returns false.
    bool check_and_mark(uint16_t node_id, uint16_t msg_id, uint8_t frag_index);
    // Mark a locally sent packet so self-echoes can be recognized.
    void mark_own_sent(uint16_t node_id, uint16_t msg_id, uint8_t frag_index);
    bool is_own_sent(uint16_t node_id, uint16_t msg_id, uint8_t frag_index) const;
    void clear();

private:
    static uint64_t make_key(uint16_t node_id, uint16_t msg_id, uint8_t frag_index) {
        return (static_cast<uint64_t>(node_id) << 24) |
               (static_cast<uint64_t>(msg_id) << 8) |
               static_cast<uint64_t>(frag_index);
    }
    size_t max_entries_;
    std::deque<uint64_t> seen_;
    std::deque<uint64_t> own_sent_;
};

// Active room peer tracker
struct PeerInfo {
    uint16_t node_id = 0;
    std::string nickname;
    float last_snr_db = 0.0f;
    uint64_t last_seen_ms = 0;
    int packets_rx = 0;
};

class PeerTable {
public:
    void update(uint16_t node_id, const std::string& nickname, float snr_db, uint64_t now_ms);
    void remove(uint16_t node_id);
    void prune_stale(uint64_t now_ms, uint64_t timeout_ms = 180000);
    std::vector<PeerInfo> list() const;
    void clear();

private:
    std::map<uint16_t, PeerInfo> peers_;
};

} // namespace sac
