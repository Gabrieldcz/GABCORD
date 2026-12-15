#include "common/rudp_tunnel.hpp"

#ifdef _WIN32
#include "common/realtime_thread.hpp"
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/time.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstring>

namespace velox {

namespace {

#ifdef _WIN32
constexpr int kRudpSendFlags = 0;
constexpr int kRudpShutSend = SD_SEND;
constexpr int kRudpShutBoth = SD_BOTH;
inline void RudpCloseSock(SOCKET s) { closesocket(s); }
inline void RudpSetNonBlocking(SOCKET s) {
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
}
inline bool RudpWouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK; }
#else
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
constexpr int kRudpSendFlags = MSG_NOSIGNAL;
constexpr int kRudpShutSend = SHUT_WR;
constexpr int kRudpShutBoth = SHUT_RDWR;
inline void RudpCloseSock(SOCKET s) { ::close(s); }
inline void RudpSetNonBlocking(SOCKET s) {
    int flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0) fcntl(s, F_SETFL, flags | O_NONBLOCK);
}
inline bool RudpWouldBlock() { return errno == EWOULDBLOCK || errno == EAGAIN; }
#endif

template <typename T>
void WriteLE(uint8_t* dst, T v) {
    std::memcpy(dst, &v, sizeof(T));
}

template <typename T>
T ReadLE(const uint8_t* src) {
    T v{};
    std::memcpy(&v, src, sizeof(T));
    return v;
}

void ConfigureLoopbackTcp(SOCKET s) {
    if (s == INVALID_SOCKET) return;
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    int buf_sz = 512 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf_sz), sizeof(buf_sz));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf_sz), sizeof(buf_sz));
    RudpSetNonBlocking(s);
}

} // namespace

size_t SerializeRudpPacketInto(const RudpHeader& hdr, const uint8_t* payload, size_t payload_len,
                               uint8_t* out, size_t out_cap) {
    if (!out || payload_len > kRudpMaxPayload) return 0;
    if (payload_len > 0 && !payload) return 0;
    const size_t total = kRudpHeaderSize + payload_len;
    if (total > out_cap) return 0;
    out[0] = static_cast<uint8_t>(UdpPacketType::RudpPacket);
    out[1] = hdr.flags;
    WriteLE<uint16_t>(out + 2, static_cast<uint16_t>(payload_len));
    WriteLE<uint32_t>(out + 4, hdr.session_id);
    WriteLE<uint32_t>(out + 8, hdr.stream_id);
    WriteLE<uint32_t>(out + 12, hdr.seq);
    WriteLE<uint32_t>(out + 16, hdr.ack_seq);
    WriteLE<uint32_t>(out + 20, hdr.sack_bits);
    if (payload_len > 0) {
        std::memcpy(out + kRudpHeaderSize, payload, payload_len);
    }
    return total;
}

bool SerializeRudpPacket(const RudpHeader& hdr, const uint8_t* payload, size_t payload_len,
                         std::vector<uint8_t>& out) {
    if (payload_len > kRudpMaxPayload) return false;
    if (payload_len > 0 && !payload) return false;
    out.resize(kRudpHeaderSize + payload_len);
    return SerializeRudpPacketInto(hdr, payload, payload_len, out.data(), out.size()) == out.size();
}

bool DeserializeRudpHeader(const uint8_t* data, size_t len, RudpHeader& out) {
    if (!data || len < kRudpHeaderSize) return false;
    if (data[0] != static_cast<uint8_t>(UdpPacketType::RudpPacket)) return false;
    out.udp_type = data[0];
    out.flags = data[1];
    out.payload_len = ReadLE<uint16_t>(data + 2);
    out.session_id = ReadLE<uint32_t>(data + 4);
    out.stream_id = ReadLE<uint32_t>(data + 8);
    out.seq = ReadLE<uint32_t>(data + 12);
    out.ack_seq = ReadLE<uint32_t>(data + 16);
    out.sack_bits = ReadLE<uint32_t>(data + 20);
    if (out.payload_len > kRudpMaxPayload) return false;
    if (kRudpHeaderSize + static_cast<size_t>(out.payload_len) > len) return false;
    return out.session_id != 0;
}

