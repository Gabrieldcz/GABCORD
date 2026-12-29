#pragma once

#include "common/auth_crypto.hpp"
#include "common/types.hpp"

#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace velox {

constexpr uint16_t kSupabaseOAuthPreferredPort = 47891;

struct SupabaseAuthResult {
    bool ok = false;
    bool needs_verification = false;
    int http_status = 0;
    int expires_in = 3600;
    std::string error;
    std::string message;
    std::string access_token;
    std::string refresh_token;
    std::string user_uuid;
    std::string email;
    bool email_verified = false;
    std::string handle;
    std::string display_name;
    uint32_t accent_color = 0x5865F2;
    uint32_t banner_color = 0x5865F2;
    std::string custom_status;
    std::string bio;
    bool is_app_owner = false;
    bool has_google = false;
    bool profile_loaded = false; // nome, cores, status e bio vieram da nuvem (false = são os valores de fábrica)
};

struct SupabaseFriendsResult {
    bool ok = false;
    int http_status = 0; // do último pedido; 0 = sem resposta
    std::string error;
    std::vector<FriendEntry> friends;
    std::vector<FriendRequestEntry> requests;
};

// Só para os testes: troca a rede por uma função que recebe (método, caminho, corpo). Função vazia volta ao normal.
// O endereço que o login com Google abriria no navegador chega com o método "ABRIR".
struct SupabaseMockReply {
    unsigned status = 200;
    std::string body;
    std::time_t server_utc = 0;
};
using SupabaseMockFn = std::function<SupabaseMockReply(const std::string& method, const std::string& path,
                                                       const std::string& body)>;
void SetSupabaseMockForTests(SupabaseMockFn fn);
// Só para os testes: com false, nenhum pedido nem relay sai para o Supabase de verdade (plano grátis tem cota).
// Devolve quantas tentativas já foram barradas.
int AllowRealSupabaseForTests(bool allow);
bool SupabaseUrlAllowed(const std::string& url); // false também conta a tentativa; 127.0.0.1 sempre pode

// Corta os pedidos à nuvem feitos dentro de um SupabaseCancelScope: o que está parado na rede volta na hora com
// erro, e os seguintes nem saem, até o Reset. Só no cliente do Windows.
class SupabaseCancel {
public:
    void Cancel();
    void Reset();

private:
    friend struct SupabaseRequestSlot;
    std::mutex mtx_;
    bool cancelled_ = false;
    std::unordered_set<void*> requests_; // HINTERNET em andamento
};

// Enquanto existir, os pedidos desta thread podem ser cortados por "cancel"
class SupabaseCancelScope {
public:
    explicit SupabaseCancelScope(SupabaseCancel& cancel);
    ~SupabaseCancelScope();
    SupabaseCancelScope(const SupabaseCancelScope&) = delete;
    SupabaseCancelScope& operator=(const SupabaseCancelScope&) = delete;

private:
    SupabaseCancel* prev_;
};

// ID numérico de 64 bits, determinístico e diferente de zero, derivado de uma string UUID do Supabase
uint64_t UuidToAccountId(const std::string& uuid);

// "Pulso" leve no banco: o plano grátis do Supabase pausa o projeto depois de 7 dias sem uso
bool SupabaseKeepalivePing(const AuthServerConfig& cfg, int* out_status = nullptr);

// Helper puro de parse de URL (testável sem rede)
bool ParseHttpsHostAndBasePath(const std::string& url, std::string& out_host,
                               uint16_t& out_port, std::string& out_base_path);

// Operações de autenticação no Supabase GoTrue v2 via HTTPS nativo do WinHTTP do Windows
SupabaseAuthResult SupabaseSignUp(const AuthServerConfig& cfg,
                                  const std::string& email,
                                  const std::string& handle,
                                  const std::string& display_name,
                                  const std::string& password);

SupabaseAuthResult SupabaseVerifyEmailOtp(const AuthServerConfig& cfg,
                                          const std::string& email,
                                          const std::string& six_digit_code);

SupabaseAuthResult SupabaseResendOtp(const AuthServerConfig& cfg,
                                     const std::string& email);

SupabaseAuthResult SupabaseSignInPassword(const AuthServerConfig& cfg,
                                          const std::string& email,
                                          const std::string& password);

// fetch_profile = false troca só o token, sem baixar o perfil de novo
SupabaseAuthResult SupabaseRefreshSession(const AuthServerConfig& cfg,
                                          const std::string& refresh_token,
                                          bool fetch_profile = true);

// Login com Google em 1 clique via OAuth do Supabase (abre o navegador padrão do usuário no seletor de contas do Google)
SupabaseAuthResult SupabaseSignInWithGoogle(const AuthServerConfig& cfg,
                                            std::atomic<bool>& cancel_flag,
                                            int timeout_seconds = 180);

// Consulta /auth/v1/settings para confirmar se o Google OAuth está ativado no projeto do Supabase
bool SupabaseCheckGoogleProviderEnabled(const AuthServerConfig& cfg, bool& out_enabled);

