#include "common/net_socket.hpp"
#include "common/auth_crypto.hpp"
#include "common/external_launch.hpp"
#include "common/protocol.hpp"
#include "common/secure_channel.hpp"

#ifdef _WIN32
#include <iphlpapi.h>
#include <mstcpip.h>
#include <mswsock.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <cerrno>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/time.h>
#ifdef __linux__
#include <sys/uio.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

namespace velox {

namespace {

#ifdef _WIN32
std::mutex g_wsa_mtx;
int g_wsa_ref = 0;
constexpr int kSendFlags = 0;
constexpr int kShutdownBoth = SD_BOTH;

inline void CloseSock(SOCKET s) { closesocket(s); }
inline void SetNonBlocking(SOCKET s, bool nb) {
    u_long mode = nb ? 1 : 0;
    ioctlsocket(s, FIONBIO, &mode);
}
inline bool LastConnectInProgress() {
    int err = WSAGetLastError();
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}
#else
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
constexpr int kSendFlags = MSG_NOSIGNAL;
constexpr int kShutdownBoth = SHUT_RDWR;

inline void CloseSock(SOCKET s) { ::close(s); }
inline void SetNonBlocking(SOCKET s, bool nb) {
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return;
    if (nb) flags |= O_NONBLOCK;
    else flags &= ~O_NONBLOCK;
    fcntl(s, F_SETFL, flags);
}
inline bool LastConnectInProgress() {
    return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS;
}
#endif

bool WaitSocketReadable(SOCKET s, int timeout_ms) {
#ifdef _WIN32
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int r = select(0, &rfds, nullptr, nullptr, &tv);
    return r > 0 && FD_ISSET(s, &rfds);
#else
    pollfd pfd{};
    pfd.fd = s;
    pfd.events = POLLIN;
    int r = poll(&pfd, 1, timeout_ms);
    return r > 0 && (pfd.revents & (POLLIN | POLLERR | POLLHUP)) != 0;
#endif
}

bool IsIPv4MappedIPv6(const in6_addr& a) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&a);
    for (int i = 0; i < 10; ++i) {
        if (b[i] != 0) return false;
    }
    return b[10] == 0xFF && b[11] == 0xFF;
}

sockaddr_in6 MakeIPv4Mapped(const sockaddr_in& v4) {
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_port = v4.sin_port;
    uint8_t* dst = reinterpret_cast<uint8_t*>(&v6.sin6_addr);
    dst[10] = 0xFF;
    dst[11] = 0xFF;
    std::memcpy(dst + 12, &v4.sin_addr, 4);
    return v6;
}

void ExtractNormalizedV6Bytes(const Endpoint& ep, uint8_t out_ip[16], uint16_t& out_port) {
    std::memset(out_ip, 0, 16);
    out_port = 0;
    if (!ep.valid) return;
    if (ep.addr.ss_family == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(&ep.addr);
        out_ip[10] = 0xFF;
        out_ip[11] = 0xFF;
        std::memcpy(out_ip + 12, &v4->sin_addr, 4);
        out_port = v4->sin_port;
    } else if (ep.addr.ss_family == AF_INET6) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&ep.addr);
        std::memcpy(out_ip, &v6->sin6_addr, 16);
        out_port = v6->sin6_port;
    }
}

} // namespace

WinsockGuard::WinsockGuard() {
#ifdef _WIN32
    std::lock_guard<std::mutex> lk(g_wsa_mtx);
    if (g_wsa_ref == 0) {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
            g_wsa_ref = 1;
            ok_ = true;
        }
    } else {
        ++g_wsa_ref;
        ok_ = true;
    }
#else
    ok_ = true;
#endif
}

WinsockGuard::~WinsockGuard() {
#ifdef _WIN32
    if (!ok_) return;
    std::lock_guard<std::mutex> lk(g_wsa_mtx);
    --g_wsa_ref;
    if (g_wsa_ref == 0) {
        WSACleanup();
    }
#endif
}

uint16_t Endpoint::Port() const {
    if (!valid) return 0;
    if (addr.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<const sockaddr_in*>(&addr)->sin_port);
    }
    if (addr.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&addr)->sin6_port);
    }
    return 0;
}

std::string Endpoint::IpString() const {
    if (!valid) return "<invalid>";
    char buf[INET6_ADDRSTRLEN]{};
    if (addr.ss_family == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(&addr);
        if (inet_ntop(AF_INET, &v4->sin_addr, buf, sizeof(buf))) return buf;
    } else if (addr.ss_family == AF_INET6) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&addr);
        if (IsIPv4MappedIPv6(v6->sin6_addr)) {
            in_addr v4{};
            std::memcpy(&v4, reinterpret_cast<const uint8_t*>(&v6->sin6_addr) + 12, 4);
            if (inet_ntop(AF_INET, &v4, buf, sizeof(buf))) return buf;
        }
        if (inet_ntop(AF_INET6, &v6->sin6_addr, buf, sizeof(buf))) return buf;
    }
    return "<unknown>";
}

std::string Endpoint::ToString() const {
    if (!valid) return "<invalid>";
    std::string ip = IpString();
    if (ip.find(':') != std::string::npos) {
        return "[" + ip + "]:" + std::to_string(Port());
    }
    return ip + ":" + std::to_string(Port());
}

bool Endpoint::Equals(const Endpoint& o) const {
    if (!valid || !o.valid) return false;
    uint8_t a[16], b[16];
    uint16_t pa = 0, pb = 0;
    ExtractNormalizedV6Bytes(*this, a, pa);
    ExtractNormalizedV6Bytes(o, b, pb);
    return pa == pb && std::memcmp(a, b, 16) == 0;
}

