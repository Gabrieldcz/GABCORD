#pragma once

#include "common/types.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace velox {

constexpr uint32_t kTcpFrameMagic = 0x31584C56u; // 'VLX1' (JSON control channel)
constexpr uint32_t kTcpFileMagic  = 0x31464C56u; // 'VLF1' (raw streaming binary file channel, unlimited size)
constexpr uint32_t kMaxTcpFrameBytes = 6u * 1024u * 1024u; // 6 MiB safety bound for JSON control frames
constexpr size_t   kFileStreamChunkBytes = 256u * 1024u;   // 256 KiB O(1)-RAM chunk size for file streaming

constexpr size_t kMaxUdpDatagramBytes = 1400;
constexpr size_t kMaxVideoFragmentPayload = 1200; // Safe under Ethernet/VPN/PPPoE MTUs
constexpr uint16_t kMaxFragmentsPerFrame = 4096;  // Supports 4K120 75Mbps IDR keyframes up to ~4.9 MB

enum class UdpPacketType : uint8_t {
    Hello         = 1,
    Ping          = 2,
    Pong          = 3,
    VoiceAudio    = 4,
    StreamAudio   = 5,
    VideoFragment = 6,
    VideoPli      = 7,
    NatPunch      = 10,
    NatPunchAck   = 11,
    RudpPacket    = 12
};

struct UdpNatPunchPacket {
    UdpPacketType type = UdpPacketType::NatPunch;
    uint8_t role = 1; // 1 = client -> host, 2 = host -> client
    uint32_t session_id = 0;
    uint64_t nonce_lo = 0;
    uint64_t nonce_hi = 0;
};
constexpr size_t kUdpNatPunchPacketSize = 24;

constexpr uint8_t kVideoFlagKeyframe   = 0x01;
constexpr uint8_t kVideoFlagEndOfFrame = 0x02;

struct UdpControlPacket {
    UdpPacketType type = UdpPacketType::Hello;
    uint32_t peer_id = 0;
    uint32_t udp_token = 0;
    uint32_t target_id = 0;
    uint64_t timestamp_us = 0;
};

struct UdpAudioPacketHeader {
    UdpPacketType type = UdpPacketType::VoiceAudio;
    uint8_t flags = 0;
    uint16_t payload_len = 0;
    uint32_t sender_id = 0;
    uint32_t udp_token = 0;
    uint32_t seq = 0;
    uint32_t timestamp_ms = 0;
};

struct UdpVideoFragmentHeader {
    UdpPacketType type = UdpPacketType::VideoFragment;
    VideoCodec codec = VideoCodec::H264;
    uint8_t flags = 0;
    uint8_t reserved = 0;
    uint32_t sender_id = 0;
    uint32_t udp_token = 0;
    uint32_t frame_id = 0;
    uint16_t frag_index = 0;
    uint16_t frag_count = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint32_t timestamp_ms = 0;
};

constexpr size_t kUdpControlPacketSize = 24;
constexpr size_t kUdpAudioHeaderSize = 20;
constexpr size_t kUdpVideoFragmentHeaderSize = 28;

// Binary serialization helpers (strict bounds checking, little-endian wire layout)
void SerializeUdpControl(const UdpControlPacket& pkt, uint8_t out[kUdpControlPacketSize]);
bool DeserializeUdpControl(const uint8_t* data, size_t len, UdpControlPacket& out);

void SerializeUdpNatPunch(const UdpNatPunchPacket& pkt, uint8_t out[kUdpNatPunchPacketSize]);
bool DeserializeUdpNatPunch(const uint8_t* data, size_t len, UdpNatPunchPacket& out);
bool ParseHexNonce128(const std::string& hex32, uint64_t& out_lo, uint64_t& out_hi, uint32_t& out_session_id);

bool SerializeUdpAudio(const UdpAudioPacketHeader& hdr, const uint8_t* payload, size_t payload_len,
                       std::vector<uint8_t>& out);
size_t SerializeUdpAudioInto(const UdpAudioPacketHeader& hdr, const uint8_t* payload, size_t payload_len,
                             uint8_t* out, size_t out_cap);
bool DeserializeUdpAudioHeader(const uint8_t* data, size_t len, UdpAudioPacketHeader& out);

bool SerializeUdpVideoFragment(const UdpVideoFragmentHeader& hdr, const uint8_t* payload, size_t payload_len,
                               std::vector<uint8_t>& out);
bool DeserializeUdpVideoFragmentHeader(const uint8_t* data, size_t len, UdpVideoFragmentHeader& out);

// Utilities
int64_t NowEpochMs();
uint64_t NowSteadyUs();
uint32_t NowSteadyMs();

} // namespace velox
