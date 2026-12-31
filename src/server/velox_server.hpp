#pragma once

#include "common/auth_crypto.hpp"
#include "common/cloud_relay.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "common/rudp_tunnel.hpp"
#include "common/secure_channel.hpp"
#include "common/types.hpp"
#include "common/soundboard_format.hpp"
#include "common/supabase_client.hpp"
#include "server/music_bot.hpp"
#include "common/chat_extras.hpp"

#include <atomic>
#include <condition_variable>
#include <array>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace velox {

struct ServerStats {
    uint32_t connected_peers = 0;
    uint32_t guild_count = 0;
    uint64_t udp_voice_packets_relayed = 0;
    uint64_t udp_video_packets_relayed = 0;
    uint64_t udp_bytes_relayed = 0;
};

// Acrescenta a mensagem em JSON, igual byte a byte ao que nlohmann::json(m).dump() daria, sem montar a árvore
void AppendChatMessageJson(std::string& out, const ChatMessage& m);

class VeloxServer {
public:
    VeloxServer();
    ~VeloxServer();

    VeloxServer(const VeloxServer&) = delete;
    VeloxServer& operator=(const VeloxServer&) = delete;

    // port == 0 faz bind em portas efêmeras (útil para testes automatizados e hosts de failover 24/7)
    // state_file == "" usa %LOCALAPPDATA%\GABCORD\server_state.json automaticamente
    // start_empty == true pula a criação de uma guild inicial (usado ao importar um snapshot de guild 24/7 da nuvem)
    bool Start(uint16_t port = kDefaultPort,
               const std::string& state_file = "",
               const std::string& server_name = "GABCORD",
               uint32_t default_accent_color = 0x5865F2,
               bool ensure_named_guild = false,
               bool start_empty = false);
    void Stop();

    struct DirtyCloudMessage {
        std::string invite_code;
        uint64_t channel_id = 0;
        ChatMessage msg{};
        bool deleted = false;
    };

    // Exportação / importação de snapshot de guild 24/7 na nuvem e fila incremental de modificações
    bool ExportGuildCloudSnapshot(const std::string& invite_code,
                                  std::string& out_state_json,
                                  std::string& out_server_name,
                                  uint32_t& out_accent_color,
                                  int64_t& out_rev,
                                  std::vector<ChatMessage>& out_all_messages) const;
    bool ImportGuildCloudSnapshot(const std::string& invite_code,
                                  const std::string& state_json,
                                  int64_t cloud_rev,
                                  const std::vector<std::pair<ChatMessage, bool>>& cloud_messages,
                                  std::vector<ChatMessage>& out_local_only_messages,
                                  bool& out_local_was_newer);
    bool PopDirtyCloudWork(std::vector<std::string>& out_dirty_guild_codes,
                           std::vector<DirtyCloudMessage>& out_dirty_messages);
    void RequeueDirtyCloudWork(const std::vector<std::string>& guild_codes,
                               const std::vector<DirtyCloudMessage>& messages);
    bool HasDirtyCloudWork() const;

    bool IsRunning() const { return running_.load(); }
    uint16_t TcpPort() const { return tcp_port_; }
    uint16_t UdpPort() const { return udp_port_; }
    // SHA-256 da chave pública TLS do servidor (o valor que o cliente fixa para o servidor oficial)
    std::string TlsPin() const { return tls_pin_; }
    // SÓ para os testes automatizados: permite sessões sem login (em produção fica sempre desligado)
    void SetAllowGuestsForTesting(bool allow) { allow_guests_for_testing_ = allow; }
    void SetOwnFilesDirForTesting(bool own) { own_files_dir_ = own; }
    // Tempo sem nada chegando até a sessão ser dada como morta (cai) e até poder ceder a vaga do IP (testes encurtam)
    void SetSessionSilenceForTesting(uint32_t drop_ms, uint32_t evict_ms) { silence_drop_ms_ = drop_ms; silence_evict_ms_ = evict_ms; }
    uint32_t SessionDropMs() const { return silence_drop_ms_; }
    uint32_t SessionEvictMs() const { return silence_evict_ms_; }
    // Apaga da pasta de arquivos os envios interrompidos (.part parado há 1 h) e, se known_ids vier, os .bin que nenhuma
    // mensagem usa há mais de 7 dias. Só mexe em nomes gerados pelo servidor. Devolve quantos apagou
    static size_t CleanupOrphanUploads(const std::string& dir_utf8, const std::unordered_set<std::string>* known_ids);
    // Token do Supabase que nem vale a pena consultar: não tem o formato de um JWT ou já venceu (2 min de tolerância)
    static bool IsHopelessSupabaseToken(const std::string& token, uint64_t now_ms);
    void StallUdpForTesting(uint32_t ms) { udp_stall_ms_.store(ms); } // a thread do UDP para uma vez, como a VM sem CPU
    void SetUdpSilenceForTesting(uint32_t ms) { udp_silence_ms_.store(ms); }
    ServerStats GetStats() const;
    size_t MediaBlobsBytes() const;

