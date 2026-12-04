#include "common/auth_crypto.hpp"
#include "common/app_paths.hpp"

#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <schannel.h>
#include <security.h>
#include <shellapi.h>
#include <sspi.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace velox {

namespace {

constexpr uint32_t kPbkdf2Iterations = 100000u;

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string UrlEncode(const std::string& s) {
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

std::string UrlDecode(const std::string& s) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_val(s[i + 1]);
            int lo = hex_val(s[i + 2]);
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

struct HttpResponse {
    bool ok = false;
    DWORD status_code = 0;
    std::string body;
    std::string error;
};

HttpResponse WinHttpRequestHttps(const std::wstring& host, const std::wstring& path,
                                 const std::wstring& method,
                                 const std::wstring& extra_headers,
                                 const std::string& body) {
    HttpResponse res{};
    HINTERNET hSession = WinHttpOpen(L"GABCORD/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        res.error = "WinHttpOpen falhou.";
        return res;
    }

    WinHttpSetTimeouts(hSession, 8000, 8000, 12000, 12000);

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        res.error = "Não foi possível conectar ao servidor HTTPS.";
        return res;
    }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, method.c_str(), path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        res.error = "WinHttpOpenRequest falhou.";
        return res;
    }

    BOOL sent = WinHttpSendRequest(hRequest,
                                   extra_headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extra_headers.c_str(),
                                   extra_headers.empty() ? 0u : static_cast<DWORD>(extra_headers.size()),
                                   body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                                   static_cast<DWORD>(body.size()),
                                   static_cast<DWORD>(body.size()), 0);
    if (!sent || !WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        res.error = "Erro de rede HTTPS (WinHTTP " + std::to_string(err) + ").";
        return res;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
    res.status_code = status;

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0) break;
        if (res.body.size() + avail > 1024u * 1024u) break;
        size_t old_sz = res.body.size();
        res.body.resize(old_sz + avail);
        DWORD read_n = 0;
        if (!WinHttpReadData(hRequest, res.body.data() + old_sz, avail, &read_n)) break;
        res.body.resize(old_sz + read_n);
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    res.ok = true;
    return res;
}

// --- Socket cliente TLS nativo do Windows via SChannel para SMTP de verdade (STARTTLS na porta 587 / SMTPS na porta 465) ---
class SchannelTlsSocket {
public:
    SchannelTlsSocket() = default;
    ~SchannelTlsSocket() { Close(); }

    bool ConnectPlain(const std::string& host, uint16_t port, int timeout_ms = 10000) {
        Close();
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;

        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
            return false;
        }

