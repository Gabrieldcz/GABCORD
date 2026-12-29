#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace velox {

struct NatDiscoveryResult {
    std::string lan_ipv4;
    std::string stun_public_ipv4;
    std::string upnp_external_ipv4;
    std::string public_ipv6;

    bool upnp_found = false;
    bool upnp_tcp_mapped = false;
    bool upnp_udp_mapped = false;
    bool cgnat_detected = false;
    bool direct_internet_ready = false;

    std::string upnp_control_url;
    std::string upnp_service_type;
    std::string summary;
};

struct InviteLinkData {
    std::string server_name;
    std::string invite_code; // ex.: "GAB-7K29PQ"
    uint16_t port = 0;
    std::string public_ipv4;
    std::string public_ipv6;
    std::string lan_ipv4;
    std::string custom_host; // host de domínio/relay opcional

    std::vector<std::pair<std::string, uint16_t>> BuildCandidates() const;
};

// Descoberta STUN Binding da RFC 5389 contra servidores STUN públicos (Google / Cloudflare)
bool DiscoverPublicIPv4ViaStun(std::string& out_ip, uint16_t* out_mapped_port = nullptr, int timeout_ms = 1400);

// Helpers de STUN bruto para sockets UDP ativos (mantém viva a porta exata do mapeamento NAT de host/cliente!)
void BuildStunBindingRequest(uint8_t out_pkt[20], uint8_t out_tx_id[12] = nullptr);
// A resposta STUN é a NOSSA (mesmo id de transação do pedido)? Sem isto, qualquer um mandava uma "resposta" forjada
// pela internet e trocava o IP público que anunciamos
bool StunResponseMatchesTx(const uint8_t* data, size_t len, const uint8_t tx_id[12]);
bool IsStunBindingResponse(const uint8_t* data, size_t len);
bool ParseStunBindingResponse(const uint8_t* data, size_t len, std::string& out_ip, uint16_t& out_port);
bool IsPrivateOrCgnatIPv4Addr(const std::string& ip);

// Prontidão completa do host sem configuração: detecta IPv4 da LAN, IPv6 global, IPv4 do STUN e mapeia TCP+UDP via UPnP IGD
NatDiscoveryResult SetupHostConnectivity(uint16_t tcp_port, uint16_t udp_port);
void TeardownUpnpMappings(const NatDiscoveryResult& info, uint16_t tcp_port, uint16_t udp_port);

// Codificador de link gabcord://join/<base64url> e parser flexível (também entende IP:porta, [IPv6]:porta ou código de convite puro)
std::string EncodeInviteLink(const InviteLinkData& data);
bool DecodeInviteLink(const std::string& input, InviteLinkData& out);

// Registra o handler do protocolo gabcord:// em HKCU\Software\Classes\gabcord (não exige elevação de admin)
bool RegisterGabcordUrlProtocol();

} // namespace velox