    void SetLogCallback(std::function<void(const std::string&)> cb);
    void SetAuthConfig(const AuthServerConfig& cfg);
    void SetSingleGuildMode(bool enabled) { single_guild_mode_ = enabled; }
    AuthServerConfig GetAuthConfig() const;

    // Helpers de NAT Hole Punching ao vivo, Cloud Relay e diretório (operam direto no udp_socket_ ativo)
    void SendStunRefreshProbe();
    bool GetStunPublicEndpoint(std::string& out_ip, uint16_t& out_port) const;
    bool GetStunPublicIPv6(std::string& out_ip, uint16_t& out_port) const;
    std::vector<GuildInfo> GetHostedGuildSummaries() const;

    // Bot de música (GABBOT): troca a forma de abrir as músicas (os testes injetam um gerador de seno)
    void SetMusicBotBackend(MusicBotBackend backend);
    size_t ActiveMusicBotCount() const;
    void InitiateNatPunch(const std::string& session_nonce_hex,
                          const std::vector<std::pair<std::string, uint16_t>>& peer_endpoints);
    bool StartCloudRelayHostSession(const AuthServerConfig& cfg,
                                    const std::string& access_token,
                                    const std::string& session_nonce_hex);

private:
    struct StoredAccount {
        uint64_t id = 0;
        std::string email;          // em minúsculas, canônico
        std::string handle;         // handle único canônico em minúsculas
        std::string display_name;
        std::string password_hash;  // PBKDF2-HMAC-SHA256
        std::string google_sub;
        bool email_verified = false;
        std::string pending_code_hash;
        int64_t pending_code_expires_ms = 0;
        int64_t last_code_sent_ms = 0;
        int failed_code_attempts = 0;
        std::string session_token_hash;

        uint32_t accent_color = 0x5865F2;
        uint32_t banner_color = 0x5865F2;
        std::string custom_status;
        std::string bio;
        std::string avatar_hash;
        std::string banner_hash;

        std::unordered_set<uint64_t> friends;
        std::unordered_set<uint64_t> incoming_requests;
        std::unordered_set<uint64_t> outgoing_requests;
    };

    struct ClientSession {
        uint32_t peer_id = 0;
        uint32_t udp_token = 0;
        std::string udp_key_hex;                 // chave AES-256-GCM da voz/vídeo desta sessão (vai só pelo TLS)
        std::string app_version;                 // versão do app informada no hello (atualização automática)
        std::string device_id;                   // id do aparelho (opcional, até 64); a plataforma fica em info.platform
        std::shared_ptr<UdpCipher> udp_cipher;
        uint64_t account_id = 0;
        bool authenticated = false;
        bool is_loopback = false;
        TcpSocket tcp;
        std::mutex send_mtx;
        Endpoint udp_ep{};
        PeerInfo info{};
        uint32_t watching_streamer_id = 0;
        bool camera_view = false;        // está com a tela da call aberta: recebe as câmeras do canal de voz
        bool stream_video_paused = false; // assiste uma transmissão sem vê-la (janela escondida): só o som chega
        uint32_t friend_ping_window_ms = 0; // avisos de amizade mudada: no máximo 10 por minuto por sessão
        uint32_t friend_ping_count = 0;
        uint32_t camera_viewers_sent = 0; // último número de quem vê a câmera avisado a esta sessão
        std::unordered_set<uint64_t> member_guilds;
        std::atomic<bool> alive{true};
        std::atomic<uint32_t> last_rx_ms{0};     // último quadro que chegou dela (todo app manda keepalive a cada 8 s)
        std::atomic<bool> cleaned{false};        // HandleDisconnect já rodou (a limpeza acontece uma vez só)
        // Usados só pela thread da própria sessão (ClientLoop/HandleControlMessage)
        bool greeted = false;        // já mandou hello/login (senão cai em 20 s)
        uint32_t connected_ms = 0;   // quando a conexão abriu (sem login em 10 min, cai)
        // Marca da conexão que trouxe a sessão: vira true no login e tira a conexão da conta de "sem login" por IP
        std::shared_ptr<std::atomic<bool>> conn_authed;
        double rate_tokens = 400.0;  // balde de fichas (kRateBucketMax)
        uint32_t rate_last_ms = 0;
        uint32_t rate_warn_ms = 0;
        double call_tokens = 240.0;  // balde separado das mensagens da call (kCallBucketMax)
        uint32_t call_tokens_ms = 0;
        std::atomic<bool> update_blocked{false}; // versão antiga com atualização obrigatória: recebe o aviso e cai
        std::thread reader_thread;
        // Fila de saída com thread própria: um cliente com internet lenta só atrasa a si mesmo, nunca os outros
        std::mutex out_mtx;
        std::condition_variable out_cv;
        struct OutFrame {
            std::shared_ptr<const std::string> wire;
            bool state_sync = false;
        };
        std::deque<OutFrame> out_q;
        size_t out_bytes = 0;
        bool out_stop = false;
        bool out_busy = false; // escritor no meio de um envio
        std::thread writer_thread;
    };

