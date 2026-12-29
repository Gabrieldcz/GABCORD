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

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

#include "common/protocol.hpp"

namespace velox {

// true se o JSON (texto) passa de max_depth níveis de [ ] e { } fora de strings
bool JsonNestingTooDeep(const std::string& text, int max_depth);

class TlsSession;
class TlsServerIdentity;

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
// Alias para compatibilidade com versões anteriores
inline bool ResolveIPv4(const std::string& host, uint16_t port, Endpoint& out) {
    return ResolveEndpoint(host, port, out, AF_INET);
}

std::vector<std::string> GetLocalIPv4Addresses();
std::vector<std::string> GetGlobalIPv6Addresses();
std::string GetPreferredLanIPv4();
std::string GetPreferredOutboundIPv6();

// Helpers de endpoint IPv6 ULA virtual não roteável para as sessões do Cloud Relay
Endpoint MakeRelayEndpoint(uint32_t session_id);
bool IsRelayEndpoint(const Endpoint& ep, uint32_t& out_session_id);

class TcpSocket {
public:
    TcpSocket();
    explicit TcpSocket(SOCKET s);
    ~TcpSocket();

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;
    TcpSocket(TcpSocket&& o) noexcept;
    TcpSocket& operator=(TcpSocket&& o) noexcept;

    bool IsValid() const { return sock_ != INVALID_SOCKET; }
    SOCKET Raw() const { return sock_; }

    bool Connect(const std::string& host, uint16_t port, int timeout_ms = 4000);
    // Corrida paralela Happy Eyeballs entre vários candidatos (host, porta) (LAN, IPv4 via UPnP, IPv6 global)
    bool ConnectBestCandidate(const std::vector<std::pair<std::string, uint16_t>>& candidates,
                              std::string& out_connected_host, int timeout_ms = 3500);

    bool Listen(uint16_t port, const std::string& bind_ip = "");
    bool Accept(TcpSocket& out_client, Endpoint* out_ep = nullptr, int timeout_ms = 100);
    uint16_t BoundPort() const;
    bool IsDualStack() const { return dual_stack_; }

    bool SendAll(const void* data, size_t len);
    bool RecvExact(void* data, size_t len, int timeout_ms = 0);
    int RecvSome(void* data, size_t max_len, int timeout_ms = 1000);
    // Espia os 4 primeiros bytes sem consumir: 1 = veio 4 bytes, 0 = timeout, -1 = fechado/erro
    int PeekMagic(uint32_t& out_magic, int timeout_ms = 150);

    bool SendJsonFrame(const nlohmann::json& j);
    // Retorna 1 quando recebeu um quadro, 0 no timeout, -1 em erro/desconexão.
    // max_bytes: maior quadro aceito (o servidor usa um teto pequeno antes do login). frame_deadline_ms > 0: o quadro
    // inteiro, do cabeçalho ao último byte, precisa chegar nesse prazo (quem manda 1 byte a cada 4 s não segura a
    // conexão para sempre). JSON aninhado demais é recusado antes de virar objeto.
    // rx_progress_ms: se vier, recebe NowSteadyMs() a cada pedaço que chega (um quadro grande num upload lento conta
    // como conexão viva enquanto os bytes estão chegando, e não só quando ele termina)
    int RecvJsonFrame(nlohmann::json& out, int timeout_ms = 100, uint32_t max_bytes = kMaxTcpFrameBytes,
                      int frame_deadline_ms = 0, std::atomic<uint32_t>* rx_progress_ms = nullptr);

    // TLS 1.2 sobre o socket já conectado. pin_hex vazio = criptografa sem fixar a chave do servidor.
    bool StartTlsClient(const std::string& pin_hex, int timeout_ms = 8000, std::string* out_error = nullptr);
    bool StartTlsServer(const std::shared_ptr<TlsServerIdentity>& identity, int timeout_ms = 8000,
                        std::string* out_error = nullptr);
    bool IsTls() const { return static_cast<bool>(tls_); }
    // Espia o primeiro byte bruto (antes do TLS): 1 = ok, 0 = timeout, -1 = fechado/erro
    int PeekRawByte(uint8_t& out_byte, int timeout_ms = 150);

    // Só derruba a conexão (shutdown) sem fechar o handle nem pegar a trava do TLS: seguro de chamar de outra
    // thread enquanto alguém está escrevendo; quem lê vê o erro e chama Close() depois
    void Shutdown();
    void Close();

private:
    void ConfigureSocket();
    bool WaitReadable(int timeout_ms);
    // >0 bytes, 0 timeout, -1 fechado/erro (timeout_ms <= 0 = espera sem limite)
    int ReadSome(void* data, size_t max_len, int timeout_ms);
    SOCKET sock_ = INVALID_SOCKET;
    bool dual_stack_ = false;
    std::atomic<bool> aborted_{false}; // Shutdown() chamado: no Windows isso não acorda quem espera por dados
    std::unique_ptr<TlsSession> tls_;
    std::string rbuf_; // texto puro já decifrado e ainda não consumido (PeekMagic sobre TLS)
};

// Fila de recebimento UDP do cliente. Uma transmissão de 12 Mbps enche 2 MB em pouco mais de 1 s: com um jogo
// segurando a CPU o Windows descartava voz e vídeo. Com 8 MB cabem uns 5 s; a memória só é usada se encher
constexpr int kClientUdpBufferBytes = 8 * 1024 * 1024;

class UdpSocket {
public:
    UdpSocket() = default;
    ~UdpSocket();

    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    UdpSocket(UdpSocket&& o) noexcept;
    UdpSocket& operator=(UdpSocket&& o) noexcept;

    bool IsValid() const { return sock_ != INVALID_SOCKET; }
    // Quando bind_ip está vazio, faz bind dual-stack IPv6+IPv4 (cai para IPv4 se não houver IPv6)
    bool Bind(uint16_t port, const std::string& bind_ip = "", int buf_bytes = 8 * 1024 * 1024);
    // Socket explicitamente só IPv4 (usado no multicast SSDP e no STUN IPv4)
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
    // Espalha um datagrama para vários endpoints num único lote do kernel (sendmmsg no Linux, loop no Windows).
    size_t SendToMany(const void* data, size_t len, const Endpoint* eps, size_t count);
    // Retorna os bytes recebidos (>0), 0 no timeout, -1 em erro
    int RecvFrom(void* buf, size_t max_len, Endpoint& out_from, int timeout_ms = 20);
    // Recebe até max_pkts datagramas num único lote do kernel (recvmmsg no Linux; no Windows esvazia a fila).
    // Retorna a quantidade de pacotes (>0), 0 no timeout, -1 em erro.
    int RecvBatch(BatchRecvSlot* slots, int max_pkts, int timeout_ms = 20);

    void Close();
    // Acorda um RecvFrom parado em outra thread (manda 1 byte para a própria porta pelo loopback).
    // Fechar o socket nem sempre tira o select() da espera no Windows.
    void WakeRecv();

private:
    SOCKET sock_ = INVALID_SOCKET;
    int family_ = AF_UNSPEC;
    bool dual_stack_ = false;
};

} // namespace velox
