#pragma once

#include "audio/wasapi_audio.hpp"
#include "client/background_writer.hpp"
#include "client/cloud_thread.hpp"
#include "client/app_updater.hpp"
#include "client/client_config.hpp"
#include "client/control_sender.hpp"
#include "client/shared_part.hpp"
#include "client/client_extras_config.hpp"
#include "common/chat_extras.hpp"
#include "common/auth_crypto.hpp"
#include "common/cloud_relay.hpp"
#include "common/nat_traversal.hpp"
#include "common/supabase_client.hpp"
#include "common/net_socket.hpp"
#include "common/protocol.hpp"
#include "common/rudp_tunnel.hpp"
#include "common/secure_channel.hpp"
#include "common/types.hpp"
#include "server/velox_server.hpp"
#include "video/camera_capture.hpp"
#include "video/decode_backlog.hpp"
#include "video/keyframe_pacer.hpp"
#include "video/mf_decoder.hpp"
#include "video/mf_encoder.hpp"
#include "video/screen_capture.hpp"
#include "video/video_processor.hpp"
#include "video/video_transport.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <array>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace velox {

// Resposta a uma mensagem sua (como no Discord, conta como menção: selo, som e balão).
// Procura a mensagem respondida nas que estão na memória; se ela não está carregada, vale o nome do autor citado.
bool ReplyIsToSelf(const std::vector<ChatMessage>& channel_msgs, const ChatMessage& reply, uint64_t self_account_id,
                   uint32_t self_peer_id, const std::string& self_name);

// Som de entrada: quando tocar depois de entrar num canal de voz. Espera ~1,2 s (a voz ficar pronta), tenta por até
// 8 s e não repete se a pessoa caiu e voltou para o mesmo canal em menos de 1 min (reconexão não toca de novo)
struct JoinSoundState {
    uint64_t last_vc = 0;
    bool armed = false;
    uint32_t due_ms = 0;
    uint32_t joined_ms = 0;
    uint64_t played_vc = 0;
    uint32_t played_ms = 0;
};
// true = toque agora (vc = canal de voz atual, 0 fora da call)
bool JoinSoundTick(JoinSoundState& st, uint64_t vc, uint32_t now_ms, bool call_ready);

// Card do GABBOT: segundos tocados agora, contados a partir do que o servidor mandou (pausado não anda)
inline uint32_t BotCardPosition(const PeerInfo& bot, uint32_t now_ms) {
    if (bot.np_dur_s == 0) return 0;
    const uint32_t elapsed = bot.np_paused ? 0u : (now_ms - bot.np_rx_ms) / 1000u;
    return std::min(bot.np_dur_s, bot.np_pos_s + elapsed);
}

enum class ConnectionState {
    Disconnected = 0,
    Connecting   = 1,
    Connected    = 2
};

struct VideoTelemetry {
    bool active = false;
    bool is_local_preview = false;
    uint32_t width = 0;
    uint32_t height = 0;
    float decode_fps = 0.0f;
    float rx_bitrate_mbps = 0.0f;
    float decode_ms = 0.0f;
    uint64_t dropped_frames = 0;
    std::string codec_label;
    std::string decoder_name;

    bool streaming_out = false;
    float encode_fps = 0.0f;
    float tx_bitrate_mbps = 0.0f;
    std::string encoder_name;
    std::string stream_error;
};

// Estado da câmera local (ligada na call ou em teste nas configurações)
struct CameraStatus {
    bool on = false;      // ligada na call (enviando para quem está vendo)
    bool testing = false; // só a prévia das configurações, sem enviar nada
    bool capturing = false; // o dispositivo já está aberto e mandando quadros
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint32_t viewers = 0;
    uint32_t bitrate_kbps = 0;
    float send_fps = 0.0f;
    std::string device_name;
    std::string input_format;
    std::string encoder_name;
    std::string error;
};

struct ChannelMessageSnapshot {
    uint64_t version = 0;
    int pinned_count = 0;
    int files_count = 0;
    bool loading = false;        // o histórico deste canal ainda não chegou do servidor
    bool has_more_older = false; // o servidor tem mensagens mais antigas (RequestOlderHistory ao rolar até o topo)
    std::vector<ChatMessage> messages;
};

// Teto de mensagens na memória por canal (o resto fica no servidor e vem por página ao rolar para cima)
constexpr size_t kMaxChannelMessagesInRam = 2000;

struct ClientSnapshot {
    ConnectionState conn_state = ConnectionState::Disconnected;
    std::string server_name;
    std::string status_message;
    std::string connected_endpoint;
    std::string transport_mode; // "", "Local", "Direto", "P2P", "Relay TLS 443"
    uint32_t self_peer_id = 0;
    // rtt/jitter/perda: valor de quando o snapshot foi montado (não entram na chave do cache, senão o
    // snapshot inteiro seria refeito a cada ping). Para mostrar ao vivo use ClientCore::LiveNetStats().
    uint32_t rtt_ms = 0;
    uint32_t jitter_ms = 0;
    uint8_t packet_loss_pct = 0;
    bool capture_device_missing = false; // microfone escolhido desconectado: usando o padrão do Windows
    bool render_device_missing = false;  // saída escolhida desconectada: usando o padrão do Windows
    uint64_t active_voice_guild_id = 0;
    uint64_t active_voice_channel_id = 0;
    uint32_t voice_joined_at_ms = 0;
    bool speaking_while_muted = false;
    PresenceStatus presence_status = PresenceStatus::Online;
    uint32_t watching_streamer_id = 0;
    bool local_streaming = false;
    bool local_camera_on = false;
    bool local_preview = false;
    bool host_running = false;
    bool host_is_failover = false;
    uint16_t host_port = 0;
    bool has_saved_local_server = false;
    bool connected_is_local = false;
    bool reconnect_waiting = false;
    std::string reconnect_target_name;
    std::string active_remote_link;
    // Atualização automática (0 = nada, 1 = baixando, 2 = pronta para instalar, 3 = falhou)
    bool update_available = false;
    bool update_required = false; // servidor só deixa entrar depois de atualizar
    std::string update_version;
    std::string update_notes;
    int update_state = 0;
    int update_progress = 0;
    std::string update_error;
    bool nat_discovering = false;
    NatDiscoveryResult nat{};

    // Estado de autenticação e conta
    bool authenticated = false;
    bool auth_busy = false;
    bool auth_google_waiting = false;
    bool auth_needs_verification = false;
    std::string auth_pending_email;
    std::string auth_feedback_msg;
    bool auth_feedback_is_error = false;
    bool has_supabase = false;
    bool has_email_provider = false;
    bool has_google_oauth = false;
    AccountProfile self_account{};
    SharedPart<FriendEntry> friends;
    SharedPart<FriendRequestEntry> friend_requests;
    std::unordered_set<std::string> online_saved_codes;
    std::unordered_map<uint64_t, std::vector<std::string>> typing_users;

