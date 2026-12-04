#include "common/cloud_relay.hpp"

namespace velox {

bool RelayTxQueue::Push(const uint8_t* data, size_t len) {
    if (!data || len == 0 || len > kMaxUdpDatagramBytes + 64) return false;
    const auto ptype = static_cast<UdpPacketType>(data[0]);
    if (ptype == UdpPacketType::VideoFragment) {
        if (low_.size() >= kMaxLow) low_.pop_front();
        low_.emplace_back(data, data + len);
        return true;
    }
    if (ptype == UdpPacketType::StreamAudio) {
        if (med_.size() >= kMaxMed) med_.pop_front();
        med_.emplace_back(data, data + len);
        return true;
    }
    if (high_.size() >= kMaxHigh) {
        bool dropped = false;
        for (auto it = high_.begin(); it != high_.end(); ++it) {
            if (!it->empty() && static_cast<UdpPacketType>((*it)[0]) != UdpPacketType::RudpPacket) {
                high_.erase(it);
                dropped = true;
                break;
            }
        }
        if (!dropped) return false;
    }
    high_.emplace_back(data, data + len);
    return true;
}

void RelayTxQueue::Clear() {
    high_.clear();
    med_.clear();
    low_.clear();
}

void RelayTxQueue::PopBatch(std::vector<uint8_t>& out_batch, size_t max_bytes, bool* out_included_video) {
    out_batch.clear();
    bool got_video = false;
    auto drain = [&](std::deque<std::vector<uint8_t>>& q, bool is_video_tier) {
        while (!q.empty()) {
            const auto& pkt = q.front();
            if (!out_batch.empty() && out_batch.size() + 2 + pkt.size() > max_bytes) break;
            uint16_t plen = static_cast<uint16_t>(pkt.size());
            out_batch.push_back(static_cast<uint8_t>(plen & 0xFFu));
            out_batch.push_back(static_cast<uint8_t>((plen >> 8) & 0xFFu));
            out_batch.insert(out_batch.end(), pkt.begin(), pkt.end());
            q.pop_front();
            if (is_video_tier) got_video = true;
        }
    };
    drain(high_, false);
    drain(med_, false);
    drain(low_, true);
    if (out_included_video) *out_included_video = got_video;
}

bool ExtractRelayBroadcastB64(const std::string& msg, std::string_view& out_b64) {
    out_b64 = {};
    if (msg.find("\"event\":\"broadcast\"") == std::string::npos) return false;
    const size_t d_pos = msg.find("\"d\":\"");
    if (d_pos == std::string::npos) return false;
    const size_t val_start = d_pos + 5;
    const size_t val_end = msg.find('"', val_start);
    if (val_end == std::string::npos || val_end <= val_start) return false;
    if (msg.find('\\', val_start) < val_end) return false;
    out_b64 = std::string_view(msg.data() + val_start, val_end - val_start);
    return true;
}

struct SupabaseRelaySession::AsyncWsCtx {};

SupabaseRelaySession::SupabaseRelaySession() = default;
SupabaseRelaySession::~SupabaseRelaySession() { Stop(); }

bool SupabaseRelaySession::Start(const AuthServerConfig&, const std::string&, const std::string&,
                                 uint32_t, OnPacketFn, int) {
    last_error_ = "Servidor Linux dedicado opera em UDP/TCP direto sem necessidade de Cloud Relay.";
    return false;
}

void SupabaseRelaySession::Stop() {
    running_.store(false);
    joined_.store(false);
}

bool SupabaseRelaySession::SendPacket(const uint8_t*, size_t) {
    return false;
}

bool SupabaseRelaySession::IsAlive(uint32_t) const {
    return false;
}

} // namespace velox
