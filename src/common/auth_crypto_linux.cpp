#include "common/auth_crypto.hpp"
#include "common/app_paths.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace velox {

namespace {

constexpr uint32_t kPbkdf2Iterations = 100000u;

size_t CurlWriteToStr(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    const size_t n = size * nmemb;
    if (out && out->size() + n <= 2u * 1024u * 1024u) {
        out->append(ptr, n);
    }
    return n;
}

} // namespace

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

bool CryptoRandomBytes(uint8_t* dst, size_t len) {
    if (!dst || len == 0) return false;
    if (RAND_bytes(dst, static_cast<int>(len)) == 1) return true;
    std::ifstream ur("/dev/urandom", std::ios::binary);
    return ur.is_open() && static_cast<bool>(ur.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(len)));
}

std::string BytesToHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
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
    if ((hex.size() % 2) != 0) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nib(hex[i]);
        int lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

std::string GenerateRandomHexToken(size_t num_bytes) {
    std::vector<uint8_t> buf(std::max<size_t>(1, num_bytes));
    if (!CryptoRandomBytes(buf.data(), buf.size())) return {};
    return BytesToHex(buf.data(), buf.size());
}

std::string GenerateSixDigitCode() {
    uint32_t v = 0;
    if (!CryptoRandomBytes(reinterpret_cast<uint8_t*>(&v), sizeof(v))) return {};
    char buf[8]{};
    std::snprintf(buf, sizeof(buf), "%06u", v % 1000000u);
    return buf;
}

bool Sha256Bytes(const uint8_t* data, size_t len, uint8_t out32[32]) {
    if (!out32 || (len > 0 && !data)) return false;
    unsigned int out_len = 0;
    return EVP_Digest(data, len, out32, &out_len, EVP_sha256(), nullptr) == 1 && out_len == 32;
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
        EVP_MD_CTX_free(static_cast<EVP_MD_CTX*>(hash_));
        hash_ = nullptr;
    }
    alg_ = nullptr;
    obj_buf_.clear();
}

bool StreamingSha256::Init() {
    Reset();
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        return false;
    }
    hash_ = ctx;
    return true;
}

bool StreamingSha256::Update(const uint8_t* data, size_t len) {
    if (!hash_) return false;
    if (len == 0) return true;
    if (!data) return false;
    return EVP_DigestUpdate(static_cast<EVP_MD_CTX*>(hash_), data, len) == 1;
}

bool StreamingSha256::FinalHex(std::string& out_hex) {
    out_hex.clear();
    if (!hash_) return false;
    uint8_t digest[32]{};
    unsigned int dlen = 0;
    bool ok = (EVP_DigestFinal_ex(static_cast<EVP_MD_CTX*>(hash_), digest, &dlen) == 1 && dlen == 32);
    Reset();
    if (!ok) return false;
    out_hex = BytesToHex(digest, sizeof(digest));
    return true;
}

std::string Base64UrlNoPad(const uint8_t* data, size_t len) {
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3Fu]);
        out.push_back(kTbl[(v >> 12) & 0x3Fu]);
        if (i + 1 < len) out.push_back(kTbl[(v >> 6) & 0x3Fu]);
        if (i + 2 < len) out.push_back(kTbl[v & 0x3Fu]);
    }
    return out;
}

std::string Base64StdEncode(const uint8_t* data, size_t len) {
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3Fu]);
        out.push_back(kTbl[(v >> 12) & 0x3Fu]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3Fu] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3Fu] : '=');
    }
    return out;
}

bool ConstantTimeEquals(const uint8_t* a, const uint8_t* b, size_t len) {
    if (!a || !b) return false;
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
    uint8_t dk[32]{};
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                          salt, sizeof(salt), static_cast<int>(kPbkdf2Iterations),
                          EVP_sha256(), sizeof(dk), dk) != 1) {
        return false;
    }
    out_stored_hash = "pbkdf2_sha256$" + std::to_string(kPbkdf2Iterations) + "$" +
                      BytesToHex(salt, sizeof(salt)) + "$" + BytesToHex(dk, sizeof(dk));
    return true;
}

bool VerifyPasswordPbkdf2(const std::string& password, const std::string& stored_hash) {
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
    uint8_t actual_dk[32]{};
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                          salt.data(), static_cast<int>(salt.size()), static_cast<int>(iters),
                          EVP_sha256(), sizeof(actual_dk), actual_dk) != 1) {
        return false;
    }
    return ConstantTimeEquals(actual_dk, expected_dk.data(), 32);
}

std::string NormalizeEmail(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c > 0x20 && c < 0x7F) out.push_back(static_cast<char>(std::tolower(c)));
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

EmailSendResult SendVerificationEmail(const AuthServerConfig& cfg,
                                      const std::string& to_email,
                                      const std::string& display_name,
                                      const std::string& six_digit_code) {
    if (!cfg.dev_local_outbox_path.empty()) {
        nlohmann::json entry{
            {"to", to_email},
            {"display_name", display_name},
            {"code", six_digit_code}
        };
        if (WriteFileAtomicUtf8(cfg.dev_local_outbox_path, entry.dump(2))) {
            return {true, ""};
        }
    }
    return {false, "Use login via Supabase Cloud no cliente GABCORD."};
}

GoogleOAuthResult RunGoogleOAuthDesktopFlow(const AuthServerConfig&, std::atomic<bool>&, int) {
    GoogleOAuthResult r{};
    r.error = "Fluxo OAuth desktop indisponivel no servidor headless Linux.";
    return r;
}

GoogleOAuthResult VerifyGoogleAccessToken(const std::string& access_token) {
    GoogleOAuthResult res{};
    if (access_token.size() < 16) {
        res.error = "Token Google invalido.";
        return res;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        res.error = "libcurl indisponivel.";
        return res;
    }
    std::string body;
    curl_slist* hdrs = curl_slist_append(nullptr, ("Authorization: Bearer " + access_token).c_str());
    curl_easy_setopt(curl, CURLOPT_URL, "https://openidconnect.googleapis.com/v1/userinfo");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteToStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || status != 200) {
        res.error = "Falha ao validar token Google.";
        return res;
    }
    try {
        auto j = nlohmann::json::parse(body);
        res.google_sub = j.value("sub", std::string{});
        res.email = NormalizeEmail(j.value("email", std::string{}));
        res.email_verified = j.value("email_verified", false);
        res.display_name = j.value("name", std::string{});
        res.access_token = access_token;
        res.ok = !res.google_sub.empty() && !res.email.empty();
    } catch (...) {
        res.error = "Resposta Google invalida.";
    }
    return res;
}

} // namespace velox