    SharedPart<GuildInfo> guilds;
    std::vector<PeerInfo> peers;
};

class ClientCore {
public:
    ClientCore();
    ~ClientCore();

    ClientCore(const ClientCore&) = delete;
    ClientCore& operator=(const ClientCore&) = delete;

    void Initialize();
    void StartVideoDecodeThread(); // Initialize já chama; sozinho serve aos testes, que não carregam a conta do PC
    void Shutdown();

    // Acesso à configuração.
    // Regra de threads: a thread da interface é a única que escreve no config_ (as threads de fundo mandam
    // a mudança por EditConfig, que a interface aplica no próximo TickUi). Por isso a interface lê sem trava.
    // Threads de fundo leem sob config_mtx_ e a interface trava config_mtx_ só quando escreve em algo que
    // uma thread de fundo lê (servidores salvos, perfil). config_mtx_ é a trava mais interna: pode ser
    // pega com state_mtx_ já pego, nunca o contrário, e nunca se bloqueia nada com ela pega.
    ClientConfig& Config() { return config_; }
    const ClientConfig& Config() const { return config_; }
    std::unique_lock<std::recursive_mutex> LockConfig() const { return std::unique_lock<std::recursive_mutex>(config_mtx_); }
    ClientConfig ConfigCopy() const;
    // Chamado pelo client_main na thread da janela: a partir daí as escritas de fundo vão para a fila da interface
    // e a gravação do arquivo acontece no TickUi, fora de qualquer trava
    void SetUiThread();
    void ApplyAudioConfig();
    void SaveConfig();
    void UpdateProfile(const std::string& username, uint32_t accent_color,
                       uint32_t banner_color, const std::string& custom_status,
                       const std::string& bio);

    // Avatar e banner do perfil local (bytes PNG/JPG/GIF, persistidos e sincronizados sob demanda)
    bool SetLocalAvatar(const std::vector<uint8_t>& bytes);
    bool SetLocalBanner(const std::vector<uint8_t>& bytes);
    std::string GetSelfAvatarHash() const;
    std::string GetSelfBannerHash() const;
    // Dá para abrir esta imagem agora (RAM ou disco)? Falso enquanto ela ainda vem pela rede. Não lê o disco.
    uint32_t MediaArrivals() const { return media_arrivals_.load(std::memory_order_acquire); } // quantas fotos já chegaram pela rede
    bool CanLoadMedia(const std::string& hash) const;
    bool TryGetMediaBytes(const std::string& hash, std::vector<uint8_t>& out_bytes);
    // Depois que a imagem já foi para a placa de vídeo, solta a cópia da RAM se ela estiver salva no disco
    void ReleaseMediaBytes(const std::string& hash);

    // Hospedagem de servidor em 1 clique sem configuração (inicia servidor dual-stack + UPnP/STUN/IPv6 automáticos + conecta sozinho)
    bool StartLocalHost(uint16_t port, const std::string& server_name, uint32_t accent_color = 0x5865F2);
    bool ResumeSavedLocalHost(bool connect_client = true);
    void StopLocalHost(bool disable_auto_host = false);
    bool IsLocalHostRunning() const { return local_server_.IsRunning(); }
    ServerStats GetLocalHostStats() const { return local_server_.GetStats(); }

    // Fila de notificações de interface de disparo único e hook de alerta na barra de tarefas/bandeja do Windows
    bool PopNotification(std::string& out_msg);
    // Atualização automática oferecida pelo servidor oficial
    void StartAppUpdate();
    void DismissAppUpdate();
    bool TakeReadyUpdate(std::string& out_exe_path);
    void ReportUpdateInstallFailure(const std::string& err);
    bool ConsumeFlashRequest(std::string& out_title, std::string& out_body);
    void OnSystemResume();

    // Presença e mixagem de áudio persistente por conta
    void SetPresenceStatus(PresenceStatus status);
    void SetPeerVolumePersistent(uint32_t peer_id, uint64_t account_id, float volume);
    void SetPeerMutePersistent(uint32_t peer_id, uint64_t account_id, bool muted);

    // Conecta direto OU por link de convite clicável gabcord://join/... (corrida Happy Eyeballs com vários candidatos)
    void ConnectAsync(const std::string& host, uint16_t port, const std::string& auto_join_code = "");
    bool JoinByInviteLink(const std::string& link_or_addr, bool is_auto_reconnect = false);
    void LeaveCurrentServer();
    void CancelAutoReconnect();
    void RetryAutoReconnectNow();
    void SetLastSelectedGuild(uint64_t guild_id);
    void Disconnect(bool preserve_voice_resume = false);

    // Gera um link gabcord://join/... compartilhável para qualquer guild (pronto para colar no WhatsApp/Steam)
    std::string BuildShareableInviteLink(uint64_t guild_id) const;

    // Autenticação de conta (email+senha+código de 6 dígitos, Google OAuth PKCE, persistência da sessão)
    void EnsureAuthBackendConnected();
    void AuthRegister(const std::string& email, const std::string& handle,
                      const std::string& display_name, const std::string& password);
    void AuthVerifyCode(const std::string& email, const std::string& code);
    void AuthResendCode(const std::string& email);
    void AuthLogin(const std::string& email, const std::string& password);
    void AuthStartGoogleLogin(const std::string& desired_handle = "");
    void AuthCancelGoogleLogin();
    void AuthLogout();
    void ClearAuthFeedback();
    AuthServerConfig GetAuthConfig() const;
    void UpdateAuthConfig(const AuthServerConfig& cfg);

    // Sistema de amigos
    void SendFriendRequest(const std::string& handle_or_email);
    void RespondFriendRequest(uint64_t account_id, bool accept);
    void RemoveFriend(uint64_t account_id);

    // Cargos e moderação (aplicados no servidor; o dono do app é totalmente imune e onipotente)
    void CreateRole(uint64_t guild_id, const std::string& name, uint32_t color, uint32_t permissions, bool hoist);
    void UpdateRole(uint64_t guild_id, const RoleInfo& role);
    void DeleteRole(uint64_t guild_id, uint64_t role_id);
    void MoveRole(uint64_t guild_id, uint64_t role_id, int direction); // +1 sobe, -1 desce
    void AssignRole(uint64_t guild_id, uint64_t target_account_id, uint64_t role_id, bool assign);
    void ModerateMember(uint64_t guild_id, uint32_t target_peer_id, uint64_t target_account_id,
                        const std::string& action, const std::string& reason = "");
    bool DeleteChatMessage(uint64_t guild_id, uint64_t channel_id, uint64_t message_id);

