#include "common/supabase_client.hpp"
#include "common/protocol.hpp"
#include "common/external_launch.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace velox {

static thread_local SupabaseCancel* t_cancel = nullptr;

SupabaseCancelScope::SupabaseCancelScope(SupabaseCancel& cancel) : prev_(t_cancel) { t_cancel = &cancel; }
SupabaseCancelScope::~SupabaseCancelScope() { t_cancel = prev_; }

void SupabaseCancel::Cancel() {
    std::lock_guard<std::mutex> lk(mtx_);
    cancelled_ = true;
    // Fechar o pedido é o jeito do WinHTTP de abortar uma chamada síncrona presa em outra thread
    for (void* r : requests_) WinHttpCloseHandle(static_cast<HINTERNET>(r));
    requests_.clear();
}

void SupabaseCancel::Reset() {
    std::lock_guard<std::mutex> lk(mtx_);
    cancelled_ = false;
}

// Dono do HINTERNET de um pedido; quem tira da lista é quem fecha
struct SupabaseRequestSlot {
    explicit SupabaseRequestSlot(HINTERNET r) : req(r), cancel(t_cancel) {
        if (!cancel) return;
        std::lock_guard<std::mutex> lk(cancel->mtx_);
        if (cancel->cancelled_) {
            WinHttpCloseHandle(req);
            req = nullptr;
        } else {
            cancel->requests_.insert(req);
        }
    }
    ~SupabaseRequestSlot() {
        if (!req) return;
        if (cancel) {
            std::lock_guard<std::mutex> lk(cancel->mtx_);
            if (cancel->requests_.erase(req) == 0) return; // o Cancel já fechou
        }
        WinHttpCloseHandle(req);
    }
    HINTERNET req;
    SupabaseCancel* cancel;
};

namespace {

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string UrlEnc(const std::string& s) {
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

std::string UrlDec(const std::string& s) {
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hv(s[i + 1]);
            int lo = hv(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

// Diferença entre o relógio da nuvem e o deste PC, aprendida no cabeçalho Date de cada resposta
std::atomic<int64_t> g_cloud_clock_offset_s{0};

std::time_t CloudNow() {
    return std::time(nullptr) + static_cast<std::time_t>(g_cloud_clock_offset_s.load(std::memory_order_relaxed));
}

void LearnCloudClock(std::time_t server_utc) {
    if (server_utc > 0) g_cloud_clock_offset_s.store(static_cast<int64_t>(server_utc) - static_cast<int64_t>(std::time(nullptr)), std::memory_order_relaxed);
}

std::string Iso8601Utc(std::time_t now) {
    std::tm gmt{};
    gmtime_s(&gmt, &now);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  gmt.tm_year + 1900, gmt.tm_mon + 1, gmt.tm_mday,
                  gmt.tm_hour, gmt.tm_min, gmt.tm_sec);
    return buf;
}

std::string NowIso8601Utc() {
    return Iso8601Utc(CloudNow());
}

// Amigo sem sinal de vida há mais que isto aparece offline
constexpr int kFriendOnlineSeconds = 100;

bool IsIsoTimestampRecent(const std::string& iso, int max_age_seconds, std::time_t reference_utc = 0) {
    if (iso.size() < 19) return false;
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    if (std::sscanf(iso.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &yr, &mo, &dy, &hr, &mn, &sc) != 6) {
        return false;
    }
    std::tm tm_utc{};
    tm_utc.tm_year = yr - 1900;
    tm_utc.tm_mon = mo - 1;
    tm_utc.tm_mday = dy;
    tm_utc.tm_hour = hr;
    tm_utc.tm_min = mn;
    tm_utc.tm_sec = sc;
    std::time_t ts = _mkgmtime(&tm_utc);
    if (ts <= 0) return false;
    std::time_t now = (reference_utc > 0) ? reference_utc : CloudNow();
    double diff = std::difftime(now, ts);
    return diff >= -120.0 && diff <= static_cast<double>(max_age_seconds);
}

struct SbHttpResp {
    bool ok = false;
    DWORD status = 0;
    std::time_t server_utc = 0;
    std::string body;
    std::string error;
};

SupabaseMockFn g_http_mock; // só os testes preenchem
std::atomic<bool> g_real_network{true};
std::atomic<int> g_real_network_blocked{0};

// Uma sessão e uma conexão só por endereço, abertas uma vez e usadas por todas as threads (o WinHTTP permite).
// Assim ele guarda a conexão TLS aberta e os pedidos seguintes não repetem o aperto de mão (~4 KB e ~3 idas e voltas).
HINTERNET SharedSupabaseConnection(const std::wstring& host, uint16_t port, std::string& out_error) {
    static std::mutex mtx;
    static HINTERNET sess = nullptr;
    static auto& conns = *new std::map<std::pair<std::wstring, uint16_t>, HINTERNET>; // vive até o fim do processo
    std::lock_guard<std::mutex> lk(mtx);
    if (!sess) {
        sess = WinHttpOpen(L"GABCORD/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!sess) {
            out_error = "WinHttpOpen falhou.";
            return nullptr;
        }
        WinHttpSetTimeouts(sess, 8000, 8000, 12000, 12000);
    }
    HINTERNET& conn = conns[{host, port}];
    if (!conn) conn = WinHttpConnect(sess, host.c_str(), port, 0);
    if (!conn) out_error = "Não foi possível conectar ao Supabase.";
    return conn;
}

SbHttpResp SupabaseHttp(const AuthServerConfig& cfg,
                        const std::string& method,
                        const std::string& path_and_query,
                        const std::string& body,
                        const std::string& bearer_token = "",
                        const std::string& extra_hdr = "") {
    SbHttpResp res{};
    if (g_http_mock) {
        SupabaseMockReply r = g_http_mock(method, path_and_query, body);
        res.ok = r.status != 0;
        res.status = r.status;
        res.body = std::move(r.body);
        res.server_utc = r.server_utc;
        LearnCloudClock(res.server_utc);
        return res;
    }
    std::string base_url = cfg.EffectiveSupabaseUrl();
    std::string anon_key = cfg.EffectiveSupabaseAnonKey();
    if (!SupabaseUrlAllowed(base_url)) {
        res.error = "Supabase de verdade bloqueado nos testes.";
        return res;
    }
    if (base_url.empty() || anon_key.empty()) {
        res.error = "Supabase não configurado.";
        return res;
    }

    std::string host, base_path;
    uint16_t port = 443;
    if (!ParseHttpsHostAndBasePath(base_url, host, port, base_path)) {
        res.error = "URL do Supabase inválida.";
        return res;
    }

    std::string full_path = base_path + path_and_query;
    std::wstring whost = ToWide(host);
    std::wstring wpath = ToWide(full_path);
    std::wstring wmethod = ToWide(method);

    std::string hdrs = "apikey: " + anon_key + "\r\n";
    if (!bearer_token.empty()) {
        hdrs += "Authorization: Bearer " + bearer_token + "\r\n";
    } else if (anon_key.rfind("eyJ", 0) == 0) {
        hdrs += "Authorization: Bearer " + anon_key + "\r\n";
    }
    if (!body.empty()) {
        hdrs += "Content-Type: application/json\r\n";
    }
    if (!extra_hdr.empty()) {
        hdrs += extra_hdr;
    }
    std::wstring whdrs = ToWide(hdrs);

    HINTERNET hConn = SharedSupabaseConnection(whost, port, res.error);
    if (!hConn) return res;

    HINTERNET hReq = WinHttpOpenRequest(hConn, wmethod.c_str(), wpath.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        WINHTTP_FLAG_SECURE);
    if (!hReq) {
        res.error = "WinHttpOpenRequest falhou.";
        return res;
    }
    const SupabaseRequestSlot slot(hReq);
    if (!slot.req) {
        res.error = "Pedido à nuvem cancelado.";
        return res;
    }
    // Pede a resposta compactada e deixa o WinHTTP abrir: lista de amigos e mensagens encolhem bastante
    DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
    WinHttpSetOption(hReq, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));

    BOOL sent = WinHttpSendRequest(hReq, whdrs.c_str(), static_cast<DWORD>(whdrs.size()),
                                   body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                                   static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);
    if (!sent || !WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD err = GetLastError();
        res.error = "Falha de conexão com a nuvem (HTTP/WinHTTP " + std::to_string(err) + ").";
        return res;
    }

    DWORD st = 0, st_sz = sizeof(st);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &st, &st_sz, WINHTTP_NO_HEADER_INDEX);
    res.status = st;

    SYSTEMTIME srv_st{};
    DWORD srv_st_sz = sizeof(srv_st);
    if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_DATE | WINHTTP_QUERY_FLAG_SYSTEMTIME,
                            WINHTTP_HEADER_NAME_BY_INDEX, &srv_st, &srv_st_sz, WINHTTP_NO_HEADER_INDEX)) {
        std::tm tm_srv{};
        tm_srv.tm_year = srv_st.wYear - 1900;
        tm_srv.tm_mon = srv_st.wMonth - 1;
        tm_srv.tm_mday = srv_st.wDay;
        tm_srv.tm_hour = srv_st.wHour;
        tm_srv.tm_min = srv_st.wMinute;
        tm_srv.tm_sec = srv_st.wSecond;
        res.server_utc = _mkgmtime(&tm_srv);
        LearnCloudClock(res.server_utc);
    }

    bool complete = true;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) { complete = false; break; }
        if (avail == 0) break;
        if (res.body.size() + avail > 2u * 1024u * 1024u) { complete = false; break; }
        size_t old_sz = res.body.size();
        res.body.resize(old_sz + avail);
        DWORD got = 0;
        if (!WinHttpReadData(hReq, res.body.data() + old_sz, avail, &got)) { complete = false; break; }
        res.body.resize(old_sz + got);
    }

    // Resposta cortada no meio (a rede caiu) é falha: lida como boa, virava "lista de amigos vazia"
    res.ok = complete;
    return res;
}