    struct StoredGuild {
        GuildInfo info;
        bool open_to_all = true;
        std::unordered_set<std::string> allowed_usernames;
        std::unordered_set<uint64_t> allowed_accounts;
    };

    struct StoredFileRecord {
        std::string file_id;
        uint64_t guild_id = 0;
        uint64_t channel_id = 0;
        std::string filename;
        uint64_t size_bytes = 0;
        std::string mime_type;
        std::string sha256;
        bool is_image = false;
        bool is_gif = false;
        std::string thumb_hash;
        std::string disk_path;
    };

    struct PendingFileTransfer {
        std::string token; // hex de 64 caracteres
        bool is_upload = true;
        uint32_t peer_id = 0;
        uint64_t account_id = 0;
        uint64_t guild_id = 0;
        uint64_t channel_id = 0;
        std::string file_id;
        std::string filename;
        uint64_t size_bytes = 0;
        std::string mime_type;
        std::string caption;
        bool is_image = false;
        bool is_gif = false;
        std::string thumb_hash;
        int64_t expires_ms = 0;
    };

    struct ConnectionWorker {
        TcpSocket tcp;
        std::string peer_ip;
        bool is_loopback = false;
        std::atomic<bool> done{false};
        // Já mostrou quem é (login ou token de arquivo válido). Quem não mostrou tem teto próprio por IP e no total:
        // robôs que abrem e ficam parados não tomam a vaga de quem já entrou (amigos atrás do mesmo IP/CGNAT)
        std::shared_ptr<std::atomic<bool>> authed = std::make_shared<std::atomic<bool>>(false);
        std::thread worker_thread;
        std::weak_ptr<ClientSession> session; // canal de controle aberto por esta conexão (state_mtx_)
    };

    struct SfuPeerRoute {
        uint32_t peer_id = 0;
        uint32_t udp_token = 0;
        std::shared_ptr<UdpCipher> cipher;
        Endpoint udp_ep{};
        uint64_t voice_channel_id = 0;
        uint32_t watching_streamer_id = 0;
        bool alive = false;
        bool streaming = false;
        bool server_muted = false;
        bool deafened = false;
        bool camera_on = false;
        bool camera_view = false;
        bool stream_video_paused = false;
        uint32_t last_pli_ms[2] = {0, 0}; // último pedido de quadro-chave repassado a ela (0 = tela, 1 = câmera)
        uint32_t last_udp_ms = 0; // último pacote UDP recebido desta pessoa (os apps mandam um ping por segundo)
    };
    // Dá para mandar mídia? Sem nenhum pacote há 30 s o aparelho sumiu (dormiu, perdeu a rede) e o TCP ainda não caiu
    bool CanReceiveMedia(const SfuPeerRoute& r, uint32_t now_ms) const {
        return r.alive && r.udp_ep.valid && now_ms - r.last_udp_ms < udp_silence_ms_.load(std::memory_order_relaxed);
    }
    std::atomic<uint32_t> udp_silence_ms_{30000};