        for (addrinfo* p = res; p; p = p->ai_next) {
            SOCKET s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (s == INVALID_SOCKET) continue;

            DWORD tv = static_cast<DWORD>(timeout_ms);
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));

            if (connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0) {
                sock_ = s;
                break;
            }
            closesocket(s);
        }
        freeaddrinfo(res);
        return sock_ != INVALID_SOCKET;
    }

    bool UpgradeToTls(const std::string& server_name) {
        if (sock_ == INVALID_SOCKET || tls_active_) return false;

        SCHANNEL_CRED sc{};
        sc.dwVersion = SCHANNEL_CRED_VERSION;
        sc.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_AUTO_CRED_VALIDATION;

        SECURITY_STATUS st = AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W),
                                                       SECPKG_CRED_OUTBOUND, nullptr, &sc,
                                                       nullptr, nullptr, &cred_, nullptr);
        if (st != SEC_E_OK) return false;
        has_cred_ = true;

        std::wstring wserver = Utf8ToWideLocal(server_name);
        DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                      ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        DWORD out_flags = 0;

        SecBuffer out_buf{0, SECBUFFER_TOKEN, nullptr};
        SecBufferDesc out_desc{SECBUFFER_VERSION, 1, &out_buf};

        st = InitializeSecurityContextW(&cred_, nullptr, const_cast<LPWSTR>(wserver.c_str()),
                                        flags, 0, 0, nullptr, 0, &ctxt_, &out_desc, &out_flags, nullptr);
        if (st != SEC_I_CONTINUE_NEEDED) return false;
        has_ctxt_ = true;

        if (out_buf.cbBuffer > 0 && out_buf.pvBuffer) {
            bool ok = SendRawAll(static_cast<const uint8_t*>(out_buf.pvBuffer), out_buf.cbBuffer);
            FreeContextBuffer(out_buf.pvBuffer);
            if (!ok) return false;
        }

        std::vector<uint8_t> hs_in;
        uint8_t tmp[16384];
        while (st == SEC_I_CONTINUE_NEEDED || st == SEC_E_INCOMPLETE_MESSAGE) {
            if (st == SEC_E_INCOMPLETE_MESSAGE || hs_in.empty()) {
                int r = recv(sock_, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
                if (r <= 0) return false;
                hs_in.insert(hs_in.end(), tmp, tmp + r);
            }

            SecBuffer in_bufs[2];
            in_bufs[0] = {static_cast<unsigned long>(hs_in.size()), SECBUFFER_TOKEN, hs_in.data()};
            in_bufs[1] = {0, SECBUFFER_EMPTY, nullptr};
            SecBufferDesc in_desc{SECBUFFER_VERSION, 2, in_bufs};

            SecBuffer ob{0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc od{SECBUFFER_VERSION, 1, &ob};

            st = InitializeSecurityContextW(&cred_, &ctxt_, const_cast<LPWSTR>(wserver.c_str()),
                                            flags, 0, 0, &in_desc, 0, nullptr, &od, &out_flags, nullptr);
            if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
                if (ob.cbBuffer > 0 && ob.pvBuffer) {
                    bool ok = SendRawAll(static_cast<const uint8_t*>(ob.pvBuffer), ob.cbBuffer);
                    FreeContextBuffer(ob.pvBuffer);
                    if (!ok) return false;
                }
                if (in_bufs[1].BufferType == SECBUFFER_EXTRA && in_bufs[1].cbBuffer > 0) {
                    size_t extra = in_bufs[1].cbBuffer;
                    std::memmove(hs_in.data(), hs_in.data() + (hs_in.size() - extra), extra);
                    hs_in.resize(extra);
                } else {
                    hs_in.clear();
                }
            } else if (st == SEC_E_INCOMPLETE_MESSAGE) {
                continue;
            } else {
                return false;
            }
        }

        if (st != SEC_E_OK) return false;
        if (QueryContextAttributesW(&ctxt_, SECPKG_ATTR_STREAM_SIZES, &stream_sizes_) != SEC_E_OK) {
            return false;
        }
        tls_active_ = true;
        if (!hs_in.empty()) {
            enc_in_buf_.insert(enc_in_buf_.end(), hs_in.begin(), hs_in.end());
        }
        return true;
    }

    bool SendString(const std::string& s) {
        if (!tls_active_) {
            return SendRawAll(reinterpret_cast<const uint8_t*>(s.data()), s.size());
        }
        size_t off = 0;
        while (off < s.size()) {
            size_t chunk = std::min<size_t>(s.size() - off, stream_sizes_.cbMaximumMessage);
            std::vector<uint8_t> pkt(stream_sizes_.cbHeader + chunk + stream_sizes_.cbTrailer);
            std::memcpy(pkt.data() + stream_sizes_.cbHeader, s.data() + off, chunk);

            SecBuffer bufs[4];
            bufs[0] = {stream_sizes_.cbHeader, SECBUFFER_STREAM_HEADER, pkt.data()};
            bufs[1] = {static_cast<unsigned long>(chunk), SECBUFFER_DATA, pkt.data() + stream_sizes_.cbHeader};
            bufs[2] = {stream_sizes_.cbTrailer, SECBUFFER_STREAM_TRAILER, pkt.data() + stream_sizes_.cbHeader + chunk};
            bufs[3] = {0, SECBUFFER_EMPTY, nullptr};
            SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};

            if (EncryptMessage(&ctxt_, 0, &desc, 0) != SEC_E_OK) return false;
            size_t total = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
            if (!SendRawAll(pkt.data(), total)) return false;
            off += chunk;
        }
        return true;
    }

    bool RecvLine(std::string& out_line) {
        out_line.clear();
        for (;;) {
            auto nl = plain_in_buf_.find('\n');
            if (nl != std::string::npos) {
                out_line = plain_in_buf_.substr(0, nl + 1);
                plain_in_buf_.erase(0, nl + 1);
                return true;
            }
            if (!FillPlainBuffer()) return false;
            if (plain_in_buf_.size() > 65536) return false;
        }
    }

    void Close() {
        if (has_ctxt_) {
            DeleteSecurityContext(&ctxt_);
            has_ctxt_ = false;
        }
        if (has_cred_) {
            FreeCredentialsHandle(&cred_);
            has_cred_ = false;
        }
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
        tls_active_ = false;
        enc_in_buf_.clear();
        plain_in_buf_.clear();
    }

