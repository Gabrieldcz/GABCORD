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
    std::string invite_code; // e.g. "GAB-7K29PQ"
    uint16_t port = 0;
    std::string public_ipv4;
    std::string public_ipv6;
    std::string lan_ipv4;
    std::string custom_host; // optional domain/relay host

    std::vector<std::pair<std::string, uint16_t>> BuildCandidates() const;
};

// RFC 5389 STUN Binding discovery against public STUN servers (Google / Cloudflare)
bool DiscoverPublicIPv4ViaStun(std::string& out_ip, uint16_t* out_mapped_port = nullptr, int timeout_ms = 1400);

// Raw STUN helpers for live UDP sockets (keeps exact host/client NAT mapping port alive!)
void BuildStunBindingRequest(uint8_t out_pkt[20], uint8_t out_tx_id[12] = nullptr);
bool IsStunBindingResponse(const uint8_t* data, size_t len);
bool ParseStunBindingResponse(const uint8_t* data, size_t len, std::string& out_ip, uint16_t& out_port);
bool IsPrivateOrCgnatIPv4Addr(const std::string& ip);

// Full zero-config host readiness: detects LAN IPv4, Global IPv6, STUN IPv4, and maps TCP+UDP via UPnP IGD
NatDiscoveryResult SetupHostConnectivity(uint16_t tcp_port, uint16_t udp_port);
void TeardownUpnpMappings(const NatDiscoveryResult& info, uint16_t tcp_port, uint16_t udp_port);

// gabcord://join/<base64url> link encoder & flexible parser (also parses IP:port, [IPv6]:port, or raw invite code)
std::string EncodeInviteLink(const InviteLinkData& data);
bool DecodeInviteLink(const std::string& input, InviteLinkData& out);

// Registers gabcord:// protocol handler under HKCU\Software\Classes\gabcord (zero admin elevation required)
bool RegisterGabcordUrlProtocol();

} // namespace velox
