#include "common/cloud_relay.hpp"
#include "common/app_paths.hpp"
#include "common/realtime_thread.hpp"
#include "common/supabase_client.hpp"

#include <windows.h>
#include <winhttp.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace velox {

namespace {

std::wstring Utf8ToWideRelay(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string UrlEncRelay(const std::string& s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

void Base64EncodeRelayAppend(const uint8_t* data, size_t len, std::string& out) {
    static constexpr char kTbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    out.reserve(out.size() + ((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3Fu]);
        out.push_back(kTbl[(v >> 12) & 0x3Fu]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3Fu] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3Fu] : '=');
    }
}

bool Base64DecodeRelay(std::string_view in, std::vector<uint8_t>& out) {
    out.clear();
    if (in.empty()) return true;
    // Tabela montada uma vez só e de forma segura entre threads: o relay do cliente e o do host decodificam
    // em threads diferentes, e o "if (!init)" de antes podia rodar nas duas ao mesmo tempo
    struct DecTable {
        int8_t v[256];
        DecTable() {
            std::memset(v, -1, sizeof(v));
            for (int i = 0; i < 26; ++i) v['A' + i] = static_cast<int8_t>(i);
            for (int i = 0; i < 26; ++i) v['a' + i] = static_cast<int8_t>(26 + i);
            for (int i = 0; i < 10; ++i) v['0' + i] = static_cast<int8_t>(52 + i);
            v[static_cast<unsigned char>('+')] = 62;
            v[static_cast<unsigned char>('/')] = 63;
        }
    };
    static const DecTable kDecTable;
    const int8_t* dec = kDecTable.v;

    out.reserve((in.size() * 3) / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : in) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c == '=' || c == '\r' || c == '\n' || c == ' ') continue;
        int8_t v = dec[c];
        if (v < 0) return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    return true;
}

} // namespace

bool RelayTxQueue::Push(const uint8_t* data, size_t len) {
    if (!data || len == 0 || len > kMaxUdpDatagramBytes + 64) return false;
    const auto ptype = static_cast<UdpPacketType>(data[0]);
    if (ptype == UdpPacketType::VideoFragment) {
        if (low_.size() >= kMaxLow) {
            low_.pop_front(); // Descarta o fragmento de vídeo mais antigo para os quadros mais novos vencerem e nunca travarem a voz
        }
        low_.emplace_back(data, data + len);
        return true;
    }
    if (ptype == UdpPacketType::StreamAudio) {
        if (med_.size() >= kMaxMed) {
            med_.pop_front();
        }
        med_.emplace_back(data, data + len);
        return true;
    }
    // Alta prioridade: VoiceAudio, RudpPacket, Ping/Pong/Hello/VideoPli, NatPunch
    if (high_.size() >= kMaxHigh) {
        // Em queda extrema, descarta primeiro o pacote de alta prioridade não-RUDP mais antigo, para proteger o controle confiável
        bool dropped = false;
        for (auto it = high_.begin(); it != high_.end(); ++it) {
            if (!it->empty() && static_cast<UdpPacketType>((*it)[0]) != UdpPacketType::RudpPacket) {
                high_.erase(it);
                dropped = true;
                break;
            }
        }
        if (!dropped) return false;
    }
    high_.emplace_back(data, data + len);
    return true;
}

void RelayTxQueue::Clear() {
    high_.clear();
    med_.clear();
    low_.clear();
}

void RelayTxQueue::PopBatch(std::vector<uint8_t>& out_batch, size_t max_bytes, bool* out_included_video) {
    out_batch.clear();
    bool got_video = false;
    auto drain = [&](std::deque<std::vector<uint8_t>>& q, bool is_video_tier) {
        while (!q.empty()) {
            const auto& pkt = q.front();
            if (!out_batch.empty() && out_batch.size() + 2 + pkt.size() > max_bytes) break;
            uint16_t plen = static_cast<uint16_t>(pkt.size());
            out_batch.push_back(static_cast<uint8_t>(plen & 0xFFu));
            out_batch.push_back(static_cast<uint8_t>((plen >> 8) & 0xFFu));
            out_batch.insert(out_batch.end(), pkt.begin(), pkt.end());
            q.pop_front();
            if (is_video_tier) got_video = true;
        }
    };
    drain(high_, false);
    drain(med_, false);
    drain(low_, true);
    if (out_included_video) *out_included_video = got_video;
}