private:
    bool SendRawAll(const uint8_t* data, size_t len) {
        size_t sent = 0;
        while (sent < len) {
            int n = send(sock_, reinterpret_cast<const char*>(data + sent), static_cast<int>(len - sent), 0);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    bool FillPlainBuffer() {
        uint8_t tmp[16384];
        if (!tls_active_) {
            int r = recv(sock_, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
            if (r <= 0) return false;
            plain_in_buf_.append(reinterpret_cast<const char*>(tmp), static_cast<size_t>(r));
            return true;
        }

        for (;;) {
            if (!enc_in_buf_.empty()) {
                SecBuffer bufs[4];
                bufs[0] = {static_cast<unsigned long>(enc_in_buf_.size()), SECBUFFER_DATA, enc_in_buf_.data()};
                bufs[1] = {0, SECBUFFER_EMPTY, nullptr};
                bufs[2] = {0, SECBUFFER_EMPTY, nullptr};
                bufs[3] = {0, SECBUFFER_EMPTY, nullptr};
                SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};

                SECURITY_STATUS st = DecryptMessage(&ctxt_, &desc, 0, nullptr);
                if (st == SEC_E_OK) {
                    const uint8_t* extra_ptr = nullptr;
                    size_t extra_len = 0;
                    for (int i = 0; i < 4; ++i) {
                        if (bufs[i].BufferType == SECBUFFER_DATA && bufs[i].cbBuffer > 0) {
                            plain_in_buf_.append(static_cast<const char*>(bufs[i].pvBuffer), bufs[i].cbBuffer);
                        } else if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer > 0) {
                            extra_ptr = static_cast<const uint8_t*>(bufs[i].pvBuffer);
                            extra_len = bufs[i].cbBuffer;
                        }
                    }
                    if (extra_ptr && extra_len > 0) {
                        std::memmove(enc_in_buf_.data(), extra_ptr, extra_len);
                        enc_in_buf_.resize(extra_len);
                    } else {
                        enc_in_buf_.clear();
                    }
                    if (!plain_in_buf_.empty()) return true;
                    continue;
                }
                if (st != SEC_E_INCOMPLETE_MESSAGE) {
                    return false;
                }
            }

            int r = recv(sock_, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
            if (r <= 0) return false;
            enc_in_buf_.insert(enc_in_buf_.end(), tmp, tmp + r);
        }
    }

    SOCKET sock_ = INVALID_SOCKET;
    CredHandle cred_{};
    CtxtHandle ctxt_{};
    SecPkgContext_StreamSizes stream_sizes_{};
    bool has_cred_ = false;
    bool has_ctxt_ = false;
    bool tls_active_ = false;
    std::vector<uint8_t> enc_in_buf_;
    std::string plain_in_buf_;
};

bool SmtpReadReply(SchannelTlsSocket& s, int& out_code, std::string& out_last_line) {
    out_code = 0;
    out_last_line.clear();
    std::string line;
    for (int guard = 0; guard < 64; ++guard) {
        if (!s.RecvLine(line)) return false;
        out_last_line = line;
        if (line.size() >= 4 && std::isdigit(static_cast<unsigned char>(line[0])) &&
            std::isdigit(static_cast<unsigned char>(line[1])) &&
            std::isdigit(static_cast<unsigned char>(line[2]))) {
            out_code = std::stoi(line.substr(0, 3));
            if (line[3] == ' ') return true;
        }
    }
    return false;
}

EmailSendResult SendViaSmtpTls(const AuthServerConfig& cfg,
                               const std::string& to_email,
                               const std::string& display_name,
                               const std::string& six_digit_code) {
    EmailSendResult res{};
    SchannelTlsSocket sock;
    if (!sock.ConnectPlain(cfg.smtp_host, cfg.smtp_port, 10000)) {
        res.error = "Não foi possível conectar ao servidor SMTP (" + cfg.smtp_host + ":" + std::to_string(cfg.smtp_port) + ").";
        return res;
    }

    const bool implicit_tls = (cfg.smtp_port == 465);
    if (implicit_tls && !sock.UpgradeToTls(cfg.smtp_host)) {
        res.error = "Falha no handshake TLS com o servidor SMTP (porta 465).";
        return res;
    }

    int code = 0;
    std::string line;
    if (!SmtpReadReply(sock, code, line) || code != 220) {
        res.error = "Servidor SMTP não respondeu ao banner inicial.";
        return res;
    }

    auto cmd = [&](const std::string& c, int expected_code) -> bool {
        if (!sock.SendString(c + "\r\n")) return false;
        return SmtpReadReply(sock, code, line) && (code == expected_code);
    };

    if (!cmd("EHLO gabcord.local", 250)) {
        res.error = "SMTP EHLO rejeitado.";
        return res;
    }

    if (!implicit_tls) {
        if (!cmd("STARTTLS", 220)) {
            res.error = "Servidor SMTP não aceitou STARTTLS.";
            return res;
        }
        if (!sock.UpgradeToTls(cfg.smtp_host)) {
            res.error = "Falha no handshake STARTTLS (SChannel).";
            return res;
        }
        if (!cmd("EHLO gabcord.local", 250)) {
            res.error = "SMTP EHLO pós-TLS rejeitado.";
            return res;
        }
    }

    // AUTH LOGIN
    if (!cmd("AUTH LOGIN", 334)) {
        res.error = "Servidor SMTP rejeitou AUTH LOGIN.";
        return res;
    }
    std::string u64 = Base64StdEncode(reinterpret_cast<const uint8_t*>(cfg.smtp_username.data()), cfg.smtp_username.size());
    if (!cmd(u64, 334)) {
        res.error = "Usuário SMTP rejeitado.";
        return res;
    }
    std::string p64 = Base64StdEncode(reinterpret_cast<const uint8_t*>(cfg.smtp_password.data()), cfg.smtp_password.size());
    if (!cmd(p64, 235)) {
        res.error = "Falha de autenticação SMTP (verifique usuário e Senha de App).";
        return res;
    }

    std::string from_addr = cfg.smtp_from_email.empty() ? cfg.smtp_username : cfg.smtp_from_email;
    if (!cmd("MAIL FROM:<" + from_addr + ">", 250)) {
        res.error = "SMTP MAIL FROM rejeitado.";
        return res;
    }
    if (!cmd("RCPT TO:<" + to_email + ">", 250)) {
        res.error = "E-mail destinatário rejeitado pelo servidor SMTP.";
        return res;
    }
    if (!cmd("DATA", 354)) {
        res.error = "SMTP DATA rejeitado.";
        return res;
    }

    std::string from_name = cfg.smtp_from_name.empty() ? "GABCORD" : cfg.smtp_from_name;
    std::string subj_prefix = "Seu código de verificação GABCORD: ";
    std::ostringstream mime;
    mime << "From: " << from_name << " <" << from_addr << ">\r\n"
         << "To: <" << to_email << ">\r\n"
         << "Subject: =?UTF-8?B?"
         << Base64StdEncode(reinterpret_cast<const uint8_t*>(subj_prefix.data()), subj_prefix.size())
         << "?= " << six_digit_code << "\r\n"
         << "MIME-Version: 1.0\r\n"
         << "Content-Type: text/plain; charset=UTF-8\r\n"
         << "\r\n"
         << "Olá " << (display_name.empty() ? "jogador" : display_name) << ",\r\n\r\n"
         << "Seu código de verificação do GABCORD é:\r\n\r\n"
         << "    " << six_digit_code << "\r\n\r\n"
         << "Este código expira em 15 minutos. Se você não solicitou este cadastro, ignore este e-mail.\r\n"
         << ".\r\n";

    if (!sock.SendString(mime.str()) || !SmtpReadReply(sock, code, line) || code != 250) {
        res.error = "Servidor SMTP recusou o envio da mensagem.";
        return res;
    }

    sock.SendString("QUIT\r\n");
    res.ok = true;
    return res;
}

EmailSendResult SendViaResendHttps(const AuthServerConfig& cfg,
                                   const std::string& to_email,
                                   const std::string& display_name,
                                   const std::string& six_digit_code) {
    EmailSendResult res{};
    nlohmann::json payload{
        {"from", cfg.resend_from.empty() ? "GABCORD <onboarding@resend.dev>" : cfg.resend_from},
        {"to", nlohmann::json::array({to_email})},
        {"subject", "Código de verificação GABCORD: " + six_digit_code},
        {"text", "Olá " + (display_name.empty() ? "jogador" : display_name) +
                     ",\n\nSeu código de verificação do GABCORD é: " + six_digit_code +
                     "\n\nEste código expira em 15 minutos."}
    };

    std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " +
                           Utf8ToWideLocal(cfg.resend_api_key) + L"\r\n";
    HttpResponse hr = WinHttpRequestHttps(L"api.resend.com", L"/emails", L"POST", headers, payload.dump());
    if (!hr.ok) {
        res.error = hr.error;
        return res;
    }
    if (hr.status_code < 200 || hr.status_code >= 300) {
        res.error = "Resend retornou HTTP " + std::to_string(hr.status_code) + ".";
        return res;
    }
    res.ok = true;
    return res;
}

} // namespace