std::string ExtractSupabaseError(const std::string& body, DWORD status) {
    try {
        auto j = nlohmann::json::parse(body);
        std::string msg = j.value("msg", std::string{});
        if (msg.empty()) msg = j.value("error_description", std::string{});
        if (msg.empty()) msg = j.value("message", std::string{});
        if (msg.empty()) msg = j.value("error", std::string{});
        if (!msg.empty()) {
            // Traduz as mensagens mais comuns do GoTrue para um português claro
            if (msg.find("Invalid login credentials") != std::string::npos) return "E-mail ou senha incorretos.";
            if (msg.find("Email not confirmed") != std::string::npos) return "Confirme o código enviado para o seu e-mail.";
            if (msg.find("User already registered") != std::string::npos) return "Já existe uma conta cadastrada com este e-mail.";
            if (msg.find("Token has expired") != std::string::npos || msg.find("otp_expired") != std::string::npos) {
                return "Código expirado ou inválido. Clique em Reenviar código.";
            }
            if (msg.find("rate limit") != std::string::npos) return "Muitas tentativas. Aguarde alguns instantes e tente novamente.";
            return msg;
        }
    } catch (...) {
    }
    return "Erro do servidor de autenticação (HTTP " + std::to_string(status) + ").";
}

void ParseSupabaseUserObject(const AuthServerConfig& cfg, const nlohmann::json& u, SupabaseAuthResult& out) {
    out.user_uuid = u.value("id", std::string{});
    out.email = NormalizeEmail(u.value("email", std::string{}));
    out.email_verified = (u.contains("email_confirmed_at") && u["email_confirmed_at"].is_string() &&
                          !u["email_confirmed_at"].get<std::string>().empty()) ||
                         (u.contains("confirmed_at") && u["confirmed_at"].is_string() &&
                          !u["confirmed_at"].get<std::string>().empty());

    if (u.contains("app_metadata") && u["app_metadata"].is_object()) {
        std::string prov = u["app_metadata"].value("provider", std::string{});
        if (prov == "google") out.has_google = true;
    }
    if (u.contains("user_metadata") && u["user_metadata"].is_object()) {
        const auto& md = u["user_metadata"];
        if (out.display_name.empty()) {
            out.display_name = md.value("display_name", std::string{});
            if (out.display_name.empty()) out.display_name = md.value("full_name", std::string{});
            if (out.display_name.empty()) out.display_name = md.value("name", std::string{});
        }
        if (out.handle.empty()) {
            out.handle = NormalizeHandle(md.value("handle", std::string{}));
        }
    }
    if (out.handle.size() < 3) {
        // Nunca monta o @ a partir do e-mail (vazaria o endereço): usa um @ neutro baseado no id da conta
        std::string hex;
        for (char c : out.user_uuid) if (c != '-' && hex.size() < 8) hex.push_back(c);
        out.handle = "user_" + (hex.empty() ? std::string("novo") : hex);
    }
    if (out.display_name.empty()) out.display_name = out.handle;
    out.is_app_owner = false; // vem do perfil no banco (SupabaseFetchOwnProfile)
}

void ParseQueryString(const std::string& qs, std::unordered_map<std::string, std::string>& out) {
    size_t p = 0;
    while (p < qs.size()) {
        size_t amp = qs.find('&', p);
        std::string kv = (amp == std::string::npos) ? qs.substr(p) : qs.substr(p, amp - p);
        size_t eq = kv.find('=');
        if (eq != std::string::npos) {
            out[UrlDec(kv.substr(0, eq))] = UrlDec(kv.substr(eq + 1));
        }
        if (amp == std::string::npos) break;
        p = amp + 1;
    }
}

// ---------------------------------------------------------------------------
// Retorno do navegador em 127.0.0.1 (confirmação de e-mail e login com Google)
// ---------------------------------------------------------------------------

struct LoopbackRequest {
    std::string method, route, host, origin, secret, fetch_mode, fetch_dest;
    std::unordered_map<std::string, std::string> params; // da URL; no POST, do corpo
};

// Lê um pedido HTTP inteiro (pode chegar em pedaços). Cabeçalho ou corpo grande demais, ou lento demais: recusa
bool ReadLoopbackRequest(SOCKET cli, LoopbackRequest& out) {
    DWORD rto = 3000;
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string raw;
    size_t head_end = std::string::npos, body_len = 0;
    while (head_end == std::string::npos || raw.size() < head_end + 4 + body_len) {
        if (raw.size() > 65536 || std::chrono::steady_clock::now() >= deadline) return false;
        char buf[8192];
        const int n = recv(cli, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        raw.append(buf, static_cast<size_t>(n));
        if (head_end != std::string::npos || (head_end = raw.find("\r\n\r\n")) == std::string::npos) continue;

        const size_t line_end = raw.find("\r\n");
        const std::string first = raw.substr(0, line_end);
        const size_t sp1 = first.find(' ');
        const size_t sp2 = sp1 == std::string::npos ? std::string::npos : first.find(' ', sp1 + 1);
        if (sp2 == std::string::npos) return false;
        out.method = first.substr(0, sp1);
        out.route = first.substr(sp1 + 1, sp2 - sp1 - 1);
        const size_t q = out.route.find('?');
        if (q != std::string::npos) {
            ParseQueryString(out.route.substr(q + 1), out.params);
            out.route.resize(q);
        }
        for (size_t at = line_end; at < head_end;) {
            at += 2;
            const size_t end = raw.find("\r\n", at);
            const size_t colon = raw.find(':', at);
            if (colon < end) {
                std::string name = raw.substr(at, colon - at);
                for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                size_t v = colon + 1;
                while (v < end && raw[v] == ' ') ++v;
                const std::string value = raw.substr(v, end - v);
                if (name == "host") out.host = value;
                else if (name == "origin") out.origin = value;
                else if (name == "x-gabcord-segredo") out.secret = value;
                else if (name == "sec-fetch-mode") out.fetch_mode = value;
                else if (name == "sec-fetch-dest") out.fetch_dest = value;
                else if (name == "content-length") body_len = std::strtoul(value.c_str(), nullptr, 10);
            }
            at = end;
        }
        if (body_len > 65536) return false;
    }
    if (out.method == "POST") {
        out.params.clear(); // token só vale no corpo: na URL ele ficaria no histórico
        ParseQueryString(raw.substr(head_end + 4, body_len), out.params);
    }
    return true;
}

struct LoopbackResult {
    std::string code, access_token, refresh_token, error;
};

std::string LoopbackPage(const std::string& title, const std::string& text, const std::string& script = "") {
    return "<!doctype html><html><head><meta charset='utf-8'><title>GABCORD</title></head>"
           "<body style='background:#121214;color:#F2F3F5;font-family:Segoe UI,sans-serif;display:flex;"
           "align-items:center;justify-content:center;height:100vh;margin:0'>"
           "<div style='background:#1E1F24;padding:32px 40px;border-radius:14px;text-align:center;"
           "border:1px solid #2E3038'><h2 id='t' style='margin:0 0 8px'>" + title + "</h2>"
           "<p id='p' style='color:#949BA4;margin:0'>" + text + "</p></div>" + script + "</body></html>";
}

// Espera o navegador voltar do login. Aceita ?code=... (PKCE) e #access_token=... (a parte depois do # só a página
// enxerga, então ela repassa por POST /token).
// Qualquer site aberto no navegador alcança esta porta: sem conferir nada, ele mandava a sessão de OUTRA conta para
// cá e a pessoa passava a usar (e a escrever em) uma conta que não é a dela. Por isso o /token só aceita a página
// que este app acabou de servir: segredo sorteado a cada login, Origin e Host daqui.
LoopbackResult WaitLoopbackCallback(SOCKET listener, uint16_t port, std::atomic<bool>& cancel_flag, int timeout_seconds,
                                    bool email_confirm) {
    LoopbackResult res;
    uint8_t raw_secret[32]{};
    if (!CryptoRandomBytes(raw_secret, sizeof(raw_secret))) return res;
    const std::string secret = Base64UrlNoPad(raw_secret, sizeof(raw_secret));
    const std::string here = "127.0.0.1:" + std::to_string(port), here_name = "localhost:" + std::to_string(port);
    const std::string done_title = email_confirm ? "E-mail confirmado!" : "Login concluído!";
    const std::string done_text = "Pode fechar esta aba e voltar para o GABCORD.";
    const std::string bridge = LoopbackPage(
        email_confirm ? "Confirmando sua conta..." : "Finalizando login...", "Conectando sua conta ao GABCORD.",
        "<script>const h=location.hash.replace(/^#/,''),m=(t,p)=>{document.getElementById('t').textContent=t;"
        "document.getElementById('p').textContent=p;};history.replaceState(null,'','/callback');"
        "if(h){fetch('/token',{method:'POST',headers:{'X-Gabcord-Segredo':'" + secret + "',"
        "'Content-Type':'application/x-www-form-urlencoded'},body:h}).then(r=>r.ok?m('" + done_title + "','" + done_text + "')"
        ":m('Não deu certo','Volte ao GABCORD e tente de novo.'));}else{" +
        (email_confirm ? "m('" + done_title + "','Volte ao GABCORD e clique em Entrar.');" : std::string{}) + "}</script>");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    while (!cancel_flag.load() && std::chrono::steady_clock::now() < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listener, &rfds);
        timeval tv{0, 200000};
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;
        SOCKET cli = accept(listener, nullptr, nullptr);
        if (cli == INVALID_SOCKET) continue;

        const auto reply = [&](const char* status, const std::string& body) {
            const std::string resp = std::string("HTTP/1.1 ") + status + "\r\nContent-Type: text/html; charset=utf-8\r\n"
                                     "Cache-Control: no-store\r\nX-Frame-Options: DENY\r\nContent-Length: " +
                                     std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            send(cli, resp.data(), static_cast<int>(resp.size()), 0);
        };
        LoopbackRequest rq;
        if (!ReadLoopbackRequest(cli, rq)) {
            closesocket(cli);
            continue;
        }
        // Host com outro nome = site que apontou o próprio domínio para 127.0.0.1 para conseguir ler a página
        const bool host_ok = rq.host == here || rq.host == here_name;
        bool done = false;
        if (host_ok && rq.method == "GET" && rq.route == "/callback" &&
            (rq.fetch_mode.empty() || rq.fetch_mode == "navigate") && (rq.fetch_dest.empty() || rq.fetch_dest == "document")) {
            // Só a aba indo para cá; imagem ou quadro escondido noutra página não cancela o login da pessoa
            if (rq.params.count("error")) {
                res.error = rq.params.count("error_description") ? rq.params["error_description"] : rq.params["error"];
                reply("200 OK", LoopbackPage("Login não concluído", "Volte ao GABCORD e tente de novo."));
                done = true;
            } else if (!email_confirm && !rq.params["code"].empty()) {
                res.code = rq.params["code"];
                reply("200 OK", LoopbackPage(done_title, done_text));
                done = true;
            } else {
                reply("200 OK", bridge);
            }
        } else if (host_ok && rq.method == "POST" && rq.route == "/token" && rq.secret == secret &&
                   (rq.origin.empty() || rq.origin == "http://" + rq.host)) {
            res.access_token = rq.params["access_token"];
            res.refresh_token = rq.params["refresh_token"];
            if (rq.params.count("error")) {
                res.error = rq.params.count("error_description") ? rq.params["error_description"] : rq.params["error"];
            }
            reply("200 OK", "OK");
            done = !res.access_token.empty() || !res.error.empty();
        } else if (rq.route == "/callback" || rq.route == "/token") {
            reply("403 Forbidden", "");
        } else {
            reply("404 Not Found", "");
        }
        closesocket(cli);
        if (done) break;
    }
    return res;
}

} // namespace