    void AcceptLoop();
    void SaveLoop();
    void UdpLoop();
    void SyncSfuRoutesLocked();
    // Câmera: desliga a de quem saiu da call e avisa cada câmera ligada de quantos no canal estão vendo
    void UpdateCameraViewersLocked();
    bool CanAccessGuildLocked(const ClientSession& s, uint64_t gid);
    // Acesso ao grupo (membro e não banido) + o canal existe nesse grupo e é do tipo pedido
    bool CanUseChannelLocked(const ClientSession& s, uint64_t gid, uint64_t cid, ChannelType type);
    // Atualização automática: oferece a versão do arquivo update.json (pasta do estado) a quem estiver atrás
    void SendUpdateOfferLocked(const std::shared_ptr<ClientSession>& session);
    // Atualização obrigatória: se a versão do app é antiga, manda o aviso e marca para desconectar (antes de logar)
    bool BlockOutdatedClient(const std::shared_ptr<ClientSession>& session, const nlohmann::json& hello);
    bool ShouldNotifyLegacyClient(const std::string& ip, uint32_t interval_ms = 10u * 60u * 1000u);
    uint64_t GuildOfChannelLocked(uint64_t cid) const;
    void SendUdpRouted(const uint8_t* data, size_t len, const Endpoint& dst);
    void SendUdpFanout(const uint8_t* data, size_t len, const Endpoint* eps, size_t count);
    void HandleIncomingUdpDatagram(uint8_t* buf, size_t n, const Endpoint& from);
    void HandleSfuDatagram(uint8_t* buf, size_t n, const Endpoint& from, uint32_t envelope_peer_id);
    void SendSfuSealed(const uint8_t* data, size_t len, const Endpoint& dst, const std::shared_ptr<UdpCipher>& cipher);
    void ConnectionDispatchLoop(std::shared_ptr<ConnectionWorker> cw);
    void HandleFileStreamConnection(TcpSocket& sock, std::atomic<bool>* authed = nullptr);
    // Com gente na call, os downloads somados ficam em ~4 MB/s: a VM tem 50 Mbps e um arquivo grande engasgava a voz
    void PaceDownload(size_t bytes);
    std::mutex pace_mtx_;
    std::chrono::steady_clock::time_point pace_next_{};
    void ClientLoop(std::shared_ptr<ClientSession> session);

    void HandleControlMessage(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg);
    void HandleHello(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg);
    void HandleAuthRegister(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg);
    void HandleAuthResendCode(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg);
    void HandleAuthGoogle(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg);
    void HandleAuthLogin(const std::shared_ptr<ClientSession>& session, const nlohmann::json& msg);
    void HandleDisconnect(const std::shared_ptr<ClientSession>& session);

    bool SendToClient(const std::shared_ptr<ClientSession>& session, const nlohmann::json& j);
    // Mesmo quadro já serializado para vários clientes (monta o JSON uma vez só)
    static std::shared_ptr<const std::string> MakeWireFrame(const nlohmann::json& j);
    bool SendWireToClient(const std::shared_ptr<ClientSession>& session, const std::shared_ptr<const std::string>& wire,
                          bool is_state_sync = false);
    void SessionWriterLoop(std::shared_ptr<ClientSession> session);
    static void StopSessionWriter(ClientSession& s);
    static constexpr size_t kMaxSessionOutBytes = 32u * 1024u * 1024u; // acima disso o cliente está travado: desconecta
    void NotifyStreamerViewerCountLocked(uint32_t streamer_id);
    // Tira a sessão da call (moderação, saída, outro aparelho, canal apagado): transmissão, quem assiste e contagem
    void LeaveVoiceLocked(ClientSession& s);
    // except_peer_id: quem acabou de receber o welcome já tem o estado atual (0 = manda para todos)
    void BroadcastStateSyncLocked(uint32_t except_peer_id = 0);
    void SendStateSyncNowLocked(uint32_t except_peer_id);
    void FlushPendingStateSync(); // manda o state_sync adiado (chamado pela thread de manutenção)
    void BroadcastPeerUpdateLocked(const PeerInfo& peer);
    void BroadcastToGuildMembersLocked(uint64_t guild_id, const nlohmann::json& j, uint32_t exclude_peer_id = 0);
    bool UpsertGuildMemberLocked(StoredGuild& sg, const PeerInfo& info);
    bool SyncMemberProfileAcrossGuildsLocked(const ClientSession& session);

