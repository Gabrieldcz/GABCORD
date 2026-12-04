#pragma once

#include "common/net_socket.hpp"
#include "common/protocol.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace velox {

constexpr size_t kRudpHeaderSize = 24;
constexpr size_t kRudpMaxPayload = 1180; // Cabe com folga dentro do MTU de 1220 bytes de IPv6/PPPoE
constexpr size_t kRudpMaxWindow  = 256;  // ~300 KiB em trânsito por stream (~10 MB/s a 30ms de RTT, RAM O(1))

constexpr uint8_t kRudpFlagSyn  = 0x01;
constexpr uint8_t kRudpFlagAck  = 0x02;
constexpr uint8_t kRudpFlagFin  = 0x04;
constexpr uint8_t kRudpFlagRst  = 0x08;
constexpr uint8_t kRudpFlagData = 0x10;
constexpr uint8_t kRudpFlagPing = 0x20;

struct RudpHeader {
    uint8_t udp_type = static_cast<uint8_t>(UdpPacketType::RudpPacket);
    uint8_t flags = 0;
    uint16_t payload_len = 0;
    uint32_t session_id = 0;
    uint32_t stream_id = 0;
    uint32_t seq = 0;
    uint32_t ack_seq = 0;
    uint32_t sack_bits = 0;
};

bool SerializeRudpPacket(const RudpHeader& hdr, const uint8_t* payload, size_t payload_len,
                         std::vector<uint8_t>& out);
size_t SerializeRudpPacketInto(const RudpHeader& hdr, const uint8_t* payload, size_t payload_len,
                               uint8_t* out, size_t out_cap);
bool DeserializeRudpHeader(const uint8_t* data, size_t len, RudpHeader& out);

// Ponte confiável e ordenada de vários streams UDP <-> TCP em localhost.
// Multiplexa conexões TCP quaisquer (controle 'VLX1' + streams de arquivo 'VLF1' simultâneos e sem limite)
// sobre um furo UDP já aberto por punch, enquanto mantém voz/vídeo 4K120 em tempo real no UDP bruto.
class RudpPeer {
public:
    using SendUdpFn = std::function<void(const uint8_t* data, size_t len, const Endpoint& dst)>;
    using OnLocalTcpOpenedFn = std::function<void(uint16_t local_source_port)>;

    RudpPeer();
    ~RudpPeer();

    RudpPeer(const RudpPeer&) = delete;
    RudpPeer& operator=(const RudpPeer&) = delete;

    // Modo cliente: escuta em 127.0.0.1:<out_local_tcp_port> e repassa cada conexão TCP local aceita
    // por UDP confiável para remote_ep.
    bool StartClientBridge(uint32_t session_id, const Endpoint& remote_ep,
                           SendUdpFn send_udp, uint16_t& out_local_tcp_port);

    // Modo host: quando o remoto abre um stream (SYN), conecta um socket TCP local de loopback em
    // 127.0.0.1:<target_local_tcp_port> (registrando antes a porta de origem via on_local_opened).
    bool StartHostBridge(uint32_t session_id, const Endpoint& remote_ep,
                         uint16_t target_local_tcp_port, SendUdpFn send_udp,
                         OnLocalTcpOpenedFn on_local_opened = nullptr,
                         OnLocalTcpOpenedFn on_local_failed = nullptr);

    void Stop();

    // Recebe os datagramas UdpPacketType::RudpPacket vindos do loop de recebimento do UdpSocket compartilhado.
    // Não bloqueante: enfileira o pacote para a thread de bombeamento dedicada do RudpPeer.
    void OnUdpPacket(const uint8_t* data, size_t len, const Endpoint& from);

    bool IsRunning() const { return running_.load(); }
    bool IsAlive(uint32_t timeout_ms = 20000) const;
    uint32_t SessionId() const { return session_id_; }
    uint16_t LocalListenPort() const { return local_listen_port_; }
    Endpoint RemoteEndpoint() const;

private:
    struct TxPacket {
        uint8_t flags = 0;
        std::vector<uint8_t> payload;
        uint32_t last_sent_ms = 0;
        uint32_t first_sent_ms = 0;
        uint32_t retransmits = 0;
    };

    struct RxPacket {
        uint8_t flags = 0;
        std::vector<uint8_t> payload;
    };

    struct Stream {
        uint32_t id = 0;
        SOCKET tcp = INVALID_SOCKET;
        uint32_t next_tx_seq = 1;
        uint32_t tx_acked_seq = 0;
        std::map<uint32_t, TxPacket> unacked;

        uint32_t rx_next_seq = 1;
        std::map<uint32_t, RxPacket> rx_ooo;
        std::deque<std::vector<uint8_t>> tcp_write_q;
        size_t tcp_write_off = 0;

        bool fin_sent = false;
        bool fin_recvd = false;
        bool shutdown_sent = false;
        bool rst_or_dead = false;
        bool ack_dirty = false;
        uint32_t unacked_rx_count = 0;
        uint32_t last_ack_sent_ms = 0;
        uint32_t closed_at_ms = 0;
    };

    struct IncomingDatagram {
        std::vector<uint8_t> bytes;
        Endpoint from;
    };

    void PumpLoop();
    void ProcessIncoming(const IncomingDatagram& dg, uint32_t now_ms);
    void SendRudpFrame(uint8_t flags, uint32_t stream_id, uint32_t seq,
                       uint32_t ack_seq, uint32_t sack_bits,
                       const uint8_t* payload, size_t payload_len);
    uint32_t BuildSackBits(const Stream& s) const;
    void FlushStreamAck(Stream& s, uint32_t now_ms);
    void QueueTxPacket(Stream& s, uint8_t flags, const uint8_t* payload, size_t len, uint32_t now_ms);
    void DrainOrderedRx(Stream& s);
    void ObserveRttSample(uint32_t sample_ms);
    uint32_t ComputeBaseRtoMs() const;
    SOCKET OpenLoopbackTargetSocket(uint16_t target_port);
    void CloseStreamSocket(Stream& s);

    bool is_host_ = false;
    bool is_relay_ = false;
    double srtt_ms_ = 0.0;
    double rttvar_ms_ = 0.0;
    bool has_rtt_sample_ = false;
    uint32_t session_id_ = 0;
    uint16_t local_listen_port_ = 0;
    uint16_t target_local_tcp_port_ = 0;
    SOCKET listen_sock_ = INVALID_SOCKET;

    SendUdpFn send_udp_;
    OnLocalTcpOpenedFn on_local_opened_;
    OnLocalTcpOpenedFn on_local_failed_;

    mutable std::mutex ep_mtx_;
    Endpoint remote_ep_{};

    std::mutex rx_mtx_;
    std::deque<IncomingDatagram> rx_queue_;

    std::map<uint32_t, Stream> streams_;
    uint32_t next_stream_id_ = 1;

    std::atomic<bool> running_{false};
    std::atomic<uint32_t> last_rx_ms_{0};
    std::thread pump_thread_;
};

} // namespace velox