RudpPeer::RudpPeer() = default;

RudpPeer::~RudpPeer() {
    Stop();
}

bool RudpPeer::StartClientBridge(uint32_t session_id, const Endpoint& remote_ep,
                                 SendUdpFn send_udp, uint16_t& out_local_tcp_port) {
    Stop();
    out_local_tcp_port = 0;
    if (session_id == 0 || !remote_ep.valid || !send_udp) return false;

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;
    int reuse = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    if (bind(ls, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0 ||
        listen(ls, 16) != 0) {
        RudpCloseSock(ls);
        return false;
    }
    socklen_t slen = sizeof(sin);
    if (getsockname(ls, reinterpret_cast<sockaddr*>(&sin), &slen) != 0) {
        RudpCloseSock(ls);
        return false;
    }
    RudpSetNonBlocking(ls);

    is_host_ = false;
    uint32_t dummy_rsid = 0;
    is_relay_ = IsRelayEndpoint(remote_ep, dummy_rsid);
    session_id_ = session_id;
    listen_sock_ = ls;
    local_listen_port_ = ntohs(sin.sin_port);
    out_local_tcp_port = local_listen_port_;
    target_local_tcp_port_ = 0;
    send_udp_ = std::move(send_udp);
    on_local_opened_ = nullptr;
    on_local_failed_ = nullptr;
    {
        std::lock_guard<std::mutex> lk(ep_mtx_);
        remote_ep_ = remote_ep;
    }
    next_stream_id_ = 1;
    last_rx_ms_.store(NowSteadyMs());
    running_.store(true);
    pump_thread_ = std::thread(&RudpPeer::PumpLoop, this);
    return true;
}

bool RudpPeer::StartHostBridge(uint32_t session_id, const Endpoint& remote_ep,
                               uint16_t target_local_tcp_port, SendUdpFn send_udp,
                               OnLocalTcpOpenedFn on_local_opened,
                               OnLocalTcpOpenedFn on_local_failed) {
    Stop();
    if (session_id == 0 || !remote_ep.valid || target_local_tcp_port == 0 || !send_udp) return false;

    is_host_ = true;
    uint32_t dummy_rsid = 0;
    is_relay_ = IsRelayEndpoint(remote_ep, dummy_rsid);
    session_id_ = session_id;
    listen_sock_ = INVALID_SOCKET;
    local_listen_port_ = 0;
    target_local_tcp_port_ = target_local_tcp_port;
    send_udp_ = std::move(send_udp);
    on_local_opened_ = std::move(on_local_opened);
    on_local_failed_ = std::move(on_local_failed);
    {
        std::lock_guard<std::mutex> lk(ep_mtx_);
        remote_ep_ = remote_ep;
    }
    last_rx_ms_.store(NowSteadyMs());
    running_.store(true);
    pump_thread_ = std::thread(&RudpPeer::PumpLoop, this);
    return true;
}

void RudpPeer::Stop() {
    running_.store(false);
    // Espera a thread de bombeamento sair ANTES de fechar o socket de escuta: ela usa listen_sock_ no
    // accept/select, e fechar por baixo dela era corrida (o número do socket podia até ser reaproveitado
    // por outro socket do app e a thread aceitar nele). Ela sai sozinha em no máximo ~10 ms.
    if (pump_thread_.joinable() && pump_thread_.get_id() != std::this_thread::get_id()) {
        pump_thread_.join();
    }
    if (listen_sock_ != INVALID_SOCKET) {
        RudpCloseSock(listen_sock_);
        listen_sock_ = INVALID_SOCKET;
    }
    for (auto& [sid, s] : streams_) {
        CloseStreamSocket(s);
    }
    streams_.clear();
    {
        std::lock_guard<std::mutex> lk(rx_mtx_);
        rx_queue_.clear();
    }
    local_listen_port_ = 0;
    srtt_ms_ = 0.0;
    rttvar_ms_ = 0.0;
    has_rtt_sample_ = false;
}

void RudpPeer::OnUdpPacket(const uint8_t* data, size_t len, const Endpoint& from) {
    if (!running_.load() || !data || len < kRudpHeaderSize) return;
    last_rx_ms_.store(NowSteadyMs());
    if (from.valid) {
        std::lock_guard<std::mutex> lk(ep_mtx_);
        remote_ep_ = from;
    }
    IncomingDatagram dg;
    dg.bytes.assign(data, data + len);
    dg.from = from;
    std::lock_guard<std::mutex> lk(rx_mtx_);
    if (rx_queue_.size() < 8192) {
        rx_queue_.push_back(std::move(dg));
    }
}

bool RudpPeer::IsAlive(uint32_t timeout_ms) const {
    if (!running_.load()) return false;
    const uint32_t last = last_rx_ms_.load(); // antes do relógio: um pacote chegando no meio daria "49 dias parado"
    return (NowSteadyMs() - last) < timeout_ms;
}

Endpoint RudpPeer::RemoteEndpoint() const {
    std::lock_guard<std::mutex> lk(ep_mtx_);
    return remote_ep_;
}

void RudpPeer::CloseStreamSocket(Stream& s) {
    if (s.tcp != INVALID_SOCKET) {
        shutdown(s.tcp, kRudpShutBoth);
        RudpCloseSock(s.tcp);
        s.tcp = INVALID_SOCKET;
    }
}

SOCKET RudpPeer::OpenLoopbackTargetSocket(uint16_t target_port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    // Faz bind explícito em 127.0.0.1:0 PRIMEIRO, para sabermos a porta de origem local exata ANTES do connect()
    // -> garante que o VeloxServer marque esta conexão em ponte como não-loopback, SEM nenhuma condição de corrida!
    sockaddr_in local_addr{};
    local_addr.sin_family = AF_INET;
    local_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local_addr.sin_port = 0;
    if (bind(s, reinterpret_cast<const sockaddr*>(&local_addr), sizeof(local_addr)) != 0) {
        RudpCloseSock(s);
        return INVALID_SOCKET;
    }
    socklen_t alen = sizeof(local_addr);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&local_addr), &alen) != 0) {
        RudpCloseSock(s);
        return INVALID_SOCKET;
    }
    uint16_t src_port = ntohs(local_addr.sin_port);
    if (on_local_opened_) {
        on_local_opened_(src_port);
    }

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons(target_port);
    if (connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) != 0) {
        if (on_local_failed_) {
            on_local_failed_(src_port);
        }
        RudpCloseSock(s);
        return INVALID_SOCKET;
    }
    ConfigureLoopbackTcp(s);
    return s;
}