    void CompleteAuthenticatedLoginLocked(const std::shared_ptr<ClientSession>& session,
                                          StoredAccount& acc,
                                          const std::string& raw_session_token);
    // Sessão dupla (PC + celular na mesma conta): só derruba a sessão antiga do MESMO aparelho
    // (mesmo device_id quando as duas têm um; senão a mesma plataforma). true = derrubou alguma.
    bool EvictSameDeviceSessionsLocked(const std::shared_ptr<ClientSession>& session);
    // Todas as sessões vivas de uma conta (PC, celular...); vazio se account_id == 0
    std::vector<std::shared_ptr<ClientSession>> AccountSessionsLocked(uint64_t account_id) const;
    // Voz em um aparelho por vez: tira da call as outras sessões da mesma conta
    void KickOtherVoiceSessionsLocked(const std::shared_ptr<ClientSession>& session);
    // Perfil mudou num aparelho: copia nome, cores, status, bio e imagens para as outras sessões da conta
    void MirrorProfileToAccountSessionsLocked(const std::shared_ptr<ClientSession>& session);
    void SendFriendsSyncLocked(const std::shared_ptr<ClientSession>& session);
    void PushFriendsSyncForAccountLocked(uint64_t account_id);
    bool IsAccountOnlineLocked(uint64_t account_id) const;
    // Sessão viva e com login (ou convidado nos testes): só ela recebe chat, lista de grupos e pessoas
    bool ReceivesBroadcastsLocked(const ClientSession& s) const {
        return s.alive.load() && (s.authenticated || allow_guests_for_testing_);
    }
    bool IsAccountAppOwnerLocked(uint64_t account_id) const;
    bool IsAccountBannedLocked(const StoredGuild& sg, uint64_t account_id) const;
    // A conta ainda é membro do grupo (não foi expulsa nem banida): vale para quem já saiu da conexão de controle
    bool AccountInGuildLocked(const StoredGuild& sg, uint64_t account_id) const;
    std::string MakeUniqueHandleLocked(const std::string& base) const;
    void EnsureDefaultRolesLocked(GuildInfo& g);

    std::vector<GuildInfo> VisibleGuildsForLocked(const ClientSession& session) const;
    std::vector<PeerInfo> SnapshotPeersLocked() const;
    std::string GenerateInviteCodeLocked();
    uint32_t GenerateRandomToken();

    void CreateDefaultGuildIfEmptyLocked(uint32_t accent_color, bool ensure_named);
    void DeleteStoredFileLocked(const std::string& file_id);
    void DeleteStoredFilesForChannelLocked(uint64_t channel_id);
    void DeleteStoredFilesForGuildLocked(uint64_t guild_id);
    void EvictOverflowMessagesLocked(uint64_t channel_id);
    void ReapRetiredWorkersLocked();
    static constexpr size_t kMaxChannelsPerGuild = 100;
    // Transferências de arquivo pedidas e ainda não começadas (tira as vencidas antes de contar)
    size_t CountPendingTransfersLocked(uint32_t peer_id, bool uploads);
    static constexpr size_t kMaxPendingUploadsPerSession = 16;
    static constexpr size_t kMaxPendingDownloadsPerSession = 32;
    // No PC a pasta de arquivos é dividida entre servidores com estados diferentes: lá só saem os .part
#ifdef _WIN32
    bool own_files_dir_ = false;
#else
    bool own_files_dir_ = true;
#endif
    bool LoadState(); // true = o arquivo principal abriu inteiro
    bool ApplyStateJson(const nlohmann::json& root, bool salvage); // salvage = pula só os itens ruins
    std::unordered_set<std::string> KnownUploadsLocked(bool state_intact); // vazio = não dá para saber o que é abandonado
    static bool HasCorruptCopy(const std::string& state_file);
    nlohmann::json BuildStateJsonLocked() const; // tudo menos as mensagens
    std::string BuildStateTextLocked() const;    // o arquivo de estado inteiro, já como texto
    // Pede a gravação do estado logo (feita fora da trava pela thread de manutenção)
    void SaveStateLocked();
    void SaveStateNowLocked(); // síncrona: subida e desligamento
    bool WriteStateFileToDisk(const std::string& path, const std::string& payload);
    void MarkStateDirtyLocked();
    void FlushDeferredStateIfNeeded(bool force = false);
    // Diário do chat (velox_server_diario.cpp): o que muda no chat vai para <estado>.diario em até ~100 ms e a subida
    // aplica por cima do estado. Uma queda feia perdia até 10 s de conversa (o estado inteiro só é regravado com folga)
    std::string ChatJournalPath() const;
    void JournalChatLocked(uint64_t channel_id, const ChatMessage& msg, bool deleted);
    void FlushChatJournal();                                    // thread de manutenção, a cada volta
    void ResetChatJournal(const std::string& snapshot_payload); // logo depois de gravar o estado inteiro
    size_t ReplayChatJournalLocked();                           // na subida, só por cima do estado que abriu inteiro
    void StoreMediaBlobLocked(const std::string& hash, std::string data_b64);
    void LoadAccounts();
    bool ApplyAccountsJson(const nlohmann::json& root, bool salvage);
    void SaveAccountsLocked();
    void FlushAccountsIfNeeded();
    std::string BuildAccountsJsonLocked();
    bool WriteAccountsFileToDisk(const std::string& payload);
    void MarkGuildCloudDirtyLocked(uint64_t guild_id);
    void QueueCloudMessageDirtyLocked(uint64_t guild_id, uint64_t channel_id,
                                      const ChatMessage& msg, bool deleted = false);
    void Log(const std::string& msg);