void SetSupabaseMockForTests(SupabaseMockFn fn) {
    g_http_mock = std::move(fn);
}

int AllowRealSupabaseForTests(bool allow) {
    g_real_network.store(allow);
    return g_real_network_blocked.load();
}

bool SupabaseUrlAllowed(const std::string& url) {
    if (g_real_network.load(std::memory_order_relaxed) || url.find("://127.0.0.1:") != std::string::npos) return true;
    g_real_network_blocked.fetch_add(1);
    return false;
}

uint64_t UuidToAccountId(const std::string& uuid) {
    if (uuid.empty()) return 0;
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : uuid) {
        h ^= static_cast<uint64_t>(std::tolower(c));
        h *= 1099511628211ULL;
    }
    return h == 0 ? 1ULL : h;
}

bool ParseHttpsHostAndBasePath(const std::string& url, std::string& out_host,
                               uint16_t& out_port, std::string& out_base_path) {
    out_host.clear();
    out_port = 443;
    out_base_path.clear();

    std::string s = url;
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '/')) s.pop_back();

    const std::string prefix = "https://";
    if (s.rfind(prefix, 0) != 0) return false;
    s = s.substr(prefix.size());
    if (s.empty()) return false;

    size_t slash = s.find('/');
    std::string hostport = (slash == std::string::npos) ? s : s.substr(0, slash);
    out_base_path = (slash == std::string::npos) ? "" : s.substr(slash);

    size_t colon = hostport.find(':');
    if (colon != std::string::npos) {
        out_host = hostport.substr(0, colon);
        try {
            int p = std::stoi(hostport.substr(colon + 1));
            if (p <= 0 || p > 65535) return false;
            out_port = static_cast<uint16_t>(p);
        } catch (...) {
            return false;
        }
    } else {
        out_host = hostport;
    }
    return !out_host.empty();
}

bool SupabaseFetchOwnProfile(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             SupabaseAuthResult& inout_auth) {
    if (access_token.empty() || inout_auth.user_uuid.empty()) return false;
    SbHttpResp hr = SupabaseHttp(cfg, "GET",
                                 "/rest/v1/profiles?id=eq." + UrlEnc(inout_auth.user_uuid) +
                                     "&select=handle,display_name,accent_color,banner_color,custom_status,bio,is_app_owner",
                                 "", access_token);
    if (!hr.ok || hr.status != 200) return false;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (!arr.is_array() || arr.empty()) return false;
        const auto& p = arr[0];
        inout_auth.handle = p.value("handle", inout_auth.handle);
        inout_auth.display_name = p.value("display_name", inout_auth.display_name);
        inout_auth.accent_color = p.value("accent_color", inout_auth.accent_color) & 0xFFFFFFu;
        inout_auth.banner_color = p.value("banner_color", inout_auth.banner_color) & 0xFFFFFFu;
        inout_auth.custom_status = p.value("custom_status", inout_auth.custom_status);
        inout_auth.bio = p.value("bio", inout_auth.bio);
        // Dono oficial: campo is_app_owner do perfil, calculado pelo banco (o cliente não consegue alterar)
        inout_auth.is_app_owner = inout_auth.email_verified && p.value("is_app_owner", false);
        inout_auth.profile_loaded = true;
        return true;
    } catch (...) {
        return false;
    }
}

SupabaseAuthResult SupabaseSignUp(const AuthServerConfig& cfg,
                                  const std::string& email_raw,
                                  const std::string& handle_raw,
                                  const std::string& display_name,
                                  const std::string& password) {
    SupabaseAuthResult out{};
    std::string email = NormalizeEmail(email_raw);
    std::string handle = NormalizeHandle(handle_raw);
    if (!IsValidEmailFormat(email)) { out.error = "Informe um e-mail válido."; return out; }
    if (!IsValidHandleFormat(handle)) { out.error = "Nome de usuário deve ter 3 a 24 caracteres (letras, números, . _ -)."; return out; }
    if (display_name.empty()) { out.error = "Informe um nome para a sua conta."; return out; }
    if (password.size() < 6) { out.error = "A senha precisa ter pelo menos 6 caracteres."; return out; }

    nlohmann::json body{
        {"email", email},
        {"password", password},
        {"data", {
            {"display_name", display_name},
            {"handle", handle}
        }}
    };

    const std::string cb_uri = "http://127.0.0.1:" + std::to_string(kSupabaseOAuthPreferredPort) + "/callback";
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/auth/v1/signup?redirect_to=" + UrlEnc(cb_uri), body.dump());
    out.http_status = hr.status;
    if (!hr.ok) { out.error = hr.error; return out; }
    if (hr.status < 200 || hr.status >= 300) {
        out.error = ExtractSupabaseError(hr.body, hr.status);
        return out;
    }

    try {
        auto j = nlohmann::json::parse(hr.body);
        if (j.contains("access_token") && j["access_token"].is_string() && !j["access_token"].get<std::string>().empty()) {
            out.access_token = j["access_token"].get<std::string>();
            out.refresh_token = j.value("refresh_token", std::string{});
            out.expires_in = j.value("expires_in", 3600);
            if (j.contains("user") && j["user"].is_object()) {
                ParseSupabaseUserObject(cfg, j["user"], out);
            }
            SupabaseFetchOwnProfile(cfg, out.access_token, out);
            out.ok = true;
            out.needs_verification = false;
            out.message = "Conta criada com sucesso!";
            return out;
        }
        // Fluxo padrão de confirmação de email do Supabase (aceita tanto o código OTP quanto o clique direto no link)
        out.ok = true;
        out.needs_verification = true;
        out.email = email;
        out.message = "Enviamos a confirmação para " + email + ". Digite o código ou clique no link do e-mail.";
        return out;
    } catch (...) {
        out.error = "Resposta inesperada ao criar conta.";
        return out;
    }
}