void RudpPeer::SendRudpFrame(uint8_t flags, uint32_t stream_id, uint32_t seq,
                             uint32_t ack_seq, uint32_t sack_bits,
                             const uint8_t* payload, size_t payload_len) {
    RudpHeader hdr{};
    hdr.flags = flags;
    hdr.payload_len = static_cast<uint16_t>(payload_len);
    hdr.session_id = session_id_;
    hdr.stream_id = stream_id;
    hdr.seq = seq;
    hdr.ack_seq = ack_seq;
    hdr.sack_bits = sack_bits;
    uint8_t wire[kRudpHeaderSize + kRudpMaxPayload];
    const size_t wire_len = SerializeRudpPacketInto(hdr, payload, payload_len, wire, sizeof(wire));
    if (wire_len == 0) return;
    Endpoint dst = RemoteEndpoint();
    if (dst.valid && send_udp_) {
        send_udp_(wire, wire_len, dst);
    }
}

void RudpPeer::ObserveRttSample(uint32_t sample_ms) {
    const double s = std::clamp(static_cast<double>(sample_ms), 2.0, 2500.0);
    if (!has_rtt_sample_) {
        srtt_ms_ = s;
        rttvar_ms_ = s * 0.5;
        has_rtt_sample_ = true;
    } else {
        const double diff = (srtt_ms_ >= s) ? (srtt_ms_ - s) : (s - srtt_ms_);
        rttvar_ms_ = 0.75 * rttvar_ms_ + 0.25 * diff;
        srtt_ms_ = 0.875 * srtt_ms_ + 0.125 * s;
    }
}

