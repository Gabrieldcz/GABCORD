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

// 3-tier strict QoS priority queue for Cloud Relay TX:
// - High:   VoiceAudio, RudpPacket, Ping/Pong/Hello/VideoPli, NatPunch (never starved by video bursts)
// - Medium: StreamAudio (game/system audio)
// - Low:    VideoFragment (oldest dropped on cap so latest frames win and voice/RUDP stay low-latency)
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

// Zero-DOM fast-path extractor for Supabase Realtime broadcast payloads (returns false to fall back to JSON)
bool ExtractRelayBroadcastB64(const std::string& msg, std::string_view& out_b64);

// Automatic Cloud Relay transport over native Windows WinHTTP Async WebSockets (TLS port 443)
// using Supabase Realtime Broadcast channels (realtime:gab_r_<128-bit-nonce>).
// Features:
// - True full-duplex WINHTTP_FLAG_ASYNC Send + Receive
// - 3-tier QoS priority scheduling (Voice/Control/RUDP > StreamAudio > Video)
// - Adaptive 26ms (voice) / 36ms (video) batching safely below Supabase's 100 msg/s limit
// - Transparent in-place auto-reconnect on transient WS drops without tearing down RudpPeer/call!
class SupabaseRelaySession {
public:
    using OnPacketFn = std::function<void(const uint8_t* data, size_t len)>;

    SupabaseRelaySession();
    ~SupabaseRelaySession();

    SupabaseRelaySession(const SupabaseRelaySession&) = delete;
    SupabaseRelaySession& operator=(const SupabaseRelaySession&) = delete;

    // Connects to Supabase Realtime WebSocket over TLS 443 and joins room "realtime:gab_r_<room_nonce>".
    // Blocks up to connect_timeout_ms until the room phx_join reply ("ok") is confirmed.
    bool Start(const AuthServerConfig& cfg,
               const std::string& access_token,
               const std::string& room_nonce,
               uint32_t session_id,
               OnPacketFn on_packet,
               int connect_timeout_ms = 5000);

    void Stop();

    // Queue a datagram (RUDP frame, VoiceAudio, StreamAudio, VideoFragment, Ping/Pong, etc.) for batched WSS relay.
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