SupabaseAuthResult SupabaseVerifyEmailOtp(const AuthServerConfig& cfg,
                                          const std::string& email_raw,
                                          const std::string& code) {
    SupabaseAuthResult out{};
    std::string email = NormalizeEmail(email_raw);
    if (!IsValidEmailFormat(email) || code.size() < 4) {
        out.error = "Informe o código recebido no seu e-mail.";
        out.needs_verification = true;
        out.email = email;
        return out;
    }

    auto try_verify = [&](const std::string& vtype) -> SbHttpResp {
        nlohmann::json body{{"email", email}, {"token", code}, {"type", vtype}};
        return SupabaseHttp(cfg, "POST", "/auth/v1/verify", body.dump());
    };

    SbHttpResp hr = try_verify("signup");
    if (hr.ok && (hr.status < 200 || hr.status >= 300)) {
        SbHttpResp hr2 = try_verify("email");
        if (hr2.ok && hr2.status >= 200 && hr2.status < 300) hr = std::move(hr2);
    }

    out.http_status = hr.status;
    if (!hr.ok) { out.error = hr.error; out.needs_verification = true; out.email = email; return out; }
    if (hr.status < 200 || hr.status >= 300) {
        out.error = ExtractSupabaseError(hr.body, hr.status);
        out.needs_verification = true;
        out.email = email;
        return out;
    }

    try {
        auto j = nlohmann::json::parse(hr.body);
        out.access_token = j.value("access_token", std::string{});
        out.refresh_token = j.value("refresh_token", std::string{});
        out.expires_in = j.value("expires_in", 3600);
        if (j.contains("user") && j["user"].is_object()) {
            ParseSupabaseUserObject(cfg, j["user"], out);
        }
        out.email_verified = true;
        out.is_app_owner = false;
        SupabaseFetchOwnProfile(cfg, out.access_token, out);
        out.ok = !out.access_token.empty();
        out.needs_verification = !out.ok;
        out.message = out.is_app_owner ? "Bem-vindo, Dono do GABCORD!" : "Conta verificada com sucesso!";
        return out;
    } catch (...) {
        out.error = "Resposta inválida ao verificar código.";
        out.needs_verification = true;
        out.email = email;
        return out;
    }
}

SupabaseAuthResult SupabaseResendOtp(const AuthServerConfig& cfg, const std::string& email_raw) {
    SupabaseAuthResult out{};
    std::string email = NormalizeEmail(email_raw);
    out.email = email;
    out.needs_verification = true;
    const std::string cb_uri = "http://127.0.0.1:" + std::to_string(kSupabaseOAuthPreferredPort) + "/callback";
    nlohmann::json body{{"type", "signup"}, {"email", email}, {"options", {{"emailRedirectTo", cb_uri}}}};
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/auth/v1/resend?redirect_to=" + UrlEnc(cb_uri), body.dump());
    if (!hr.ok) { out.error = hr.error; return out; }
    if (hr.status < 200 || hr.status >= 300) {
        out.error = ExtractSupabaseError(hr.body, hr.status);
        return out;
    }
    out.ok = true;
    out.message = "Nova confirmação enviada para " + email + ".";
    return out;
}

SupabaseAuthResult SupabaseSignInPassword(const AuthServerConfig& cfg,
                                          const std::string& email_raw,
                                          const std::string& password) {
    SupabaseAuthResult out{};
    std::string email = NormalizeEmail(email_raw);
    if (!IsValidEmailFormat(email)) {
        out.error = "Digite o e-mail da sua conta.";
        return out;
    }

    nlohmann::json body{{"email", email}, {"password", password}};
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/auth/v1/token?grant_type=password", body.dump());
    out.http_status = hr.status;
    if (!hr.ok) { out.error = hr.error; return out; }
    if (hr.status < 200 || hr.status >= 300) {
        out.error = ExtractSupabaseError(hr.body, hr.status);
        if (hr.body.find("email_not_confirmed") != std::string::npos ||
            hr.body.find("Email not confirmed") != std::string::npos) {
            out.needs_verification = true;
            out.email = email;
        }
        return out;
    }

    try {
        auto j = nlohmann::json::parse(hr.body);
        out.access_token = j.value("access_token", std::string{});
        out.refresh_token = j.value("refresh_token", std::string{});
        out.expires_in = j.value("expires_in", 3600);
        if (j.contains("user") && j["user"].is_object()) {
            ParseSupabaseUserObject(cfg, j["user"], out);
        }
        SupabaseFetchOwnProfile(cfg, out.access_token, out);
        out.ok = !out.access_token.empty();
        out.message = out.is_app_owner ? "Bem-vindo, Dono do GABCORD!" : "Login realizado!";
        return out;
    } catch (...) {
        out.error = "Resposta inválida do servidor de login.";
        return out;
    }
}

SupabaseAuthResult SupabaseRefreshSession(const AuthServerConfig& cfg, const std::string& refresh_token,
                                          bool fetch_profile) {
    SupabaseAuthResult out{};
    if (refresh_token.empty()) { out.error = "Sessão vazia."; return out; }

    nlohmann::json body{{"refresh_token", refresh_token}};
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/auth/v1/token?grant_type=refresh_token", body.dump());
    out.http_status = hr.status;
    if (!hr.ok || hr.status < 200 || hr.status >= 300) {
        out.error = hr.ok ? ExtractSupabaseError(hr.body, hr.status) : hr.error;
        return out;
    }

    try {
        auto j = nlohmann::json::parse(hr.body);
        out.access_token = j.value("access_token", std::string{});
        out.refresh_token = j.value("refresh_token", refresh_token);
        out.expires_in = j.value("expires_in", 3600);
        if (j.contains("user") && j["user"].is_object()) {
            ParseSupabaseUserObject(cfg, j["user"], out);
        }
        if (fetch_profile) SupabaseFetchOwnProfile(cfg, out.access_token, out);
        out.ok = !out.access_token.empty();
        return out;
    } catch (...) {
        out.error = "Falha ao renovar sessão.";
        return out;
    }
}

SupabaseAuthResult SupabaseVerifyAccessToken(const AuthServerConfig& cfg, const std::string& access_token) {
    SupabaseAuthResult out{};
    if (access_token.size() < 20) { out.error = "Token inválido."; return out; }

    SbHttpResp hr = SupabaseHttp(cfg, "GET", "/auth/v1/user", "", access_token);
    out.http_status = hr.ok ? hr.status : 0; // 0 = sem resposta (Supabase fora do ar)
    if (!hr.ok || hr.status != 200) {
        out.error = hr.ok ? ExtractSupabaseError(hr.body, hr.status) : hr.error;
        return out;
    }

    try {
        auto u = nlohmann::json::parse(hr.body);
        out.access_token = access_token;
        ParseSupabaseUserObject(cfg, u, out);
        out.ok = !out.user_uuid.empty() && !out.email.empty();
        return out;
    } catch (...) {
        out.error = "Resposta inválida ao verificar sessão.";
        return out;
    }
}

bool SupabaseCheckGoogleProviderEnabled(const AuthServerConfig& cfg, bool& out_enabled) {
    out_enabled = false;
    if (!cfg.HasSupabaseConfigured()) return false;
    SbHttpResp hr = SupabaseHttp(cfg, "GET", "/auth/v1/settings", "");
    if (!hr.ok || hr.status != 200) return false;
    try {
        auto j = nlohmann::json::parse(hr.body);
        if (j.contains("external") && j["external"].is_object()) {
            out_enabled = j["external"].value("google", false);
            return true;
        }
    } catch (...) {
    }
    return false;
}