    // Ações de guild / canal / chat
    void CreateGuild(const std::string& name, uint32_t accent_color, bool open_to_all);
    void JoinGuild(const std::string& invite_code);
    void DeleteGuild(uint64_t guild_id);
    void CreateChannel(uint64_t guild_id, const std::string& name, ChannelType type, const std::string& topic = "");
    void UpdateChannel(uint64_t guild_id, uint64_t channel_id, const std::string& name, const std::string& topic);
    void DeleteChannel(uint64_t guild_id, uint64_t channel_id);
    void SendChatMessage(uint64_t guild_id, uint64_t channel_id, const std::string& content, uint64_t reply_to_id = 0);
    bool EditChatMessage(uint64_t guild_id, uint64_t channel_id, uint64_t message_id, const std::string& new_content);
    bool PinChatMessage(uint64_t guild_id, uint64_t channel_id, uint64_t message_id);
    void ToggleMessageReaction(uint64_t guild_id, uint64_t channel_id, uint64_t message_id, const std::string& emoji);
    void SendTypingIndicator(uint64_t guild_id, uint64_t channel_id);
    // tail_only: na reconexão pede só as últimas mensagens e mescla com o que já está na tela
    void RequestHistory(uint64_t guild_id, uint64_t channel_id, bool tail_only = false);
    // Pede a página anterior (before_id) quando o usuário rola até o topo. false = nada a pedir agora.
    bool RequestOlderHistory(uint64_t guild_id, uint64_t channel_id);

    // Transferências de arquivo no chat por streaming, até 100 MB cada (stream binário de 256 KiB com RAM O(1) sobre 'VLF1')
    std::string UploadChatFile(uint64_t guild_id, uint64_t channel_id, const std::string& local_path,
                               const std::string& caption = "");
    std::string DownloadChatFile(const ChatAttachment& att, const std::string& custom_dest_path = "");
    static bool CheckUploadFile(const std::string& local_path, uint64_t& out_size, std::string& out_error);
    void CancelFileTransfer(const std::string& transfer_id);
    void DismissFileTransfer(const std::string& transfer_id);
    bool RetryFileTransfer(const std::string& transfer_id); // põe de novo na fila uma que falhou
    std::vector<FileTransferProgress> GetFileTransfers() const;
    std::string GetDownloadedFilePath(const std::string& file_id, bool verify_on_disk = false) const;

    // Ações de voz e stream
    void JoinVoiceChannel(uint64_t guild_id, uint64_t channel_id);
    void LeaveVoiceChannel();
    void SetMuted(bool muted);
    void SetDeafened(bool deafened);
    bool IsMuted() const { return audio_.IsMuted(); }
    bool IsDeafened() const { return audio_.IsDeafened(); }

    // Em caso de recusa, `why` recebe o motivo já pronto para mostrar na tela
    bool StartScreenShare(const StreamSettings& settings, std::string* why = nullptr);
    // Conexão pelo retransmissor da nuvem: a transmissão sai limitada a 60 FPS e 3,8 Mbps
    bool IsRelayConnection() const { return relay_mode_.load(std::memory_order_relaxed); }
    // Testes: o servidor local conta como o servidor oficial (onde os amigos veem quem está conectado)
    static void TreatServerAsOfficialForTests(bool on);
    void StopScreenShare();
    // Troca qualidade, monitor ou som com a transmissão no ar, sem tirar quem está assistindo
    bool ChangeScreenShare(const StreamSettings& settings);
    void WatchStream(uint32_t streamer_id); // 0 = parar de assistir
    // only_covered: a janela continua aberta, mas outra a tapa (conta da tela ou DXGI_STATUS_OCCLUDED). Para de
    // decodificar como antes, mas não pede ao servidor para cortar o vídeo: a conta de "tapada" pode errar
    // (sobreposição sem estilo transparente, jogo em tela cheia exclusiva no outro monitor)
    void SetWindowVisible(bool visible, bool only_covered = false);
    void ReleaseHiddenMemory(); // solta da RAM o que é fácil de refazer (janela escondida)
    // A interface avisa se a aba Amigos está na tela (decide o ritmo das consultas à nuvem)
    void SetFriendsViewOpen(bool open);
    // O vídeo da transmissão está aparecendo agora? Fora da tela ele chega, mas não é decodificado (o som continua)
    void SetStreamVideoVisible(bool visible);
    // A interface lê o quadro direto da placa de vídeo (textura compartilhada): o decodificador não copia para a CPU
    void SetGpuFrameSharing(bool on) { gpu_frame_sharing_.store(on, std::memory_order_relaxed); }
    uint32_t StreamKeyframeRequests() const { return pli_rx_count_.load(std::memory_order_relaxed); } // recebidos de quem assiste
    uint32_t RemoteStreamViewers() const { return remote_stream_viewers_.load(std::memory_order_relaxed); }

    // Câmera na call (webcam ou qualquer câmera). Só liga dentro de um canal de voz; pode ficar junto com a tela.
    static std::vector<CameraDeviceInfo> EnumerateCameras();
    bool StartCamera();
    void StopCamera();
    bool IsCameraOn() const { return camera_mode_.load() == kCameraModeCall; }
    // Prévia nas configurações, sem estar na call e sem enviar nada
    void StartCameraTest();
    void StopCameraTest();
    // A interface avisa a cada quadro se a tela da call (grade de câmeras) está à vista.
    // Fora dela o servidor não manda as câmeras e nenhum decodificador fica ligado.
    void SetCameraGridVisible(bool visible);
    // Quadros novos desde a última chamada (id do peer -> quadro). A própria câmera vem com id kLocalCameraKey.
    bool ConsumeCameraFrames(std::vector<std::pair<uint32_t, DecodedNv12Frame>>& out);
    CameraStatus GetCameraStatus() const;
    bool CameraDecodeRunning() const { return cam_rx_enabled_.load(); }
    size_t ActiveCameraDecoders() const { return cam_decoder_count_.load(); }
    bool CameraThreadRunning() const { return camera_thread_running_.load(); }
    static constexpr uint32_t kLocalCameraKey = 0;
    // Soundboard do grupo: sons padrão (sintetizados) + sons personalizados guardados no servidor
    void RequestSoundboard(uint64_t guild_id);                       // pede a lista (o servidor avisa mudanças depois)
    bool HasSoundboardList(uint64_t guild_id) const;
    std::vector<SoundboardSoundInfo> GetSoundboardSounds(uint64_t guild_id) const;
    bool AddSoundboardSound(uint64_t guild_id, const std::string& file_utf8, const std::string& name,
                            const std::string& emoji, std::string& out_error);
    void DeleteSoundboardSound(uint64_t guild_id, const std::string& sound_id);
    // key = "builtin:..." ou id de som do grupo. Devolve "" se tocou (ou vai tocar ao terminar de baixar) ou o motivo
    std::string PlaySoundboard(uint64_t guild_id, const std::string& key);
    bool ConsumeSoundboardNotice(std::string& out_msg, bool& out_is_error);