bool ExtractRelayBroadcastB64(const std::string& msg, std::string_view& out_b64) {
    out_b64 = {};
    if (msg.find("\"event\":\"broadcast\"") == std::string::npos) return false;
    const size_t d_pos = msg.find("\"d\":\"");
    if (d_pos == std::string::npos) return false;
    const size_t val_start = d_pos + 5;
    const size_t val_end = msg.find('"', val_start);
    if (val_end == std::string::npos || val_end <= val_start) return false;
    // Rejeita strings com escape (base64 válido nunca tem barra invertida)
    if (msg.find('\\', val_start) < val_end) return false;
    out_b64 = std::string_view(msg.data() + val_start, val_end - val_start);
    return true;
}

// Contexto assíncrono full-duplex de WebSocket do WinHTTP.
// Mantido vivo via shared_ptr até WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING disparar em hWs.
struct SupabaseRelaySession::AsyncWsCtx {
    HANDLE ev_req = nullptr;
    HANDLE ev_rx = nullptr;
    HANDLE ev_tx = nullptr;
    HANDLE ev_abort = nullptr;
    HANDLE ev_ws_closing = nullptr;

    std::atomic<HINTERNET> ws_handle{nullptr};
    std::atomic<DWORD> req_err{NO_ERROR};
    std::atomic<DWORD> rx_err{NO_ERROR};
    std::atomic<DWORD> rx_got{0};
    std::atomic<DWORD> rx_btype{0};
    std::atomic<DWORD> tx_err{NO_ERROR};

    std::vector<char> rx_buf;
    std::string tx_buf;

    AsyncWsCtx() : rx_buf(16384) {
        ev_req = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ev_rx = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ev_tx = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ev_abort = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ev_ws_closing = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~AsyncWsCtx() {
        if (ev_req) CloseHandle(ev_req);
        if (ev_rx) CloseHandle(ev_rx);
        if (ev_tx) CloseHandle(ev_tx);
        if (ev_abort) CloseHandle(ev_abort);
        if (ev_ws_closing) CloseHandle(ev_ws_closing);
    }

    bool Valid() const {
        return ev_req && ev_rx && ev_tx && ev_abort && ev_ws_closing;
    }

    static void CALLBACK StatusCallback(HINTERNET hInternet,
                                        DWORD_PTR dwContext,
                                        DWORD dwInternetStatus,
                                        LPVOID lpvStatusInformation,
                                        DWORD dwStatusInformationLength) {
        auto* ctx = reinterpret_cast<AsyncWsCtx*>(dwContext);
        if (!ctx) return;

        switch (dwInternetStatus) {
            case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
            case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
                ctx->req_err.store(NO_ERROR);
                SetEvent(ctx->ev_req);
                break;

            case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
                if (lpvStatusInformation && dwStatusInformationLength >= sizeof(WINHTTP_WEB_SOCKET_STATUS)) {
                    const auto* st = static_cast<const WINHTTP_WEB_SOCKET_STATUS*>(lpvStatusInformation);
                    ctx->rx_got.store(st->dwBytesTransferred);
                    ctx->rx_btype.store(static_cast<DWORD>(st->eBufferType));
                } else {
                    ctx->rx_got.store(0);
                }
                ctx->rx_err.store(NO_ERROR);
                SetEvent(ctx->ev_rx);
                break;

            case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE:
                ctx->tx_err.store(NO_ERROR);
                SetEvent(ctx->ev_tx);
                break;

            case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
                DWORD err = ERROR_WINHTTP_OPERATION_CANCELLED;
                DWORD_PTR api = 0;
                if (lpvStatusInformation && dwStatusInformationLength >= sizeof(WINHTTP_ASYNC_RESULT)) {
                    const auto* ar = static_cast<const WINHTTP_ASYNC_RESULT*>(lpvStatusInformation);
                    err = ar->dwError;
                    api = ar->dwResult;
                }
                if (api == API_READ_DATA) {
                    ctx->rx_err.store(err);
                    SetEvent(ctx->ev_rx);
                } else if (api == API_WRITE_DATA) {
                    ctx->tx_err.store(err);
                    SetEvent(ctx->ev_tx);
                } else {
                    ctx->req_err.store(err);
                    SetEvent(ctx->ev_req);
                }
                break;
            }

            case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
                if (hInternet && hInternet == ctx->ws_handle.load()) {
                    SetEvent(ctx->ev_ws_closing);
                }
                break;

            default:
                break;
        }
    }
};