SupabaseAuthResult SupabaseWaitEmailConfirmCallback(const AuthServerConfig& cfg,
                                                    std::atomic<bool>& cancel_flag,
                                                    int timeout_seconds) {
    SupabaseAuthResult out{};
    if (!cfg.HasSupabaseConfigured()) return out;

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return out;
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = htons(kSupabaseOAuthPreferredPort);
    if (bind(listener, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0 ||
        listen(listener, 4) != 0) {
        closesocket(listener);
        return out;
    }

    const LoopbackResult cb = WaitLoopbackCallback(listener, kSupabaseOAuthPreferredPort, cancel_flag, std::max(30, timeout_seconds), true);
    closesocket(listener);
    if (cancel_flag.load() || !cb.error.empty() || cb.access_token.empty()) return out;

    out = SupabaseVerifyAccessToken(cfg, cb.access_token);
    out.refresh_token = cb.refresh_token;
    if (out.ok) {
        out.email_verified = true;
        out.is_app_owner = false;
        SupabaseFetchOwnProfile(cfg, out.access_token, out);
        out.message = out.is_app_owner ? "Bem-vindo, Dono do GABCORD!" : "E-mail confirmado com sucesso!";
    }
    return out;
}

SupabaseAuthResult SupabaseSignInWithGoogle(const AuthServerConfig& cfg,
                                            std::atomic<bool>& cancel_flag,
                                            int timeout_seconds) {
    SupabaseAuthResult out{};
    std::string base_url = cfg.EffectiveSupabaseUrl();
    if (!cfg.HasSupabaseConfigured()) {
        out.error = "Serviço de nuvem ainda não vinculado ao executável.";
        return out;
    }

    bool google_enabled = false;
    if (SupabaseCheckGoogleProviderEnabled(cfg, google_enabled) && !google_enabled) {
        out.error = "Login com Google ainda não está ativado no painel do servidor. Use E-mail e senha por enquanto.";
        return out;
    }

    // 1. Abre o listener local de callback em loopback (prefere 127.0.0.1:47891, cai para uma porta efêmera)
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        out.error = "Falha ao abrir porta local de retorno OAuth.";
        return out;
    }
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = htons(kSupabaseOAuthPreferredPort);
    if (bind(listener, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0) {
        sin.sin_port = 0;
        if (bind(listener, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0) {
            closesocket(listener);
            out.error = "Falha ao escutar retorno local do Google.";
            return out;
        }
    }
    if (listen(listener, 4) != 0) {
        closesocket(listener);
        out.error = "Falha ao escutar callback local.";
        return out;
    }
    int slen = sizeof(sin);
    getsockname(listener, reinterpret_cast<sockaddr*>(&sin), &slen);
    uint16_t port = ntohs(sin.sin_port);

    // 2. Verifier PKCE + challenge S256
    uint8_t vraw[32]{};
    if (!CryptoRandomBytes(vraw, sizeof(vraw))) {
        closesocket(listener);
        out.error = "Falha no gerador criptográfico CNG.";
        return out;
    }
    std::string code_verifier = Base64UrlNoPad(vraw, sizeof(vraw));
    uint8_t csha[32]{};
    Sha256Bytes(reinterpret_cast<const uint8_t*>(code_verifier.data()), code_verifier.size(), csha);
    std::string code_challenge = Base64UrlNoPad(csha, sizeof(csha));

    std::string redirect_uri = "http://127.0.0.1:" + std::to_string(port) + "/callback";
    std::string auth_url =
        base_url + "/auth/v1/authorize?provider=google"
        "&redirect_to=" + UrlEnc(redirect_uri) +
        "&code_challenge=" + UrlEnc(code_challenge) +
        "&code_challenge_method=s256"
        "&prompt=select_account";

    // 3. Abre o navegador padrão do usuário direto no seletor de contas do Google!
    if (g_http_mock) {
        g_http_mock("ABRIR", auth_url, ""); // teste: quem finge ser o navegador é ele
    } else if (AllowExternalLaunch(auth_url)) {
        ShellExecuteW(nullptr, L"open", ToWide(auth_url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    // 4. Espera o callback (trata sem emendas TANTO o ?code=... do PKCE QUANTO o #access_token=... implícito!)
    const LoopbackResult cb = WaitLoopbackCallback(listener, port, cancel_flag, std::max(20, timeout_seconds), false);
    closesocket(listener);

    if (cancel_flag.load()) { out.error = "Login Google cancelado."; return out; }
    if (!cb.error.empty()) { out.error = "Login Google recusado: " + cb.error; return out; }

    if (!cb.code.empty()) {
        nlohmann::json body{{"auth_code", cb.code}, {"code_verifier", code_verifier}};
        SbHttpResp hr = SupabaseHttp(cfg, "POST", "/auth/v1/token?grant_type=pkce", body.dump());
        out.http_status = hr.status;
        if (!hr.ok || hr.status < 200 || hr.status >= 300) {
            out.error = hr.ok ? ExtractSupabaseError(hr.body, hr.status) : hr.error;
            return out;
        }
        try {
            auto j = nlohmann::json::parse(hr.body);
            out.access_token = j.value("access_token", std::string{});
            out.refresh_token = j.value("refresh_token", std::string{});
            out.expires_in = j.value("expires_in", 3600);
            if (j.contains("user") && j["user"].is_object()) {
                ParseSupabaseUserObject(cfg, j["user"], out);
            }
            out.has_google = true;
            SupabaseFetchOwnProfile(cfg, out.access_token, out);
            out.ok = !out.access_token.empty();
            out.message = out.is_app_owner ? "Bem-vindo, Dono do GABCORD!" : "Login Google concluído!";
            return out;
        } catch (...) {
            out.error = "Falha ao processar sessão Google.";
            return out;
        }
    }

    if (!cb.access_token.empty()) {
        out = SupabaseVerifyAccessToken(cfg, cb.access_token);
        out.refresh_token = cb.refresh_token;
        out.has_google = true;
        if (out.ok) {
            SupabaseFetchOwnProfile(cfg, out.access_token, out);
            out.message = out.is_app_owner ? "Bem-vindo, Dono do GABCORD!" : "Login Google concluído!";
        }
        return out;
    }

    out.error = "Tempo esgotado aguardando escolha da conta Google no navegador.";
    return out;
}

bool SupabaseUpdateCloudProfile(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::string& user_uuid,
                                const std::string& display_name,
                                uint32_t accent_color,
                                uint32_t banner_color,
                                const std::string& custom_status,
                                const std::string& bio,
                                bool mark_seen) {
    if (access_token.empty() || user_uuid.empty()) return false;
    nlohmann::json body{
        {"display_name", display_name},
        {"accent_color", static_cast<int>(accent_color & 0xFFFFFFu)},
        {"banner_color", static_cast<int>(banner_color & 0xFFFFFFu)},
        {"custom_status", custom_status},
        {"bio", bio}
    };
    if (mark_seen) body["last_seen_at"] = NowIso8601Utc();
    SbHttpResp hr = SupabaseHttp(cfg, "PATCH",
                                 "/rest/v1/profiles?id=eq." + UrlEnc(user_uuid),
                                 body.dump(), access_token, "Prefer: return=minimal\r\n");
    return hr.ok && hr.status >= 200 && hr.status < 300;
}

bool SupabaseSendPresenceHeartbeat(const AuthServerConfig& cfg,
                                   const std::string& access_token,
                                   const std::string& user_uuid) {
    if (access_token.empty() || user_uuid.empty()) return false;
    nlohmann::json body{{"last_seen_at", NowIso8601Utc()}};
    SbHttpResp hr = SupabaseHttp(cfg, "PATCH",
                                 "/rest/v1/profiles?id=eq." + UrlEnc(user_uuid),
                                 body.dump(), access_token, "Prefer: return=minimal\r\n");
    return hr.ok && hr.status >= 200 && hr.status < 300;
}

SupabaseFriendsResult SupabaseFetchFriends(const AuthServerConfig& cfg,
                                           const std::string& access_token,
                                           const std::string& self_uuid,
                                           SupabaseFriendsCache* cache,
                                           const SupabaseFriendsWant* want) {
    SupabaseFriendsResult res{};
    if (access_token.empty() || self_uuid.empty()) return res;

    std::string q = "/rest/v1/friendships?or=(requester_id.eq." + UrlEnc(self_uuid) +
                    ",addressee_id.eq." + UrlEnc(self_uuid) + ")&select=requester_id,addressee_id,status";
    SbHttpResp hr = SupabaseHttp(cfg, "GET", q, "", access_token);
    res.http_status = hr.ok ? static_cast<int>(hr.status) : 0;
    if (!hr.ok || hr.status != 200) {
        res.error = hr.ok ? ExtractSupabaseError(hr.body, hr.status) : hr.error;
        return res;
    }

    try {
        auto rows = nlohmann::json::parse(hr.body);
        if (!rows.is_array()) { res.ok = true; return res; }

        struct Edge { std::string other_uuid; std::string status; bool incoming; };
        std::vector<Edge> edges;
        std::vector<std::string> ids;
        std::string all_list;
        for (const auto& r : rows) {
            std::string req_id = r.value("requester_id", std::string{});
            std::string add_id = r.value("addressee_id", std::string{});
            std::string st = r.value("status", std::string{});
            std::string other = (req_id == self_uuid) ? add_id : req_id;
            if (other.empty()) continue;
            if (!all_list.empty()) all_list += ",";
            all_list += other;
            ids.push_back(other);
            edges.push_back(Edge{other, st, add_id == self_uuid});
        }

        if (edges.empty()) {
            res.ok = true;
            return res;
        }

        SupabaseFriendsCache local;
        SupabaseFriendsCache& store = cache ? *cache : local;
        std::sort(ids.begin(), ids.end());
        std::unordered_set<std::string> online;
        const uint32_t max_age = (!want || want->profiles) ? SupabaseFriendsCache::kProfilesMaxAgeMs
                                                          : SupabaseFriendsCache::kProfilesIdleMaxAgeMs;
        const bool fresh = store.valid && store.self_uuid == self_uuid && store.ids == ids &&
                           (NowSteadyMs() - store.fetched_ms) < max_age;
        if (fresh && want && !want->online) {
            // Ninguém está vendo quem está online: fica o que já sabia, sem perguntar
            online = store.online;
        } else if (fresh) {
            // Amigo conectado no servidor já aparece online por lá; só pergunta pelos outros
            std::string ask;
            for (const auto& e : edges) {
                if (e.status != "accepted") continue;
                if (want && want->live_accounts.count(UuidToAccountId(e.other_uuid))) {
                    online.insert(e.other_uuid);
                    continue;
                }
                if (!ask.empty()) ask += ",";
                ask += e.other_uuid;
            }
            // Só quem deu sinal nos últimos 100 s volta na resposta; amigo offline não custa nada
            if (!ask.empty()) {
                SbHttpResp ohr = SupabaseHttp(cfg, "GET",
                                              "/rest/v1/profiles?id=in.(" + UrlEnc(ask) +
                                                  ")&last_seen_at=gte." + UrlEnc(Iso8601Utc(CloudNow() - kFriendOnlineSeconds)) +
                                                  "&select=id",
                                              "", access_token);
                if (!ohr.ok || ohr.status != 200) {
                    res.error = ohr.ok ? ExtractSupabaseError(ohr.body, ohr.status) : ohr.error;
                    return res;
                }
                for (const auto& p : nlohmann::json::parse(ohr.body)) online.insert(p.value("id", std::string{}));
            }
            store.online = online;
        } else {
            SbHttpResp phr = SupabaseHttp(cfg, "GET",
                                          "/rest/v1/profiles?id=in.(" + UrlEnc(all_list) +
                                              ")&select=id,handle,display_name,accent_color,banner_color,custom_status,"
                                              "bio,avatar_hash,banner_hash,is_app_owner,last_seen_at",
                                          "", access_token);
            if (!phr.ok || phr.status != 200) {
                res.error = phr.ok ? ExtractSupabaseError(phr.body, phr.status) : phr.error;
                return res;
            }
            store = SupabaseFriendsCache{};
            for (const auto& p : nlohmann::json::parse(phr.body)) {
                const std::string pid = p.value("id", std::string{});
                if (pid.empty()) continue;
                FriendEntry fe{};
                fe.account_id = UuidToAccountId(pid);
                fe.cloud_uuid = pid;
                fe.handle = p.value("handle", std::string{});
                fe.display_name = p.value("display_name", fe.handle);
                fe.accent_color = static_cast<uint32_t>(p.value("accent_color", 0x5865F2)) & 0xFFFFFFu;
                fe.banner_color = static_cast<uint32_t>(p.value("banner_color", static_cast<int>(fe.accent_color))) & 0xFFFFFFu;
                fe.custom_status = p.value("custom_status", std::string{});
                fe.bio = p.value("bio", std::string{});
                fe.avatar_hash = p.value("avatar_hash", std::string{});
                fe.banner_hash = p.value("banner_hash", std::string{});
                fe.is_app_owner = p.value("is_app_owner", false);
                if (IsIsoTimestampRecent(p.value("last_seen_at", std::string{}), kFriendOnlineSeconds) ||
                    (want && want->live_accounts.count(fe.account_id))) {
                    online.insert(pid);
                }
                store.profiles.emplace(pid, std::move(fe));
            }
            store.self_uuid = self_uuid;
            store.ids = std::move(ids);
            store.fetched_ms = NowSteadyMs();
            store.online = online;
            store.valid = true;
        }

        for (const auto& e : edges) {
            auto it = store.profiles.find(e.other_uuid);
            if (it == store.profiles.end()) continue;
            const FriendEntry& p = it->second;
            if (e.status == "accepted") {
                FriendEntry fe = p;
                fe.online = online.count(e.other_uuid) > 0;
                res.friends.push_back(std::move(fe));
            } else if (e.status == "pending") {
                FriendRequestEntry rq{};
                rq.account_id = p.account_id;
                rq.cloud_uuid = p.cloud_uuid;
                rq.handle = p.handle;
                rq.display_name = p.display_name;
                rq.accent_color = p.accent_color;
                rq.avatar_hash = p.avatar_hash;
                rq.incoming = e.incoming;
                res.requests.push_back(std::move(rq));
            }
        }
        std::sort(res.friends.begin(), res.friends.end(), [](const FriendEntry& a, const FriendEntry& b) {
            if (a.online != b.online) return a.online > b.online;
            return a.display_name < b.display_name;
        });
        res.ok = true;
        return res;
    } catch (...) {
        res.error = "Erro ao ler lista de amigos da nuvem.";
        return res;
    }
}

bool SupabaseSendFriendRequest(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::string& self_uuid,
                               const std::string& handle_or_email,
                               std::string& out_message,
                               std::string* out_target_uuid) {
    out_message.clear();
    std::string norm_email = NormalizeEmail(handle_or_email);
    std::string norm_handle = NormalizeHandle(handle_or_email);
    SbHttpResp hr;
    if (IsValidEmailFormat(norm_email)) {
        // O e-mail não fica mais visível na tabela de perfis: a busca exata é feita por uma função no banco
        hr = SupabaseHttp(cfg, "POST", "/rest/v1/rpc/find_profile_by_email",
                          nlohmann::json{{"p_email", norm_email}}.dump(), access_token);
    } else if (!norm_handle.empty()) {
        // @ aceita maiúsculas (ex.: @GabrielDVD); a busca no banco ignora maiúsculas/minúsculas
        hr = SupabaseHttp(cfg, "POST", "/rest/v1/rpc/find_profile_by_handle",
                          nlohmann::json{{"p_handle", norm_handle}}.dump(), access_token);
    } else {
        out_message = "Digite um @usuario ou e-mail válido.";
        return false;
    }
    if (!hr.ok || hr.status != 200) {
        out_message = hr.ok ? ExtractSupabaseError(hr.body, hr.status) : hr.error;
        return false;
    }

    std::string target_uuid, target_handle;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (!arr.is_array() || arr.empty()) {
            out_message = "Usuário não encontrado: " + handle_or_email;
            return false;
        }
        target_uuid = arr[0].value("id", std::string{});
        target_handle = arr[0].value("handle", std::string{});
    } catch (...) {
        out_message = "Erro ao buscar usuário.";
        return false;
    }

    if (target_uuid == self_uuid) {
        out_message = "Você não pode adicionar a si mesmo.";
        return false;
    }
    if (out_target_uuid) *out_target_uuid = target_uuid;

    // Verifica se a pessoa já nos mandou um pedido pendente -> aceita sozinho!
    SbHttpResp rev = SupabaseHttp(cfg, "GET",
                                  "/rest/v1/friendships?requester_id=eq." + UrlEnc(target_uuid) +
                                  "&addressee_id=eq." + UrlEnc(self_uuid) + "&select=status",
                                  "", access_token);
    if (rev.ok && rev.status == 200) {
        try {
            auto rarr = nlohmann::json::parse(rev.body);
            if (rarr.is_array() && !rarr.empty()) {
                if (rarr[0].value("status", std::string{}) == "accepted") {
                    out_message = "@" + target_handle + " já é seu amigo.";
                    return true;
                }
                std::string err;
                if (SupabaseRespondFriendRequest(cfg, access_token, self_uuid, target_uuid, true, err)) {
                    out_message = "Agora vocês são amigos: @" + target_handle + "!";
                    return true;
                }
            }
        } catch (...) {
        }
    }

    nlohmann::json body{
        {"requester_id", self_uuid},
        {"addressee_id", target_uuid},
        {"status", "pending"}
    };
    SbHttpResp ins = SupabaseHttp(cfg, "POST", "/rest/v1/friendships", body.dump(),
                                  access_token, "Prefer: return=minimal\r\n");
    if (!ins.ok || (ins.status < 200 || ins.status >= 300)) {
        if (ins.status == 409) {
            out_message = "Pedido já enviado ou já são amigos.";
            return true;
        }
        out_message = ins.ok ? ExtractSupabaseError(ins.body, ins.status) : ins.error;
        return false;
    }

    out_message = "Pedido de amizade enviado para @" + target_handle + "!";
    return true;
}

bool SupabaseRespondFriendRequest(const AuthServerConfig& cfg,
                                  const std::string& access_token,
                                  const std::string& self_uuid,
                                  const std::string& other_uuid,
                                  bool accept,
                                  std::string& out_error) {
    if (other_uuid.empty()) return false;
    if (accept) {
        nlohmann::json body{{"status", "accepted"}};
        SbHttpResp hr = SupabaseHttp(cfg, "PATCH",
                                     "/rest/v1/friendships?requester_id=eq." + UrlEnc(other_uuid) +
                                     "&addressee_id=eq." + UrlEnc(self_uuid),
                                     body.dump(), access_token, "Prefer: return=minimal\r\n");
        if (!hr.ok || hr.status < 200 || hr.status >= 300) {
            out_error = hr.ok ? ExtractSupabaseError(hr.body, hr.status) : hr.error;
            return false;
        }
        return true;
    }
    return SupabaseRemoveFriend(cfg, access_token, self_uuid, other_uuid, out_error);
}

bool SupabaseRemoveFriend(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          const std::string& self_uuid,
                          const std::string& other_uuid,
                          std::string& out_error) {
    if (other_uuid.empty()) return false;
    std::string q = "/rest/v1/friendships?or=(and(requester_id.eq." + UrlEnc(self_uuid) +
                    ",addressee_id.eq." + UrlEnc(other_uuid) + "),and(requester_id.eq." +
                    UrlEnc(other_uuid) + ",addressee_id.eq." + UrlEnc(self_uuid) + "))";
    SbHttpResp hr = SupabaseHttp(cfg, "DELETE", q, "", access_token, "Prefer: return=minimal\r\n");
    if (!hr.ok || hr.status < 200 || hr.status >= 300) {
        out_error = hr.ok ? ExtractSupabaseError(hr.body, hr.status) : hr.error;
        return false;
    }
    return true;
}

bool SupabaseUpsertServerHosts(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::vector<CloudServerHostRecord>& hosts) {
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || hosts.empty()) return false;
    nlohmann::json arr = nlohmann::json::array();
    const std::string now_iso = NowIso8601Utc();
    for (const auto& h : hosts) {
        if (h.invite_code.empty() || h.host_user_id.empty()) continue;
        arr.push_back({
            {"invite_code", h.invite_code},
            {"host_user_id", h.host_user_id},
            {"server_name", h.server_name},
            {"accent_color", static_cast<int>(h.accent_color & 0xFFFFFFu)},
            {"tcp_port", static_cast<int>(h.tcp_port)},
            {"lan_ipv4", h.lan_ipv4},
            {"public_ipv6", h.public_ipv6},
            {"stun_ipv4", h.stun_ipv4},
            {"stun_port", static_cast<int>(h.stun_port)},
            {"upnp_ready", h.upnp_ready},
            {"updated_at", now_iso}
        });
    }
    if (arr.empty()) return false;
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/rest/v1/server_hosts?on_conflict=invite_code", arr.dump(),
                                 access_token, "Prefer: resolution=merge-duplicates,return=minimal\r\n");
    return hr.ok && hr.status >= 200 && hr.status < 300;
}

bool SupabaseDeleteServerHosts(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::vector<std::string>& invite_codes) {
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || invite_codes.empty()) return false;
    std::string in_list;
    for (const auto& c : invite_codes) {
        if (c.empty()) continue;
        if (!in_list.empty()) in_list += ",";
        in_list += UrlEnc(c);
    }
    if (in_list.empty()) return false;
    SbHttpResp hr = SupabaseHttp(cfg, "DELETE",
                                 "/rest/v1/server_hosts?invite_code=in.(" + in_list + ")",
                                 "", access_token, "Prefer: return=minimal\r\n");
    return hr.ok && hr.status >= 200 && hr.status < 300;
}

bool SupabaseLookupServerHost(const AuthServerConfig& cfg,
                              const std::string& access_token,
                              const std::string& invite_code,
                              CloudServerHostRecord& out_host) {
    out_host = CloudServerHostRecord{};
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || invite_code.empty()) return false;
    // Só o próprio host lê a tabela; quem tem o código de convite consulta pela função do banco
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/rest/v1/rpc/lookup_server_host",
                                 nlohmann::json{{"p_invite_code", invite_code}}.dump(), access_token);
    if (!hr.ok || hr.status != 200) return false;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (!arr.is_array() || arr.empty()) return false;
        const auto& r = arr[0];
        out_host.invite_code = r.value("invite_code", std::string{});
        out_host.host_user_id = r.value("host_user_id", std::string{});
        out_host.server_name = r.value("server_name", std::string{});
        out_host.accent_color = static_cast<uint32_t>(r.value("accent_color", 0x5865F2)) & 0xFFFFFFu;
        out_host.tcp_port = static_cast<uint16_t>(r.value("tcp_port", static_cast<int>(kDefaultPort)));
        out_host.lan_ipv4 = r.value("lan_ipv4", std::string{});
        out_host.public_ipv6 = r.value("public_ipv6", std::string{});
        out_host.stun_ipv4 = r.value("stun_ipv4", std::string{});
        out_host.stun_port = static_cast<uint16_t>(r.value("stun_port", 0));
        out_host.upnp_ready = r.value("upnp_ready", false);
        out_host.online = IsIsoTimestampRecent(r.value("updated_at", std::string{}), 40, hr.server_utc);
        return !out_host.invite_code.empty();
    } catch (...) {
        return false;
    }
}