// ---------- AuthServerConfig ----------

bool AuthServerConfig::Load(const std::string& path) {
    const std::string resolved = path.empty() ? GetAuthConfigPath() : path;
    std::ifstream f(PathFromUtf8(resolved), std::ios::binary);
    if (!f.is_open()) return false;
    try {
        nlohmann::json j;
        f >> j;
        owner_email = NormalizeEmail(j.value("owner_email", owner_email));
        supabase_url = j.value("supabase_url", supabase_url);
        supabase_anon_key = j.value("supabase_anon_key", supabase_anon_key);
        auth_server_host = j.value("auth_server_host", auth_server_host);
        auth_server_port = j.value("auth_server_port", auth_server_port);
        smtp_host = j.value("smtp_host", smtp_host);
        smtp_port = j.value("smtp_port", smtp_port);
        smtp_username = j.value("smtp_username", smtp_username);
        smtp_password = j.value("smtp_password", smtp_password);
        smtp_from_email = j.value("smtp_from_email", smtp_from_email);
        smtp_from_name = j.value("smtp_from_name", smtp_from_name);
        resend_api_key = j.value("resend_api_key", resend_api_key);
        resend_from = j.value("resend_from", resend_from);
        google_client_id = j.value("google_client_id", google_client_id);
        google_client_secret = j.value("google_client_secret", google_client_secret);
        dev_local_outbox_path = j.value("dev_local_outbox_path", dev_local_outbox_path);
        return true;
    } catch (...) {
        return false;
    }
}

