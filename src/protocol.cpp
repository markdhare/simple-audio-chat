#include "protocol.h"
#include "fec.h"

#include <algorithm>

namespace sac {

FecParams get_fec_params(FecProfile profile) {
    switch (profile) {
        case FecProfile::Fast:
            return {12, true, false};
        case FecProfile::UltraRobust:
            return {32, false, true};
        case FecProfile::MaxReliable:
        default:
            return {16, false, false};
    }
}

const char* fec_profile_name(FecProfile profile) {
    switch (profile) {
        case FecProfile::Fast:        return "Fast (2/3 Viterbi + RS-12)";
        case FecProfile::UltraRobust: return "Ultra Long-Range (1/2 Viterbi + RS-32, 40ms)";
        case FecProfile::MaxReliable:
        default:                      return "Max FEC (1/2 Viterbi + RS-16)";
    }
}

std::string truncate_utf8(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t len = max_bytes;
    // Back up past any UTF-8 continuation bytes (10xxxxxx)
    while (len > 0 && (static_cast<uint8_t>(s[len]) & 0xC0) == 0x80) {
        --len;
    }
    return s.substr(0, len);
}

std::vector<uint8_t> serialize_packet(const ChatPacket& pkt) {
    std::string nick = truncate_utf8(pkt.nickname, MAX_NICK_BYTES);
    std::string body = truncate_utf8(pkt.body, MAX_BODY_BYTES);

    std::vector<uint8_t> buf;
    buf.reserve(8 + nick.size() + body.size() + 2);

    uint8_t ver_type = static_cast<uint8_t>(((PROTOCOL_VERSION & 0x0F) << 4) |
                                            (static_cast<uint8_t>(pkt.type) & 0x0F));
    buf.push_back(ver_type);
    buf.push_back(static_cast<uint8_t>((pkt.node_id >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(pkt.node_id & 0xFF));
    buf.push_back(static_cast<uint8_t>((pkt.msg_id >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(pkt.msg_id & 0xFF));

    uint8_t total_clamped = static_cast<uint8_t>(std::clamp<int>(pkt.frag_total, 1, 16));
    uint8_t idx_clamped = static_cast<uint8_t>(std::min<int>(pkt.frag_index, total_clamped - 1));
    uint8_t frag_byte = static_cast<uint8_t>(((idx_clamped & 0x0F) << 4) |
                                             ((total_clamped - 1) & 0x0F));
    buf.push_back(frag_byte);

    buf.push_back(static_cast<uint8_t>(nick.size()));
    buf.insert(buf.end(), nick.begin(), nick.end());

    buf.push_back(static_cast<uint8_t>(body.size()));
    buf.insert(buf.end(), body.begin(), body.end());

    uint16_t crc = crc16_ccitt(buf.data(), buf.size());
    buf.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>(crc & 0xFF));
    return buf;
}

bool deserialize_packet(const std::vector<uint8_t>& bytes, ChatPacket& out_pkt) {
    if (bytes.size() < MIN_FRAME_BYTES || bytes.size() > MAX_FRAME_BYTES) {
        return false;
    }

    // Verify CRC-16 first
    uint16_t expected_crc = crc16_ccitt(bytes.data(), bytes.size() - 2);
    uint16_t actual_crc = (static_cast<uint16_t>(bytes[bytes.size() - 2]) << 8) |
                           static_cast<uint16_t>(bytes[bytes.size() - 1]);
    if (expected_crc != actual_crc) {
        return false;
    }

    uint8_t ver = (bytes[0] >> 4) & 0x0F;
    uint8_t type_raw = bytes[0] & 0x0F;
    if (ver != PROTOCOL_VERSION) return false;
    if (type_raw < 1 || type_raw > 5) return false;

    size_t pos = 1;
    ChatPacket pkt;
    pkt.type = static_cast<PacketType>(type_raw);
    pkt.node_id = (static_cast<uint16_t>(bytes[pos]) << 8) | bytes[pos + 1];
    pos += 2;
    pkt.msg_id = (static_cast<uint16_t>(bytes[pos]) << 8) | bytes[pos + 1];
    pos += 2;

    uint8_t frag_byte = bytes[pos++];
    pkt.frag_index = (frag_byte >> 4) & 0x0F;
    pkt.frag_total = (frag_byte & 0x0F) + 1;
    if (pkt.frag_index >= pkt.frag_total) return false;

    if (pos >= bytes.size() - 2) return false;
    uint8_t nick_len = bytes[pos++];
    if (nick_len > MAX_NICK_BYTES || pos + nick_len >= bytes.size() - 2) return false;
    pkt.nickname.assign(reinterpret_cast<const char*>(bytes.data() + pos), nick_len);
    pos += nick_len;

    uint8_t body_len = bytes[pos++];
    if (body_len > MAX_BODY_BYTES || pos + body_len + 2 != bytes.size()) return false;
    pkt.body.assign(reinterpret_cast<const char*>(bytes.data() + pos), body_len);

    out_pkt = std::move(pkt);
    return true;
}

std::vector<ChatPacket> make_chat_packets(uint16_t node_id,
                                          uint16_t& next_msg_id,
                                          const std::string& nickname,
                                          const std::string& message) {
    std::string nick = truncate_utf8(nickname, MAX_NICK_BYTES);
    std::vector<std::string> chunks;

    size_t offset = 0;
    while (offset < message.size() && chunks.size() < 16) {
        size_t rem = message.size() - offset;
        if (rem <= MAX_BODY_BYTES) {
            chunks.push_back(message.substr(offset));
            break;
        }
        size_t cut = MAX_BODY_BYTES;
        while (cut > 0 && (static_cast<uint8_t>(message[offset + cut]) & 0xC0) == 0x80) {
            --cut;
        }
        if (cut == 0) cut = MAX_BODY_BYTES;
        // Prefer splitting on a space if one is within the last 24 bytes
        size_t space_cut = cut;
        while (space_cut > cut / 2 && message[offset + space_cut - 1] != ' ') {
            --space_cut;
        }
        if (space_cut > cut / 2) {
            cut = space_cut;
        }
        chunks.push_back(message.substr(offset, cut));
        offset += cut;
    }

    if (chunks.empty()) {
        chunks.push_back("");
    }

    uint16_t mid = next_msg_id++;
    std::vector<ChatPacket> result;
    result.reserve(chunks.size());
    for (size_t i = 0; i < chunks.size(); ++i) {
        ChatPacket p;
        p.type = PacketType::Chat;
        p.node_id = node_id;
        p.msg_id = mid;
        p.frag_index = static_cast<uint8_t>(i);
        p.frag_total = static_cast<uint8_t>(chunks.size());
        p.nickname = nick;
        p.body = chunks[i];
        result.push_back(std::move(p));
    }
    return result;
}

bool PacketDeduplicator::check_and_mark(uint16_t node_id, uint16_t msg_id, uint8_t frag_index) {
    uint64_t key = make_key(node_id, msg_id, frag_index);
    for (uint64_t k : seen_) {
        if (k == key) return true;
    }
    seen_.push_back(key);
    while (seen_.size() > max_entries_) {
        seen_.pop_front();
    }
    return false;
}

void PacketDeduplicator::mark_own_sent(uint16_t node_id, uint16_t msg_id, uint8_t frag_index) {
    uint64_t key = make_key(node_id, msg_id, frag_index);
    own_sent_.push_back(key);
    while (own_sent_.size() > max_entries_) {
        own_sent_.pop_front();
    }
}

bool PacketDeduplicator::is_own_sent(uint16_t node_id, uint16_t msg_id, uint8_t frag_index) const {
    uint64_t key = make_key(node_id, msg_id, frag_index);
    for (uint64_t k : own_sent_) {
        if (k == key) return true;
    }
    return false;
}

void PacketDeduplicator::clear() {
    seen_.clear();
    own_sent_.clear();
}

void PeerTable::update(uint16_t node_id, const std::string& nickname, float snr_db, uint64_t now_ms) {
    auto& info = peers_[node_id];
    info.node_id = node_id;
    if (!nickname.empty()) {
        info.nickname = nickname;
    } else if (info.nickname.empty()) {
        info.nickname = "Node-" + std::to_string(node_id);
    }
    info.last_snr_db = snr_db;
    info.last_seen_ms = now_ms;
    info.packets_rx += 1;
}

void PeerTable::remove(uint16_t node_id) {
    peers_.erase(node_id);
}

void PeerTable::prune_stale(uint64_t now_ms, uint64_t timeout_ms) {
    for (auto it = peers_.begin(); it != peers_.end();) {
        if (now_ms > it->second.last_seen_ms && (now_ms - it->second.last_seen_ms) > timeout_ms) {
            it = peers_.erase(it);
        } else {
            ++it;
        }
    }
}

std::vector<PeerInfo> PeerTable::list() const {
    std::vector<PeerInfo> out;
    out.reserve(peers_.size());
    for (const auto& kv : peers_) {
        out.push_back(kv.second);
    }
    std::sort(out.begin(), out.end(), [](const PeerInfo& a, const PeerInfo& b) {
        return a.last_seen_ms > b.last_seen_ms;
    });
    return out;
}

void PeerTable::clear() {
    peers_.clear();
}

} // namespace sac
