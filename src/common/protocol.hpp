#pragma once

#include "common/types.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace velox {

constexpr uint32_t kTcpFrameMagic = 0x31584C56u; // 'VLX1' (canal de controle JSON)
constexpr uint32_t kTcpFileMagic  = 0x31464C56u; // 'VLF1' (canal binário bruto de arquivos por streaming, sem limite de tamanho)
constexpr uint32_t kMaxTcpFrameBytes = 6u * 1024u * 1024u; // Limite de segurança de 6 MiB para quadros de controle JSON
// Profundidade máxima de colchetes/chaves num quadro JSON (o protocolo usa no máximo ~8; o resto é ataque)
constexpr int      kMaxJsonNesting = 64;
constexpr size_t   kFileStreamChunkBytes = 256u * 1024u;   // Tamanho de pedaço de 256 KiB com RAM O(1) para o streaming de arquivos

constexpr size_t kMaxUdpDatagramBytes = 1400;
constexpr size_t kMaxVideoFragmentPayload = 1200; // Seguro abaixo dos MTUs de Ethernet/VPN/PPPoE
constexpr uint16_t kMaxFragmentsPerFrame = 4096;  // Suporta keyframes IDR de 4K120 a 75Mbps de até ~4.9 MB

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
    uint8_t role = 1; // 1 = cliente -> host, 2 = host -> cliente
    uint32_t session_id = 0;
    uint64_t nonce_lo = 0;
    uint64_t nonce_hi = 0;
};
constexpr size_t kUdpNatPunchPacketSize = 24;

// Bits de flags do UdpAudioPacketHeader (VoiceAudio / StreamAudio)
constexpr uint8_t kAudioFlagSpeaking = 0x01; // remetente está falando (VAD aberto)
constexpr uint8_t kAudioFlagStereo   = 0x02; // payload Opus ESTÉREO (bot de música): o cliente usa decoder de 2 canais

// IDs de peer reservados para os bots do servidor (um bot de música por grupo); nunca colidem com sessões reais
constexpr uint32_t kBotPeerIdBase = 0xB0000000u;
constexpr uint32_t kBotPeerIdMask = 0xFFF00000u;
inline bool IsBotPeerId(uint32_t peer_id) { return (peer_id & kBotPeerIdMask) == kBotPeerIdBase; }
inline uint32_t BotPeerIdForGuild(uint64_t guild_id) {
    return kBotPeerIdBase | static_cast<uint32_t>(guild_id & 0x000FFFFFu);
}

constexpr uint8_t kVideoFlagKeyframe   = 0x01;
constexpr uint8_t kVideoFlagEndOfFrame = 0x02;

// Tipo de vídeo no byte 3 do fragmento (era reservado e sempre 0: clientes antigos só mandam tela)
constexpr uint8_t kVideoKindScreen = 0;
constexpr uint8_t kVideoKindCamera = 1;

// Flags do pacote de controle (byte 1 no fio, antes sempre 0): no VideoPli, pede quadro-chave da câmera e não da tela
constexpr uint8_t kPliFlagCamera = 0x01;

struct UdpControlPacket {
    UdpPacketType type = UdpPacketType::Hello;
    uint32_t peer_id = 0;
    uint32_t udp_token = 0;
    uint32_t target_id = 0;
    uint64_t timestamp_us = 0;
    uint8_t flags = 0; // fica no fim da struct para não mudar quem monta o pacote por posição; no fio é o byte 1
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
    uint8_t kind = kVideoKindScreen; // 0 = tela, 1 = câmera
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

// Helpers de serialização binária (verificação estrita de limites, layout little-endian no fio)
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

// Utilitários
int64_t NowEpochMs();
uint64_t NowSteadyUs();
uint32_t NowSteadyMs();

} // namespace velox