bool SupabaseCheckServersOnline(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::vector<std::string>& invite_codes,
                                std::unordered_set<std::string>& out_online_codes) {
    out_online_codes.clear();
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || invite_codes.empty()) return false;
    std::string in_list;
    for (const auto& c : invite_codes) {
        if (c.empty()) continue;
        if (!in_list.empty()) in_list += ",";
        in_list += UrlEnc(c);
    }
    if (in_list.empty()) return false;
    nlohmann::json codes = nlohmann::json::array();
    for (const auto& c : invite_codes) if (!c.empty()) codes.push_back(c);
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/rest/v1/rpc/guild_presence",
                                 nlohmann::json{{"p_codes", codes}}.dump(), access_token);
    if (!hr.ok || hr.status != 200) return false;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (!arr.is_array()) return true;
        for (const auto& r : arr) {
            std::string code = r.value("invite_code", std::string{});
            const std::string upd = (r.contains("host_updated_at") && r["host_updated_at"].is_string())
                                        ? r["host_updated_at"].get<std::string>() : std::string{};
            const bool host_on = !upd.empty() && IsIsoTimestampRecent(upd, 40, hr.server_utc);
            if (!code.empty() && (host_on || r.value("in_cloud", false))) {
                out_online_codes.insert(std::move(code));
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

static CloudNatSignalRecord ParseSignalRow(const nlohmann::json& r) {
    CloudNatSignalRecord s{};
    s.id = r.value("id", int64_t{0});
    s.invite_code = r.value("invite_code", std::string{});
    s.from_user_id = r.value("from_user_id", std::string{});
    s.session_nonce = r.value("session_nonce", std::string{});
    s.client_lan_ipv4 = r.value("client_lan_ipv4", std::string{});
    s.client_ipv6 = r.value("client_ipv6", std::string{});
    s.client_ipv6_port = static_cast<uint16_t>(r.value("client_ipv6_port", 0));
    s.client_stun_ipv4 = r.value("client_stun_ipv4", std::string{});
    s.client_stun_port = static_cast<uint16_t>(r.value("client_stun_port", 0));
    s.host_stun_ipv4 = r.value("host_stun_ipv4", std::string{});
    s.host_stun_port = static_cast<uint16_t>(r.value("host_stun_port", 0));
    s.host_ipv6 = r.value("host_ipv6", std::string{});
    s.host_port = static_cast<uint16_t>(r.value("host_port", 0));
    s.host_acked = r.value("host_acked", false);
    return s;
}

bool SupabasePostNatSignal(const AuthServerConfig& cfg,
                           const std::string& access_token,
                           const CloudNatSignalRecord& sig,
                           int64_t& out_signal_id) {
    out_signal_id = 0;
    if (!cfg.HasSupabaseConfigured() || access_token.empty() ||
        sig.invite_code.empty() || sig.from_user_id.empty() || sig.session_nonce.size() < 32) {
        return false;
    }
    nlohmann::json body{
        {"invite_code", sig.invite_code},
        {"from_user_id", sig.from_user_id},
        {"session_nonce", sig.session_nonce},
        {"client_lan_ipv4", sig.client_lan_ipv4},
        {"client_ipv6", sig.client_ipv6},
        {"client_ipv6_port", static_cast<int>(sig.client_ipv6_port)},
        {"client_stun_ipv4", sig.client_stun_ipv4},
        {"client_stun_port", static_cast<int>(sig.client_stun_port)}
    };
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/rest/v1/nat_signals", body.dump(),
                                 access_token, "Prefer: return=representation\r\n");
    if (!hr.ok || hr.status < 200 || hr.status >= 300) return false;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (arr.is_array() && !arr.empty()) {
            out_signal_id = arr[0].value("id", int64_t{0});
            return out_signal_id > 0;
        }
        if (arr.is_object()) {
            out_signal_id = arr.value("id", int64_t{0});
            return out_signal_id > 0;
        }
    } catch (...) {}
    return false;
}