bool AuthServerConfig::Save(const std::string& path) const {
    try {
        nlohmann::json j{
            {"owner_email", NormalizeEmail(owner_email)},
            {"supabase_url", supabase_url},
            {"supabase_anon_key", supabase_anon_key},
            {"auth_server_host", auth_server_host},
            {"auth_server_port", auth_server_port},
            {"smtp_host", smtp_host},
            {"smtp_port", smtp_port},
            {"smtp_username", smtp_username},
            {"smtp_password", smtp_password},
            {"smtp_from_email", smtp_from_email},
            {"smtp_from_name", smtp_from_name},
            {"resend_api_key", resend_api_key},
            {"resend_from", resend_from},
            {"google_client_id", google_client_id},
            {"google_client_secret", google_client_secret},
            {"dev_local_outbox_path", dev_local_outbox_path}
        };
        const std::string resolved = path.empty() ? GetAuthConfigPath() : path;
        return WriteFileAtomicUtf8(resolved, j.dump(2));
    } catch (...) {
        return false;
    }
}

bool AuthServerConfig::IsAppOwnerEmail(const std::string& email) const {
    std::string norm = NormalizeEmail(email);
    if (norm.empty()) return false;
    std::string compiled = NormalizeEmail(kCompiledAppOwnerEmail);
    if (!compiled.empty() && norm == compiled) return true;
    // Só permite substituir owner_email em tempo de execução quando não há email de dono compilado travado (ex.: testes)
    if (compiled.empty()) {
        std::string cfg_owner = NormalizeEmail(owner_email);
        if (!cfg_owner.empty() && norm == cfg_owner) return true;
    }
    return false;
}

std::string AuthServerConfig::EffectiveSupabaseUrl() const {
    std::string u = !supabase_url.empty() ? supabase_url : std::string(kCompiledSupabaseUrl);
    while (!u.empty() && (u.back() == '/' || u.back() == ' ')) u.pop_back();
    return u;
}

std::string AuthServerConfig::EffectiveSupabaseAnonKey() const {
    return !supabase_anon_key.empty() ? supabase_anon_key : std::string(kCompiledSupabaseAnonKey);
}

bool AuthServerConfig::HasSupabaseConfigured() const {
    return !EffectiveSupabaseUrl().empty() && !EffectiveSupabaseAnonKey().empty();
}

bool AuthServerConfig::HasSmtpConfigured() const {
    return !smtp_host.empty() && smtp_port > 0 && !smtp_username.empty() && !smtp_password.empty();
}

bool AuthServerConfig::HasResendConfigured() const {
    return !resend_api_key.empty();
}

bool AuthServerConfig::HasEmailProvider() const {
    return HasResendConfigured() || HasSmtpConfigured() || !dev_local_outbox_path.empty();
}

bool AuthServerConfig::HasGoogleOAuth() const {
    return !google_client_id.empty();
}

// ---------- Criptografia CNG ----------

bool CryptoRandomBytes(uint8_t* dst, size_t len) {
    if (!dst || len == 0) return false;
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, dst, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

std::string BytesToHex(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0xF]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

bool HexToBytes(const std::string& hex, std::vector<uint8_t>& out) {
    out.clear();
    if (hex.size() % 2 != 0) return false;
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = val(hex[i]);
        int lo = val(hex[i + 1]);
        if (hi < 0 || lo < 0) { out.clear(); return false; }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

std::string GenerateRandomHexToken(size_t num_bytes) {
    std::vector<uint8_t> buf(std::max<size_t>(num_bytes, 16));
    if (!CryptoRandomBytes(buf.data(), buf.size())) return {};
    return BytesToHex(buf.data(), buf.size());
}

std::string GenerateSixDigitCode() {
    uint32_t v = 0;
    // Amostragem por rejeição para [0, 999999] sem viés
    const uint32_t limit = (UINT32_MAX / 1000000u) * 1000000u;
    do {
        if (!CryptoRandomBytes(reinterpret_cast<uint8_t*>(&v), sizeof(v))) {
            v = 0;
            break;
        }
    } while (v >= limit);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%06u", v % 1000000u);
    return buf;
}

bool Sha256Bytes(const uint8_t* data, size_t len, uint8_t out32[32]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return false;
    }
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
        if (len == 0 || BCRYPT_SUCCESS(BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0))) {
            ok = BCRYPT_SUCCESS(BCryptFinishHash(hash, out32, 32, 0));
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

std::string Sha256Hex(const uint8_t* data, size_t len) {
    uint8_t digest[32]{};
    if (!Sha256Bytes(data, len, digest)) return {};
    return BytesToHex(digest, sizeof(digest));
}

std::string Sha256Hex(const std::string& s) {
    return Sha256Hex(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

StreamingSha256::StreamingSha256() = default;

StreamingSha256::~StreamingSha256() {
    Reset();
}

void StreamingSha256::Reset() {
    if (hash_) {
        BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(hash_));
        hash_ = nullptr;
    }
    if (alg_) {
        BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(alg_), 0);
        alg_ = nullptr;
    }
    obj_buf_.clear();
}

bool StreamingSha256::Init() {
    Reset();
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return false;
    }
    alg_ = alg;

    DWORD obj_len = 0;
    DWORD cb_data = 0;
    if (!BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH,
                                          reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb_data, 0)) ||
        obj_len == 0) {
        Reset();
        return false;
    }
    obj_buf_.resize(obj_len);
    BCRYPT_HASH_HANDLE h = nullptr;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, obj_buf_.data(), obj_len, nullptr, 0, 0))) {
        Reset();
        return false;
    }
    hash_ = h;
    return true;
}