// Listener de loopback em segundo plano em 127.0.0.1:47891/callback para completar o cadastro sozinho quando o usuário clica
// no link padrão do email de confirmação do Supabase nesta máquina (cancelável a qualquer momento)
SupabaseAuthResult SupabaseWaitEmailConfirmCallback(const AuthServerConfig& cfg,
                                                    std::atomic<bool>& cancel_flag,
                                                    int timeout_seconds = 600);

// Verificação independente, no servidor / no cliente, de um access token JWT do Supabase (GET /auth/v1/user)
SupabaseAuthResult SupabaseVerifyAccessToken(const AuthServerConfig& cfg,
                                             const std::string& access_token);

// Sincronização de perfil e presença na nuvem (public.profiles)
bool SupabaseFetchOwnProfile(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             SupabaseAuthResult& inout_auth);

bool SupabaseUpdateCloudProfile(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::string& user_uuid,
                                const std::string& display_name,
                                uint32_t accent_color,
                                uint32_t banner_color,
                                const std::string& custom_status,
                                const std::string& bio,
                                bool mark_seen = true);

bool SupabaseSendPresenceHeartbeat(const AuthServerConfig& cfg,
                                   const std::string& access_token,
                                   const std::string& user_uuid);

// Guarda os perfis dos amigos entre uma consulta e outra. Nome, foto e bio mudam pouco; quem está online muda
// sempre. Com o perfil guardado, a consulta pede só os ids de quem deu sinal de vida há pouco.
struct SupabaseFriendsCache {
    static constexpr uint32_t kProfilesMaxAgeMs = 10u * 60u * 1000u;
    // Com ninguém olhando a lista (aba Amigos fechada, janela na bandeja) os perfis guardados valem 1 h
    static constexpr uint32_t kProfilesIdleMaxAgeMs = 60u * 60u * 1000u;
    bool valid = false;
    uint32_t fetched_ms = 0;
    std::string self_uuid;
    std::vector<std::string> ids; // amizades e pedidos de quando os perfis foram baixados
    std::unordered_map<std::string, FriendEntry> profiles;
    std::unordered_set<std::string> online; // quem estava online da última vez que perguntou
};

// O que a consulta de amigos precisa trazer. Sem isto, traz tudo, como na 1.9.1.
struct SupabaseFriendsWant {
    bool online = true;   // false: não pergunta quem está online e repete o que sabia
    bool profiles = true; // false: os perfis guardados valem até kProfilesIdleMaxAgeMs
    // Contas que já aparecem conectadas no servidor do GABCORD: contam como online sem perguntar ao Supabase
    std::unordered_set<uint64_t> live_accounts;
};

// Operações de amigos na nuvem (public.friendships + public.profiles)
SupabaseFriendsResult SupabaseFetchFriends(const AuthServerConfig& cfg,
                                           const std::string& access_token,
                                           const std::string& self_uuid,
                                           SupabaseFriendsCache* cache = nullptr,
                                           const SupabaseFriendsWant* want = nullptr);

bool SupabaseSendFriendRequest(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::string& self_uuid,
                               const std::string& handle_or_email,
                               std::string& out_message,
                               std::string* out_target_uuid = nullptr);

bool SupabaseRespondFriendRequest(const AuthServerConfig& cfg,
                                  const std::string& access_token,
                                  const std::string& self_uuid,
                                  const std::string& other_uuid,
                                  bool accept,
                                  std::string& out_error);

bool SupabaseRemoveFriend(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          const std::string& self_uuid,
                          const std::string& other_uuid,
                          std::string& out_error);

// ============================================================================
// Diretório de servidores na nuvem e ponto de encontro para NAT UDP Hole Punching (server_hosts + nat_signals)
// Permite que amigos atrás de CGNAT / firewalls SPI de IPv6 / provedores que trocam de IP se conectem de qualquer lugar!
// ============================================================================
struct CloudServerHostRecord {
    std::string invite_code;
    std::string host_user_id;
    std::string server_name;
    uint32_t accent_color = 0x5865F2;
    uint16_t tcp_port = kDefaultPort;
    std::string lan_ipv4;
    std::string public_ipv6;
    std::string stun_ipv4;
    uint16_t stun_port = 0;
    bool upnp_ready = false;
    bool online = false; // true se e somente se updated_at está dentro dos últimos 75 segundos
};

struct CloudNatSignalRecord {
    int64_t id = 0;
    std::string invite_code;
    std::string from_user_id;
    std::string session_nonce; // 32 caracteres hex (128 bits)
    std::string client_lan_ipv4;
    std::string client_ipv6;
    uint16_t client_ipv6_port = 0;
    std::string client_stun_ipv4;
    uint16_t client_stun_port = 0;
    std::string host_stun_ipv4;
    uint16_t host_stun_port = 0;
    std::string host_ipv6;
    uint16_t host_port = 0;
    bool host_acked = false;
};