bool ResolveEndpoint(const std::string& host, uint16_t port, Endpoint& out, int preferred_family) {
    out = Endpoint{};
    if (host.empty()) return false;

    std::string clean_host = host;
    if (clean_host.size() >= 2 && clean_host.front() == '[' && clean_host.back() == ']') {
        clean_host = clean_host.substr(1, clean_host.size() - 2);
    }

    addrinfo hints{};
    hints.ai_family = preferred_family;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    std::string port_str = std::to_string(port);
    if (getaddrinfo(clean_host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        if (preferred_family != AF_UNSPEC) {
            hints.ai_family = AF_UNSPEC;
            if (getaddrinfo(clean_host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
                return false;
            }
        } else {
            return false;
        }
    }

    std::memcpy(&out.addr, res->ai_addr, res->ai_addrlen);
    out.addr_len = static_cast<int>(res->ai_addrlen);
    out.valid = true;
    freeaddrinfo(res);
    // Modo de teste (gabcord_tests.exe e os filhos dele): o servidor oficial não é alcançável por nenhum caminho,
    // seja o endereço direto, um nome que leve a ele, o convite ou a lista de servidores da nuvem
    if (TestModeActive() && kCompiledDedicatedServerHost[0] != '\0' && out.IpString() == kCompiledDedicatedServerHost) {
        TestModeState().official_refused.fetch_add(1);
        out = Endpoint{};
        return false;
    }
    return true;
}

std::vector<std::string> GetLocalIPv4Addresses() {
    std::vector<std::string> ips;
#ifdef _WIN32
    ULONG sz = 16384;
    std::vector<uint8_t> buf(sz);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, adapters, &sz);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(sz);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, adapters, &sz);
    }
    if (ret == NO_ERROR) {
        for (auto* a = adapters; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* ua = a->FirstUnicastAddress; ua; ua = ua->Next) {
                if (ua->Address.lpSockaddr && ua->Address.lpSockaddr->sa_family == AF_INET) {
                    auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
                    char s[INET_ADDRSTRLEN]{};
                    if (inet_ntop(AF_INET, &sin->sin_addr, s, sizeof(s))) {
                        std::string ip(s);
                        if (ip != "127.0.0.1" && ip.rfind("169.254.", 0) != 0) {
                            if (std::find(ips.begin(), ips.end(), ip) == ips.end()) {
                                ips.push_back(ip);
                            }
                        }
                    }
                }
            }
        }
    }
#else
    ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) == 0 && ifa) {
        for (auto* cur = ifa; cur; cur = cur->ifa_next) {
            if (!cur->ifa_addr || cur->ifa_addr->sa_family != AF_INET) continue;
            if (!(cur->ifa_flags & IFF_UP) || (cur->ifa_flags & IFF_LOOPBACK)) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(cur->ifa_addr);
            char s[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &sin->sin_addr, s, sizeof(s))) {
                std::string ip(s);
                if (ip != "127.0.0.1" && ip.rfind("169.254.", 0) != 0) {
                    if (std::find(ips.begin(), ips.end(), ip) == ips.end()) ips.push_back(ip);
                }
            }
        }
        freeifaddrs(ifa);
    }
#endif
    return ips;
}

std::string GetPreferredLanIPv4() {
    // Usa uma sondagem de rota UDP para 8.8.8.8:53 (não envia nenhum pacote!) para achar o IPv4 da placa de rede ativa principal
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != INVALID_SOCKET) {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(53);
        inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
        if (connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
            sockaddr_in local{};
            socklen_t len = sizeof(local);
            if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
                char buf[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) {
                    CloseSock(s);
                    return std::string(buf);
                }
            }
        }
        CloseSock(s);
    }
    auto ips = GetLocalIPv4Addresses();
    return ips.empty() ? std::string{} : ips[0];
}

std::string GetPreferredOutboundIPv6() {
    // Sondagem de rota UDP sem pacotes para o IPv6 da Cloudflare (2606:4700:4700::1111:53) para obter o endereço
    // IPv6 global temporário/preferido EXATO da RFC 4941 que o sistema de fato coloca nos pacotes UDP de saída!
    SOCKET s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s != INVALID_SOCKET) {
        sockaddr_in6 dst{};
        dst.sin6_family = AF_INET6;
        dst.sin6_port = htons(53);
        inet_pton(AF_INET6, "2606:4700:4700::1111", &dst.sin6_addr);
        if (connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
            sockaddr_in6 local{};
            socklen_t len = sizeof(local);
            if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
                const uint8_t* b = reinterpret_cast<const uint8_t*>(&local.sin6_addr);
                if ((b[0] & 0xE0) == 0x20 && !(b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x00)) {
                    char buf[INET6_ADDRSTRLEN]{};
                    if (inet_ntop(AF_INET6, &local.sin6_addr, buf, sizeof(buf))) {
                        CloseSock(s);
                        return std::string(buf);
                    }
                }
            }
        }
        CloseSock(s);
    }
    return {};
}

std::vector<std::string> GetGlobalIPv6Addresses() {
    std::vector<std::string> ips;
    std::string preferred = GetPreferredOutboundIPv6();
    if (!preferred.empty()) {
        ips.push_back(preferred);
    }
#ifdef _WIN32
    ULONG sz = 24576;
    std::vector<uint8_t> buf(sz);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG ret = GetAdaptersAddresses(AF_INET6, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, adapters, &sz);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(sz);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        ret = GetAdaptersAddresses(AF_INET6, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, adapters, &sz);
    }
    if (ret == NO_ERROR) {
        for (auto* a = adapters; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* ua = a->FirstUnicastAddress; ua; ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET6) continue;
                auto* sin6 = reinterpret_cast<sockaddr_in6*>(ua->Address.lpSockaddr);
                const uint8_t* b = reinterpret_cast<const uint8_t*>(&sin6->sin6_addr);
                if ((b[0] & 0xE0) != 0x20) continue;
                if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x00) continue;
                char s[INET6_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET6, &sin6->sin6_addr, s, sizeof(s))) {
                    std::string ip(s);
                    if (std::find(ips.begin(), ips.end(), ip) == ips.end()) {
                        ips.push_back(ip);
                    }
                }
            }
        }
    }