bool StreamingSha256::Update(const uint8_t* data, size_t len) {
    if (!hash_) return false;
    if (len == 0) return true;
    if (!data) return false;
    return BCRYPT_SUCCESS(BCryptHashData(static_cast<BCRYPT_HASH_HANDLE>(hash_),
                                         const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0));
}

bool StreamingSha256::FinalHex(std::string& out_hex) {
    out_hex.clear();
    if (!hash_) return false;
    uint8_t digest[32]{};
    bool ok = BCRYPT_SUCCESS(BCryptFinishHash(static_cast<BCRYPT_HASH_HANDLE>(hash_), digest, sizeof(digest), 0));
    Reset();
    if (!ok) return false;
    out_hex = BytesToHex(digest, sizeof(digest));
    return true;
}

std::string Base64UrlNoPad(const uint8_t* data, size_t len) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        if (i + 1 < len) out.push_back(kTbl[(v >> 6) & 0x3F]);
        if (i + 2 < len) out.push_back(kTbl[v & 0x3F]);
    }
    return out;
}

std::string Base64StdEncode(const uint8_t* data, size_t len) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

bool ConstantTimeEquals(const uint8_t* a, const uint8_t* b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

bool HashPasswordPbkdf2(const std::string& password, std::string& out_stored_hash) {
    out_stored_hash.clear();
    if (password.size() < 6) return false;

    uint8_t salt[16]{};
    if (!CryptoRandomBytes(salt, sizeof(salt))) return false;

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        return false;
    }

    uint8_t dk[32]{};
    NTSTATUS st = BCryptDeriveKeyPBKDF2(alg,
                                        reinterpret_cast<PUCHAR>(const_cast<char*>(password.data())),
                                        static_cast<ULONG>(password.size()),
                                        salt, sizeof(salt),
                                        kPbkdf2Iterations, dk, sizeof(dk), 0);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!BCRYPT_SUCCESS(st)) return false;

    out_stored_hash = "pbkdf2_sha256$" + std::to_string(kPbkdf2Iterations) + "$" +
                      BytesToHex(salt, sizeof(salt)) + "$" + BytesToHex(dk, sizeof(dk));
    return true;
}

bool VerifyPasswordPbkdf2(const std::string& password, const std::string& stored_hash) {
    // Interpreta "pbkdf2_sha256$<iters>$<salt_hex>$<dk_hex>"
    size_t p1 = stored_hash.find('$');
    if (p1 == std::string::npos) return false;
    size_t p2 = stored_hash.find('$', p1 + 1);
    if (p2 == std::string::npos) return false;
    size_t p3 = stored_hash.find('$', p2 + 1);
    if (p3 == std::string::npos) return false;

    if (stored_hash.substr(0, p1) != "pbkdf2_sha256") return false;
    uint64_t iters = 0;
    try {
        iters = std::stoull(stored_hash.substr(p1 + 1, p2 - p1 - 1));
    } catch (...) {
        return false;
    }
    if (iters < 10000 || iters > 2000000) return false;

    std::vector<uint8_t> salt, expected_dk;
    if (!HexToBytes(stored_hash.substr(p2 + 1, p3 - p2 - 1), salt) || salt.size() < 8) return false;
    if (!HexToBytes(stored_hash.substr(p3 + 1), expected_dk) || expected_dk.size() != 32) return false;

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        return false;
    }
    uint8_t actual_dk[32]{};
    NTSTATUS st = BCryptDeriveKeyPBKDF2(alg,
                                        reinterpret_cast<PUCHAR>(const_cast<char*>(password.data())),
                                        static_cast<ULONG>(password.size()),
                                        salt.data(), static_cast<ULONG>(salt.size()),
                                        iters, actual_dk, sizeof(actual_dk), 0);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!BCRYPT_SUCCESS(st)) return false;

    return ConstantTimeEquals(actual_dk, expected_dk.data(), 32);
}

// ---------- Normalização ----------

std::string NormalizeEmail(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c > 0x20 && c < 0x7F) {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return out;
}

bool IsValidEmailFormat(const std::string& email) {
    if (email.size() < 5 || email.size() > 120) return false;
    size_t at = email.find('@');
    if (at == std::string::npos || at == 0 || at + 3 >= email.size()) return false;
    if (email.find('@', at + 1) != std::string::npos) return false;
    size_t dot = email.find('.', at + 1);
    if (dot == std::string::npos || dot <= at + 1 || dot + 2 > email.size()) return false;
    return true;
}

std::string NormalizeHandle(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c == '@' && out.empty()) continue;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        }
        if (out.size() >= 24) break;
    }
    return out;
}

bool IsValidHandleFormat(const std::string& h) {
    if (h.size() < 3 || h.size() > 24) return false;
    for (unsigned char c : h) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')) {
            return false;
        }
    }
    return true;
}

// ---------- Envio de email de verdade ----------

