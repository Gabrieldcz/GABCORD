#pragma once

#include "common/protocol.hpp"

#include <cstdint>
#include <map>
#include <vector>

namespace velox {

struct AssembledVideoFrame {
    uint32_t frame_id = 0;
    VideoCodec codec = VideoCodec::H264;
    bool keyframe = false;
    uint16_t width = 0;
    uint16_t height = 0;
    uint32_t timestamp_ms = 0;
    std::vector<uint8_t> bitstream;
};

class VideoPacketizer {
public:
    static bool Packetize(uint32_t sender_id, uint32_t udp_token, uint32_t frame_id,
                          VideoCodec codec, bool keyframe, uint16_t width, uint16_t height,
                          uint32_t timestamp_ms, const uint8_t* data, size_t len,
                          std::vector<std::vector<uint8_t>>& out_packets);
};

class VideoReassembler {
public:
    void Reset();
    void SetNetworkProfile(bool relay_mode, uint32_t rtt_ms);

    // Feed a raw UDP video fragment packet.
    // Returns true when a complete frame is assembled into out_frame.
    // Sets out_request_pli = true when frame loss is detected and decoder needs a fresh IDR keyframe.
    bool PushFragment(const UdpVideoFragmentHeader& hdr, const uint8_t* payload, size_t payload_len,
                      uint32_t now_ms, AssembledVideoFrame& out_frame, bool& out_request_pli);

    uint64_t DroppedFrames() const { return dropped_frames_; }
    uint64_t CompletedFrames() const { return completed_frames_; }

private:
    struct PendingFrame {
        VideoCodec codec = VideoCodec::H264;
        bool keyframe = false;
        uint16_t width = 0;
        uint16_t height = 0;
        uint32_t timestamp_ms = 0;
        uint32_t first_seen_ms = 0;
        uint16_t frag_count = 0;
        uint16_t received_count = 0;
        uint16_t last_frag_size = 0;
        std::vector<uint8_t> flat_buf; // Single contiguous allocation per frame (zero per-fragment heap allocs)
        std::vector<uint8_t> received; // 0 = missing, 1 = received
    };

    std::map<uint32_t, PendingFrame> pending_;
    uint32_t last_emitted_frame_id_ = 0;
    bool has_emitted_ = false;
    bool awaiting_keyframe_ = true;
    uint32_t last_pli_ms_ = 0;
    bool relay_mode_ = false;
    uint32_t rtt_ms_ = 0;
    uint64_t dropped_frames_ = 0;
    uint64_t completed_frames_ = 0;
};

} // namespace velox
