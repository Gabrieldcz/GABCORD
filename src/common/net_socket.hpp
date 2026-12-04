#pragma once

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
using SOCKET = int;
inline constexpr SOCKET INVALID_SOCKET = -1;
inline constexpr int SOCKET_ERROR = -1;
#endif

#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

namespace velox {

class WinsockGuard {
public:
    WinsockGuard();
    ~WinsockGuard();
    bool Ok() const { return ok_; }
    WinsockGuard(const WinsockGuard&) = delete;
    WinsockGuard& operator=(const WinsockGuard&) = delete;
private:
    bool ok_ = false;
};

struct Endpoint {
    sockaddr_storage addr{};
    int addr_len = 0;
    bool valid = false;

    int Family() const { return valid ? addr.ss_family : AF_UNSPEC; }
    uint16_t Port() const;
    std::string IpString() const;
    std::string ToString() const;
    bool Equals(const Endpoint& o) const;
};

bool ResolveEndpoint(const std::string& host, uint16_t port, Endpoint& out, int preferred_family = AF_UNSPEC);
// Backwards-compatible alias
inline bool ResolveIPv4(const std::string& host, uint16_t port, Endpoint& out) {
    return ResolveEndpoint(host, port, out, AF_INET);
}

std::vector<std::string> GetLocalIPv4Addresses();
std::vector<std::string> GetGlobalIPv6Addresses();
std::string GetPreferredLanIPv4();
std::string GetPreferredOutboundIPv6();

// Virtual non-routable IPv6 ULA endpoint helpers for Cloud Relay sessions
Endpoint MakeRelayEndpoint(uint32_t session_id);
bool IsRelayEndpoint(const Endpoint& ep, uint32_t& out_session_id);

class TcpSocket {
public:
    TcpSocket() = default;
    explicit TcpSocket(SOCKET s);
    ~TcpSocket();

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;
    TcpSocket(TcpSocket&& o) noexcept;
    TcpSocket& operator=(TcpSocket&& o) noexcept;

    bool IsValid() const { return sock_ != INVALID_SOCKET; }
    SOCKET Raw() const { return sock_; }

    bool Connect(const std::string& host, uint16_t port, int timeout_ms = 4000);
    // Happy Eyeballs parallel race across multiple (host, port) candidates (LAN, UPnP IPv4, Global IPv6)
    bool ConnectBestCandidate(const std::vector<std::pair<std::string, uint16_t>>& candidates,
                              std::string& out_connected_host, int timeout_ms = 3500);

    bool Listen(uint16_t port, const std::string& bind_ip = "");
    bool Accept(TcpSocket& out_client, Endpoint* out_ep = nullptr, int timeout_ms = 100);
    uint16_t BoundPort() const;
    bool IsDualStack() const { return dual_stack_; }

    bool SendAll(const void* data, size_t len);
    bool RecvExact(void* data, size_t len, int timeout_ms = 0);
    int RecvSome(void* data, size_t max_len, int timeout_ms = 1000);
    // Peeks first 4 bytes without consuming: 1 = got 4 bytes, 0 = timeout, -1 = closed/error
    int PeekMagic(uint32_t& out_magic, int timeout_ms = 150);

    bool SendJsonFrame(const nlohmann::json& j);
    // Returns 1 on frame received, 0 on timeout, -1 on error/disconnect
    int RecvJsonFrame(nlohmann::json& out, int timeout_ms = 100);

    void Close();

private:
    void ConfigureSocket();
    SOCKET sock_ = INVALID_SOCKET;
    bool dual_stack_ = false;
};

class UdpSocket {
public:
    UdpSocket() = default;
    ~UdpSocket();

    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    UdpSocket(UdpSocket&& o) noexcept;
    UdpSocket& operator=(UdpSocket&& o) noexcept;

    bool IsValid() const { return sock_ != INVALID_SOCKET; }
    // When bind_ip is empty, binds Dual-Stack IPv6+IPv4 (falls back to IPv4 if IPv6 unavailable)
    bool Bind(uint16_t port, const std::string& bind_ip = "", int buf_bytes = 8 * 1024 * 1024);
    // Explicit IPv4-only socket (used for SSDP multicast & IPv4 STUN)
    bool BindIPv4(uint16_t port, const std::string& bind_ip = "0.0.0.0", int buf_bytes = 256 * 1024);

    uint16_t BoundPort() const;
    int Family() const { return family_; }
    bool IsDualStack() const { return dual_stack_; }

    struct BatchRecvSlot {
        uint8_t* data = nullptr;
        size_t cap = 0;
        size_t len = 0;
        Endpoint from{};
    };

    bool SendTo(const void* data, size_t len, const Endpoint& ep);
    // Fans out one datagram to multiple endpoints in a single kernel batch (sendmmsg on Linux, loop on Windows).
    size_t SendToMany(const void* data, size_t len, const Endpoint* eps, size_t count);
    // Returns bytes received (>0), 0 on timeout, -1 on error
    int RecvFrom(void* buf, size_t max_len, Endpoint& out_from, int timeout_ms = 20);
    // Receives up to max_pkts datagrams in a single kernel batch (recvmmsg on Linux, RecvFrom on Windows).
    // Returns packet count (>0), 0 on timeout, -1 on error.
    int RecvBatch(BatchRecvSlot* slots, int max_pkts, int timeout_ms = 20);

    void Close();

private:
    SOCKET sock_ = INVALID_SOCKET;
    int family_ = AF_UNSPEC;
    bool dual_stack_ = false;
};

} // namespace velox