    AudioEngine& Audio() { return audio_; }
    const AudioEngine& Audio() const { return audio_; }

    void TickUi();

    // Snapshot versionado sem cópia para quadros de interface sem alocação (GetSnapshot() devolve uma cópia para quem chama/testes)
    std::shared_ptr<const ClientSnapshot> GetSnapshotPtr() const;
    ClientSnapshot GetSnapshot() const;
    uint64_t StateVersion() const { return state_version_.load(std::memory_order_acquire); }
    struct NetStats { uint32_t rtt_ms = 0; uint32_t jitter_ms = 0; uint8_t loss_pct = 0; };
    NetStats LiveNetStats() const {
        return NetStats{rtt_ms_.load(std::memory_order_relaxed), jitter_ms_.load(std::memory_order_relaxed),
                        packet_loss_pct_.load(std::memory_order_relaxed)};
    }
    std::shared_ptr<const ChannelMessageSnapshot> GetChannelMessagesPtr(uint64_t channel_id) const;
    std::vector<ChatMessage> GetChannelMessages(uint64_t channel_id) const;
    void SetUiWakeWindow(HWND hwnd, uint32_t wake_msg = 0);
    // Sinalizado a cada quadro de stream decodificado: a interface assistindo stream dorme nele
    // em vez de redesenhar sem parar
    HANDLE VideoFrameEvent() const { return video_frame_event_; }
    void ClearUiWakePending();
    bool ConsumeHasUnread(uint64_t channel_id);
    bool HasUnread(uint64_t channel_id) const;
    // "Marcar como lido": apaga a bolinha e o selo de menções e lembra a última mensagem como lida (a linha
    // "NOVAS MENSAGENS" não volta ao abrir). Devolve quantos canais tinham algo não lido
    int MarkChannelsRead(const std::vector<uint64_t>& channel_ids);
    // Recursos que o servidor anunciou no welcome (kServerFeature...); servidor 1.9.1 não anuncia nenhum
    std::vector<std::string> ServerFeatures() const;
    bool ServerHasFeature(const char* name) const;
    uint32_t MentionCount(uint64_t channel_id) const; // menções a você ainda não vistas no canal

    bool ConsumeLatestVideoFrame(DecodedNv12Frame& out_frame);
    VideoTelemetry GetVideoTelemetry() const;
    float GetProcessMemoryMb() const { return mem_mb_.load(); }
    float GetProcessCpuPercent() const { return cpu_pct_.load(); }

    bool HasHwH264Encoder() const;
    bool HasHwHevcEncoder() const;
    bool HasHevcDecoder() const;
    bool ProtocolRegistered() const { return protocol_registered_; }

    // ---- Recursos extras (client_core_extras.cpp) ----
    ExtrasConfig ExtrasSnapshot() const;
    std::string JoinSoundKey() const; // sem copiar o resto das preferências (o painel do soundboard pede a cada quadro)
    // Muda as preferências extras; save_now = false só marca para salvar depois (FlushExtrasIfDirty)
    void UpdateExtras(const std::function<void(ExtrasConfig&)>& fn, bool save_now = true);
    void FlushExtrasIfDirty();
    // Grava config e preferências agora, antes de devolver (o Windows vai encerrar o processo)
    void SaveAllNow();
    int ChannelNotifyMode(uint64_t channel_id) const;
    void SetChannelNotifyMode(uint64_t channel_id, int mode);
    // Canal de texto aberto na tela (0 = nenhum): mensagem dele com a janela em foco não toca som
    void SetViewedChannel(uint64_t channel_id);
    bool IsMatchModeActive() const;
    // Modo leve valendo agora: ligado nas configurações ou, se a pessoa deixou, com um jogo aberto
    // `janela_em_uso`: o ligado sozinho pelo jogo vale só enquanto a pessoa está em outra janela
    bool ModoLeveAtivo(bool janela_em_uso = false) const;
    bool GameIsOpen() const { return !game_name_cache_empty_.load(std::memory_order_relaxed); }
    bool IsStreamerMode() const;
    // Jogo aberto agora ("" = nenhum) e o texto de atividade mandado para os outros
    std::string CurrentGameName() const;
    std::string CurrentActivity() const;
    // "Chamar a galera pra call" (servidor limita a 1 a cada 2 min)
    void SendCallPing();
    // Convite recebido de alguém chamando pra call (UI mostra uma faixa com "Entrar")
    struct CallInvite {
        uint64_t guild_id = 0;
        uint64_t channel_id = 0;
        std::string channel_name;
        std::string guild_name;
        std::string from_name;
        uint32_t until_ms = 0;
    };
    bool GetCallInvite(CallInvite& out) const;
    void DismissCallInvite();
    // Voto na enquete (option = índice da opção)
    void VotePoll(uint64_t guild_id, uint64_t channel_id, uint64_t message_id, int option);
    // Botões do card "Tocando agora" do GABBOT: "pause", "resume", "skip", "stop" ou "volume"
    void SendBotControl(uint64_t guild_id, const std::string& action, int volume = -1);
    // Soundboard: ouvir o som só no seu PC; "" = tocou, senão o motivo
    std::string PreviewSoundboard(uint64_t guild_id, const std::string& key);
    // "Iniciar com o Windows" (HKCU\...\Run); minimized = abre escondido na bandeja
    // Última mensagem lida por canal (linha "Novas mensagens"), guardada em recursos.json
    uint64_t LastReadId(uint64_t channel_id) const;
    void SetLastReadId(uint64_t channel_id, uint64_t message_id);
    // Mensagem que não saiu (sem conexão): a UI mostra "Tentar de novo"
    struct FailedSend {
        uint64_t guild_id = 0;
        uint64_t channel_id = 0;
        uint64_t reply_to_id = 0;
        std::string content;
        uint64_t after_id = 0;  // última mensagem do canal quando esta foi mandada
        bool unsure = false;    // saiu daqui, mas a conexão caiu antes de o servidor confirmar: pode ter chegado
    };
    bool PeekFailedSend(FailedSend& out) const;
    void DropFailedSend();
    void RetryFailedSend();
    static bool IsStartWithWindows();
    static bool SetStartWithWindows(bool enable, bool minimized);

private:
    friend struct RedeTeste; // tests/rede_tests.cpp: manda e confere a voz sem microfone nem caixa de som
    std::function<void(uint32_t sender, uint32_t seq, const uint8_t* data, size_t len)> voice_rx_tap_; // só os testes preenchem
    // Um quadro de 20 ms do microfone, chamado pela thread de captura
    void SendVoiceFrame(const uint8_t* opus, size_t len, uint32_t seq, bool speaking);
    struct VoiceRoute {
        bool connected = false;
        uint32_t pid = 0, tok = 0;
        uint64_t vch = 0;
        Endpoint ep;
    };
    VoiceRoute voice_route_; // só a thread do microfone usa
    friend struct UiVitrine; // tests/ui_vitrine.cpp: monta o estado inventado para desenhar a interface sem servidor
    friend struct SegurancaTeste; // tests/seguranca_tests.cpp: joga mensagens mutadas no leitor do app (fuzz)
    void InitExtras();
    void ShutdownExtras();
    ChatNotifyResult DecideIncomingChatNotifyLocked(const ChatMessage& cm, bool& out_mentioned);
    std::string NotificationBodyFor(const ChatMessage& cm) const;
    // Roda a cada quadro no TickUi, mas só trabalha de tempos em tempos (jogo aberto, ping, ausente...)
    void TickExtras(uint32_t now_ms);
    void ForgetAccountLeftovers(); // saiu da conta: nada dela fica para a próxima
    void NoteFailedSend(uint64_t guild_id, uint64_t channel_id, const std::string& content, uint64_t reply_to_id);
    // Mensagens novas do servidor (call_invite, call_ping_result); true = tratou
    bool HandleExtrasMessage(const std::string& type, const nlohmann::json& msg);
    uint32_t extras_next_game_check_ms_ = 0;
    JoinSoundState extras_join_sound_;
    std::future<std::string> extras_game_scan_;
    uint32_t extras_next_ping_ms_ = 0;
    uint32_t extras_next_idle_check_ms_ = 0;
    uint32_t extras_next_flush_ms_ = 0;
    uint32_t extras_last_ping_sent_ = 0;
    bool extras_auto_away_active_ = false;
    bool extras_was_connected_ = false;
    std::string extras_sent_activity_;
    mutable std::mutex extras_rt_mtx_; // protege os campos abaixo (lidos pela UI)
    std::string extras_game_;
    std::string extras_activity_;
    CallInvite extras_call_invite_;
    std::deque<FailedSend> extras_failed_sends_;
    // Mandadas que o servidor ainda não devolveu. Conexão morta demora até 26 s para ser percebida, e o que era
    // escrito nesse tempo sumia sem aviso
    std::deque<std::pair<FailedSend, uint32_t>> extras_unconfirmed_; // a segunda parte é quando saiu
    void NoteSent(FailedSend m);
    void NoteArrived(uint64_t channel_id, const std::vector<ChatMessage>& msgs); // não chamar com state_mtx_ preso
    void UnconfirmedToFailed(); // a conexão caiu
    void TickSoundboardHotkeys(bool authed);
    std::array<bool, 256> extras_sb_prev_{};
    mutable std::mutex extras_mtx_;
    ExtrasConfig extras_;
    bool extras_dirty_ = false;
    std::atomic<uint64_t> viewed_channel_id_{0};
    std::atomic<bool> game_name_cache_empty_{true}; // nenhum jogo aberto agora