    // ---- Bot de música (velox_server_bot.cpp) ----
    struct MusicBot;
    // Trata /play, /pause... vindos do chat. Chamado com state_mtx_ travado, depois de a mensagem ir para o canal.
    void HandleMusicBotCommandLocked(const std::shared_ptr<ClientSession>& session, uint64_t guild_id,
                                     uint64_t text_channel_id, const ParsedBotCommand& cmd);
    void PostBotChatLocked(uint64_t guild_id, uint64_t channel_id, const std::string& text);
    void AppendBotPeersLocked(std::vector<PeerInfo>& out) const;
    void MusicBotThread(std::shared_ptr<MusicBot> bot);
    std::string MusicBotLoop(const std::shared_ptr<MusicBot>& bot); // corpo da thread; devolve o motivo da saída
    void BotPostChat(const std::shared_ptr<MusicBot>& bot, const std::string& text);
    void BotBroadcastPeer(const std::shared_ptr<MusicBot>& bot);
    void StopAllMusicBots();
    void BroadcastBotPeerLocked(uint64_t gid);         // card "Tocando agora" (state_mtx_ travado)
    uint64_t MusicBotTextChannelLocked(uint64_t gid);  // canal de texto onde o bot responde (0 = nenhum)

public:
    // Dados do card "Tocando agora" (usado só dentro de velox_server_bot.cpp)
    struct MusicBotView {
        bool has_current = false;
        bool paused = false;
        int volume = 100;
        size_t queue = 0;
        const std::string& title;
        const std::string& by;
        uint32_t pos = 0; // segundos já tocados
        uint32_t dur = 0; // duração (0 = não sabe)
    };

private:
    // ---- Recursos extras (velox_server_extras.cpp) ----
    // Atividade, ping da call, chamar a galera, voto em enquete e botões do GABBOT. true = mensagem tratada.
    bool HandleExtrasMessageLocked(const std::shared_ptr<ClientSession>& session, const std::string& type,
                                   const nlohmann::json& msg);
    struct ExtrasSessionState {
        SlidingRateLimit activity_rl{6, 60000};
        SlidingRateLimit vote_rl{10, 10000};
        SlidingRateLimit bot_rl{8, 10000};
        uint32_t last_ping_broadcast_ms = 0;
    };
    ExtrasSessionState& ExtrasStateLocked(uint32_t peer_id);
    std::unordered_map<uint32_t, ExtrasSessionState> extras_sessions_;
    std::unordered_map<uint64_t, uint32_t> call_ping_last_ms_; // conta -> último "chamar a galera"

    // ---- Soundboard do grupo (velox_server_soundboard.cpp) ----
    void HandleSoundboardMessageLocked(const std::shared_ptr<ClientSession>& session, const std::string& type,
                                       const nlohmann::json& msg);
    void EnsureSoundboardLoadedLocked();
    void SaveSoundboardIndexLocked();
    std::string SoundboardDirLocked() const;
    void DeleteSoundboardForGuildLocked(uint64_t guild_id);

    WinsockGuard wsa_;
    std::shared_ptr<TlsServerIdentity> tls_identity_;
    std::string tls_pin_;
    bool allow_guests_for_testing_ = false;
    // Cache de tokens do Supabase já validados (chave: sha256 do token)
    struct SbTokenCacheEntry {
        SupabaseAuthResult result;
        uint64_t verified_at_ms = 0;
        uint64_t expires_at_ms = 0;
    };
    SupabaseAuthResult VerifySupabaseTokenCached(const AuthServerConfig& cfg, const std::string& token);
    std::mutex sb_token_cache_mtx_;
    std::unordered_map<std::string, SbTokenCacheEntry> sb_token_cache_;
    std::unordered_map<std::string, uint64_t> sb_refused_until_; // tokens que o Supabase acabou de recusar (1 min)
    std::string update_manifest_path_;
    // Cache do update.json (relido só quando o arquivo muda)
    nlohmann::json LoadUpdateManifest();
    std::mutex update_manifest_mtx_;
    nlohmann::json update_manifest_cache_;
    std::filesystem::file_time_type update_manifest_mtime_{};
    uintmax_t update_manifest_size_ = 0;
    bool update_manifest_loaded_ = false;
    std::mutex legacy_notice_mtx_;
    std::unordered_map<std::string, uint32_t> legacy_notice_ms_;
    std::unordered_map<std::string, SlidingRateLimit> accept_rate_; // conexões novas por IP (só a AcceptLoop mexe)
    std::atomic<bool> running_{false};
    bool is_failover_host_ = false;
    uint16_t tcp_port_ = 0;
    uint16_t udp_port_ = 0;
    std::string state_file_;
    std::string accounts_file_;
    std::string server_name_;