#else
    ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) == 0 && ifa) {
        for (auto* cur = ifa; cur; cur = cur->ifa_next) {
            if (!cur->ifa_addr || cur->ifa_addr->sa_family != AF_INET6) continue;
            if (!(cur->ifa_flags & IFF_UP) || (cur->ifa_flags & IFF_LOOPBACK)) continue;
            auto* sin6 = reinterpret_cast<sockaddr_in6*>(cur->ifa_addr);
            const uint8_t* b = reinterpret_cast<const uint8_t*>(&sin6->sin6_addr);
            if ((b[0] & 0xE0) != 0x20) continue;
            if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x00) continue;
            char s[INET6_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET6, &sin6->sin6_addr, s, sizeof(s))) {
                std::string ip(s);
                if (std::find(ips.begin(), ips.end(), ip) == ips.end()) ips.push_back(ip);
            }
        }
        freeifaddrs(ifa);
    }
#endif
    return ips;
}

Endpoint MakeRelayEndpoint(uint32_t session_id) {
    Endpoint ep{};
    if (session_id == 0) return ep;
    static constexpr uint8_t kRelayPrefix[12] = {
        0xFD, 0x47, 0x41, 0x42, 0x52, 0x45, 0x4C, 0x41, 0x00, 0x00, 0x00, 0x01
    };
    auto* sin6 = reinterpret_cast<sockaddr_in6*>(&ep.addr);
    std::memset(sin6, 0, sizeof(*sin6));
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(1);
    uint8_t* bytes = reinterpret_cast<uint8_t*>(&sin6->sin6_addr);
    std::memcpy(bytes, kRelayPrefix, 12);
    bytes[12] = static_cast<uint8_t>((session_id >> 24) & 0xFFu);
    bytes[13] = static_cast<uint8_t>((session_id >> 16) & 0xFFu);
    bytes[14] = static_cast<uint8_t>((session_id >> 8) & 0xFFu);
    bytes[15] = static_cast<uint8_t>(session_id & 0xFFu);
    ep.addr_len = sizeof(sockaddr_in6);
    ep.valid = true;
    return ep;
}

bool IsRelayEndpoint(const Endpoint& ep, uint32_t& out_session_id) {
    out_session_id = 0;
    if (!ep.valid || ep.addr.ss_family != AF_INET6) return false;
    static constexpr uint8_t kRelayPrefix[12] = {
        0xFD, 0x47, 0x41, 0x42, 0x52, 0x45, 0x4C, 0x41, 0x00, 0x00, 0x00, 0x01
    };
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&ep.addr);
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&sin6->sin6_addr);
    if (std::memcmp(bytes, kRelayPrefix, 12) != 0) return false;
    out_session_id = (static_cast<uint32_t>(bytes[12]) << 24) |
                     (static_cast<uint32_t>(bytes[13]) << 16) |
                     (static_cast<uint32_t>(bytes[14]) << 8) |
                     static_cast<uint32_t>(bytes[15]);
    return out_session_id != 0;
}

// ============================================================================
// TcpSocket
// ============================================================================

TcpSocket::TcpSocket() = default;

TcpSocket::TcpSocket(SOCKET s) : sock_(s) {
    ConfigureSocket();
}

TcpSocket::~TcpSocket() {
    Close();
}

TcpSocket::TcpSocket(TcpSocket&& o) noexcept
    : sock_(o.sock_), dual_stack_(o.dual_stack_), aborted_(o.aborted_.load()), tls_(std::move(o.tls_)), rbuf_(std::move(o.rbuf_)) {
    o.sock_ = INVALID_SOCKET;
    o.dual_stack_ = false;
    o.rbuf_.clear();
}

TcpSocket& TcpSocket::operator=(TcpSocket&& o) noexcept {
    if (this != &o) {
        Close();
        sock_ = o.sock_;
        dual_stack_ = o.dual_stack_;
        aborted_ = o.aborted_.load();
        tls_ = std::move(o.tls_);
        rbuf_ = std::move(o.rbuf_);
        o.sock_ = INVALID_SOCKET;
        o.dual_stack_ = false;
        o.rbuf_.clear();
    }
    return *this;
}

void TcpSocket::ConfigureSocket() {
    if (sock_ == INVALID_SOCKET) return;
    int nodelay = 1;
    setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    int keepalive = 1;
    setsockopt(sock_, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepalive), sizeof(keepalive));
    // Buffers TCP generosos, sem exagero, para quadros de controle e pedaços de arquivo nunca travarem nas janelas padrão de 64 KiB
    int buf_sz = 256 * 1024;
    setsockopt(sock_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf_sz), sizeof(buf_sz));
    setsockopt(sock_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf_sz), sizeof(buf_sz));
#ifdef _WIN32
    // Limita o send() bloqueante a 3s para um cliente travado/caído nunca bloquear as threads de broadcast!
    DWORD send_timeout_ms = 3000;
    setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_timeout_ms), sizeof(send_timeout_ms));
    // Substitui o keepalive TCP padrão de 2 horas do Windows para roteadores/CGNAT ociosos nunca derrubarem os sockets de controle da call!
    tcp_keepalive ka{};
    ka.onoff = 1;
    ka.keepalivetime = 15000;     // 15s ocioso antes da primeira sondagem
    ka.keepaliveinterval = 3000;  // 3s entre sondagens
    DWORD bytes_ret = 0;
    WSAIoctl(sock_, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &bytes_ret, nullptr, nullptr);
#else
    timeval snd_tv{3, 0};
    setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd_tv), sizeof(snd_tv));
#ifdef TCP_KEEPIDLE
    int ka_idle = 15;
    setsockopt(sock_, IPPROTO_TCP, TCP_KEEPIDLE, &ka_idle, sizeof(ka_idle));
