#include "video/video_transport.hpp"

#include <algorithm>
#include <cstring>

namespace velox {

bool VideoPacketizer::Packetize(uint32_t sender_id, uint32_t udp_token, uint32_t frame_id,
                                VideoCodec codec, bool keyframe, uint16_t width, uint16_t height,
                                uint32_t timestamp_ms, const uint8_t* data, size_t len,
                                std::vector<std::vector<uint8_t>>& out_packets,
                                uint8_t kind) {
    if (!data || len == 0) {
        out_packets.clear();
        return false;
    }

    const size_t total_frags = (len + kMaxVideoFragmentPayload - 1) / kMaxVideoFragmentPayload;
    if (total_frags == 0 || total_frags > kMaxFragmentsPerFrame) {
        out_packets.clear();
        return false;
    }

    // Reaproveita os buffers de vector internos já existentes, para eliminar as alocações no heap por quadro em regime estável!
    out_packets.resize(total_frags);
    for (size_t i = 0; i < total_frags; ++i) {
        const size_t offset = i * kMaxVideoFragmentPayload;
        const size_t chunk = std::min(kMaxVideoFragmentPayload, len - offset);

        UdpVideoFragmentHeader hdr{};
        hdr.type = UdpPacketType::VideoFragment;
        hdr.codec = codec;
        hdr.kind = kind;
        hdr.flags = (keyframe ? kVideoFlagKeyframe : 0) | ((i + 1 == total_frags) ? kVideoFlagEndOfFrame : 0);
        hdr.sender_id = sender_id;
        hdr.udp_token = udp_token;
        hdr.frame_id = frame_id;
        hdr.frag_index = static_cast<uint16_t>(i);
        hdr.frag_count = static_cast<uint16_t>(total_frags);
        hdr.width = width;
        hdr.height = height;
        hdr.timestamp_ms = timestamp_ms;

        if (!SerializeUdpVideoFragment(hdr, data + offset, chunk, out_packets[i])) {
            out_packets.clear();
            return false;
        }
    }
    return true;
}

void VideoReassembler::Reset() {
    pending_.clear();
    last_emitted_frame_id_ = 0;
    has_emitted_ = false;
    awaiting_keyframe_ = true;
    last_pli_ms_ = 0;
    dropped_frames_ = 0;
    completed_frames_ = 0;
}

void VideoReassembler::SetNetworkProfile(bool relay_mode, uint32_t rtt_ms) {
    relay_mode_ = relay_mode;
    rtt_ms_ = std::min<uint32_t>(rtt_ms, 1000u);
}

bool VideoReassembler::PushFragment(const UdpVideoFragmentHeader& hdr, const uint8_t* payload, size_t payload_len,
                                    uint32_t now_ms, AssembledVideoFrame& out_frame, bool& out_request_pli) {
    out_request_pli = false;
    if (!payload || payload_len == 0 || payload_len > kMaxVideoFragmentPayload) return false;
    if (hdr.frag_count == 0 || hdr.frag_count > kMaxFragmentsPerFrame || hdr.frag_index >= hdr.frag_count) {
        return false;
    }
    // Fragmentos não finais do VideoPacketizer são sempre pedaços cheios de kMaxVideoFragmentPayload
    if (hdr.frag_count > 1 && hdr.frag_index + 1 < hdr.frag_count && payload_len != kMaxVideoFragmentPayload) {
        return false;
    }

    // Ignora quadros velhos, anteriores ao que já foi exibido
    if (has_emitted_ && static_cast<int32_t>(hdr.frame_id - last_emitted_frame_id_) <= 0) {
        return false;
    }

    // Janelas de expiração adaptativas para keyframes grandes terminarem direito pelo Wi-Fi / Cloud Relay em lotes de 36ms / WAN com RTT alto
    const uint32_t kf_max_age_ms = relay_mode_ ? 650u : std::clamp<uint32_t>(380u + rtt_ms_ * 2u, 380u, 650u);
    const uint32_t delta_max_age_ms = relay_mode_ ? 240u : std::clamp<uint32_t>(120u + rtt_ms_, 120u, 280u);
    const uint32_t pli_cooldown_ms = relay_mode_ ? 850u : std::clamp<uint32_t>(350u + rtt_ms_, 350u, 750u);

    for (auto it = pending_.begin(); it != pending_.end(); ) {
        const uint32_t max_age_ms = it->second.keyframe ? kf_max_age_ms : delta_max_age_ms;
        if ((now_ms - it->second.first_seen_ms) > max_age_ms || pending_.size() > 16) {
            dropped_frames_++;
            awaiting_keyframe_ = true;
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }

    auto& pf = pending_[hdr.frame_id];
    if (pf.frag_count == 0) {
        pf.codec = hdr.codec;
        pf.keyframe = (hdr.flags & kVideoFlagKeyframe) != 0;
        pf.width = hdr.width;
        pf.height = hdr.height;
        pf.timestamp_ms = hdr.timestamp_ms;
        pf.first_seen_ms = now_ms;
        pf.frag_count = hdr.frag_count;
        pf.received_count = 0;
        pf.last_frag_size = 0;
        pf.received.assign(hdr.frag_count, 0);
        if (hdr.frag_count == 1) {
            pf.flat_buf.resize(payload_len);
        } else {
            pf.flat_buf.resize(static_cast<size_t>(hdr.frag_count) * kMaxVideoFragmentPayload);
        }
    }

    if (hdr.frag_count != pf.frag_count || hdr.frag_index >= pf.frag_count) {
        return false;
    }

    if (pf.received[hdr.frag_index] == 0) {
        const size_t dst_off = static_cast<size_t>(hdr.frag_index) * kMaxVideoFragmentPayload;
        if (dst_off + payload_len > pf.flat_buf.size()) return false;
        std::memcpy(pf.flat_buf.data() + dst_off, payload, payload_len);
        pf.received[hdr.frag_index] = 1;
        pf.received_count++;
        if (hdr.frag_index + 1 == pf.frag_count) {
            pf.last_frag_size = static_cast<uint16_t>(payload_len);
        }
    }

    if (awaiting_keyframe_ && !pf.keyframe) {
        if ((now_ms - last_pli_ms_) > pli_cooldown_ms) {
            out_request_pli = true;
            last_pli_ms_ = now_ms;
        }
    }

    if (pf.received_count < pf.frag_count) {
        return false;
    }

    // Quadro completo montado!
    if (has_emitted_ && !pf.keyframe && hdr.frame_id != last_emitted_frame_id_ + 1) {
        dropped_frames_ += (hdr.frame_id - last_emitted_frame_id_ - 1);
        awaiting_keyframe_ = true;
        if ((now_ms - last_pli_ms_) > pli_cooldown_ms) {
            out_request_pli = true;
            last_pli_ms_ = now_ms;
        }
        pending_.erase(hdr.frame_id);
        return false;
    }

    if (awaiting_keyframe_ && !pf.keyframe) {
        pending_.erase(hdr.frame_id);
        return false;
    }

    const size_t total_bytes = (pf.frag_count == 1)
        ? static_cast<size_t>(pf.last_frag_size)
        : (static_cast<size_t>(pf.frag_count - 1) * kMaxVideoFragmentPayload + static_cast<size_t>(pf.last_frag_size));
    pf.flat_buf.resize(total_bytes);

    out_frame.frame_id = hdr.frame_id;
    out_frame.codec = pf.codec;
    out_frame.keyframe = pf.keyframe;
    out_frame.width = pf.width;
    out_frame.height = pf.height;
    out_frame.timestamp_ms = pf.timestamp_ms;
    out_frame.bitstream = std::move(pf.flat_buf); // Passagem sem cópia para a fila de decodificação!

    // Descarta quaisquer quadros incompletos mais antigos
    for (auto it = pending_.begin(); it != pending_.end(); ) {
        if (static_cast<int32_t>(it->first - hdr.frame_id) <= 0) {
            if (it->first != hdr.frame_id) dropped_frames_++;
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }

    has_emitted_ = true;
    last_emitted_frame_id_ = hdr.frame_id;
    if (out_frame.keyframe) awaiting_keyframe_ = false;
    completed_frames_++;
    return true;
}

} // namespace velox