    void ConnectCandidatesWorker(uint64_t connect_gen,
                                 std::vector<std::pair<std::string, uint16_t>> candidates,
                                 std::string auto_join_code,
                                 std::string display_name,
                                 std::string raw_link,
                                 bool auth_handshake_only = false,
                                 bool is_auto_reconnect = false);
    void RunAutoResumeIfNeeded();
    void RunNatDiscoveryWorker(uint16_t tcp_port, uint16_t udp_port);
    void JoinConnectThread();
    void JoinNatThread();
    void StartEmailConfirmListener();
    void StopEmailConfirmListener();
    void StartCloudFriendsLoop();
    void StopCloudFriendsLoop();
    void StartCloudHostRendezvousLoop();
    void StopCloudHostRendezvousLoop();
    void TriggerCloudHostPublishNow();
    bool SendUdpSafe(const void* data, size_t len, const Endpoint& ep);
    bool TryNatPunchConnect(uint64_t connect_gen,
                            const AuthServerConfig& sb_cfg,
                            const std::string& sb_tok,
                            const std::string& self_uuid,
                            const CloudServerHostRecord& cloud_host,
                            const std::string& invite_code,
                            UdpSocket& out_udp,
                            Endpoint& out_host_ep,
                            uint32_t& out_session_id,
                            std::atomic<bool>* cancel_early = nullptr);
    bool TryCloudRelayConnect(uint64_t connect_gen,
                              const AuthServerConfig& sb_cfg,
                              const std::string& sb_tok,
                              const std::string& self_uuid,
                              const std::string& invite_code,
                              std::shared_ptr<SupabaseRelaySession>& out_relay,
                              Endpoint& out_host_ep,
                              uint32_t& out_session_id,
                              std::atomic<bool>* cancel_early = nullptr);
    void ApplySavedPeerAudioPrefsLocked();
    void SaveConfigIfLoaded() const;
    void EditConfig(std::function<void(ClientConfig&)> fn, bool save = true);
    void ApplyPendingConfigEdits();
    void WriteConfigNow() const;
    void PostUiWake() const;
    void BumpStateVersion();
    void InvalidateChannelMsgCacheLocked(uint64_t channel_id);
    void StopAllFileTransfers(bool keep_for_reconnect = false);
    // Falha os envios/downloads que ainda esperam a resposta do servidor (nenhuma thread começou ainda)
    void RequeueWaitingTransfers();
    void StartUploadStreamWorker(const std::string& req_id, const std::string& token, const std::string& file_id);
    void StartDownloadStreamWorker(const std::string& req_id, const std::string& token,
                                   const std::string& file_id, uint64_t expected_size, const std::string& expected_sha);
    void ApplySupabaseAuthResult(const SupabaseAuthResult& r, bool silent_refresh = false);
    void SwapProfileMedia(const std::string& from_uuid, const std::string& to_uuid);
    void RefreshCloudFriendsAsync();
    void RecheckCloudFriendsPace();
    void PingFriendChange(const std::string& other_uuid); // avisa a outra pessoa pelo servidor
    void SyncStreamVideoPause(); // conta ao servidor se a transmissão que assisto está à vista
    void ApplyStreamVisibility(); // junta palco + janela: decide se decodifica e se o servidor corta o vídeo
    void NoteUnreadableSavedLogin(); // token salvo que a DPAPI não abriu: avisa na tela de login, sem apagar
    // Último perfil que a nuvem confirmou; salvar sem mudar nada não gera pedido
    struct CloudProfileSent {
        bool valid = false;
        std::string name;
        uint32_t accent = 0;
        uint32_t banner = 0;
        std::string status;
        std::string bio;
        bool operator==(const CloudProfileSent&) const = default;
    };
    bool PushCloudProfile(CloudProfileSent& last);