uint32_t RudpPeer::ComputeBaseRtoMs() const {
    if (!has_rtt_sample_) {
        return is_relay_ ? 420u : 110u;
    }
    const double rto = srtt_ms_ + std::max(25.0, 4.0 * rttvar_ms_);
    const uint32_t floor_ms = is_relay_ ? 240u : 65u;
    const uint32_t ceil_ms = is_relay_ ? 1400u : 700u;
    return std::clamp(static_cast<uint32_t>(rto + 0.5), floor_ms, ceil_ms);
}

uint32_t RudpPeer::BuildSackBits(const Stream& s) const {
    uint32_t bits = 0;
    for (const auto& [seq, _] : s.rx_ooo) {
        if (seq > s.rx_next_seq) {
            uint32_t diff = seq - s.rx_next_seq;
            if (diff >= 1 && diff <= 32) {
                bits |= (1u << (diff - 1));
            }
        }
    }
    return bits;
}

void RudpPeer::FlushStreamAck(Stream& s, uint32_t now_ms) {
    uint32_t ack = (s.rx_next_seq > 1) ? (s.rx_next_seq - 1) : 0;
    SendRudpFrame(kRudpFlagAck, s.id, 0, ack, BuildSackBits(s), nullptr, 0);
    s.ack_dirty = false;
    s.unacked_rx_count = 0;
    s.last_ack_sent_ms = now_ms;
}

void RudpPeer::QueueTxPacket(Stream& s, uint8_t flags, const uint8_t* payload, size_t len, uint32_t now_ms) {
    uint32_t seq = s.next_tx_seq++;
    TxPacket tp{};
    tp.flags = flags;
    if (payload && len > 0) tp.payload.assign(payload, payload + len);
    tp.first_sent_ms = now_ms;
    tp.last_sent_ms = now_ms;
    tp.retransmits = 0;
    uint32_t ack = (s.rx_next_seq > 1) ? (s.rx_next_seq - 1) : 0;
    uint8_t wire_flags = flags | (ack > 0 ? kRudpFlagAck : 0);
    SendRudpFrame(wire_flags, s.id, seq, ack, BuildSackBits(s), tp.payload.data(), tp.payload.size());
    if (ack > 0) {
        s.ack_dirty = false;
        s.unacked_rx_count = 0;
        s.last_ack_sent_ms = now_ms;
    }
    s.unacked[seq] = std::move(tp);
}

void RudpPeer::DrainOrderedRx(Stream& s) {
    while (true) {
        auto it = s.rx_ooo.find(s.rx_next_seq);
        if (it == s.rx_ooo.end()) break;
        RxPacket rp = std::move(it->second);
        s.rx_ooo.erase(it);
        s.rx_next_seq++;
        if (!rp.payload.empty()) {
            s.tcp_write_q.push_back(std::move(rp.payload));
        }
        if (rp.flags & kRudpFlagFin) {
            s.fin_recvd = true;
        }
    }
}