    AuthServerConfig auth_config_{};
    bool auth_config_explicit_ = false;

    TcpSocket tcp_listener_;
    UdpSocket udp_socket_;
    std::mutex udp_send_mtx_;

    // Mapeamento STUN ativo, sessões de punch de NAT autorizadas e pontes RUDP ativas com peers remotos
    struct PendingNatPunch {
        uint32_t session_id = 0;
        uint64_t nonce_lo = 0;
        uint64_t nonce_hi = 0;
        std::vector<Endpoint> targets;
        uint32_t expires_ms = 0;
        uint32_t last_burst_ms = 0;
        bool punched = false;
    };
    mutable std::mutex nat_mtx_;
    std::string stun_public_ipv4_;
    std::deque<std::array<uint8_t, 12>> stun_tx_ids_; // ids dos últimos pedidos STUN (só a resposta deles vale)
    uint16_t stun_public_port_ = 0;
    std::string stun_public_ipv6_;
    uint16_t stun_public_v6_port_ = 0;
    std::unordered_map<uint32_t, PendingNatPunch> pending_punches_;
    std::unordered_map<uint32_t, std::shared_ptr<RudpPeer>> rudp_peers_;
    std::unordered_map<uint32_t, std::shared_ptr<SupabaseRelaySession>> relay_sessions_;
    std::unordered_map<uint16_t, uint32_t> bridged_loopback_ports_; // porta -> NowSteadyMs() em que foi registrada

    std::thread accept_thread_;
    std::thread pulse_thread_; // pulso de atividade no Supabase (o Stop espera)
    std::atomic<bool> pulse_failed_{false};
    std::atomic<uint32_t> sb_calls_{0}, sb_saved_{0}; // chamadas feitas e evitadas desde o último resumo no log
    std::atomic<uint32_t> sb_last_profile_ms_{0}; // último perfil lido do banco do Supabase (0 = nunca)
    std::thread udp_thread_;
    std::thread save_thread_; // grava o estado e as contas no disco

    mutable std::mutex state_mtx_;
    bool single_guild_mode_ = false;
    uint64_t official_guild_id_ = 0; // no modo do servidor oficial: o grupo aberto a todos (os outros são privados)
    uint32_t next_peer_id_ = 1;
    uint32_t last_state_sync_ms_ = 0;              // último state_sync mandado para todos
    std::atomic<bool> state_sync_pending_{false};  // há um state_sync adiado (várias mudanças seguidas viram um só)
    uint32_t state_sync_pending_except_ = 0;
    uint64_t next_account_id_ = 1;
    uint64_t next_guild_id_ = 1;
    uint64_t next_channel_id_ = 1;
    uint64_t next_role_id_ = 1;
    uint64_t next_message_id_ = 1;

    std::unordered_map<uint64_t, StoredAccount> accounts_;
    std::unordered_set<uint64_t> verified_cloud_owner_ids_; // IDs de conta do dono do app verificados pelo Supabase
    std::unordered_map<uint32_t, std::shared_ptr<ClientSession>> sessions_;
    std::vector<std::shared_ptr<ClientSession>> retired_sessions_;
    std::vector<std::shared_ptr<ConnectionWorker>> conn_workers_;
    std::unordered_map<uint64_t, StoredGuild> guilds_;
    std::unordered_map<uint64_t, std::deque<ChatMessage>> channel_messages_;
    std::unordered_map<std::string, StoredFileRecord> stored_files_;
    std::unordered_map<std::string, PendingFileTransfer> pending_transfers_;
    // Quanto cada conta já enviou na janela de 24 h (só memória: zera se o servidor reiniciar)
    struct UploadQuota { int64_t window_start_ms = 0; uint64_t bytes = 0; };
    std::unordered_map<uint64_t, UploadQuota> upload_quota_;
    uint64_t uploads_in_progress_bytes_ = 0; // envios de arquivo chegando agora (conta no espaço livre)
    std::unordered_map<std::string, std::string> media_blobs_; // hash -> bytes de imagem/GIF em base64
    std::deque<std::string> media_blob_order_;
    size_t media_blobs_bytes_ = 0;
    static constexpr size_t kMaxMediaBlobsTotalBytes = 24u * 1024u * 1024u; // Teto estrito de 24 MiB de RAM para VMs na nuvem de 1 GB