#endif
#ifdef TCP_KEEPINTVL
    int ka_intvl = 3;
    setsockopt(sock_, IPPROTO_TCP, TCP_KEEPINTVL, &ka_intvl, sizeof(ka_intvl));
#endif
#ifdef TCP_KEEPCNT
    int ka_cnt = 5;
    setsockopt(sock_, IPPROTO_TCP, TCP_KEEPCNT, &ka_cnt, sizeof(ka_cnt));
#endif
#endif
}

bool TcpSocket::Connect(const std::string& host, uint16_t port, int timeout_ms) {
    Close();
    tls_.reset();
    rbuf_.clear();
    Endpoint ep;
    if (!ResolveEndpoint(host, port, ep, AF_UNSPEC)) return false;

    SOCKET s = socket(ep.addr.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;

    SetNonBlocking(s, true);

    int r = connect(s, reinterpret_cast<const sockaddr*>(&ep.addr), ep.addr_len);
    if (r == SOCKET_ERROR) {
        if (!LastConnectInProgress()) {
            CloseSock(s);
            return false;
        }
        fd_set wfds, efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
#ifdef _WIN32
        int sel = select(0, nullptr, &wfds, &efds, &tv);
#else
        int sel = select(s + 1, nullptr, &wfds, &efds, &tv);
#endif
        if (sel <= 0 || !FD_ISSET(s, &wfds)) {
            CloseSock(s);
            return false;
        }
        int so_err = 0;
        socklen_t so_len = sizeof(so_err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &so_len) != 0 || so_err != 0) {
            CloseSock(s);
            return false;
        }
    }

    SetNonBlocking(s, false);
    sock_ = s;
    ConfigureSocket();
    return true;
}

bool TcpSocket::ConnectBestCandidate(const std::vector<std::pair<std::string, uint16_t>>& candidates,
                                     std::string& out_connected_host, int timeout_ms) {
    Close();
    tls_.reset();
    rbuf_.clear();
    out_connected_host.clear();
    if (candidates.empty()) return false;

    struct PendingAttempt {
        SOCKET s = INVALID_SOCKET;
        std::string host;
    };
    std::vector<PendingAttempt> attempts;
    attempts.reserve(candidates.size());

    auto cleanup_all = [&](SOCKET keep) {
        for (auto& a : attempts) {
            if (a.s != INVALID_SOCKET && a.s != keep) {
                CloseSock(a.s);
            }
        }
        attempts.clear();
    };

    for (const auto& [host, port] : candidates) {
        if (host.empty() || port == 0) continue;
        Endpoint ep;
        if (!ResolveEndpoint(host, port, ep, AF_UNSPEC)) continue;

        SOCKET s = socket(ep.addr.ss_family, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) continue;
        SetNonBlocking(s, true);

        int r = connect(s, reinterpret_cast<const sockaddr*>(&ep.addr), ep.addr_len);
        if (r == 0) {
            SetNonBlocking(s, false);
            cleanup_all(s);
            sock_ = s;
            out_connected_host = host;
            ConfigureSocket();
            return true;
        }
        if (LastConnectInProgress()) {
            attempts.push_back({s, host});
        } else {
            CloseSock(s);
        }
    }

    if (attempts.empty()) return false;

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!attempts.empty()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();

        fd_set wfds, efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        SOCKET max_fd = 0;
        for (const auto& a : attempts) {
            FD_SET(a.s, &wfds);
            FD_SET(a.s, &efds);
            if (a.s > max_fd) max_fd = a.s;
        }
        timeval tv{};
        tv.tv_sec = static_cast<long>(rem_ms / 1000);
        tv.tv_usec = static_cast<long>((rem_ms % 1000) * 1000);
#ifdef _WIN32
        int sel = select(0, nullptr, &wfds, &efds, &tv);
#else
        int sel = select(max_fd + 1, nullptr, &wfds, &efds, &tv);
#endif
        if (sel <= 0) break;

        for (auto it = attempts.begin(); it != attempts.end(); ) {
            if (FD_ISSET(it->s, &wfds)) {
                int so_err = 0;
                socklen_t so_len = sizeof(so_err);
                if (getsockopt(it->s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &so_len) == 0 && so_err == 0) {
                    SOCKET winner = it->s;
                    std::string whost = it->host;
                    SetNonBlocking(winner, false);
                    cleanup_all(winner);
                    sock_ = winner;
                    out_connected_host = whost;
                    ConfigureSocket();
                    return true;
                }
                CloseSock(it->s);
                it = attempts.erase(it);
            } else if (FD_ISSET(it->s, &efds)) {
                CloseSock(it->s);
                it = attempts.erase(it);
            } else {
                ++it;
            }
        }
    }

    cleanup_all(INVALID_SOCKET);
    return false;
}

bool TcpSocket::Listen(uint16_t port, const std::string& bind_ip) {
    Close();
    tls_.reset();
    rbuf_.clear();
    dual_stack_ = false;

    // Prefere dual-stack IPv6+IPv4 quando não foi pedido um endereço IPv4 específico para o bind
    if (bind_ip.empty() || bind_ip == "::" || bind_ip == "0.0.0.0") {
        SOCKET s6 = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        if (s6 != INVALID_SOCKET) {
            int v6only = 0;
            int reuse = 1;
            setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
            setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

            sockaddr_in6 a6{};
            a6.sin6_family = AF_INET6;
            a6.sin6_port = htons(port);
            a6.sin6_addr = in6addr_any;
            if (bind(s6, reinterpret_cast<const sockaddr*>(&a6), sizeof(a6)) == 0 && listen(s6, SOMAXCONN) == 0) {
                sock_ = s6;
                dual_stack_ = true;
                return true;
            }
            CloseSock(s6);
        }
    }

    // Alternativa: listener IPv4
    SOCKET s4 = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s4 == INVALID_SOCKET) return false;
    int reuse = 1;
    setsockopt(s4, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in a4{};
    a4.sin_family = AF_INET;
    a4.sin_port = htons(port);
    if (bind_ip.empty() || bind_ip == "0.0.0.0" || bind_ip == "::") {
        a4.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        inet_pton(AF_INET, bind_ip.c_str(), &a4.sin_addr);
    }

    if (bind(s4, reinterpret_cast<const sockaddr*>(&a4), sizeof(a4)) == SOCKET_ERROR ||
        listen(s4, SOMAXCONN) == SOCKET_ERROR) {
        CloseSock(s4);
        return false;
    }
    sock_ = s4;
    return true;
}