void RudpPeer::ProcessIncoming(const IncomingDatagram& dg, uint32_t now_ms) {
    RudpHeader hdr{};
    if (!DeserializeRudpHeader(dg.bytes.data(), dg.bytes.size(), hdr)) return;
    if (hdr.session_id != session_id_) return;

    if (hdr.stream_id == 0) {
        if (hdr.flags & kRudpFlagPing) {
            SendRudpFrame(kRudpFlagAck, 0, 0, 0, 0, nullptr, 0);
        }
        return;
    }

    const uint8_t* payload = dg.bytes.data() + kRudpHeaderSize;
    const size_t payload_len = hdr.payload_len;

    // Trata RST
    if (hdr.flags & kRudpFlagRst) {
        auto it = streams_.find(hdr.stream_id);
        if (it != streams_.end()) {
            CloseStreamSocket(it->second);
            it->second.rst_or_dead = true;
            streams_.erase(it);
        }
        return;
    }

    auto it = streams_.find(hdr.stream_id);
    if (it == streams_.end()) {
        // O host cria um novo socket TCP local em ponte SÓ no SYN (seq == 1)
        if (!is_host_ || !(hdr.flags & kRudpFlagSyn) || hdr.seq != 1) {
            if ((hdr.flags & (kRudpFlagData | kRudpFlagFin)) && hdr.seq > 64u) {
                SendRudpFrame(kRudpFlagRst, hdr.stream_id, 0, 0, 0, nullptr, 0);
            }
            return;
        }
        SOCKET local_s = OpenLoopbackTargetSocket(target_local_tcp_port_);
        if (local_s == INVALID_SOCKET) {
            SendRudpFrame(kRudpFlagRst, hdr.stream_id, 0, 0, 0, nullptr, 0);
            return;
        }
        Stream st{};
        st.id = hdr.stream_id;
        st.tcp = local_s;
        st.rx_next_seq = 2; // SYN (seq=1) consumido!
        if (payload_len > 0) {
            st.tcp_write_q.emplace_back(payload, payload + payload_len);
        }
        auto [ins_it, _] = streams_.emplace(hdr.stream_id, std::move(st));
        FlushStreamAck(ins_it->second, now_ms);
        return;
    }

    Stream& s = it->second;

    // 1. Processa o ACK cumulativo + máscara de bits do SACK (com amostragem de RTT pelo algoritmo de Karn)
    if ((hdr.flags & kRudpFlagAck) || hdr.ack_seq > 0) {
        // ACK de algo que nunca foi enviado (pacote velho de outra sessão, lixo do relay) é ignorado: com
        // tx_acked_seq passando de next_tx_seq, a conta da janela (next_tx_seq - tx_acked_seq) dava a volta
        // e o stream parava de enviar para sempre
        if (hdr.ack_seq > s.tx_acked_seq && hdr.ack_seq < s.next_tx_seq) {
            s.tx_acked_seq = hdr.ack_seq;
            for (auto uit = s.unacked.begin(); uit != s.unacked.end(); ) {
                if (uit->first <= s.tx_acked_seq) {
                    if (uit->second.retransmits == 0 && now_ms >= uit->second.first_sent_ms) {
                        ObserveRttSample(now_ms - uit->second.first_sent_ms);
                    }
                    uit = s.unacked.erase(uit);
                } else {
                    ++uit;
                }
            }
        }
        if (hdr.sack_bits != 0 && !s.unacked.empty()) {
            uint32_t highest_sacked = hdr.ack_seq;
            for (uint32_t bit = 0; bit < 32; ++bit) {
                if (hdr.sack_bits & (1u << bit)) {
                    // ack_seq foi recebido; ack_seq+1 é o primeiro pacote faltando (rx_next_seq);
                    // portanto o bit 0 representa ack_seq+2 (rx_next_seq+1).
                    uint32_t sseq = hdr.ack_seq + 2u + bit;
                    auto sit = s.unacked.find(sseq);
                    if (sit != s.unacked.end()) {
                        if (sit->second.retransmits == 0 && now_ms >= sit->second.first_sent_ms) {
                            ObserveRttSample(now_ms - sit->second.first_sent_ms);
                        }
                        s.unacked.erase(sit);
                    }
                    if (sseq > highest_sacked) highest_sacked = sseq;
                }
            }
            // Retransmissão rápida das lacunas abaixo de highest_sacked (limitada por rajada para não inundar a fila do roteador)
            int fast_rtx = 0;
            for (auto& [useq, tp] : s.unacked) {
                if (useq >= highest_sacked || fast_rtx >= 16) break;
                if ((now_ms - tp.last_sent_ms) >= 25u) {
                    tp.last_sent_ms = now_ms;
                    tp.retransmits++;
                    uint32_t ack = (s.rx_next_seq > 1) ? (s.rx_next_seq - 1) : 0;
                    SendRudpFrame(tp.flags | (ack > 0 ? kRudpFlagAck : 0), s.id, useq, ack,
                                  BuildSackBits(s), tp.payload.data(), tp.payload.size());
                    ++fast_rtx;
                }
            }
        }
    }

    // 2. Processa SYN / DATA / FIN em sequência
    const bool has_seq = (hdr.flags & (kRudpFlagSyn | kRudpFlagData | kRudpFlagFin)) != 0;
    if (has_seq && hdr.seq > 0) {
        if (hdr.seq < s.rx_next_seq) {
            // Pacote duplicado -> manda o ACK de novo na hora para o peer liberar a janela
            FlushStreamAck(s, now_ms);
        } else if (hdr.seq == s.rx_next_seq) {
            s.rx_next_seq++;
            if (payload_len > 0) {
                s.tcp_write_q.emplace_back(payload, payload + payload_len);
            }
            if (hdr.flags & kRudpFlagFin) {
                s.fin_recvd = true;
            }
            DrainOrderedRx(s);
            s.ack_dirty = true;
            s.unacked_rx_count++;
            if ((hdr.flags & (kRudpFlagSyn | kRudpFlagFin)) || s.unacked_rx_count >= 16) {
                FlushStreamAck(s, now_ms);
            }
        } else if (hdr.seq < s.rx_next_seq + static_cast<uint32_t>(kRudpMaxWindow) + 64u) {
            // Pacote fora de ordem -> guarda no buffer e manda SACK na hora!
            if (s.rx_ooo.find(hdr.seq) == s.rx_ooo.end()) {
                RxPacket rp{};
                rp.flags = hdr.flags;
                if (payload_len > 0) rp.payload.assign(payload, payload + payload_len);
                s.rx_ooo.emplace(hdr.seq, std::move(rp));
            }
            FlushStreamAck(s, now_ms);
        }
    }
}