bool SupabaseGetNatSignal(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          int64_t signal_id,
                          CloudNatSignalRecord& out_sig) {
    out_sig = CloudNatSignalRecord{};
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || signal_id <= 0) return false;
    SbHttpResp hr = SupabaseHttp(cfg, "GET",
                                 "/rest/v1/nat_signals?id=eq." + std::to_string(signal_id) + "&select=*",
                                 "", access_token);
    if (!hr.ok || hr.status != 200) return false;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (!arr.is_array() || arr.empty()) return false;
        out_sig = ParseSignalRow(arr[0]);
        return out_sig.id > 0;
    } catch (...) {
        return false;
    }
}

bool SupabasePollNatSignalsForHost(const AuthServerConfig& cfg,
                                   const std::string& access_token,
                                   const std::vector<std::string>& invite_codes,
                                   std::vector<CloudNatSignalRecord>& out_signals) {
    out_signals.clear();
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || invite_codes.empty()) return false;
    std::string in_list;
    for (const auto& c : invite_codes) {
        if (c.empty()) continue;
        if (!in_list.empty()) in_list += ",";
        in_list += UrlEnc(c);
    }
    if (in_list.empty()) return false;
    SbHttpResp hr = SupabaseHttp(cfg, "GET",
                                 "/rest/v1/nat_signals?invite_code=in.(" + in_list +
                                 ")&host_acked=eq.false&order=id.asc&limit=16&select=*",
                                 "", access_token);
    if (!hr.ok || hr.status != 200) return false;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (!arr.is_array()) return true;
        for (const auto& r : arr) {
            if (!IsIsoTimestampRecent(r.value("created_at", std::string{}), 60, hr.server_utc)) continue;
            CloudNatSignalRecord s = ParseSignalRow(r);
            if (s.id > 0 && s.session_nonce.size() >= 32) {
                out_signals.push_back(std::move(s));
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool SupabaseAckNatSignal(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          int64_t signal_id,
                          const std::string& host_stun_ipv4,
                          uint16_t host_stun_port,
                          const std::string& host_ipv6,
                          uint16_t host_port) {
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || signal_id <= 0) return false;
    nlohmann::json body{
        {"host_stun_ipv4", host_stun_ipv4},
        {"host_stun_port", static_cast<int>(host_stun_port)},
        {"host_ipv6", host_ipv6},
        {"host_port", static_cast<int>(host_port)},
        {"host_acked", true}
    };
    SbHttpResp hr = SupabaseHttp(cfg, "PATCH",
                                 "/rest/v1/nat_signals?id=eq." + std::to_string(signal_id),
                                 body.dump(), access_token, "Prefer: return=minimal\r\n");
    return hr.ok && hr.status >= 200 && hr.status < 300;
}

bool SupabaseDeleteNatSignal(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             int64_t signal_id) {
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || signal_id <= 0) return false;
    SbHttpResp hr = SupabaseHttp(cfg, "DELETE",
                                 "/rest/v1/nat_signals?id=eq." + std::to_string(signal_id),
                                 "", access_token, "Prefer: return=minimal\r\n");
    return hr.ok && hr.status >= 200 && hr.status < 300;
}