EmailSendResult SendVerificationEmail(const AuthServerConfig& cfg,
                                      const std::string& to_email,
                                      const std::string& display_name,
                                      const std::string& six_digit_code) {
    if (cfg.HasResendConfigured()) {
        return SendViaResendHttps(cfg, to_email, display_name, six_digit_code);
    }
    if (cfg.HasSmtpConfigured()) {
        return SendViaSmtpTls(cfg, to_email, display_name, six_digit_code);
    }
    if (!cfg.dev_local_outbox_path.empty()) {
        try {
            nlohmann::json rec{
                {"to_email", to_email},
                {"display_name", display_name},
                {"code", six_digit_code}
            };
            std::ofstream f(cfg.dev_local_outbox_path, std::ios::binary | std::ios::trunc);
            if (!f.is_open()) {
                return {false, "Falha ao gravar arquivo de outbox local."};
            }
            f << rec.dump(2);
            return {true, ""};
        } catch (...) {
            return {false, "Exceção ao gravar outbox local."};
        }
    }
    return {false, "Provedor de e-mail não configurado (configure SMTP Gmail ou API Resend em Configurar E-mail/Google)."};
}

// ---------- Google OAuth 2.0 PKCE e verificação do token no servidor ----------

GoogleOAuthResult VerifyGoogleAccessToken(const std::string& access_token) {
    GoogleOAuthResult res{};
    if (access_token.size() < 16 || access_token.size() > 4096) {
        res.error = "Token Google inválido.";
        return res;
    }

    std::wstring hdr = L"Authorization: Bearer " + Utf8ToWideLocal(access_token) + L"\r\n";
    HttpResponse hr = WinHttpRequestHttps(L"openidconnect.googleapis.com", L"/v1/userinfo", L"GET", hdr, "");
    if (!hr.ok || hr.status_code != 200) {
        res.error = "Falha ao validar token Google (HTTP " + std::to_string(hr.status_code) + ").";
        return res;
    }

    try {
        auto j = nlohmann::json::parse(hr.body);
        res.google_sub = j.value("sub", std::string{});
        res.email = NormalizeEmail(j.value("email", std::string{}));
        res.email_verified = j.value("email_verified", false);
        res.display_name = j.value("name", std::string{});
        res.access_token = access_token;
        if (res.google_sub.empty() || !IsValidEmailFormat(res.email) || !res.email_verified) {
            res.error = "Conta Google sem e-mail verificado.";
            return res;
        }
        res.ok = true;
        return res;
    } catch (...) {
        res.error = "Resposta inválida do Google.";
        return res;
    }
}

