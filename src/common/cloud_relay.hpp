#pragma once

#include "common/auth_crypto.hpp"
#include "common/protocol.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace velox {

// Fila de prioridade de QoS estrita em 3 níveis para o envio pelo Cloud Relay:
// - Alta:   VoiceAudio, RudpPacket, Ping/Pong/Hello/VideoPli, NatPunch (nunca fica sem vez por causa de rajadas de vídeo)
// - Média:  StreamAudio (áudio do jogo/sistema)
// - Baixa:  VideoFragment (o mais antigo é descartado no limite, para os quadros mais novos vencerem e voz/RUDP manterem latência baixa)
class RelayTxQueue {
public:
    static constexpr size_t kMaxHigh = 256;
    static constexpr size_t kMaxMed  = 48;
    static constexpr size_t kMaxLow  = 72;

    bool Push(const uint8_t* data, size_t len);
    bool Empty() const { return high_.empty() && med_.empty() && low_.empty(); }
    bool HasVideoPending() const { return !low_.empty(); }
    size_t HighCount() const { return high_.size(); }
    size_t MedCount() const { return med_.size(); }
    size_t LowCount() const { return low_.size(); }
    void Clear();

    void PopBatch(std::vector<uint8_t>& out_batch, size_t max_bytes = 24576u, bool* out_included_video = nullptr);

private:
    std::deque<std::vector<uint8_t>> high_;
    std::deque<std::vector<uint8_t>> med_;
    std::deque<std::vector<uint8_t>> low_;
};

// Extrator rápido sem DOM para os payloads de broadcast do Supabase Realtime (retorna false para cair no JSON)
bool ExtractRelayBroadcastB64(const std::string& msg, std::string_view& out_b64);

// Transporte automático pelo Cloud Relay sobre WebSockets assíncronos nativos do WinHTTP do Windows (TLS na porta 443)
// usando canais de Broadcast do Supabase Realtime (realtime:gab_r_<nonce-de-128-bits>).
// Recursos:
// - Send + Receive full-duplex de verdade com WINHTTP_FLAG_ASYNC
// - Escalonamento de prioridade de QoS em 3 níveis (Voz/Controle/RUDP > StreamAudio > Vídeo)
// - Agrupamento adaptativo de 26ms (voz) / 36ms (vídeo) com folga abaixo do limite de 100 msg/s do Supabase
// - Reconexão automática transparente e in-place em quedas passageiras do WS, sem derrubar o RudpPeer/a call!
class SupabaseRelaySession {
public:
    using OnPacketFn = std::function<void(const uint8_t* data, size_t len)>;

    SupabaseRelaySession();
    ~SupabaseRelaySession();

    SupabaseRelaySession(const SupabaseRelaySession&) = delete;
    SupabaseRelaySession& operator=(const SupabaseRelaySession&) = delete;

    // Conecta ao WebSocket do Supabase Realtime sobre TLS 443 e entra na sala "realtime:gab_r_<room_nonce>".
    // Bloqueia por até connect_timeout_ms até a resposta phx_join da sala ("ok") ser confirmada.
    bool Start(const AuthServerConfig& cfg,
               const std::string& access_token,
               const std::string& room_nonce,
               uint32_t session_id,
               OnPacketFn on_packet,
               int connect_timeout_ms = 5000);

    void Stop();

    // Enfileira um datagrama (quadro RUDP, VoiceAudio, StreamAudio, VideoFragment, Ping/Pong etc.) para o relay WSS em lote.
    bool SendPacket(const uint8_t* data, size_t len);

    bool IsConnected() const { return running_.load() && joined_.load(); }
    bool IsPermanentlyDead() const { return permanently_dead_.load() || !running_.load(); }
    bool IsAlive(uint32_t timeout_ms = 60000) const;
    uint32_t SessionId() const { return session_id_; }
    const std::string& LastError() const { return last_error_; }

private:
    struct AsyncWsCtx;

    bool OpenAndJoinWebSocket(int connect_timeout_ms);
    void CloseCurrentWebSocket();
    void AbortCurrentWebSocket();
    void RxLoop();
    void TxLoop();
    bool SendWsText(const std::string& text);

    AuthServerConfig cfg_{};
    std::string access_token_;
    std::string room_nonce_;
    uint32_t session_id_ = 0;
    std::string topic_;
    std::string last_error_;
    OnPacketFn on_packet_;

    void* h_sess_ = nullptr; // HINTERNET
    void* h_conn_ = nullptr; // HINTERNET
    void* h_ws_ = nullptr;   // HINTERNET
    std::shared_ptr<AsyncWsCtx> async_ctx_;
    std::mutex ws_handle_mtx_;
    std::mutex abort_mtx_;

    std::atomic<bool> running_{false};
    std::atomic<bool> joined_{false};
    std::atomic<bool> permanently_dead_{false};
    std::atomic<bool> reconnect_requested_{false};
    std::atomic<uint32_t> last_rx_ms_{0};

    std::mutex tx_mtx_;
    std::condition_variable tx_cv_;
    RelayTxQueue tx_queue_;

    std::thread rx_thread_;
    std::thread tx_thread_;
};

} // namespace velox