    bool SendControl(const nlohmann::json& j);
    // Ação de um clique (apagar, reagir, fixar, votar...): sem conexão avisa, em vez de não acontecer nada
    bool SendAction(const nlohmann::json& j);
    void HandleSoundboardMessage(const std::string& type, const nlohmann::json& msg);
    void TcpRecvLoop();
    void UdpRecvLoop();
    void HandleControlMessage(const nlohmann::json& msg);

    void StreamCaptureLoop(StreamSettings settings);
    void VideoDecodeLoop();
    void EnqueueVideoForDecode(AssembledVideoFrame&& frame);
    void SendVideoPli(uint32_t streamer_id);

    // Câmera (implementação em client_camera.cpp)
    static constexpr int kCameraModeOff = 0;
    static constexpr int kCameraModeTest = 1;
    static constexpr int kCameraModeCall = 2;
    bool StartCameraThreadLocked(int mode);
    void StopCameraThreadLocked();
    void CameraCaptureLoop(int mode, CameraSettings settings);
    void CameraDecodeLoop();
    void HandleCameraFragment(const UdpVideoFragmentHeader& hdr, const uint8_t* payload, size_t payload_len);
    void HandleCameraPli();
    void SendCameraPli(uint32_t sender_id);
    void StopCameraDecodeLocked(); // com cam_view_mtx_ travado
    void StopAllCamera(bool include_test = false); // sai da call / desconecta / fecha o app

    WinsockGuard wsa_;
    ClientConfig config_;
    bool config_loaded_ = false;
    mutable std::recursive_mutex config_mtx_;
    mutable std::mutex config_write_mtx_; // uma gravação do arquivo por vez
    BackgroundFileWriter file_writer_;
    uint32_t config_posted_ms_ = 0;       // só a thread da interface usa
    bool save_stuck_warned_ = false;      // só a thread da interface usa
    std::mutex config_edits_mtx_;
    std::vector<std::function<void(ClientConfig&)>> config_edits_;
    mutable std::atomic<bool> config_dirty_{false};
    std::atomic<unsigned long> ui_thread_id_{0};
    VeloxServer local_server_;
    AudioEngine audio_;

    mutable std::mutex state_mtx_;
    ConnectionState conn_state_ = ConnectionState::Disconnected;
    std::string server_name_;
    std::string status_message_ = "Pronto — crie um servidor ou cole um link de convite";
    std::string connected_host_;
    uint16_t connected_port_ = 0;
    std::string pending_auto_join_code_;
    InviteLinkData last_joined_link_{};
    std::string active_remote_link_;
    bool reconnect_waiting_ = false;
    std::string update_version_;
    std::string update_url_;
    std::string update_sha_;
    std::string update_notes_;
    std::string update_error_;
    std::string update_ready_path_;
    bool update_dismissed_ = false;
    bool update_required_ = false;
    std::atomic<int> update_state_{0};
    uint32_t update_retry_at_ms_ = 0; // download falhou: hora de tentar de novo sozinho (0 = não tenta). Sob state_mtx_
    std::atomic<int> update_progress_{0};
    std::thread update_thread_;
    UpdateDownloadCancel update_cancel_; // o Shutdown aborta o download na hora (antes esperava o download inteiro no join)
    std::string reconnect_target_link_;
    std::string reconnect_target_name_;
    uint32_t next_reconnect_ms_ = 0;
    uint32_t reconnect_attempts_ = 0;
    // Espera até a próxima tentativa: cresce 1,5 s → 3 → 6 → 12 → 24 → 30 s, com variação aleatória (±20%)
    uint32_t NextReconnectDelayMsLocked();
    bool has_saved_local_server_ = false;
    std::atomic<bool> auto_resume_pending_{false};
    uint32_t self_peer_id_ = 0;
    uint32_t udp_token_ = 0;
    uint16_t server_udp_port_ = 0;
    uint64_t active_voice_guild_id_ = 0;
    uint64_t active_voice_channel_id_ = 0;
    uint32_t voice_joined_at_ms_ = 0;
    uint64_t resume_voice_guild_id_ = 0;
    uint64_t resume_voice_channel_id_ = 0;
    std::atomic<uint32_t> watching_streamer_id_{0}; // escrito sob state_mtx_, lido sem trava no caminho de cada pacote UDP
    uint32_t dismissed_streamer_id_ = 0;
    std::atomic<uint32_t> watch_gen_{0};

    bool nat_discovering_ = false;
    NatDiscoveryResult nat_result_{};
    std::thread nat_thread_;

    std::vector<GuildInfo> guilds_;
    std::vector<PeerInfo> peers_;
    std::unordered_map<uint64_t, std::vector<ChatMessage>> messages_;
    std::vector<std::string> server_features_; // do welcome (state_mtx_)
    std::unordered_map<uint64_t, bool> unread_channels_;
    std::unordered_map<uint64_t, uint32_t> mention_counts_;
    std::deque<std::string> pending_notifications_;
    std::unordered_set<std::string> online_saved_codes_;
    struct TypingEntry {
        uint32_t peer_id = 0;
        std::string username;
        uint32_t expires_ms = 0;
    };
    std::unordered_map<uint64_t, std::vector<TypingEntry>> typing_state_;
    uint32_t last_typing_sent_ms_ = 0;
    uint64_t last_typing_channel_ = 0;
    std::string pending_flash_title_;
    std::string pending_flash_body_;
    bool has_pending_flash_ = false;
    bool friends_known_ = false; // a primeira lista depois de entrar não é novidade
    // Troca a lista de amigos e avisa de pedido novo e de pedido aceito. Chamar com state_mtx_; true = algo mudou
    bool ApplyFriendsLocked(std::vector<FriendEntry> friends, std::vector<FriendRequestEntry> requests);

    // Snapshot versionado sem cópia e cache de mensagens de chat por canal
    std::atomic<uint64_t> state_version_{1};
    std::atomic<HWND> wake_hwnd_{nullptr};
    std::atomic<uint32_t> wake_msg_{0};
    mutable std::atomic<bool> wake_posted_{false};
    mutable std::mutex snap_cache_mtx_;
    mutable uint64_t cached_snap_ver_ = 0;
    mutable std::shared_ptr<const ClientSnapshot> cached_snap_;
    mutable std::unordered_map<uint64_t, std::shared_ptr<const ChannelMessageSnapshot>> cached_channel_msgs_;
    std::unordered_map<uint64_t, bool> history_has_more_;      // sob state_mtx_
    std::unordered_set<uint64_t> history_older_pending_;       // página antiga já pedida, esperando resposta
    uint64_t channel_msg_ver_seq_ = 1;