SupabaseRelaySession::SupabaseRelaySession() = default;

SupabaseRelaySession::~SupabaseRelaySession() {
    Stop();
}

void SupabaseRelaySession::AbortCurrentWebSocket() {
    std::shared_ptr<AsyncWsCtx> ctx;
    {
        std::lock_guard<std::mutex> lk(abort_mtx_);
        ctx = async_ctx_;
    }
    if (ctx) {
        SetEvent(ctx->ev_abort);
    }
}

void SupabaseRelaySession::CloseCurrentWebSocket() {
    AbortCurrentWebSocket();

    HINTERNET ws_to_close = nullptr;
    HINTERNET conn_to_close = nullptr;
    HINTERNET sess_to_close = nullptr;
    std::shared_ptr<AsyncWsCtx> ctx;
    {
        std::lock_guard<std::mutex> lk(ws_handle_mtx_);
        ws_to_close = static_cast<HINTERNET>(h_ws_);
        conn_to_close = static_cast<HINTERNET>(h_conn_);
        sess_to_close = static_cast<HINTERNET>(h_sess_);
        h_ws_ = nullptr;
        h_conn_ = nullptr;
        h_sess_ = nullptr;
        {
            std::lock_guard<std::mutex> alk(abort_mtx_);
            ctx.swap(async_ctx_);
        }
    }

    if (ws_to_close) {
        WinHttpCloseHandle(ws_to_close);
        if (ctx) {
            WaitForSingleObject(ctx->ev_ws_closing, 3000);
        }
    }
    if (conn_to_close) WinHttpCloseHandle(conn_to_close);
    if (sess_to_close) WinHttpCloseHandle(sess_to_close);
}

bool SupabaseRelaySession::SendWsText(const std::string& text) {
    if (text.empty()) return false;
    std::lock_guard<std::mutex> lk(ws_handle_mtx_);
    HINTERNET ws = static_cast<HINTERNET>(h_ws_);
    auto ctx = async_ctx_;
    if (!ws || !ctx) return false;

    ctx->tx_buf = text;
    ctx->tx_err.store(NO_ERROR);
    ResetEvent(ctx->ev_tx);

    DWORD err = WinHttpWebSocketSend(
        ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        const_cast<char*>(ctx->tx_buf.data()), static_cast<DWORD>(ctx->tx_buf.size()));
    if (err != NO_ERROR) {
        last_error_ = "WinHttpWebSocketSend err=" + std::to_string(err);
        return false;
    }

    HANDLE hs[2] = {ctx->ev_tx, ctx->ev_abort};
    DWORD wr = WaitForMultipleObjects(2, hs, FALSE, 8000);
    if (wr != WAIT_OBJECT_0) {
        last_error_ = (wr == WAIT_TIMEOUT) ? "WinHttpWebSocketSend timeout" : "WinHttpWebSocketSend aborted";
        return false;
    }
    DWORD tx_e = ctx->tx_err.load();
    if (tx_e != NO_ERROR) {
        last_error_ = "WinHttpWebSocketSend async err=" + std::to_string(tx_e);
        return false;
    }
    return true;
}