GoogleOAuthResult RunGoogleOAuthDesktopFlow(const AuthServerConfig& cfg,
                                            std::atomic<bool>& cancel_flag,
                                            int timeout_seconds) {
    GoogleOAuthResult res{};
    if (!cfg.HasGoogleOAuth()) {
        res.error = "Google OAuth não configurado (informe o Client ID Desktop do Google Cloud em Configurar E-mail/Google).";
        return res;
    }

    // 1. Abre um listener HTTP efêmero de loopback em 127.0.0.1
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        res.error = "Falha ao abrir porta local para retorno do Google.";
        return res;
    }
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    if (bind(listener, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0 ||
        listen(listener, 2) != 0) {
        closesocket(listener);
        res.error = "Falha ao escutar callback OAuth local.";
        return res;
    }
    int slen = sizeof(sin);
    getsockname(listener, reinterpret_cast<sockaddr*>(&sin), &slen);
    uint16_t port = ntohs(sin.sin_port);

    // 2. Gera o verifier/challenge PKCE + state anti-CSRF
    uint8_t vraw[32]{};
    if (!CryptoRandomBytes(vraw, sizeof(vraw))) {
        closesocket(listener);
        res.error = "Falha no gerador criptográfico CNG.";
        return res;
    }
    std::string code_verifier = Base64UrlNoPad(vraw, sizeof(vraw));
    uint8_t csha[32]{};
    Sha256Bytes(reinterpret_cast<const uint8_t*>(code_verifier.data()), code_verifier.size(), csha);
    std::string code_challenge = Base64UrlNoPad(csha, sizeof(csha));
    std::string state = GenerateRandomHexToken(16);
    std::string redirect_uri = "http://127.0.0.1:" + std::to_string(port) + "/oauth/callback";

    std::string auth_url =
        "https://accounts.google.com/o/oauth2/v2/auth?"
        "client_id=" + UrlEncode(cfg.google_client_id) +
        "&redirect_uri=" + UrlEncode(redirect_uri) +
        "&response_type=code"
        "&scope=" + UrlEncode("openid email profile") +
        "&state=" + UrlEncode(state) +
        "&code_challenge=" + UrlEncode(code_challenge) +
        "&code_challenge_method=S256"
        "&prompt=select_account";

    // 3. Abre o navegador padrão de verdade do usuário
    std::wstring wurl = Utf8ToWideLocal(auth_url);
    ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);

    // 4. Espera o redirect do OAuth (cancelável)
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(15, timeout_seconds));
    std::string auth_code;
    std::string cb_error;

    while (!cancel_flag.load() && std::chrono::steady_clock::now() < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listener, &rfds);
        timeval tv{0, 200000}; // consulta a cada 200ms
        int r = select(0, &rfds, nullptr, nullptr, &tv);
        if (r <= 0) continue;

        SOCKET cli = accept(listener, nullptr, nullptr);
        if (cli == INVALID_SOCKET) continue;

        DWORD rto = 3000;
        setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
        char req[4096]{};
        int n = recv(cli, req, sizeof(req) - 1, 0);
        if (n > 0) {
            std::string req_s(req, static_cast<size_t>(n));
            auto line_end = req_s.find("\r\n");
            std::string first = (line_end != std::string::npos) ? req_s.substr(0, line_end) : req_s;
            // Interpreta "GET /oauth/callback?code=...&state=... HTTP/1.1"
            auto qpos = first.find('?');
            auto sp2 = first.rfind(' ');
            std::string rx_state;
            if (qpos != std::string::npos && sp2 != std::string::npos && sp2 > qpos) {
                std::string qs = first.substr(qpos + 1, sp2 - qpos - 1);
                size_t p = 0;
                while (p < qs.size()) {
                    size_t amp = qs.find('&', p);
                    std::string kv = (amp == std::string::npos) ? qs.substr(p) : qs.substr(p, amp - p);
                    size_t eq = kv.find('=');
                    if (eq != std::string::npos) {
                        std::string k = UrlDecode(kv.substr(0, eq));
                        std::string v = UrlDecode(kv.substr(eq + 1));
                        if (k == "code") auth_code = v;
                        else if (k == "state") rx_state = v;
                        else if (k == "error") cb_error = v;
                    }
                    if (amp == std::string::npos) break;
                    p = amp + 1;
                }
            }

            bool ok_cb = (!auth_code.empty() && rx_state == state && cb_error.empty());
            std::string html = ok_cb
                ? "<!doctype html><html><head><meta charset='utf-8'><title>GABCORD</title></head>"
                  "<body style='background:#121214;color:#F2F3F5;font-family:Segoe UI,sans-serif;display:flex;"
                  "align-items:center;justify-content:center;height:100vh;margin:0'>"
                  "<div style='background:#1E1F24;padding:32px 40px;border-radius:14px;text-align:center;"
                  "border:1px solid #2E3038'><h2 style='margin:0 0 8px'>Login concluído!</h2>"
                  "<p style='color:#949BA4;margin:0'>Você já pode fechar esta aba e voltar para o GABCORD.</p></div></body></html>"
                : "<!doctype html><html><head><meta charset='utf-8'><title>GABCORD</title></head>"
                  "<body style='background:#121214;color:#F2F3F5;font-family:Segoe UI,sans-serif;display:flex;"
                  "align-items:center;justify-content:center;height:100vh;margin:0'>"
                  "<div style='background:#1E1F24;padding:32px 40px;border-radius:14px;text-align:center'>"
                  "<h2>Login cancelado</h2><p style='color:#949BA4'>Volte ao GABCORD para tentar novamente.</p></div></body></html>";

            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
                               std::to_string(html.size()) + "\r\nConnection: close\r\n\r\n" + html;
            send(cli, resp.data(), static_cast<int>(resp.size()), 0);
            closesocket(cli);

            if (!ok_cb) {
                closesocket(listener);
                res.error = cb_error.empty() ? "Estado OAuth inválido." : ("Google OAuth recusado: " + cb_error);
                return res;
            }
            break;
        }
        closesocket(cli);
    }
    closesocket(listener);

    if (cancel_flag.load()) {
        res.error = "Login Google cancelado.";
        return res;
    }
    if (auth_code.empty()) {
        res.error = "Tempo esgotado aguardando login no navegador.";
        return res;
    }

    // 5. Troca o código de autorização + verifier PKCE por um access token via WinHTTP
    std::string form =
        "client_id=" + UrlEncode(cfg.google_client_id) +
        "&code=" + UrlEncode(auth_code) +
        "&code_verifier=" + UrlEncode(code_verifier) +
        "&grant_type=authorization_code"
        "&redirect_uri=" + UrlEncode(redirect_uri);
    if (!cfg.google_client_secret.empty()) {
        form += "&client_secret=" + UrlEncode(cfg.google_client_secret);
    }

    HttpResponse tok_hr = WinHttpRequestHttps(L"oauth2.googleapis.com", L"/token", L"POST",
                                              L"Content-Type: application/x-www-form-urlencoded\r\n", form);
    if (!tok_hr.ok || tok_hr.status_code != 200) {
        res.error = "Falha ao trocar código OAuth com o Google (HTTP " + std::to_string(tok_hr.status_code) + ").";
        return res;
    }

    std::string access_token;
    try {
        auto tj = nlohmann::json::parse(tok_hr.body);
        access_token = tj.value("access_token", std::string{});
    } catch (...) {
    }
    if (access_token.empty()) {
        res.error = "Google não retornou access_token.";
        return res;
    }

    return VerifyGoogleAccessToken(access_token);
}

} // namespace velox
