#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace velox {

// O dono do app NÃO fica mais no código: no Supabase ele vem do campo is_app_owner do perfil
// (calculado no banco a partir de uma tabela privada); em contas locais vem de owner_email na config do servidor.

// Configuração pública de autenticação e amigos na nuvem do Supabase (segura para embutir no cliente; o RLS protege todos os dados).
// Definida uma vez pelo dono do app para os usuários finais não precisarem configurar nada (Google em 1 clique + verificação de email de verdade).
// Origem: projeto Supabase GABCORD (ref: fhfmgifmhmheullmouhw, região: sa-east-1, verificado em produção em 2026-12-01).
inline constexpr const char* kCompiledSupabaseUrl     = "https://fhfmgifmhmheullmouhw.supabase.co";
inline constexpr const char* kCompiledSupabaseAnonKey = "sb_publishable_5hMZk1o6fL9uRom7G5LDvQ_VoAIAZb1";

// Servidor dedicado 24/7 do GABCORD Squad na Oracle Cloud Brazil Southeast (Vinhedo)
inline constexpr bool        kSingleOfficialServerMode    = true;
inline constexpr const char* kCompiledDedicatedServerName = "GABCORD Squad";
inline constexpr const char* kCompiledDedicatedServerHost = "144.33.12.173";
// SHA-256 da chave pública TLS do servidor oficial: o cliente recusa qualquer outro servidor se passando por ele.
inline constexpr const char* kOfficialServerTlsPin = "cedb7a8bb335abac4704ec46e43bb768e146c0d4930b20c0f380ec3c47afddad";
inline constexpr uint16_t    kCompiledDedicatedServerPort = 47890;
inline constexpr const char* kCompiledDedicatedInviteCode = "GAB-A3MTLX";
inline constexpr const char* kCompiledDedicatedInviteLink =
    "gabcord://join/eyJjIjoiR0FCLUEzTVRMWCIsIm4iOiJHQUJDT1JEIFNxdWFkIiwicCI6NDc4OTAsInY0IjoiMTQ0LjMzLjEyLjE3MyJ9";

struct AuthServerConfig {
    // Email canônico em minúsculas do dono do app (Dono do GABCORD).
    // SÓ esta conta verificada recebe no servidor a imunidade de dono do app e todos os poderes de admin.
    std::string owner_email;

    // URL do projeto na nuvem do Supabase e chave pública Publishable/Anon (substitui os padrões compilados se não estiver vazia)
    std::string supabase_url;
    std::string supabase_anon_key;

    // Host/porta opcional de um servidor GABCORD central (só usado ao hospedar por conta própria sem Supabase)
    std::string auth_server_host;
    uint16_t auth_server_port = 47890;

    // Opção A de provedor de email de verificação: SMTP sobre TLS/STARTTLS (ex.: smtp.gmail.com:587 + senha de app)
    std::string smtp_host;
    uint16_t smtp_port = 587;
    std::string smtp_username;
    std::string smtp_password;
    std::string smtp_from_email;
    std::string smtp_from_name = "GABCORD";

    // Opção B de provedor de email de verificação: API HTTPS do Resend (https://api.resend.com/emails)
    std::string resend_api_key;
    std::string resend_from = "GABCORD <onboarding@resend.dev>";

    // Credenciais de app desktop do Google OAuth 2.0 (fluxo PKCE com loopback da RFC 8252)
    std::string google_client_id;
    std::string google_client_secret;

    // Caminho explícito do arquivo de caixa de saída de teste/local (vazio por padrão em produção; usado pelos testes automatizados)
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

// --- Criptografia CNG nativa do Windows (bcrypt.dll, sem dependências externas) ---
bool CryptoRandomBytes(uint8_t* dst, size_t len);
std::string BytesToHex(const uint8_t* data, size_t len);
bool HexToBytes(const std::string& hex, std::vector<uint8_t>& out);
std::string GenerateRandomHexToken(size_t num_bytes = 32);
std::string GenerateSixDigitCode();

bool Sha256Bytes(const uint8_t* data, size_t len, uint8_t out32[32]);
std::string Sha256Hex(const uint8_t* data, size_t len);
std::string Sha256Hex(const std::string& s);

// Hasher SHA-256 incremental com RAM O(1) via CNG do Windows (bcrypt.dll), para streaming de arquivos de vários GB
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

// PBKDF2-HMAC-SHA256 (100.000 iterações + salt de 16 bytes de CSPRNG), verificação em tempo constante
bool HashPasswordPbkdf2(const std::string& password, std::string& out_stored_hash);
bool VerifyPasswordPbkdf2(const std::string& password, const std::string& stored_hash);
bool ConstantTimeEquals(const uint8_t* a, const uint8_t* b, size_t len);

// Normalização e validação estrita
std::string NormalizeEmail(const std::string& raw);
bool IsValidEmailFormat(const std::string& normalized_email);
std::string NormalizeHandle(const std::string& raw);
bool IsValidHandleFormat(const std::string& normalized_handle);

// Envio real do email de verificação (API HTTPS do Resend ou SMTP com TLS via SChannel)
EmailSendResult SendVerificationEmail(const AuthServerConfig& cfg,
                                      const std::string& to_email,
                                      const std::string& display_name,
                                      const std::string& six_digit_code);

// Fluxo PKCE real de app desktop do Google OAuth 2.0 (abre o navegador do sistema + callback efêmero em 127.0.0.1 + troca do token via WinHTTP)
GoogleOAuthResult RunGoogleOAuthDesktopFlow(const AuthServerConfig& cfg,
                                            std::atomic<bool>& cancel_flag,
                                            int timeout_seconds = 180);

// Verificação independente, no servidor, de um access token do Google OAuth via https://openidconnect.googleapis.com/v1/userinfo
GoogleOAuthResult VerifyGoogleAccessToken(const std::string& access_token);

} // namespace velox