bool TcpSocket::Accept(TcpSocket& out_client, Endpoint* out_ep, int timeout_ms) {
    if (sock_ == INVALID_SOCKET) return false;
    if (timeout_ms > 0 && !WaitSocketReadable(sock_, timeout_ms)) return false;

    sockaddr_storage caddr{};
    socklen_t clen = sizeof(caddr);
    SOCKET cs = accept(sock_, reinterpret_cast<sockaddr*>(&caddr), &clen);
    if (cs == INVALID_SOCKET) return false;

    out_client = TcpSocket(cs);
    if (out_ep) {
        out_ep->addr = caddr;
        out_ep->addr_len = static_cast<int>(clen);
        out_ep->valid = true;
    }
    return true;
}

uint16_t TcpSocket::BoundPort() const {
    if (sock_ == INVALID_SOCKET) return 0;
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    if (getsockname(sock_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return 0;
    if (addr.ss_family == AF_INET) return ntohs(reinterpret_cast<const sockaddr_in*>(&addr)->sin_port);
    if (addr.ss_family == AF_INET6) return ntohs(reinterpret_cast<const sockaddr_in6*>(&addr)->sin6_port);
    return 0;
}

bool TcpSocket::StartTlsClient(const std::string& pin_hex, int timeout_ms, std::string* out_error) {
    if (sock_ == INVALID_SOCKET) return false;
    if (tls_) return true;
    std::string err;
    auto s = TlsSession::Client(static_cast<uintptr_t>(sock_), pin_hex, timeout_ms, err);
    if (!s) {
        if (out_error) *out_error = err;
        return false;
    }
    tls_ = std::move(s);
    return true;
}

bool TcpSocket::StartTlsServer(const std::shared_ptr<TlsServerIdentity>& identity, int timeout_ms, std::string* out_error) {
    if (sock_ == INVALID_SOCKET) return false;
    if (tls_) return true;
    std::string err;
    auto s = TlsSession::Server(static_cast<uintptr_t>(sock_), identity, timeout_ms, err);
    if (!s) {
        if (out_error) *out_error = err;
        return false;
    }
    tls_ = std::move(s);
    return true;
}

int TcpSocket::PeekRawByte(uint8_t& out_byte, int timeout_ms) {
    out_byte = 0;
    if (sock_ == INVALID_SOCKET) return -1;
    if (!WaitSocketReadable(sock_, std::max(1, timeout_ms))) return 0;
    char b = 0;
    int n = static_cast<int>(recv(sock_, &b, 1, MSG_PEEK));
    if (n == 1) {
        out_byte = static_cast<uint8_t>(b);
        return 1;
    }
    return -1;
}

bool TcpSocket::WaitReadable(int timeout_ms) {
    if (!rbuf_.empty()) return true;
    if (tls_ && tls_->HasBuffered()) return true;
    return WaitSocketReadable(sock_, timeout_ms);
}

int TcpSocket::ReadSome(void* data, size_t max_len, int timeout_ms) {
    if (sock_ == INVALID_SOCKET || !data || max_len == 0) return -1;
    if (!rbuf_.empty()) {
        const size_t k = std::min(max_len, rbuf_.size());
        std::memcpy(data, rbuf_.data(), k);
        rbuf_.erase(0, k);
        return static_cast<int>(k);
    }
    if (!tls_) {
        if (timeout_ms > 0 && !WaitSocketReadable(sock_, timeout_ms)) return 0;
        int chunk = static_cast<int>(max_len > 65536 ? 65536 : max_len);
        int n = static_cast<int>(recv(sock_, static_cast<char*>(data), chunk, 0));
        return n > 0 ? n : -1;
    }
    const bool unlimited = timeout_ms <= 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(unlimited ? 0 : timeout_ms);
    for (;;) {
        int r = tls_->Read(data, max_len);
        if (r != 0) return r;
        if (sock_ == INVALID_SOCKET) return -1;
        int wait_ms = 1000;
        if (!unlimited) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return 0;
            wait_ms = static_cast<int>(std::min<int64_t>(
                1000, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
        }
        WaitSocketReadable(sock_, std::max(1, wait_ms));
    }
}

bool TcpSocket::SendAll(const void* data, size_t len) {
    if (sock_ == INVALID_SOCKET) return false;
    if (tls_) return tls_->Write(data, len);
    const auto* ptr = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < len) {
        int chunk = static_cast<int>((len - sent) > 65536 ? 65536 : (len - sent));
        int n = static_cast<int>(send(sock_, ptr + sent, chunk, kSendFlags));
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool TcpSocket::RecvExact(void* data, size_t len, int timeout_ms) {
    if (sock_ == INVALID_SOCKET) return false;
    auto* ptr = static_cast<char*>(data);
    size_t got = 0;
    while (got < len) {
        int n = ReadSome(ptr + got, len - got, timeout_ms);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

int TcpSocket::RecvSome(void* data, size_t max_len, int timeout_ms) {
    return ReadSome(data, max_len, timeout_ms);
}

int TcpSocket::PeekMagic(uint32_t& out_magic, int timeout_ms) {
    out_magic = 0;
    if (sock_ == INVALID_SOCKET) return -1;
    if (tls_) {
        auto tdeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
        while (rbuf_.size() < 4) {
            char tmp[512];
            int n = tls_->Read(tmp, sizeof(tmp));
            if (n < 0) return -1;
            if (n > 0) {
                rbuf_.append(tmp, static_cast<size_t>(n));
                continue;
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= tdeadline) return 0;
            int rem = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(tdeadline - now).count());
            WaitSocketReadable(sock_, std::max(1, std::min(rem, 50)));
        }
        std::memcpy(&out_magic, rbuf_.data(), 4);
        return 1;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
    for (;;) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return 0;
        int rem = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        if (!WaitSocketReadable(sock_, std::max(1, std::min(rem, 50)))) continue;
        uint32_t m = 0;
        int n = static_cast<int>(recv(sock_, reinterpret_cast<char*>(&m), sizeof(m), MSG_PEEK));
        if (n == 0 || n == SOCKET_ERROR) return -1;
        if (n == static_cast<int>(sizeof(m))) {
            out_magic = m;
            return 1;
        }
        // Menos de 4 bytes no buffer até agora; cede um pouco para chegar o resto do cabeçalho
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool TcpSocket::SendJsonFrame(const nlohmann::json& j) {
    // dump() comum lança exceção com UTF-8 inválido (texto cortado no meio de um acento, por exemplo) e,
    // sem ninguém para pegar, fechava o app; com replace o caractere ruim vira U+FFFD e a mensagem segue
    std::string payload = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    if (payload.size() > kMaxTcpFrameBytes) return false;
    uint32_t hdr[2] = { kTcpFrameMagic, static_cast<uint32_t>(payload.size()) };
    // Cabeçalho + JSON num único envio (um único registro TLS por quadro)
    std::string wire(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    wire += payload;
    if (SendAll(wire.data(), wire.size())) return true;
    // O quadro pode ter saído pela metade: o próximo seria lido do meio dele. Encerra já, e quem lê reconecta,
    // em vez de seguir numa conexão estragada até o prazo de silêncio
    Shutdown();
    return false;
}

bool JsonNestingTooDeep(const std::string& text, int max_depth) {
    int depth = 0;
    bool in_str = false, esc = false;
    for (const char c : text) {
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{' || c == '[') {
            if (++depth > max_depth) return true;
        } else if (c == '}' || c == ']') {
            --depth;
        }
    }
    return false;
}

int TcpSocket::RecvJsonFrame(nlohmann::json& out, int timeout_ms, uint32_t max_bytes, int frame_deadline_ms,
                              std::atomic<uint32_t>* rx_progress_ms) {
    if (sock_ == INVALID_SOCKET) return -1;
    if (timeout_ms > 0 && !WaitReadable(timeout_ms)) {
        return aborted_.load() ? -1 : 0;
    }

    // Cada leitura espera até 5 s; com prazo para o quadro inteiro, nunca além do que sobra dele
    const auto frame_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, frame_deadline_ms));
    const auto read_wait_ms = [&]() -> int {
        if (frame_deadline_ms <= 0) return 5000;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(frame_deadline - std::chrono::steady_clock::now()).count();
        return left <= 0 ? -1 : static_cast<int>(std::min<int64_t>(left, 5000));
    };
    const auto read_exact = [&](char* dst, size_t len) {
        size_t got = 0;
        while (got < len) {
            const int wait_ms = read_wait_ms();
            if (wait_ms < 0) return false;
            const int n = ReadSome(dst + got, len - got, std::max(1, wait_ms));
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
            if (rx_progress_ms) rx_progress_ms->store(NowSteadyMs());
        }
        return true;
    };

    uint32_t hdr[2]{};
    if (!read_exact(reinterpret_cast<char*>(hdr), sizeof(hdr))) return -1;
    if (hdr[0] != kTcpFrameMagic || hdr[1] == 0 || hdr[1] > std::min(max_bytes, kMaxTcpFrameBytes)) return -1;

    // A memória cresce com o que chega de verdade: antes o cabeçalho dizia "6 MiB" e os 6 MiB eram reservados na hora,
    // mesmo que depois viessem só 3 bytes (64 conexões assim seguravam 384 MiB da VM)
    std::string payload;
    payload.reserve(std::min<size_t>(hdr[1], 64u * 1024u));
    while (payload.size() < hdr[1]) {
        const size_t old = payload.size();
        const size_t want = std::min<size_t>(hdr[1] - old, 64u * 1024u);
        payload.resize(old + want);
        if (!read_exact(payload.data() + old, want)) return -1;
    }
    if (JsonNestingTooDeep(payload, kMaxJsonNesting)) return -1;

    try {
        out = nlohmann::json::parse(payload);
        return 1;
    } catch (...) {
        return -1;
    }
}

void TcpSocket::Shutdown() {
    const auto s = sock_;
    aborted_ = true;
    if (s != INVALID_SOCKET) shutdown(s, kShutdownBoth);
}

void TcpSocket::Close() {
    // Derruba a conexão ANTES de desligar o TLS: um envio travado em outra thread (cliente lento) sai na hora
    // e solta a trava da sessão TLS, em vez de o Close ficar esperando por ela
    if (sock_ != INVALID_SOCKET) shutdown(sock_, kShutdownBoth);
    // Não destrói a sessão TLS aqui: outra thread pode estar lendo; só a desliga do socket
    if (tls_) tls_->Detach();
    if (sock_ != INVALID_SOCKET) {
        CloseSock(sock_);
        sock_ = INVALID_SOCKET;
    }
    aborted_ = false;
    dual_stack_ = false;
}

// ============================================================================
// UdpSocket (dual-stack IPv6+IPv4 com SendTo automático para IPv4 mapeado)
// ============================================================================

UdpSocket::~UdpSocket() {
    Close();
}

UdpSocket::UdpSocket(UdpSocket&& o) noexcept
    : sock_(o.sock_), family_(o.family_), dual_stack_(o.dual_stack_) {
    o.sock_ = INVALID_SOCKET;
    o.family_ = AF_UNSPEC;
    o.dual_stack_ = false;
}

UdpSocket& UdpSocket::operator=(UdpSocket&& o) noexcept {
    if (this != &o) {
        Close();
        sock_ = o.sock_;
        family_ = o.family_;
        dual_stack_ = o.dual_stack_;
        o.sock_ = INVALID_SOCKET;
        o.family_ = AF_UNSPEC;
        o.dual_stack_ = false;
    }
    return *this;
}

bool UdpSocket::Bind(uint16_t port, const std::string& bind_ip, int buf_bytes) {
    Close();

    if (bind_ip.empty() || bind_ip == "::" || bind_ip == "0.0.0.0") {
        SOCKET s6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (s6 != INVALID_SOCKET) {
            int v6only = 0;
            int reuse = 1;
            setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
            setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
            setsockopt(s6, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf_bytes), sizeof(buf_bytes));
            setsockopt(s6, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf_bytes), sizeof(buf_bytes));
            // Dica de QoS DSCP EF (Expedited Forwarding) em melhor esforço, para roteadores de voz/vídeo de baixa latência
            int dscp_ef = 0xB8;
#ifdef IPV6_TCLASS
            setsockopt(s6, IPPROTO_IPV6, IPV6_TCLASS, reinterpret_cast<const char*>(&dscp_ef), sizeof(dscp_ef));
#endif
            setsockopt(s6, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&dscp_ef), sizeof(dscp_ef));

#ifdef _WIN32
            BOOL new_behavior = FALSE;
            DWORD bytes_ret = 0;
            WSAIoctl(s6, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior), nullptr, 0, &bytes_ret, nullptr, nullptr);
#endif

            sockaddr_in6 a6{};
            a6.sin6_family = AF_INET6;
            a6.sin6_port = htons(port);
            a6.sin6_addr = in6addr_any;
            if (bind(s6, reinterpret_cast<const sockaddr*>(&a6), sizeof(a6)) == 0) {
                sock_ = s6;
                family_ = AF_INET6;
                dual_stack_ = true;
                return true;
            }
            CloseSock(s6);
        }
    }

    return BindIPv4(port, bind_ip.empty() ? "0.0.0.0" : bind_ip, buf_bytes);
}

bool UdpSocket::BindIPv4(uint16_t port, const std::string& bind_ip, int buf_bytes) {
    Close();
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;

    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf_bytes), sizeof(buf_bytes));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf_bytes), sizeof(buf_bytes));
    int dscp_ef = 0xB8;
    setsockopt(s, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&dscp_ef), sizeof(dscp_ef));