    // Estado do cliente de autenticação e amigos
    AuthServerConfig auth_config_{};
    bool authenticated_ = false;
    bool auth_busy_ = false;
    bool auth_needs_verification_ = false;
    std::string auth_pending_email_;
    std::string auth_feedback_msg_;
    bool auth_feedback_is_error_ = false;
    AccountProfile self_account_{};
    std::string cloud_access_token_;
    int64_t cloud_token_refresh_at_ms_ = 0;
    std::vector<FriendEntry> friends_;
    std::vector<FriendRequestEntry> friend_requests_;

    std::atomic<bool> google_oauth_active_{false};
    std::atomic<bool> google_oauth_cancel_{false};
    CloudThread google_oauth_thread_;
    CloudThread cloud_auth_thread_;
    std::atomic<bool> email_confirm_cancel_{false};
    CloudThread email_confirm_thread_;
    std::atomic<bool> cloud_friends_running_{false};
    std::atomic<bool> cloud_friends_poll_now_{false};
    std::atomic<bool> cloud_friends_recheck_{false};   // o ritmo mudou: refaz a conta do próximo prazo
    std::atomic<bool> friends_view_open_{false};
    std::atomic<bool> server_friend_events_{false}; // o servidor avisa de amizade mudada (welcome.friend_events)
    std::atomic<bool> on_official_server_{false};   // conexão atual é no servidor oficial, onde estão os amigos
    std::atomic<uint32_t> friends_event_ms_{0};      // aviso de amizade mudada ainda não conferido (0 = nenhum)
    std::atomic<uint32_t> cloud_profile_dirty_ms_{0}; // hora da última edição do perfil ainda não gravada na nuvem
    std::mutex cloud_friends_wake_mtx_;            // a thread de amigos dorme até o próximo prazo
    std::condition_variable cloud_friends_wake_cv_;
    CloudThread cloud_friends_thread_;
    // Pedido, resposta e remoção de amizade em andamento; só a thread da interface mexe na lista
    std::vector<std::unique_ptr<CloudThread>> friend_jobs_;
    void RunFriendJob(std::function<void()> fn);
    void StopFriendJobs();
    std::atomic<bool> cloud_host_running_{false};
    std::atomic<bool> cloud_host_publish_now_{false};
    std::atomic<bool> host_is_failover_{false};
    std::string failover_invite_code_;
    std::string pending_handoff_link_;
    std::thread cloud_host_thread_;
    std::vector<std::string> published_host_codes_;
    std::mutex published_codes_mtx_;
    bool FlushDirtyCloudWorkOnce(const AuthServerConfig& cfg, const std::string& tok, const std::string& uuid);
    void StopFailoverHostIfRunning();

    // Soundboard (client_core_soundboard.cpp)
    mutable std::mutex sb_mtx_;
    std::unordered_map<uint64_t, std::vector<SoundboardSoundInfo>> sb_lists_;
    std::unordered_map<std::string, SoundPcm> sb_pcm_cache_;       // id do som -> PCM já decodificado
    std::unordered_map<std::string, SoundPcm> sb_pending_add_pcm_; // pedido de envio -> PCM (vira cache quando o servidor aceitar)
    std::string sb_pending_play_id_;                                // som esperando download para tocar
    uint32_t sb_pending_play_ms_ = 0;
    std::deque<std::pair<std::string, bool>> sb_notices_;          // (mensagem, é erro)
    uint32_t sb_req_seq_ = 0;

    // Cache de mídia de perfil (próprio e peers remotos, indexado por hash hex de 64 bits)
    mutable std::mutex media_mtx_;
    std::string self_avatar_hash_;
    std::string self_banner_hash_;
    std::vector<uint8_t> self_avatar_bytes_;
    std::vector<uint8_t> self_banner_bytes_;
    std::unordered_map<std::string, std::vector<uint8_t>> media_bytes_;
    std::unordered_set<std::string> media_requested_;
    std::atomic<uint32_t> media_arrivals_{0};
    std::unordered_set<std::string> media_on_disk_; // soltas da RAM, relidas do disco se precisar de novo

    // Transferências de arquivo no chat por streaming: fila, 2 envios e 2 downloads por vez
    struct ActiveTransfer {
        FileTransferProgress info;
        std::string expected_sha256;
        std::atomic<bool> cancel{false};
        std::atomic<bool> done{false};
        std::thread worker;
        nlohmann::json init;      // pedido que vai ao servidor quando chegar a vez (com transfer_mtx_)
        bool user_cancel = false; // a pessoa desistiu (e não a conexão que caiu)
        int attempts = 0;
    };
    std::shared_ptr<ActiveTransfer> RequeueCopy(const ActiveTransfer& t);
    void EnqueueTransfer(const std::shared_ptr<ActiveTransfer>& tr);
    void StartQueuedTransfer(const std::shared_ptr<ActiveTransfer>& tr);
    void TransferPumpLoop();
    std::thread transfer_pump_;
    std::condition_variable transfer_cv_;
    bool transfer_stop_ = false; // com transfer_mtx_
    mutable std::mutex transfer_mtx_;
    std::vector<std::shared_ptr<ActiveTransfer>> file_transfers_;
    std::unordered_map<std::string, std::string> downloaded_files_; // file_id -> caminho local
    std::atomic<bool> has_file_transfers_{false};
    std::atomic<bool> has_downloaded_files_{false};

    // Rede
    std::atomic<uint64_t> connect_gen_{0};
    std::thread connect_thread_;
    std::atomic<bool> net_running_{false};
    TcpSocket tcp_;
    ControlSender control_out_;
    UdpSocket udp_;
    std::mutex udp_send_mtx_;
    std::mutex udp_cipher_mtx_;
    std::shared_ptr<UdpCipher> udp_cipher_;   // chave AES-GCM da voz/vídeo recebida do servidor pelo TLS
    uint32_t udp_cipher_pid_ = 0;
    std::string tls_pin_for_session_;         // pin TLS do servidor atual (vazio fora do servidor oficial)
    Endpoint server_udp_ep_{};
    bool using_rudp_tunnel_ = false;
    bool using_cloud_relay_ = false;
    std::atomic<bool> relay_mode_{false};
    std::mutex rudp_mtx_;
    std::shared_ptr<RudpPeer> rudp_client_;
    std::shared_ptr<SupabaseRelaySession> relay_client_;
    std::mutex relay_rx_mtx_;
    std::condition_variable relay_rx_cv_;
    std::deque<std::pair<Endpoint, std::vector<uint8_t>>> relay_rx_queue_;
    std::thread tcp_thread_;
    std::thread udp_thread_;