bool SupabaseRelaySession::OpenAndJoinWebSocket(int connect_timeout_ms) {
    CloseCurrentWebSocket();

    std::string host, base_path;
    uint16_t port = 443;
    std::string url = cfg_.EffectiveSupabaseUrl();
    const bool local = url.rfind("http://127.0.0.1:", 0) == 0; // servidor de mentira dos testes: sem TLS, nunca sai do PC
    if (!SupabaseUrlAllowed(url)) {
        last_error_ = "Supabase de verdade bloqueado nos testes.";
        return false;
    }
    if (local) url.replace(0, 4, "https");
    if (!ParseHttpsHostAndBasePath(url, host, port, base_path) || (local && host != "127.0.0.1")) {
        last_error_ = "URL do Supabase inválida para relay.";
        return false;
    }

    auto ctx = std::make_shared<AsyncWsCtx>();
    if (!ctx->Valid()) {
        last_error_ = "Falha ao criar eventos WinHTTP async.";
        return false;
    }

    const std::string anon_key = cfg_.EffectiveSupabaseAnonKey();
    std::string ws_path = base_path + "/realtime/v1/websocket?apikey=" + UrlEncRelay(anon_key) + "&vsn=1.0.0";

    HINTERNET hSess = WinHttpOpen(L"GABCORD/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                  WINHTTP_FLAG_ASYNC);
    if (!hSess) {
        last_error_ = "WinHttpOpen(ASYNC) falhou para relay.";
        return false;
    }
    WinHttpSetTimeouts(hSess, 6000, 6000, 8000, 8000);

    std::wstring whost = Utf8ToWideRelay(host);
    HINTERNET hConn = WinHttpConnect(hSess, whost.c_str(), port, 0);
    if (!hConn) {
        WinHttpCloseHandle(hSess);
        last_error_ = "Falha ao conectar ao relay na nuvem.";
        return false;
    }

    std::wstring wpath = Utf8ToWideRelay(ws_path);
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", wpath.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        local ? 0 : WINHTTP_FLAG_SECURE);
    if (!hReq) {
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        last_error_ = "Falha ao criar requisição WebSocket.";
        return false;
    }

    auto cleanup_req_fail = [&](const std::string& msg) {
        WinHttpSetStatusCallback(hReq, nullptr, WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS, 0);
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        last_error_ = msg;
        return false;
    };

    if (!WinHttpSetOption(hReq, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
        return cleanup_req_fail("WinHTTP WebSocket upgrade não suportado.");
    }

    if (WinHttpSetStatusCallback(hReq, &AsyncWsCtx::StatusCallback,
                                 WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
                                 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
        return cleanup_req_fail("WinHttpSetStatusCallback falhou.");
    }

    const DWORD wait_ms = static_cast<DWORD>(std::max(2000, connect_timeout_ms));

    ctx->req_err.store(NO_ERROR);
    ResetEvent(ctx->ev_req);
    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0,
                            reinterpret_cast<DWORD_PTR>(ctx.get()))) {
        return cleanup_req_fail("WinHttpSendRequest falhou para relay.");
    }
    if (WaitForSingleObject(ctx->ev_req, wait_ms) != WAIT_OBJECT_0 || ctx->req_err.load() != NO_ERROR) {
        return cleanup_req_fail("Falha no handshake TLS 443 com o relay (send err=" +
                                std::to_string(ctx->req_err.load()) + ").");
    }

    ctx->req_err.store(NO_ERROR);
    ResetEvent(ctx->ev_req);
    if (!WinHttpReceiveResponse(hReq, nullptr)) {
        return cleanup_req_fail("WinHttpReceiveResponse falhou para relay.");
    }
    if (WaitForSingleObject(ctx->ev_req, wait_ms) != WAIT_OBJECT_0 || ctx->req_err.load() != NO_ERROR) {
        return cleanup_req_fail("Falha no handshake TLS 443 com o relay (recv err=" +
                                std::to_string(ctx->req_err.load()) + ").");
    }

    DWORD status = 0, st_sz = sizeof(status);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
    if (status != 101) {
        return cleanup_req_fail("Relay recusou WebSocket (HTTP " + std::to_string(status) + ").");
    }

    HINTERNET hWs = WinHttpWebSocketCompleteUpgrade(hReq, reinterpret_cast<DWORD_PTR>(ctx.get()));
    WinHttpSetStatusCallback(hReq, nullptr, WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS, 0);
    WinHttpCloseHandle(hReq);
    if (!hWs) {
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        last_error_ = "WinHttpWebSocketCompleteUpgrade falhou.";
        return false;
    }

    ctx->ws_handle.store(hWs);
    WinHttpSetStatusCallback(hWs, &AsyncWsCtx::StatusCallback,
                             WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
                             0);

    // Desativa o timeout curto de recebimento no WebSocket já promovido, para sessões ociosas ficarem abertas por 24h+
    DWORD inf_to = 0;
    WinHttpSetOption(hWs, WINHTTP_OPTION_RECEIVE_TIMEOUT, &inf_to, sizeof(inf_to));

    {
        std::lock_guard<std::mutex> lk(ws_handle_mtx_);
        h_sess_ = hSess;
        h_conn_ = hConn;
        h_ws_ = hWs;
        {
            std::lock_guard<std::mutex> alk(abort_mtx_);
            async_ctx_ = ctx;
        }
    }

    // Envia o phx_join do Phoenix e espera de forma síncrona o phx_reply ("ok") antes de publicar joined_ = true
    nlohmann::json join_payload{
        {"config", {
            {"broadcast", {
                {"self", false},
                {"ack", false}
            }}
        }}
    };
    // Canais de broadcast funcionam com a apikey publishable mesmo através de rotações de JWT de 24h+, sem expirar a autenticação!
    nlohmann::json join_msg{
        {"topic", topic_},
        {"event", "phx_join"},
        {"payload", join_payload},
        {"ref", "1"}
    };
    if (!SendWsText(join_msg.dump())) {
        CloseCurrentWebSocket();
        return false;
    }

    // Lê até chegar o phx_reply ref="1" (limitado por connect_timeout_ms)
    const uint32_t deadline = NowSteadyMs() + static_cast<uint32_t>(std::max(1500, connect_timeout_ms));
    std::string msg;
    msg.reserve(2048);
    bool join_ok = false;

    // Diferença com sinal: o relógio de 32 bits volta a zero a cada ~49 dias e "now < prazo" erraria a conta
    while (static_cast<int32_t>(NowSteadyMs() - deadline) < 0) {
        ctx->rx_err.store(NO_ERROR);
        ctx->rx_got.store(0);
        ResetEvent(ctx->ev_rx);
        DWORD err = WinHttpWebSocketReceive(
            hWs, ctx->rx_buf.data(), static_cast<DWORD>(ctx->rx_buf.size()),
            nullptr, nullptr);
        if (err != NO_ERROR) break;

        const int32_t left = static_cast<int32_t>(deadline - NowSteadyMs());
        uint32_t rem = left > 0 ? static_cast<uint32_t>(left) : 1u;
        HANDLE hs[2] = {ctx->ev_rx, ctx->ev_abort};
        DWORD wr = WaitForMultipleObjects(2, hs, FALSE, rem);
        if (wr != WAIT_OBJECT_0 || ctx->rx_err.load() != NO_ERROR) break;

        const DWORD got = ctx->rx_got.load();
        const auto btype = static_cast<WINHTTP_WEB_SOCKET_BUFFER_TYPE>(ctx->rx_btype.load());
        if (btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
        if (btype != WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE &&
            btype != WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) {
            continue;
        }
        msg.append(ctx->rx_buf.data(), got);
        if (btype == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) continue;

        try {
            auto j = nlohmann::json::parse(msg);
            const std::string ev = j.value("event", std::string{});
            if (ev == "phx_reply" && j.contains("ref") && j["ref"].is_string() && j["ref"].get<std::string>() == "1") {
                if (j.contains("payload") && j["payload"].is_object() &&
                    j["payload"].value("status", std::string{}) == "ok") {
                    join_ok = true;
                }
                break;
            }
        } catch (...) {
        }
        msg.clear();
    }

    if (!join_ok) {
        if (last_error_.empty()) last_error_ = "Tempo esgotado aguardando confirmação da sala relay.";
        CloseCurrentWebSocket();
        return false;
    }

    last_rx_ms_.store(NowSteadyMs());
    reconnect_requested_.store(false);
    joined_.store(true);
    return true;
}

bool SupabaseRelaySession::Start(const AuthServerConfig& cfg,
                                 const std::string& access_token,
                                 const std::string& room_nonce,
                                 uint32_t session_id,
                                 OnPacketFn on_packet,
                                 int connect_timeout_ms) {
    Stop();
    last_error_.clear();
    if (!cfg.HasSupabaseConfigured() || room_nonce.size() < 16 || session_id == 0 || !on_packet) {
        last_error_ = "Parâmetros inválidos para relay na nuvem.";
        return false;
    }

    cfg_ = cfg;
    access_token_ = access_token;
    room_nonce_ = room_nonce;
    session_id_ = session_id;
    topic_ = "realtime:gab_r_" + room_nonce;
    on_packet_ = std::move(on_packet);
    joined_.store(false);
    permanently_dead_.store(false);
    reconnect_requested_.store(false);

    if (!OpenAndJoinWebSocket(connect_timeout_ms)) {
        permanently_dead_.store(true);
        return false;
    }

    running_.store(true);
    rx_thread_ = std::thread(&SupabaseRelaySession::RxLoop, this);
    tx_thread_ = std::thread(&SupabaseRelaySession::TxLoop, this);
    return true;
}

void SupabaseRelaySession::Stop() {
    running_.store(false);
    joined_.store(false);
    permanently_dead_.store(true);
    AbortCurrentWebSocket();
    tx_cv_.notify_all();

    if (rx_thread_.joinable() && rx_thread_.get_id() != std::this_thread::get_id()) {
        rx_thread_.join();
    }
    if (tx_thread_.joinable() && tx_thread_.get_id() != std::this_thread::get_id()) {
        tx_thread_.join();
    }

    CloseCurrentWebSocket();

    {
        std::lock_guard<std::mutex> lk(tx_mtx_);
        tx_queue_.Clear();
    }
}

bool SupabaseRelaySession::SendPacket(const uint8_t* data, size_t len) {
    if (!running_.load() || permanently_dead_.load() || !data || len == 0 || len > kMaxUdpDatagramBytes + 64) {
        return false;
    }
    bool queued = false;
    {
        std::lock_guard<std::mutex> lk(tx_mtx_);
        queued = tx_queue_.Push(data, len);
    }
    if (queued) tx_cv_.notify_one();
    return queued;
}

bool SupabaseRelaySession::IsAlive(uint32_t timeout_ms) const {
    if (!running_.load() || permanently_dead_.load()) return false;
    const uint32_t last = last_rx_ms_.load(); // antes do relógio: um pacote chegando no meio daria "49 dias parado"
    return (NowSteadyMs() - last) < timeout_ms;
}

void SupabaseRelaySession::RxLoop() {
    // Com internet ruim a voz inteira passa por aqui, e "acima do normal" perde a vez para um jogo em prioridade Alta
    const RealtimeThreadScope prio(RealtimeThreadScope::Use::Network);
    std::string msg;
    msg.reserve(32768);
    std::vector<uint8_t> raw;
    raw.reserve(26000);

    while (running_.load()) {
        std::shared_ptr<AsyncWsCtx> ctx;
        HINTERNET ws = nullptr;
        {
            std::lock_guard<std::mutex> lk(ws_handle_mtx_);
            ctx = async_ctx_;
            ws = static_cast<HINTERNET>(h_ws_);
        }

        bool need_reconnect = (!ctx || !ws || !joined_.load() || reconnect_requested_.load());
        if (!need_reconnect) {
            msg.clear();
            while (running_.load() && !reconnect_requested_.load()) {
                ctx->rx_err.store(NO_ERROR);
                ctx->rx_got.store(0);
                ResetEvent(ctx->ev_rx);

                // No modo WINHTTP_FLAG_ASYNC, pdwBytesRead e peBufferType PRECISAM ser nullptr!
                DWORD err = WinHttpWebSocketReceive(
                    ws, ctx->rx_buf.data(), static_cast<DWORD>(ctx->rx_buf.size()),
                    nullptr, nullptr);
                if (err != NO_ERROR) {
                    if (running_.load()) last_error_ = "WinHttpWebSocketReceive err=" + std::to_string(err);
                    need_reconnect = true;
                    break;
                }

                HANDLE hs[2] = {ctx->ev_rx, ctx->ev_abort};
                DWORD wr = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
                if (!running_.load()) break;
                if (wr != WAIT_OBJECT_0 || reconnect_requested_.load()) {
                    need_reconnect = true;
                    break;
                }

                DWORD rx_e = ctx->rx_err.load();
                if (rx_e != NO_ERROR) {
                    last_error_ = "WinHttpWebSocketReceive async err=" + std::to_string(rx_e);
                    need_reconnect = true;
                    break;
                }

                const DWORD got = ctx->rx_got.load();
                const auto btype = static_cast<WINHTTP_WEB_SOCKET_BUFFER_TYPE>(ctx->rx_btype.load());

                if (btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                    last_error_ = "Relay WebSocket closed by server";
                    need_reconnect = true;
                    break;
                }
                if (btype != WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE &&
                    btype != WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) {
                    continue;
                }

                if (msg.size() + got > 512u * 1024u) {
                    msg.clear();
                    continue;
                }
                msg.append(ctx->rx_buf.data(), got);
                if (btype == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) {
                    continue;
                }

                last_rx_ms_.store(NowSteadyMs());

                auto dispatch_b64 = [&](std::string_view b64) {
                    if (!b64.empty() && Base64DecodeRelay(b64, raw)) {
                        size_t pos = 0;
                        while (pos + 2 <= raw.size()) {
                            uint16_t plen = static_cast<uint16_t>(raw[pos]) |
                                            (static_cast<uint16_t>(raw[pos + 1]) << 8);
                            pos += 2;
                            if (plen == 0 || pos + plen > raw.size()) break;
                            if (on_packet_) {
                                on_packet_(raw.data() + pos, plen);
                            }
                            pos += plen;
                        }
                    }
                };

                // Decodificação rápida de broadcast sem DOM (evita montar a árvore nlohmann::json 30-40x por segundo!)
                std::string_view fast_b64;
                if (ExtractRelayBroadcastB64(msg, fast_b64)) {
                    dispatch_b64(fast_b64);
                } else {
                    try {
                        auto j = nlohmann::json::parse(msg);
                        const std::string ev = j.value("event", std::string{});
                        if (ev == "broadcast" && j.contains("payload") && j["payload"].is_object()) {
                            const auto& pl = j["payload"];
                            if (pl.contains("payload") && pl["payload"].is_object()) {
                                const std::string b64 = pl["payload"].value("d", std::string{});
                                dispatch_b64(b64);
                            }
                        } else if (ev == "phx_error" || ev == "phx_close") {
                            last_error_ = "Relay channel event=" + ev;
                            need_reconnect = true;
                            break;
                        }
                    } catch (...) {
                    }
                }
                msg.clear();
            }
        }

        if (!running_.load()) break;

        // Reconexão automática transparente e in-place do WebSocket na mesma sala (mantém o RudpPeer + a call de voz vivos!)
        if (need_reconnect) {
            joined_.store(false);
            ctx.reset();
            AppendAppLog("[Relay] Queda momentânea (" + last_error_ + ") — reconectando na mesma sala...");
            CloseCurrentWebSocket();

            const uint32_t retry_start = NowSteadyMs();
            uint32_t backoff_ms = 300;
            bool reconnected = false;
            while (running_.load() && (NowSteadyMs() - retry_start) < 25000u) {
                for (uint32_t s = 0; s < backoff_ms && running_.load(); s += 50) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                if (!running_.load()) break;
                if (OpenAndJoinWebSocket(5000)) {
                    reconnected = true;
                    tx_cv_.notify_all();
                    AppendAppLog("[Relay] Reconectado na nuvem (TLS 443) sem derrubar a call.");
                    break;
                }
                backoff_ms = std::min<uint32_t>(backoff_ms * 2u, 4000u);
            }
            if (!reconnected) {
                AppendAppLog("[Relay] Falha ao reconectar após 25s: " + last_error_);
                permanently_dead_.store(true);
                running_.store(false);
                break;
            }
        }
    }

    joined_.store(false);
    tx_cv_.notify_all();
}

void SupabaseRelaySession::TxLoop() {
    const RealtimeThreadScope prio(RealtimeThreadScope::Use::Network);
    uint32_t last_hb_ms = NowSteadyMs();
    uint32_t last_send_ms = 0;
    uint32_t last_video_tx_ms = 0;
    std::vector<uint8_t> batch;
    batch.reserve(26000);
    std::string frame;
    frame.reserve(36000);

    // Janela adaptativa de agrupamento:
    // - 26ms quando é só voz/RUDP (~38 msg/s no máximo por pessoa falando, -20ms de RTT em relação a 36ms!)
    // - 36ms quando há vídeo transmitindo (~27.7 msg/s, aproveitando ao máximo os bytes/quadro dentro do teto de 100 msg/s do Supabase)
    constexpr uint32_t kRelayVoiceWindowMs = 26u;
    constexpr uint32_t kRelayVideoWindowMs = 36u;

    while (running_.load()) {
        if (!joined_.load()) {
            std::unique_lock<std::mutex> lk(tx_mtx_);
            tx_cv_.wait_for(lk, std::chrono::milliseconds(80), [&] {
                return !running_.load() || joined_.load();
            });
            continue;
        }

        bool has_video_queued = false;
        {
            std::unique_lock<std::mutex> lk(tx_mtx_);
            if (tx_queue_.Empty()) {
                tx_cv_.wait_for(lk, std::chrono::milliseconds(250), [&] {
                    return !running_.load() || !tx_queue_.Empty();
                });
            }
            has_video_queued = tx_queue_.HasVideoPending();
        }
        if (!running_.load()) break;
        if (!joined_.load()) continue;

        uint32_t now_ms = NowSteadyMs();
        const bool video_active = has_video_queued || (last_video_tx_ms != 0 && (now_ms - last_video_tx_ms) < 600u);
        const uint32_t batch_window_ms = video_active ? kRelayVideoWindowMs : kRelayVoiceWindowMs;
        if (last_send_ms != 0 && (now_ms - last_send_ms) < batch_window_ms) {
            const uint32_t rem = batch_window_ms - (now_ms - last_send_ms);
            std::unique_lock<std::mutex> lk(tx_mtx_);
            tx_cv_.wait_for(lk, std::chrono::milliseconds(rem), [&] {
                return !running_.load() || !joined_.load();
            });
            if (!running_.load()) break;
            if (!joined_.load()) continue;
            now_ms = NowSteadyMs();
        }

        bool included_video = false;
        {
            std::lock_guard<std::mutex> lk(tx_mtx_);
            tx_queue_.PopBatch(batch, 24576u, &included_video);
        }
        if (included_video) last_video_tx_ms = now_ms;

        if (!batch.empty()) {
            frame.clear();
            frame += "{\"topic\":\"";
            frame += topic_;
            frame += "\",\"event\":\"broadcast\",\"payload\":{\"type\":\"broadcast\",\"event\":\"b\",\"payload\":{\"d\":\"";
            Base64EncodeRelayAppend(batch.data(), batch.size(), frame);
            frame += "\"}},\"ref\":null}";

            if (!SendWsText(frame)) {
                if (running_.load()) {
                    // Pede uma reconexão sem emendas no RxLoop em vez de derrubar a call inteira!
                    reconnect_requested_.store(true);
                    joined_.store(false);
                    AbortCurrentWebSocket();
                }
                continue;
            }
            last_send_ms = NowSteadyMs();
        }

        if (now_ms - last_hb_ms >= 22000u) {
            last_hb_ms = now_ms;
            if (!SendWsText("{\"topic\":\"phoenix\",\"event\":\"heartbeat\",\"payload\":{},\"ref\":\"hb\"}")) {
                if (running_.load()) {
                    reconnect_requested_.store(true);
                    joined_.store(false);
                    AbortCurrentWebSocket();
                }
                continue;
            }
        }
    }
}

} // namespace velox