#ifdef _WIN32
    BOOL new_behavior = FALSE;
    DWORD bytes_ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior), nullptr, 0, &bytes_ret, nullptr, nullptr);
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (bind_ip.empty() || bind_ip == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        inet_pton(AF_INET, bind_ip.c_str(), &addr.sin_addr);
    }

    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        CloseSock(s);
        return false;
    }

    sock_ = s;
    family_ = AF_INET;
    dual_stack_ = false;
    return true;
}

uint16_t UdpSocket::BoundPort() const {
    if (sock_ == INVALID_SOCKET) return 0;
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    if (getsockname(sock_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return 0;
    if (addr.ss_family == AF_INET) return ntohs(reinterpret_cast<const sockaddr_in*>(&addr)->sin_port);
    if (addr.ss_family == AF_INET6) return ntohs(reinterpret_cast<const sockaddr_in6*>(&addr)->sin6_port);
    return 0;
}

bool UdpSocket::SendTo(const void* data, size_t len, const Endpoint& ep) {
    if (sock_ == INVALID_SOCKET || !ep.valid) return false;

    if (family_ == AF_INET6 && ep.addr.ss_family == AF_INET) {
        sockaddr_in6 mapped = MakeIPv4Mapped(*reinterpret_cast<const sockaddr_in*>(&ep.addr));
        int n = static_cast<int>(sendto(sock_, static_cast<const char*>(data), static_cast<int>(len), kSendFlags,
                       reinterpret_cast<const sockaddr*>(&mapped), sizeof(mapped)));
        return n == static_cast<int>(len);
    }

    if (family_ == AF_INET && ep.addr.ss_family == AF_INET6) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&ep.addr);
        if (!IsIPv4MappedIPv6(v6->sin6_addr)) return false;
        sockaddr_in v4{};
        v4.sin_family = AF_INET;
        v4.sin_port = v6->sin6_port;
        std::memcpy(&v4.sin_addr, reinterpret_cast<const uint8_t*>(&v6->sin6_addr) + 12, 4);
        int n = static_cast<int>(sendto(sock_, static_cast<const char*>(data), static_cast<int>(len), kSendFlags,
                       reinterpret_cast<const sockaddr*>(&v4), sizeof(v4)));
        return n == static_cast<int>(len);
    }

    int n = static_cast<int>(sendto(sock_, static_cast<const char*>(data), static_cast<int>(len), kSendFlags,
                   reinterpret_cast<const sockaddr*>(&ep.addr), ep.addr_len));
    return n == static_cast<int>(len);
}