CloudHostLeaseResult SupabaseClaimServerHostLease(const AuthServerConfig& cfg,
                                                  const std::string& access_token,
                                                  const CloudServerHostRecord& desired_host,
                                                  int stale_seconds) {
    CloudHostLeaseResult res{};
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || desired_host.invite_code.empty()) return res;

    nlohmann::json body{
        {"p_invite_code", desired_host.invite_code},
        {"p_server_name", desired_host.server_name.empty() ? "GABCORD" : desired_host.server_name},
        {"p_accent_color", static_cast<int>(desired_host.accent_color & 0xFFFFFFu)},
        {"p_tcp_port", static_cast<int>(desired_host.tcp_port)},
        {"p_lan_ipv4", desired_host.lan_ipv4},
        {"p_public_ipv6", desired_host.public_ipv6},
        {"p_stun_ipv4", desired_host.stun_ipv4},
        {"p_stun_port", static_cast<int>(desired_host.stun_port)},
        {"p_upnp_ready", desired_host.upnp_ready},
        {"p_stale_seconds", std::clamp(stale_seconds, 10, 300)}
    };
    SbHttpResp hr = SupabaseHttp(cfg, "POST", "/rest/v1/rpc/claim_server_host_lease", body.dump(), access_token);
    if (!hr.ok || hr.status < 200 || hr.status >= 300) return res;

    try {
        auto parsed = nlohmann::json::parse(hr.body);
        const nlohmann::json* row = nullptr;
        if (parsed.is_array() && !parsed.empty() && parsed[0].is_object()) row = &parsed[0];
        else if (parsed.is_object()) row = &parsed;
        if (!row) return res;

        res.claimed           = row->value("claimed", false);
        res.host.invite_code  = row->value("invite_code", desired_host.invite_code);
        res.host.host_user_id = row->value("host_user_id", std::string{});
        res.host.server_name  = row->value("server_name", std::string{});
        res.host.accent_color = static_cast<uint32_t>(row->value("accent_color", 0x5865F2)) & 0xFFFFFFu;
        res.host.tcp_port     = static_cast<uint16_t>(row->value("tcp_port", static_cast<int>(kDefaultPort)));
        res.host.lan_ipv4     = row->value("lan_ipv4", std::string{});
        res.host.public_ipv6  = row->value("public_ipv6", std::string{});
        res.host.stun_ipv4    = row->value("stun_ipv4", std::string{});
        res.host.stun_port    = static_cast<uint16_t>(row->value("stun_port", 0));
        res.host.upnp_ready   = row->value("upnp_ready", false);
        res.host.online       = res.claimed || IsIsoTimestampRecent(row->value("updated_at", std::string{}), 40, hr.server_utc);
        res.ok                = !res.host.invite_code.empty();
        return res;
    } catch (...) {
        return res;
    }
}

bool SupabaseUpsertCloudGuild(const AuthServerConfig& cfg,
                              const std::string& access_token,
                              const CloudGuildRecord& guild) {
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || guild.invite_code.empty() || guild.state_json.empty()) {
        return false;
    }
    nlohmann::json state_obj;
    try {
        state_obj = nlohmann::json::parse(guild.state_json);
    } catch (...) {
        return false;
    }

    const std::string now_iso = NowIso8601Utc();

    // 1. Tenta PATCH primeiro, para tanto o dono original QUANTO um host de failover eleito atualizarem de forma limpa
    //    sem mexer em owner_user_id nem esbarrar na checagem RLS de dono, que só vale para INSERT.
    nlohmann::json patch_body{
        {"server_name", guild.server_name.empty() ? "GABCORD" : guild.server_name},
        {"accent_color", static_cast<int>(guild.accent_color & 0xFFFFFFu)},
        {"state_json", state_obj},
        {"state_rev", std::max<int64_t>(1, guild.state_rev)},
        {"updated_at", now_iso}
    };
    SbHttpResp phr = SupabaseHttp(cfg, "PATCH",
                                  "/rest/v1/cloud_guilds?invite_code=eq." + UrlEnc(guild.invite_code) + "&select=invite_code",
                                  patch_body.dump(), access_token, "Prefer: return=representation\r\n");
    if (phr.ok && phr.status >= 200 && phr.status < 300) {
        try {
            auto arr = nlohmann::json::parse(phr.body);
            if (arr.is_array() && !arr.empty()) return true;
        } catch (...) {}
    }

    // 2. A linha ainda não existe -> INSERT com quem chamou como owner_user_id
    if (guild.owner_user_id.empty()) return false;
    nlohmann::json ins_body{
        {"invite_code", guild.invite_code},
        {"owner_user_id", guild.owner_user_id},
        {"server_name", guild.server_name.empty() ? "GABCORD" : guild.server_name},
        {"accent_color", static_cast<int>(guild.accent_color & 0xFFFFFFu)},
        {"state_json", state_obj},
        {"state_rev", std::max<int64_t>(1, guild.state_rev)},
        {"updated_at", now_iso}
    };
    SbHttpResp ihr = SupabaseHttp(cfg, "POST", "/rest/v1/cloud_guilds", ins_body.dump(),
                                  access_token, "Prefer: return=minimal\r\n");
    return ihr.ok && ihr.status >= 200 && ihr.status < 300;
}

bool SupabaseFetchCloudGuild(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             const std::string& invite_code,
                             CloudGuildRecord& out_guild,
                             bool* out_not_found) {
    out_guild = CloudGuildRecord{};
    if (out_not_found) *out_not_found = false;
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || invite_code.empty()) return false;
    SbHttpResp hr = SupabaseHttp(cfg, "GET",
                                 "/rest/v1/cloud_guilds?invite_code=eq." + UrlEnc(invite_code) + "&select=*",
                                 "", access_token);
    if (!hr.ok || hr.status != 200) return false;
    try {
        auto arr = nlohmann::json::parse(hr.body);
        if (arr.is_array() && arr.empty()) {
            if (out_not_found) *out_not_found = true;
            return false;
        }
        if (!arr.is_array() || !arr[0].is_object()) return false;
        const auto& r = arr[0];
        out_guild.invite_code   = r.value("invite_code", std::string{});
        out_guild.owner_user_id = r.value("owner_user_id", std::string{});
        out_guild.server_name   = r.value("server_name", std::string{});
        out_guild.accent_color  = static_cast<uint32_t>(r.value("accent_color", 0x5865F2)) & 0xFFFFFFu;
        out_guild.state_rev     = r.value("state_rev", int64_t{1});
        if (r.contains("state_json") && r["state_json"].is_object()) {
            out_guild.state_json = r["state_json"].dump();
        }
        // Linha sem estado utilizável conta como ausente: quem chama pode semear de novo e consertar
        if (out_guild.state_json.empty() && out_not_found) *out_not_found = true;
        return !out_guild.invite_code.empty() && !out_guild.state_json.empty();
    } catch (...) {
        return false;
    }
}

bool SupabaseUpsertCloudMessages(const AuthServerConfig& cfg,
                                 const std::string& access_token,
                                 const std::vector<CloudMessageRow>& rows) {
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || rows.empty()) return false;
    constexpr size_t kBatchSize = 100;
    const std::string now_iso = NowIso8601Utc();

    for (size_t off = 0; off < rows.size(); off += kBatchSize) {
        const size_t end = std::min(rows.size(), off + kBatchSize);
        nlohmann::json arr = nlohmann::json::array();
        for (size_t i = off; i < end; ++i) {
            const auto& row = rows[i];
            if (row.invite_code.empty() || row.channel_id == 0 || row.message_id == 0) continue;
            arr.push_back({
                {"invite_code", row.invite_code},
                {"channel_id", row.channel_id},
                {"message_id", row.message_id},
                {"msg_json", row.message},
                {"deleted", row.deleted},
                {"updated_at", now_iso}
            });
        }
        if (arr.empty()) continue;
        SbHttpResp hr = SupabaseHttp(cfg, "POST",
                                     "/rest/v1/cloud_messages?on_conflict=invite_code,channel_id,message_id",
                                     arr.dump(), access_token,
                                     "Prefer: resolution=merge-duplicates,return=minimal\r\n");
        if (!hr.ok || hr.status < 200 || hr.status >= 300) return false;
    }
    return true;
}

bool SupabaseFetchCloudMessages(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::string& invite_code,
                                std::vector<CloudMessageRow>& out_rows) {
    out_rows.clear();
    if (!cfg.HasSupabaseConfigured() || access_token.empty() || invite_code.empty()) return false;
    constexpr size_t kPageSize = 1000;
    size_t offset = 0;

    while (offset < 200000u) {
        std::string path = "/rest/v1/cloud_messages?invite_code=eq." + UrlEnc(invite_code) +
                           "&order=channel_id.asc,message_id.asc&limit=" + std::to_string(kPageSize) +
                           "&offset=" + std::to_string(offset) +
                           "&select=invite_code,channel_id,message_id,msg_json,deleted";
        SbHttpResp hr = SupabaseHttp(cfg, "GET", path, "", access_token);
        if (!hr.ok || hr.status != 200) return false;

        size_t got = 0;
        try {
            auto arr = nlohmann::json::parse(hr.body);
            if (!arr.is_array()) return true;
            got = arr.size();
            out_rows.reserve(out_rows.size() + got);
            for (const auto& r : arr) {
                CloudMessageRow row{};
                row.invite_code = r.value("invite_code", invite_code);
                row.channel_id  = r.value("channel_id", uint64_t{0});
                row.message_id  = r.value("message_id", uint64_t{0});
                row.deleted     = r.value("deleted", false);
                if (r.contains("msg_json") && r["msg_json"].is_object()) {
                    row.message = r["msg_json"].get<ChatMessage>();
                    if (row.message.id == 0) row.message.id = row.message_id;
                    if (row.message.channel_id == 0) row.message.channel_id = row.channel_id;
                }
                if (row.channel_id != 0 && row.message_id != 0) {
                    out_rows.push_back(std::move(row));
                }
            }
        } catch (...) {
            return false;
        }
        if (got < kPageSize) break;
        offset += got;
    }
    return true;
}


bool SupabaseKeepalivePing(const AuthServerConfig& cfg, int* out_status) {
    SbHttpResp r = SupabaseHttp(cfg, "GET", "/rest/v1/profiles?select=id&limit=1", "");
    if (out_status) *out_status = static_cast<int>(r.status);
    return r.ok && r.status >= 200 && r.status < 300;
}

} // namespace velox