    // Tabela de roteamento do SFU plana e isolada por lock, para o repasse UDP de voz/vídeo NUNCA bloquear em state_mtx_ nem em I/O de disco!
    mutable std::mutex sfu_mtx_;
    std::vector<SfuPeerRoute> sfu_routes_;

    // Persistência do estado fora do lock, com debounce
    std::mutex disk_io_mtx_;
    bool state_dirty_ = false;
    bool accounts_dirty_ = false;             // contas mudaram: FlushAccountsIfNeeded grava
    uint32_t last_accounts_fail_ms_ = 0;
    bool state_flush_asap_ = false;           // alguém pediu gravação "já" (SaveStateLocked)
    uint32_t state_dirty_since_ms_ = 0;
    std::atomic<uint32_t> udp_stall_ms_{0};
    mutable size_t last_state_bytes_ = 0;     // tamanho do último estado montado: reserva o texto de uma vez
    uint32_t silence_drop_ms_ = 45000;        // sem nada chegando por isso: a conexão morreu (PC suspenso, troca de rede)
    // IP no limite de conexões: a mais quieta há mais que isso cede a vaga. 60 s, e não 20: o Android fora da call manda
    // keepalive a cada 20 s, e um celular saudável não pode ser despejado entre dois keepalives
    uint32_t silence_evict_ms_ = 60000;
    uint32_t state_flush_gap_ms_ = 1500;      // espera antes de gravar o chat; cresce quando a gravação fica cara
    std::string chat_journal_pending_;        // linhas do diário ainda não escritas (state_mtx_)
    size_t chat_journal_bytes_ = 0;           // tamanho do diário no disco (disk_io_mtx_)
    bool chat_journal_ready_ = false;         // o diário no disco começa com o estado atual (disk_io_mtx_)
    // O que está no disco agora (tamanho e hash): conteúdo igual não é gravado de novo. Protegidos por disk_io_mtx_
    struct SavedFileMark { size_t size = 0; size_t hash = 0; };
    SavedFileMark saved_state_, saved_accounts_;
    static bool AlreadySaved(const SavedFileMark& mark, const std::string& path, const std::string& payload);
    uint32_t last_state_backup_ms_ = 0;       // protegido por disk_io_mtx_
    uint32_t last_accounts_backup_ms_ = 0;    // protegido por disk_io_mtx_

    // Revisão da sincronização 24/7 com a nuvem e fila incremental de modificações (protegida por state_mtx_)
    std::unordered_map<std::string, int64_t> guild_cloud_revs_;
    std::unordered_set<std::string> dirty_cloud_guilds_;
    std::unordered_map<std::string, DirtyCloudMessage> dirty_cloud_messages_;

    std::atomic<uint64_t> stat_voice_pkts_{0};
    std::atomic<uint64_t> stat_video_pkts_{0};
    std::atomic<uint64_t> stat_udp_bytes_{0};

    std::mutex log_mtx_;
    std::function<void(const std::string&)> log_cb_;

    // Bots de música ativos (um por grupo). Ordem dos locks: state_mtx_ -> bots_mtx_ -> MusicBot::mtx
    mutable std::mutex bots_mtx_;
    std::unordered_map<uint64_t, std::shared_ptr<MusicBot>> music_bots_;
    std::vector<std::shared_ptr<MusicBot>> retired_bots_;
    MusicBotBackend bot_backend_;
    bool bot_backend_ready_ = false;

    // Sons personalizados por grupo (índice em <estado>.soundboard.json, áudio em <estado>.soundboard/<id>.gsb).
    // Carregado só no primeiro pedido do soundboard; protegido por state_mtx_
    bool soundboard_loaded_ = false;
    bool soundboard_index_dirty_ = false; // a última gravação do índice falhou: tenta de novo na manutenção
    std::unordered_map<uint64_t, std::vector<SoundboardSoundInfo>> soundboard_;
};

} // namespace velox