size_t UdpSocket::SendToMany(const void* data, size_t len, const Endpoint* eps, size_t count) {
    if (sock_ == INVALID_SOCKET || !data || len == 0 || !eps || count == 0) return 0;
    if (count == 1) return SendTo(data, len, eps[0]) ? 1u : 0u;

#ifdef __linux__
    size_t total_sent = 0;
    constexpr size_t kChunk = 64;
    mmsghdr msgs[kChunk];
    iovec iovs[kChunk];
    sockaddr_storage addrs[kChunk];

    size_t off = 0;
    while (off < count) {
        size_t batch = std::min(kChunk, count - off);
        unsigned int m = 0;
        for (size_t i = 0; i < batch; ++i) {
            const Endpoint& ep = eps[off + i];
            if (!ep.valid) continue;

            socklen_t addr_len = 0;
            if (family_ == AF_INET6 && ep.addr.ss_family == AF_INET) {
                sockaddr_in6 mapped = MakeIPv4Mapped(*reinterpret_cast<const sockaddr_in*>(&ep.addr));
                std::memcpy(&addrs[m], &mapped, sizeof(mapped));
                addr_len = sizeof(mapped);
            } else if (family_ == AF_INET && ep.addr.ss_family == AF_INET6) {
                const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&ep.addr);
                if (!IsIPv4MappedIPv6(v6->sin6_addr)) continue;
                sockaddr_in v4{};
                v4.sin_family = AF_INET;
                v4.sin_port = v6->sin6_port;
                std::memcpy(&v4.sin_addr, reinterpret_cast<const uint8_t*>(&v6->sin6_addr) + 12, 4);
                std::memcpy(&addrs[m], &v4, sizeof(v4));
                addr_len = sizeof(v4);
            } else {
                std::memcpy(&addrs[m], &ep.addr, static_cast<size_t>(ep.addr_len));
                addr_len = static_cast<socklen_t>(ep.addr_len);
            }

            iovs[m].iov_base = const_cast<void*>(data);
            iovs[m].iov_len = len;
            std::memset(&msgs[m], 0, sizeof(msgs[m]));
            msgs[m].msg_hdr.msg_name = &addrs[m];
            msgs[m].msg_hdr.msg_namelen = addr_len;
            msgs[m].msg_hdr.msg_iov = &iovs[m];
            msgs[m].msg_hdr.msg_iovlen = 1;
            ++m;
        }
        if (m > 0) {
            int sent = ::sendmmsg(sock_, msgs, m, kSendFlags);
            if (sent > 0) total_sent += static_cast<size_t>(sent);
        }
        off += batch;
    }
    return total_sent;