void RudpPeer::PumpLoop() {
#ifdef _WIN32
    // Confirmações atrasadas por um jogo em prioridade Alta viravam reenvio à toa e voz picotada
    const RealtimeThreadScope prio(RealtimeThreadScope::Use::Network);
#endif
    uint32_t last_ping_ms = NowSteadyMs();
    std::vector<uint8_t> read_buf(kRudpMaxPayload);

    while (running_.load()) {
        const uint32_t now_ms = NowSteadyMs();

        // 1. Esvazia todos os datagramas UDP recebidos na fila
        std::deque<IncomingDatagram> local_rx;
        {
            std::lock_guard<std::mutex> lk(rx_mtx_);
            local_rx.swap(rx_queue_);
        }
        for (const auto& dg : local_rx) {
            ProcessIncoming(dg, now_ms);
        }

        // 2. Modo cliente: aceita novas conexões TCP locais de loopback
        if (!is_host_ && listen_sock_ != INVALID_SOCKET) {
            for (int acc = 0; acc < 8; ++acc) {
                SOCKET cs = accept(listen_sock_, nullptr, nullptr);
                if (cs == INVALID_SOCKET) break;
                ConfigureLoopbackTcp(cs);
                uint32_t sid = next_stream_id_++;
                if (sid == 0) sid = next_stream_id_++;
                Stream st{};
                st.id = sid;
                st.tcp = cs;
                auto [it, _] = streams_.emplace(sid, std::move(st));
                // Envia o SYN (seq=1) na hora para o host abrir o socket de loopback imediatamente
                QueueTxPacket(it->second, kRudpFlagSyn, nullptr, 0, now_ms);
            }
        }

        // 3. Bombeia todos os streams ativos: grava os bytes RX ordenados no TCP local, lê os bytes TX novos do TCP local
        bool any_work = !local_rx.empty();
        for (auto it = streams_.begin(); it != streams_.end(); ) {
            Stream& s = it->second;

            // 3a. Descarrega a fila de recebimento ordenada no socket TCP local de loopback
            while (s.tcp != INVALID_SOCKET && !s.tcp_write_q.empty()) {
                const auto& front = s.tcp_write_q.front();
                const size_t rem = front.size() - s.tcp_write_off;
                int n = static_cast<int>(send(s.tcp, reinterpret_cast<const char*>(front.data() + s.tcp_write_off),
                             static_cast<int>(rem), kRudpSendFlags));
                if (n > 0) {
                    any_work = true;
                    s.tcp_write_off += static_cast<size_t>(n);
                    if (s.tcp_write_off >= front.size()) {
                        s.tcp_write_q.pop_front();
                        s.tcp_write_off = 0;
                    }
                } else {
                    if (RudpWouldBlock()) break;
                    // Socket local fechado/quebrado
                    SendRudpFrame(kRudpFlagRst, s.id, 0, 0, 0, nullptr, 0);
                    CloseStreamSocket(s);
                    s.rst_or_dead = true;
                    break;
                }
            }

            if (s.tcp != INVALID_SOCKET && s.fin_recvd && s.tcp_write_q.empty() && !s.shutdown_sent) {
                shutdown(s.tcp, kRudpShutSend);
                s.shutdown_sent = true;
            }

            // 3b. Lê do socket TCP local para a janela deslizante (o cliente espera primeiro o ACK do SYN)
            const size_t max_win = is_relay_ ? 48u : kRudpMaxWindow;
            const bool tx_ready = is_host_ || (s.tx_acked_seq >= 1u);
            if (s.tcp != INVALID_SOCKET && tx_ready && !s.fin_sent && !s.rst_or_dead) {
                int reads = 0;
                while (s.unacked.size() < max_win &&
                       (s.next_tx_seq - s.tx_acked_seq) <= static_cast<uint32_t>(max_win) &&
                       reads < 64) {
                    int n = static_cast<int>(recv(s.tcp, reinterpret_cast<char*>(read_buf.data()),
                                 static_cast<int>(read_buf.size()), 0));
                    if (n > 0) {
                        any_work = true;
                        QueueTxPacket(s, kRudpFlagData, read_buf.data(), static_cast<size_t>(n), now_ms);
                        ++reads;
                    } else if (n == 0) {
                        s.fin_sent = true;
                        QueueTxPacket(s, kRudpFlagFin, nullptr, 0, now_ms);
                        any_work = true;
                        break;
                    } else {
                        if (RudpWouldBlock()) break;
                        SendRudpFrame(kRudpFlagRst, s.id, 0, 0, 0, nullptr, 0);
                        CloseStreamSocket(s);
                        s.rst_or_dead = true;
                        break;
                    }
                }
            }

            // 3c. Retransmite os pacotes com timeout (RTO adaptativo Jacobson/Karels SRTT+RTTVAR)
            const uint32_t base_rto = ComputeBaseRtoMs();
            const uint32_t step_rto = is_relay_ ? 140u : 55u;
            const uint32_t max_rto  = is_relay_ ? 1600u : 800u;
            const uint32_t max_life = is_relay_ ? 45000u : 30000u;
            int rto_rtx = 0;
            for (auto& [useq, tp] : s.unacked) {
                uint32_t rto = std::min<uint32_t>(max_rto, base_rto + tp.retransmits * step_rto);
                if (now_ms - tp.last_sent_ms >= rto) {
                    if (now_ms - tp.first_sent_ms >= max_life) {
                        // Stream estourou o tempo sem ACK: avisa o outro lado com RST, senão a ponta dele
                        // (servidor ou app) ficava com a conexão TCP local aberta esperando dados para sempre
                        SendRudpFrame(kRudpFlagRst, s.id, 0, 0, 0, nullptr, 0);
                        CloseStreamSocket(s);
                        s.rst_or_dead = true;
                        break;
                    }
                    if (rto_rtx >= 16) break;
                    tp.last_sent_ms = now_ms;
                    tp.retransmits++;
                    uint32_t ack = (s.rx_next_seq > 1) ? (s.rx_next_seq - 1) : 0;
                    SendRudpFrame(tp.flags | (ack > 0 ? kRudpFlagAck : 0), s.id, useq, ack,
                                  BuildSackBits(s), tp.payload.data(), tp.payload.size());
                    ++rto_rtx;
                    any_work = true;
                }
            }

            // 3d. Descarrega o ACK atrasado a cada 10ms
            if (!s.rst_or_dead && s.ack_dirty && (now_ms - s.last_ack_sent_ms) >= 10u) {
                FlushStreamAck(s, now_ms);
            }

            // 3e. Recolhe os streams finalizados normalmente ou resetados
            if (s.rst_or_dead) {
                CloseStreamSocket(s);
                it = streams_.erase(it);
                continue;
            }
            if (s.fin_sent && s.unacked.empty() && s.fin_recvd && s.tcp_write_q.empty()) {
                if (s.closed_at_ms == 0) {
                    s.closed_at_ms = now_ms;
                    CloseStreamSocket(s);
                } else if (now_ms - s.closed_at_ms >= 250u) {
                    it = streams_.erase(it);
                    continue;
                }
            }
            ++it;
        }

        // 4. Mantém o furo do NAT e a sessão do relay aquecidos com PING periódico de sessão
        if (now_ms - last_ping_ms >= 3000u) {
            last_ping_ms = now_ms;
            SendRudpFrame(kRudpFlagPing, 0, 0, 0, 0, nullptr, 0);
        }

        // 5. Espera um pouco via select() nos sockets de loopback ativos quando ocioso (~0% de CPU)
        if (!any_work) {
            fd_set rfds, wfds;
            FD_ZERO(&rfds);
            FD_ZERO(&wfds);
            bool has_fd = false;
            SOCKET max_fd = 0;
            auto track_fd = [&](SOCKET fd, fd_set& set) {
#ifdef _WIN32
                if (set.fd_count >= FD_SETSIZE) return;
#else
                if (fd < 0 || fd >= FD_SETSIZE) return;
#endif
                FD_SET(fd, &set);
                if (fd > max_fd) max_fd = fd;
                has_fd = true;
            };
            if (!is_host_ && listen_sock_ != INVALID_SOCKET) {
                track_fd(listen_sock_, rfds);
            }
            bool any_pending = false;
            const size_t sel_win = is_relay_ ? 48u : kRudpMaxWindow;
            for (const auto& [sid, s] : streams_) {
                if (!s.unacked.empty() || !s.tcp_write_q.empty() || s.ack_dirty) any_pending = true;
                if (s.tcp == INVALID_SOCKET) continue;
                const bool can_read = (is_host_ || s.tx_acked_seq >= 1u) &&
                                      !s.fin_sent &&
                                      s.unacked.size() < sel_win &&
                                      (s.next_tx_seq - s.tx_acked_seq) <= static_cast<uint32_t>(sel_win);
                if (can_read) {
                    track_fd(s.tcp, rfds);
                }
                if (!s.tcp_write_q.empty()) {
                    track_fd(s.tcp, wfds);
                }
            }
            if (has_fd) {
                // Poll ágil de 3ms quando há tráfego em andamento, 10ms mais folgado quando ocioso, para quase 0% de CPU
                timeval tv{0, any_pending ? 3000 : 10000};
#ifdef _WIN32
                select(0, &rfds, &wfds, nullptr, &tv);
#else
                select(max_fd + 1, &rfds, &wfds, nullptr, &tv);
#endif
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(any_pending ? 3 : 10));
            }
        }
    }
}

} // namespace velox