    std::atomic<uint32_t> rtt_ms_{0};
    std::atomic<uint32_t> jitter_ms_{0};
    std::atomic<uint8_t> packet_loss_pct_{0};
    std::atomic<uint32_t> last_tcp_rx_ms_{0};
    uint32_t last_ping_sent_ms_ = 0;
    bool last_reported_speaking_ = false;
    HANDLE video_frame_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    void HotkeyToggleMute();   // ações dos atalhos globais (tabela no TickUi)
    void HotkeyToggleDeafen();
    uint32_t last_mem_check_ms_ = 0;
    uint64_t prev_proc_cpu_100ns_ = 0;
    uint64_t prev_sys_time_100ns_ = 0;
    std::atomic<float> mem_mb_{0.0f};
    std::atomic<float> cpu_pct_{0.0f};

    // Compartilhamento de tela de saída
    std::atomic<bool> streaming_active_{false};
    std::atomic<bool> local_preview_enabled_{false};
    std::atomic<bool> window_visible_{true};
    std::atomic<bool> stream_video_visible_{true};  // decodifica a transmissão (palco na tela e janela à vista)
    std::atomic<bool> stream_on_stage_{true};       // a interface mostra a transmissão (palco da call ou tela cheia)
    std::atomic<bool> window_covered_{false};       // escondida só por estar tapada (não minimizada nem na bandeja)
    std::atomic<bool> gpu_frame_sharing_{false};
    std::atomic<uint32_t> remote_stream_viewers_{0};       // todos que assistem a minha transmissão (o som vai para todos)
    std::atomic<uint32_t> remote_stream_video_viewers_{0}; // quem está vendo a imagem (servidor antigo: igual ao de cima)
    std::atomic<bool> server_stream_pause_{false};         // o servidor entende stream_video (welcome.stream_video_pause)
    std::atomic<bool> stream_video_paused_sent_{false};    // o servidor sabe que escondi a transmissão
    std::atomic<bool> force_keyframe_{false};
    std::atomic<bool> fallback_h264_requested_{false};
    std::atomic<uint32_t> pli_rx_count_{0};
    KeyframeRequestMerger kf_request_merger_;
    void OnStreamKeyframeRequested();
    std::atomic<uint32_t> watching_started_ms_{0};
    std::atomic<uint32_t> last_video_rx_ms_{0};
    std::atomic<uint32_t> last_video_decoded_ms_{0};
    std::thread stream_thread_;
    std::mutex stream_ctl_mtx_;
    std::mutex stream_wake_mtx_;            // acorda a thread do stream ociosa (espectador chegou, prévia, parou)
    std::condition_variable stream_wake_cv_;
    StreamSettings stream_change_;          // pedido de troca ao vivo (protegido por stream_wake_mtx_)
    std::atomic<bool> stream_change_pending_{false};
    void StartStreamAudio();
    void WakeStreamThread(); // liga/desliga do compartilhamento (interface e thread TCP podem chamar ao mesmo tempo)
    void StopScreenShareLocked();
    // Câmera/compartilhamento ligados quando a conexão caiu: religa sozinho depois de voltar à call
    std::atomic<bool> resume_camera_{false};
    std::atomic<bool> resume_stream_{false};
    void RestoreMediaAfterReconnect();

    // Pipeline de decodificação de vídeo
    std::atomic<bool> decode_running_{false};
    std::thread decode_thread_;
    std::mutex decode_q_mtx_;
    std::condition_variable decode_q_cv_;
    std::deque<AssembledVideoFrame> decode_queue_;
    bool decode_wait_keyframe_ = false;            // sob decode_q_mtx_: quadro jogado fora/quebrado, só volta no próximo quadro-chave
    DecodeBacklog decode_backlog_;                 // sob decode_q_mtx_
    KeyframePacer decode_kf_pacer_;                // sob decode_q_mtx_: quando repetir o pedido de quadro-chave
    std::atomic<uint32_t> last_decode_pli_ms_{0};  // limita o pedido de quadro-chave a um a cada 600 ms
    void RequestStreamKeyframeThrottled();

    std::mutex latest_frame_mtx_;
    DecodedNv12Frame latest_frame_;
    bool has_new_frame_ = false;

    mutable std::mutex telem_mtx_;
    VideoTelemetry telem_{};

    // Câmera local: thread só existe com a câmera ligada (ou em teste)
    std::mutex camera_ctl_mtx_;
    std::atomic<int> camera_mode_{0};
    std::atomic<bool> camera_thread_running_{false};
    std::thread camera_thread_;
    std::atomic<uint32_t> camera_viewers_{0};
    std::atomic<bool> camera_force_kf_{false};
    std::atomic<uint32_t> camera_pli_count_{0};
    std::atomic<bool> camera_preview_wanted_{false};
    mutable std::mutex camera_status_mtx_;
    CameraStatus camera_status_{};

    // Câmeras recebidas: remontagem no thread de UDP, decodificação num thread só, ligado só com a grade à vista
    struct CameraRxPeer {
        VideoReassembler reassembler;
        std::deque<AssembledVideoFrame> queue;
        bool wait_keyframe = false; // fila transbordou: descarta até o próximo quadro-chave
        KeyframePacer kf_pacer;
        DecodeBacklog backlog;
    };
    std::mutex cam_rx_mtx_;
    std::condition_variable cam_rx_cv_;
    std::unordered_map<uint32_t, CameraRxPeer> cam_rx_;
    std::atomic<bool> cam_rx_enabled_{false};
    std::atomic<size_t> cam_decoder_count_{0};
    std::thread cam_decode_thread_;
    std::mutex cam_view_mtx_;
    uint64_t cam_view_key_ = 0; // canal de voz para o qual o "camera_view" ligado foi avisado (0 = desligado)
    std::mutex cam_frames_mtx_;
    std::unordered_map<uint32_t, DecodedNv12Frame> cam_frames_;
    std::vector<DecodedNv12Frame> cam_free_frames_; // sob cam_frames_mtx_: quadros já mostrados, reaproveitados (sem alocar por quadro)
    DecodedNv12Frame TakeFreeCamFrameLocked();

    void EnsureVideoCodecCapsProbed() const;
    mutable std::once_flag codec_caps_once_;
    mutable bool has_hw_h264_enc_ = false;
    mutable bool has_hw_hevc_enc_ = false;
    mutable bool has_hevc_dec_ = false;
    bool protocol_registered_ = false;
};

} // namespace velox
