#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace velox {

// Permanent compiled App Owner email (lowercase).
// ONLY this verified account receives server-side App Owner immunity & full admin powers.
inline constexpr const char* kCompiledAppOwnerEmail = "dono@exemplo.com";

// Public Supabase Cloud Auth & Friends configuration (safe to embed in client; RLS protects all data).
// Set once by the app owner so end users have zero configuration (1-click Google + real email verification).
// Provenance: Supabase project GABCORD (ref: fhfmgifmhmheullmouhw, region: sa-east-1, verified live 2026-12-01).
inline constexpr const char* kCompiledSupabaseUrl     = "https://fhfmgifmhmheullmouhw.supabase.co";
inline constexpr const char* kCompiledSupabaseAnonKey = "sb_publishable_5hMZk1o6fL9uRom7G5LDvQ_VoAIAZb1";

// Dedicated 24/7 Oracle Cloud Brazil Southeast (Vinhedo) GABCORD Squad server
inline constexpr bool        kSingleOfficialServerMode    = true;
inline constexpr const char* kCompiledDedicatedServerName = "GABCORD Squad";
inline constexpr const char* kCompiledDedicatedServerHost = "144.33.12.173";
inline constexpr uint16_t    kCompiledDedicatedServerPort = 47890;
inline constexpr const char* kCompiledDedicatedInviteCode = "GAB-A3MTLX";
inline constexpr const char* kCompiledDedicatedInviteLink =
    "gabcord://join/eyJjIjoiR0FCLUEzTVRMWCIsIm4iOiJHQUJDT1JEIFNxdWFkIiwicCI6NDc4OTAsInY0IjoiMTQ0LjMzLjEyLjE3MyJ9";

struct AuthServerConfig {
    // Canonical lowercase email of the App Owner (Dono do GABCORD).
    // ONLY this verified account receives server-side App Owner immunity & full admin powers.
    std::string owner_email;

    // Supabase Cloud Project URL & Public Publishable/Anon Key (overrides compiled defaults if non-empty)
    std::string supabase_url;
    std::string supabase_anon_key;

    // Optional central GABCORD server host/port (only used when self-hosting without Supabase)
    std::string auth_server_host;
    uint16_t auth_server_port = 47890;

    // Outgoing Verification Email Provider Option A: SMTP over TLS/STARTTLS (e.g., smtp.gmail.com:587 + App Password)
    std::string smtp_host;
    uint16_t smtp_port = 587;
    std::string smtp_username;
    std::string smtp_password;
    std::string smtp_from_email;
    std::string smtp_from_name = "GABCORD";

    // Outgoing Verification Email Provider Option B: Resend HTTPS API (https://api.resend.com/emails)
    std::string resend_api_key;
    std::string resend_from = "GABCORD <onboarding@resend.dev>";

    // Google OAuth 2.0 Desktop App credentials (RFC 8252 loopback PKCE flow)
    std::string google_client_id;
    std::string google_client_secret;

    // Explicit test/local outbox file path (empty by default in production; used by automated tests)
    std::string dev_local_outbox_path;

    bool Load(const std::string& path = "");
    bool Save(const std::string& path = "") const;

    bool IsAppOwnerEmail(const std::string& email) const;
    std::string EffectiveSupabaseUrl() const;
    std::string EffectiveSupabaseAnonKey() const;
    bool HasSupabaseConfigured() const;
    bool HasSmtpConfigured() const;
    bool HasResendConfigured() const;
    bool HasEmailProvider() const;
    bool HasGoogleOAuth() const;
};

struct EmailSendResult {
    bool ok = false;
    std::string error;
};

struct GoogleOAuthResult {
    bool ok = false;
    std::string error;
    std::string google_sub;
    std::string email;
    bool email_verified = false;
    std::string display_name;
    std::string access_token;
};

// --- Native Windows CNG Cryptography (bcrypt.dll, zero external deps) ---
bool CryptoRandomBytes(uint8_t* dst, size_t len);
std::string BytesToHex(const uint8_t* data, size_t len);
bool HexToBytes(const std::string& hex, std::vector<uint8_t>& out);
std::string GenerateRandomHexToken(size_t num_bytes = 32);
std::string GenerateSixDigitCode();

bool Sha256Bytes(const uint8_t* data, size_t len, uint8_t out32[32]);
std::string Sha256Hex(const uint8_t* data, size_t len);
std::string Sha256Hex(const std::string& s);

// Incremental O(1)-RAM SHA-256 hasher via Windows CNG (bcrypt.dll) for multi-GB file streaming
class StreamingSha256 {
public:
    StreamingSha256();
    ~StreamingSha256();
    StreamingSha256(const StreamingSha256&) = delete;
    StreamingSha256& operator=(const StreamingSha256&) = delete;

    bool Init();
    bool Update(const uint8_t* data, size_t len);
    bool FinalHex(std::string& out_hex);
    void Reset();

private:
    void* alg_ = nullptr;
    void* hash_ = nullptr;
    std::vector<uint8_t> obj_buf_;
};
std::string Base64UrlNoPad(const uint8_t* data, size_t len);
std::string Base64StdEncode(const uint8_t* data, size_t len);

// PBKDF2-HMAC-SHA256 (100,000 iterations + 16-byte CSPRNG salt), constant-time verification
bool HashPasswordPbkdf2(const std::string& password, std::string& out_stored_hash);
bool VerifyPasswordPbkdf2(const std::string& password, const std::string& stored_hash);
bool ConstantTimeEquals(const uint8_t* a, const uint8_t* b, size_t len);

// Normalization & strict validation
std::string NormalizeEmail(const std::string& raw);
bool IsValidEmailFormat(const std::string& normalized_email);
std::string NormalizeHandle(const std::string& raw);
bool IsValidHandleFormat(const std::string& normalized_handle);

// Real outgoing verification email delivery (Resend HTTPS API or SChannel TLS SMTP)
EmailSendResult SendVerificationEmail(const AuthServerConfig& cfg,
                                      const std::string& to_email,
                                      const std::string& display_name,
                                      const std::string& six_digit_code);

// Real Google OAuth 2.0 Desktop PKCE flow (launches system browser + ephemeral 127.0.0.1 callback + WinHTTP token exchange)
GoogleOAuthResult RunGoogleOAuthDesktopFlow(const AuthServerConfig& cfg,
                                            std::atomic<bool>& cancel_flag,
                                            int timeout_seconds = 180);

// Server-side independent verification of a Google OAuth access token via https://openidconnect.googleapis.com/v1/userinfo
GoogleOAuthResult VerifyGoogleAccessToken(const std::string& access_token);

} // namespace velox