#else
    size_t total_sent = 0;
    for (size_t i = 0; i < count; ++i) {
        if (SendTo(data, len, eps[i])) ++total_sent;
    }
    return total_sent;
#endif
}

int UdpSocket::RecvFrom(void* buf, size_t max_len, Endpoint& out_from, int timeout_ms) {
    if (sock_ == INVALID_SOCKET) return -1;
    if (timeout_ms > 0 && !WaitSocketReadable(sock_, timeout_ms)) {
        return 0;
    }
    sockaddr_storage from{};
    socklen_t from_len = sizeof(from);
    int n = static_cast<int>(recvfrom(sock_, static_cast<char*>(buf), static_cast<int>(max_len), 0,
                     reinterpret_cast<sockaddr*>(&from), &from_len));
    if (n <= 0) return -1;
    out_from.addr = from;
    out_from.addr_len = static_cast<int>(from_len);
    out_from.valid = true;
    return n;
}

int UdpSocket::RecvBatch(BatchRecvSlot* slots, int max_pkts, int timeout_ms) {
    if (sock_ == INVALID_SOCKET || !slots || max_pkts <= 0) return -1;
#ifdef __linux__
    if (timeout_ms > 0 && !WaitSocketReadable(sock_, timeout_ms)) {
        return 0;
    }
    constexpr int kMaxBatch = 32;
    const int nmax = std::min(max_pkts, kMaxBatch);
    mmsghdr msgs[kMaxBatch];
    iovec iovs[kMaxBatch];
    sockaddr_storage addrs[kMaxBatch];

    for (int i = 0; i < nmax; ++i) {
        iovs[i].iov_base = slots[i].data;
        iovs[i].iov_len = slots[i].cap;
        std::memset(&msgs[i], 0, sizeof(msgs[i]));
        msgs[i].msg_hdr.msg_name = &addrs[i];
        msgs[i].msg_hdr.msg_namelen = sizeof(addrs[i]);
        msgs[i].msg_hdr.msg_iov = &iovs[i];
        msgs[i].msg_hdr.msg_iovlen = 1;
    }

    int got = ::recvmmsg(sock_, msgs, static_cast<unsigned int>(nmax), MSG_DONTWAIT, nullptr);
    if (got < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        return -1;
    }
    for (int i = 0; i < got; ++i) {
        slots[i].len = static_cast<size_t>(msgs[i].msg_len);
        slots[i].from.addr = addrs[i];
        slots[i].from.addr_len = static_cast<int>(msgs[i].msg_hdr.msg_namelen);
        slots[i].from.valid = (slots[i].from.addr_len > 0);
    }
    return got;
#else
    int n = RecvFrom(slots[0].data, slots[0].cap, slots[0].from, timeout_ms);
    if (n <= 0) return n;
    slots[0].len = static_cast<size_t>(n);
    // O que mais já estiver na fila sai agora, sem voltar ao laço de quem chamou a cada pacote
    int got = 1;
    while (got < max_pkts) {
        u_long pending = 0;
        if (ioctlsocket(sock_, FIONREAD, &pending) != 0 || pending == 0) break;
        n = RecvFrom(slots[got].data, slots[got].cap, slots[got].from, 0);
        if (n <= 0) break;
        slots[got].len = static_cast<size_t>(n);
        ++got;
    }
    return got;
#endif
}

void UdpSocket::WakeRecv() {
    if (sock_ == INVALID_SOCKET) return;
    const uint16_t port = BoundPort();
    if (port == 0) return;
    Endpoint self_ep;
    const bool v6 = (family_ == AF_INET6);
    if (!ResolveEndpoint(v6 ? "::1" : "127.0.0.1", port, self_ep, v6 ? AF_INET6 : AF_INET)) return;
    const uint8_t b = 0;
    sendto(sock_, reinterpret_cast<const char*>(&b), 1, 0, reinterpret_cast<const sockaddr*>(&self_ep.addr),
           self_ep.addr_len);
}

void UdpSocket::Close() {
    if (sock_ != INVALID_SOCKET) {
        CloseSock(sock_);
        sock_ = INVALID_SOCKET;
    }
    family_ = AF_UNSPEC;
    dual_stack_ = false;
}

} // namespace velox