// Host: publica/atualiza os endpoints ativos de STUN + IPv6 + LAN para os seus códigos de convite hospedados
bool SupabaseUpsertServerHosts(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::vector<CloudServerHostRecord>& hosts);

// Host: apaga de forma limpa as suas linhas em server_hosts ao desligar
bool SupabaseDeleteServerHosts(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::vector<std::string>& invite_codes);

// Cliente: busca os endpoints ativos mais recentes do host pelo invite_code (sobrevive à troca de IP pelo provedor!)
bool SupabaseLookupServerHost(const AuthServerConfig& cfg,
                              const std::string& access_token,
                              const std::string& invite_code,
                              CloudServerHostRecord& out_host);

// Cliente: verificação leve em lote de quais invite_codes salvos têm um host online agora
bool SupabaseCheckServersOnline(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::vector<std::string>& invite_codes,
                                std::unordered_set<std::string>& out_online_codes);

// Cliente: publica um sinal de punch de NAT com o IPv4:porta STUN + IPv6:porta + LAN do cliente
bool SupabasePostNatSignal(const AuthServerConfig& cfg,
                           const std::string& access_token,
                           const CloudNatSignalRecord& sig,
                           int64_t& out_signal_id);

// Cliente: verifica se o host confirmou o sinal de punch (e lê o IP:porta STUN mais recente do host!)
bool SupabaseGetNatSignal(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          int64_t signal_id,
                          CloudNatSignalRecord& out_sig);

// Host: busca os pedidos de punch de NAT pendentes e não confirmados para os seus códigos de convite
bool SupabasePollNatSignalsForHost(const AuthServerConfig& cfg,
                                   const std::string& access_token,
                                   const std::vector<std::string>& invite_codes,
                                   std::vector<CloudNatSignalRecord>& out_signals);

// Host: confirma um sinal de punch com o IPv4:porta STUN + IPv6:porta mais recentes do host
bool SupabaseAckNatSignal(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          int64_t signal_id,
                          const std::string& host_stun_ipv4,
                          uint16_t host_stun_port,
                          const std::string& host_ipv6,
                          uint16_t host_port);

// Limpa a linha do sinal depois que o punch termina ou estoura o tempo
bool SupabaseDeleteNatSignal(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             int64_t signal_id);

// ============================================================================
// Guilds na nuvem 24/7 sempre ligadas, histórico completo de mensagens e failover atômico da concessão de host
// Mantém todo servidor e todo o seu histórico de mensagens vivos 24/7 mesmo quando o
// PC de quem criou está completamente desligado!
// ============================================================================
struct CloudGuildRecord {
    std::string invite_code;
    std::string owner_user_id;
    std::string server_name;
    uint32_t accent_color = 0x5865F2;
    std::string state_json; // Objeto JSON serializado (GuildInfo + contadores + ACLs)
    int64_t state_rev = 1;
};

struct CloudMessageRow {
    std::string invite_code;
    uint64_t channel_id = 0;
    uint64_t message_id = 0;
    ChatMessage message{};
    bool deleted = false;
};

struct CloudHostLeaseResult {
    bool ok = false;
    bool claimed = false;
    CloudServerHostRecord host{};
};

// Reivindica ou renova de forma atômica a hospedagem de invite_code (RPC do PostgreSQL claim_server_host_lease).
// Dá certo com claimed=true se não existe host, se quem chama já tem a concessão ou se o host anterior
// ficou desatualizado (>= stale_seconds). Senão, retorna claimed=false + os endpoints ativos do host vencedor.
CloudHostLeaseResult SupabaseClaimServerHostLease(const AuthServerConfig& cfg,
                                                  const std::string& access_token,
                                                  const CloudServerHostRecord& desired_host,
                                                  int stale_seconds = 35);

// Persiste/atualiza o estado 24/7 da guild em public.cloud_guilds (funciona tanto para o dono quanto para o host de failover ativo).
bool SupabaseUpsertCloudGuild(const AuthServerConfig& cfg,
                              const std::string& access_token,
                              const CloudGuildRecord& guild);

// Busca o snapshot do estado 24/7 da guild pelo invite_code.
// out_not_found (opcional) só fica true quando o Supabase respondeu e a guild não existe lá (ou está sem
// estado); falha de rede ou resposta ruim deixam false (quem chama não deve tratar como "guild nova" e
// semear por cima)
bool SupabaseFetchCloudGuild(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             const std::string& invite_code,
                             CloudGuildRecord& out_guild,
                             bool* out_not_found = nullptr);

// Upsert em lote das mensagens de chat (novas, editadas, fixadas, com reação ou com exclusão lógica) em public.cloud_messages.
bool SupabaseUpsertCloudMessages(const AuthServerConfig& cfg,
                                 const std::string& access_token,
                                 const std::vector<CloudMessageRow>& rows);

// Busca TODAS as mensagens de invite_code desde a criação do servidor (pagina sozinho, 1000 linhas por página).
bool SupabaseFetchCloudMessages(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::string& invite_code,
                                std::vector<CloudMessageRow>& out_rows);

} // namespace velox
