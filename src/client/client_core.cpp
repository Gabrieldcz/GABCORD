#include "client/client_core.hpp"
#include "client/friend_list.hpp"
#include "audio/voice_note.hpp"
#include "client/profile_merge.hpp"
#include "client/link_watchdog.hpp"
#include "client/cloud_poll_policy.hpp"
#include "common/realtime_thread.hpp"
#include "video/driver_thread_rescue.hpp"
#include "video/video_load_guard.hpp"
#include "client/media_cache.hpp"
#include "common/app_paths.hpp"
#include "common/global_keys.hpp"
#include "common/app_version.hpp"
#include "client/app_updater.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>

namespace velox {

namespace {
std::atomic<bool> g_official_for_tests{false}; // ClientCore::TreatServerAsOfficialForTests

bool ReadBinaryFile(const std::string& path, size_t max_bytes, std::vector<uint8_t>& out) {
    out.clear();
    std::ifstream f(PathFromUtf8(path), std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    auto sz = f.tellg();
    if (sz <= 0 || static_cast<size_t>(sz) > max_bytes) return false;
    out.resize(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    return static_cast<bool>(f.read(reinterpret_cast<char*>(out.data()), sz));
}

void WriteOrDeleteBinaryFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) {
        DeleteFileUtf8(path);
        return;
    }
    WriteFileAtomicUtf8(path, bytes.data(), bytes.size());
}

} // namespace

ClientCore::ClientCore() = default;

ClientCore::~ClientCore() {
    Shutdown();
    if (video_frame_event_) CloseHandle(video_frame_event_);
}

void ClientCore::Initialize() {
    config_.Load();
    auth_config_.Load();
    config_loaded_ = true;
    NoteUnreadableSavedLogin();
    InitExtras();
    protocol_registered_ = RegisterGabcordUrlProtocol();

    // Carrega o avatar e o banner locais salvos (PNG/JPG/GIF) de %LOCALAPPDATA%\GABCORD\media
    {
        std::vector<uint8_t> av, bn;
        bool has_av = ReadBinaryFile(GetAvatarCachePath(), kMaxProfileGifBytes, av);
        bool has_bn = ReadBinaryFile(GetBannerCachePath(), kMaxProfileGifBytes, bn);
        std::lock_guard<std::mutex> lk(media_mtx_);
        if (has_av && !av.empty()) {
            self_avatar_hash_ = ComputeMediaHashHex(av.data(), av.size());
            self_avatar_bytes_ = std::move(av);
        }
        if (has_bn && !bn.empty()) {
            self_banner_hash_ = ComputeMediaHashHex(bn.data(), bn.size());
            self_banner_bytes_ = std::move(bn);
        }
    }

    // A sondagem dos codecs de hardware do Media Foundation fica adiada, sob demanda, via EnsureVideoCodecCapsProbed()
    // para a inicialização nunca puxar MFPlat.DLL / Windows.Media.dll / D3D10Warp.dll nem threads de trabalho do MF!

    audio_.Start(config_.audio, [this](const uint8_t* opus, size_t len, uint32_t seq, bool speaking) {
        SendVoiceFrame(opus, len, seq, speaking);
    });

    StartVideoDecodeThread();

    // Modo de servidor oficial único 24/7: migra qualquer favorito legado de host local ou de servidor desatualizado
    // direto para o GABCORD Squad em Vinhedo, para todo usuário SEMPRE cair exatamente na mesma sala!
    if (kSingleOfficialServerMode && kCompiledDedicatedServerHost[0] != '\0') {
        std::lock_guard<std::mutex> lk(state_mtx_);
        has_saved_local_server_ = false;
        bool migrated = false;
        if (config_.auto_host_local) { config_.auto_host_local = false; migrated = true; }
        if (config_.active_server_mode != "remote") { config_.active_server_mode = "remote"; migrated = true; }
        if (config_.last_host != kCompiledDedicatedServerHost) { config_.last_host = kCompiledDedicatedServerHost; migrated = true; }
        if (config_.last_port != kCompiledDedicatedServerPort) { config_.last_port = kCompiledDedicatedServerPort; migrated = true; }
        if (config_.last_invite_link != kCompiledDedicatedInviteLink) { config_.last_invite_link = kCompiledDedicatedInviteLink; migrated = true; }
        if (config_.recent_servers.size() != 1 || config_.recent_servers[0].link != kCompiledDedicatedInviteLink) {
            config_.recent_servers.clear();
            config_.RememberServer(kCompiledDedicatedServerName, kCompiledDedicatedInviteLink, 0x5865F2u);
            if (!config_.recent_servers.empty()) {
                config_.recent_servers[0].pinned = true;
                config_.recent_servers[0].last_transport = "direct";
            }
            migrated = true;
        }
        if (migrated) SaveConfigIfLoaded();
    } else {
        // Verifica se esta máquina já tem guilds de servidor local salvas (nunca inicia nada antes de autenticar!)
        std::lock_guard<std::mutex> lk(state_mtx_);
        has_saved_local_server_ = HasSavedLocalServerFile();
    }

    // Inicialização direta instantânea: se existe um refresh token do Supabase salvo, restaura o estado autenticado
    // de forma síncrona ANTES do quadro 1, para o usuário abrir direto no app principal (sem piscar a tela de login!),
    // enquanto renova o access token da nuvem em silêncio, em segundo plano.
    AuthServerConfig cfg_copy = GetAuthConfig();
    std::string saved_ref;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        saved_ref = config_.supabase_refresh_token;
    }
    if (cfg_copy.HasSupabaseConfigured() && !saved_ref.empty()) {
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            authenticated_ = true;
            auth_busy_ = false;
            auth_needs_verification_ = false;
            auth_feedback_msg_.clear();
            auth_feedback_is_error_ = false;
            self_account_.account_id = config_.cached_account_id != 0
                ? config_.cached_account_id
                : (!config_.cached_cloud_uuid.empty() ? UuidToAccountId(config_.cached_cloud_uuid) : 0);
            self_account_.cloud_uuid = config_.cached_cloud_uuid;
            self_account_.email = config_.saved_email;
            self_account_.handle = config_.cached_handle;
            self_account_.display_name = config_.username.empty() ? "Jogador" : config_.username;
            self_account_.email_verified = true;
            self_account_.is_app_owner = config_.cached_is_app_owner;
            if (config_.auto_host_local || !config_.last_invite_link.empty()) {
                status_message_ = "Restaurando conexão...";
            }
            BumpStateVersion();
        }
        cloud_auth_thread_.Start([this, cfg_copy, saved_ref]() {
            SupabaseAuthResult r = SupabaseRefreshSession(cfg_copy, saved_ref);
            ApplySupabaseAuthResult(r, true);
        });
    } else if (!cfg_copy.HasSupabaseConfigured() &&
               (!cfg_copy.auth_server_host.empty() || cfg_copy.HasEmailProvider() || cfg_copy.HasGoogleOAuth())) {
        EnsureAuthBackendConnected();
    }
}

void ClientCore::NoteUnreadableSavedLogin() {
    bool unreadable = false;
    {
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        unreadable = config_.HasUnreadableSecrets() && config_.supabase_refresh_token.empty();
    }
    if (!unreadable) return;
    // client.json de outro usuário do Windows (ou a DPAPI falhou): o login guardado não abre. Não apaga nada
    // (volta a valer se abrir no usuário certo) e diz por que está pedindo para entrar de novo
    AppendAppLog("[Config] Token salvo não abriu (DPAPI): pedindo login de novo, sem apagar o salvo");
    std::lock_guard<std::mutex> lk(state_mtx_);
    auth_feedback_msg_ = "O login salvo neste PC não abriu neste usuário do Windows. Entre de novo na sua conta.";
    auth_feedback_is_error_ = true;
    BumpStateVersion();
}

void ClientCore::StartVideoDecodeThread() {
    if (decode_running_.exchange(true)) return;
    DriverThreadRescue::Prepare(); // a guardiã nasce agora, com a CPU folgada, e dorme até a primeira abertura
    decode_thread_ = std::thread(&ClientCore::VideoDecodeLoop, this);
}

void ClientCore::SendVoiceFrame(const uint8_t* opus, size_t len, uint32_t seq, bool speaking) {
    if (!net_running_.load()) return;
    // Para onde mandar a voz. A thread do microfone não espera a trava do estado (a interface e a gravação das
    // configurações em disco podem segurá-la por muito tempo): se estiver ocupada, usa o destino do quadro anterior
    VoiceRoute& route = voice_route_;
    if (std::unique_lock<std::mutex> lk(state_mtx_, std::try_to_lock); lk.owns_lock()) {
        route.connected = conn_state_ == ConnectionState::Connected;
        route.pid = self_peer_id_;
        route.tok = udp_token_;
        route.vch = active_voice_channel_id_;
        route.ep = server_udp_ep_;
    }
    const uint32_t pid = route.pid, tok = route.tok;
    const Endpoint& ep = route.ep;
    if (!route.connected || route.vch == 0 || !ep.valid) return;

    UdpAudioPacketHeader hdr{};
    hdr.type = UdpPacketType::VoiceAudio;
    hdr.flags = speaking ? kAudioFlagSpeaking : 0;
    hdr.payload_len = static_cast<uint16_t>(len);
    hdr.sender_id = pid;
    hdr.udp_token = tok;
    hdr.seq = seq;
    hdr.timestamp_ms = NowSteadyMs();

    uint8_t pkt[kMaxUdpDatagramBytes];
    const size_t pkt_len = SerializeUdpAudioInto(hdr, opus, len, pkt, sizeof(pkt));
    if (pkt_len > 0) {
        SendUdpSafe(pkt, pkt_len, ep);
    }
}

void ClientCore::EnsureVideoCodecCapsProbed() const {
    std::call_once(codec_caps_once_, [this]() {
        has_hw_h264_enc_ = MfVideoEncoder::IsHardwareEncoderAvailable(VideoCodec::H264);
        has_hw_hevc_enc_ = MfVideoEncoder::IsHardwareEncoderAvailable(VideoCodec::HEVC);
        has_hevc_dec_ = MfVideoDecoder::IsCodecSupported(VideoCodec::HEVC);
    });
}

bool ClientCore::HasHwH264Encoder() const {
    EnsureVideoCodecCapsProbed();
    return has_hw_h264_enc_;
}

bool ClientCore::HasHwHevcEncoder() const {
    EnsureVideoCodecCapsProbed();
    return has_hw_hevc_enc_;
}

bool ClientCore::HasHevcDecoder() const {
    EnsureVideoCodecCapsProbed();
    return has_hevc_dec_;
}

void ClientCore::Shutdown() {
    update_cancel_.Cancel();
    if (update_thread_.joinable()) update_thread_.join();
    AuthCancelGoogleLogin();
    StopEmailConfirmListener();
    StopAllFileTransfers();
    StopCloudHostRendezvousLoop();
    // Login ainda em andamento primeiro: quando dá certo ele mesmo abre a thread de amigos
    google_oauth_thread_.Join();
    cloud_auth_thread_.Join();
    StopFriendJobs();
    StopCloudFriendsLoop();
    StopAllCamera(true);
    StopScreenShare();
    Disconnect();
    StopLocalHost();
    JoinConnectThread();
    JoinNatThread();

    if (decode_running_.exchange(false)) {
        decode_q_cv_.notify_all();
        if (decode_thread_.joinable()) decode_thread_.join();
    }
    audio_.Stop();
    SaveAllNow(); // todas as threads já pararam: aplica o que ficou na fila e grava de uma vez
}

void ClientCore::SaveAllNow() {
    ShutdownExtras();
    ApplyPendingConfigEdits();
    if (config_loaded_) WriteConfigNow();
}

void ClientCore::SetUiThread() {
    ui_thread_id_.store(GetCurrentThreadId(), std::memory_order_release);
}

ClientConfig ClientCore::ConfigCopy() const {
    std::lock_guard<std::recursive_mutex> ck(config_mtx_);
    return config_;
}

void ClientCore::PostUiWake() const {
    HWND hw = wake_hwnd_.load(std::memory_order_acquire);
    uint32_t wm = wake_msg_.load(std::memory_order_acquire);
    if (hw && wm != 0 && !wake_posted_.exchange(true, std::memory_order_acq_rel)) {
        if (!PostMessageW(hw, wm, 0, 0)) {
            wake_posted_.store(false, std::memory_order_release);
        }
    }
}

// Pede para gravar o config. Com a interface rodando, só marca e acorda a interface: o arquivo é gravado
// no próximo TickUi, fora de state_mtx_ (quem chama costuma estar com ela pega). Sem interface (testes,
// inicialização), copia sob config_mtx_ e grava na hora.
void ClientCore::SaveConfigIfLoaded() const {
    if (!config_loaded_) return;
    if (ui_thread_id_.load(std::memory_order_acquire) != 0) {
        config_dirty_.store(true, std::memory_order_release);
        PostUiWake();
        return;
    }
    WriteConfigNow();
}

void ClientCore::WriteConfigNow() const {
    config_dirty_.store(false, std::memory_order_release);
    ClientConfig copy;
    {
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        copy = config_;
    }
    std::lock_guard<std::mutex> wk(config_write_mtx_);
    // Antivírus e backup seguram o arquivo por instantes; aqui é a última chance de gravar
    for (int i = 0; i < 4 && !copy.Save(); ++i) Sleep(100);
}

// Muda o config. Na thread da interface (ou sem interface) aplica na hora; numa thread de fundo
// com a interface rodando, enfileira e a interface aplica no próximo TickUi.
void ClientCore::EditConfig(std::function<void(ClientConfig&)> fn, bool save) {
    const unsigned long ui = ui_thread_id_.load(std::memory_order_acquire);
    if (ui == 0 || ui == GetCurrentThreadId()) {
        ApplyPendingConfigEdits(); // as de fundo são mais antigas: aplicadas depois, desfariam esta
        {
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            fn(config_);
        }
        if (save) SaveConfigIfLoaded();
        return;
    }
    {
        std::lock_guard<std::mutex> ek(config_edits_mtx_);
        config_edits_.push_back(std::move(fn));
    }
    if (save && config_loaded_) config_dirty_.store(true, std::memory_order_release);
    PostUiWake();
}

void ClientCore::ApplyPendingConfigEdits() {
    std::vector<std::function<void(ClientConfig&)>> edits;
    {
        std::lock_guard<std::mutex> ek(config_edits_mtx_);
        edits.swap(config_edits_);
    }
    if (edits.empty()) return;
    {
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        for (auto& fn : edits) fn(config_);
    }
    BumpStateVersion(); // a interface mostra o que mudou (nome, servidores salvos...)
}

void ClientCore::StopEmailConfirmListener() {
    email_confirm_cancel_.store(true);
    email_confirm_thread_.Join();
}

void ClientCore::StartEmailConfirmListener() {
    StopEmailConfirmListener();
    AuthServerConfig cfg_copy = GetAuthConfig();
    if (!cfg_copy.HasSupabaseConfigured()) return;
    email_confirm_cancel_.store(false);
    email_confirm_thread_.Start([this, cfg_copy]() {
        std::string esperado;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            esperado = auth_pending_email_;
        }
        const uint32_t t0 = NowSteadyMs();
        while (!email_confirm_cancel_.load() && NowSteadyMs() - t0 < 600000u) {
            SupabaseAuthResult r = SupabaseWaitEmailConfirmCallback(cfg_copy, email_confirm_cancel_, 600);
            if (!r.ok) return;
            // A porta local aceita visita de qualquer página aberta no navegador: só vale a confirmação do e-mail que
            // está sendo cadastrado aqui (senão um site colocava o app na conta de outra pessoa)
            if (!esperado.empty() && NormalizeEmail(r.email) != NormalizeEmail(esperado)) continue;
            if (!email_confirm_cancel_.load()) ApplySupabaseAuthResult(r, false);
            return;
        }
    });
}

void ClientCore::StopCloudFriendsLoop() {
    {
        std::lock_guard<std::mutex> wk(cloud_friends_wake_mtx_);
        cloud_friends_running_.store(false);
    }
    cloud_friends_wake_cv_.notify_all();
    cloud_friends_thread_.Join();
}

void ClientCore::StartCloudFriendsLoop() {
    StopCloudFriendsLoop();
    cloud_friends_running_.store(true);
    cloud_friends_poll_now_.store(true);
    {
        // Perfil editado sem internet, ou fechado antes de subir: sobe agora
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        if (config_.profile_pending) cloud_profile_dirty_ms_.store(std::max<uint32_t>(1u, NowSteadyMs()));
    }
    cloud_friends_thread_.Start([this]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        uint32_t last_poll_ms = 0;
        uint32_t next_hb_ms = NowSteadyMs();
        uint32_t hb_errors = 0, poll_errors = 0;
        int poll_jitter = 0;
        uint32_t refresh_refusals = 0;
        bool forced_refresh = false;
        uint32_t forced_refresh_ms = 0;
        std::mt19937 rng{std::random_device{}()};
        std::uniform_int_distribution<int> jitter(-20, 20);
        uint32_t last_srv_poll_ms = 0;
        uint32_t last_details_ms = 0; // última consulta que trouxe quem está online e os perfis
        double event_tokens = 5.0;    // consultas por aviso de amizade mudada (ver abaixo)
        uint32_t event_tokens_ms = NowSteadyMs();
        SupabaseFriendsCache friends_cache;
        CloudProfileSent profile_sent;
        while (cloud_friends_running_.load()) {
            const uint32_t now_ms = NowSteadyMs();
            const int64_t now_epoch_ms = NowEpochMs();

            // 0. Renovação automática proativa do JWT (~45 min / 75% de expires_in, e na hora depois que o PC acorda da suspensão!)
            //    Garante que hospedagens de várias horas/dias mantenham vivos server_hosts, nat_signals e amigos.
            {
                AuthServerConfig ref_cfg;
                std::string ref_tok;
                bool need_refresh = false;
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    std::lock_guard<std::recursive_mutex> ck(config_mtx_);
                    if (authenticated_ && auth_config_.HasSupabaseConfigured() &&
                        !config_.supabase_refresh_token.empty() &&
                        cloud_token_refresh_at_ms_ > 0 && now_epoch_ms >= cloud_token_refresh_at_ms_) {
                        ref_cfg = auth_config_;
                        ref_tok = config_.supabase_refresh_token;
                        need_refresh = true;
                    }
                }
                if (need_refresh) {
                    SupabaseAuthResult rr = SupabaseRefreshSession(ref_cfg, ref_tok, false); // só o token interessa aqui
                    bool refreshed_ok = false;
                    {
                        std::lock_guard<std::mutex> lk(state_mtx_);
                        if (rr.ok && !rr.access_token.empty()) {
                            cloud_access_token_ = rr.access_token;
                            if (!rr.refresh_token.empty()) {
                                const std::string new_ref = rr.refresh_token;
                                EditConfig([new_ref](ClientConfig& c) { c.supabase_refresh_token = new_ref; c.sealed_refresh_token.clear(); });
                            }
                            const int delay_sec = std::clamp((rr.expires_in * 3) / 4, 240, 2700);
                            cloud_token_refresh_at_ms_ = NowEpochMs() + static_cast<int64_t>(delay_sec) * 1000LL;
                            refreshed_ok = true;
                            refresh_refusals = 0;
                        } else if (rr.http_status == 400 || rr.http_status == 401 || rr.http_status == 403) {
                            // Recusado pelo servidor — espera sem derrubar nenhuma call ativa, cada vez mais
                            cloud_token_refresh_at_ms_ = NowEpochMs() + RefusedRefreshDelayMs(++refresh_refusals);
                        } else {
                            // Queda de rede passageira — tenta de novo sozinho em 60 segundos
                            cloud_token_refresh_at_ms_ = NowEpochMs() + 60000LL;
                        }
                    }
                    if (refreshed_ok && local_server_.IsRunning()) {
                        TriggerCloudHostPublishNow();
                    }
                }
            }

            bool poll_now = cloud_friends_poll_now_.exchange(false);
            cloud_friends_recheck_.store(false);
            bool friend_events = false;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                // Aviso de amizade só chega de quem está no mesmo servidor: vale para o oficial
                friend_events = conn_state_ == ConnectionState::Connected &&
                                on_official_server_.load(std::memory_order_relaxed) &&
                                server_friend_events_.load(std::memory_order_relaxed);
            }
            uint32_t poll_interval_ms = CloudBackoffMs(
                FriendsPollIntervalMs(window_visible_.load(std::memory_order_relaxed),
                                      friends_view_open_.load(std::memory_order_relaxed), friend_events),
                poll_errors, poll_jitter);
            AuthServerConfig cfg_copy;
            std::string tok, uuid;
            bool invisible = false, server_live = false;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                // Deslogou: a thread termina. Logado mas ainda sem token (a renovação silenciosa da abertura
                // falhou por falta de rede): continua viva para o passo 0 tentar de novo na hora marcada
                if (!authenticated_) break;
                cfg_copy = auth_config_;
                tok = cloud_access_token_;
                uuid = self_account_.cloud_uuid;
                // Só no servidor oficial: num servidor de um amigo, quem está no oficial não me vê por lá
                server_live = conn_state_ == ConnectionState::Connected && on_official_server_.load(std::memory_order_relaxed);
                std::lock_guard<std::recursive_mutex> ck(config_mtx_);
                invisible = (config_.presence_status == PresenceStatus::Invisible);
            }
            const bool can_poll = !tok.empty() && !uuid.empty();

            // Perfil editado: espera 1,5 s sem mudança nova e grava. Se falhar, tenta de novo em 15 s
            uint32_t dirty_ms = cloud_profile_dirty_ms_.load();
            if (can_poll && dirty_ms != 0 && static_cast<int32_t>(now_ms - dirty_ms) >= static_cast<int32_t>(kProfilePushDelayMs)) {
                if (PushCloudProfile(profile_sent)) {
                    // Mudou durante o envio: vai de novo
                    if (cloud_profile_dirty_ms_.compare_exchange_strong(dirty_ms, 0u)) {
                        EditConfig([](ClientConfig& c) { c.profile_pending = false; });
                    }
                } else {
                    cloud_profile_dirty_ms_.compare_exchange_strong(dirty_ms, std::max<uint32_t>(1u, NowSteadyMs() + 15000u));
                }
            }

            // 1. Sinal "estou online", no ritmo próprio dele (não depende da janela nem da lista de amigos)
            if (poll_now && hb_errors > 0) next_hb_ms = now_ms; // o PC voltou da suspensão: não espera o recuo
            const bool hb_needed = PresenceHeartbeatNeeded(invisible, server_live);
            if (!hb_needed) {
                next_hb_ms = now_ms; // invisível ou visto pelo servidor; quando precisar de novo, o primeiro vai na hora
            } else if (can_poll && static_cast<int32_t>(now_ms - next_hb_ms) >= 0) {
                const bool hb_ok = SupabaseSendPresenceHeartbeat(cfg_copy, tok, uuid);
                // A primeira falha é repetida logo (ainda dá tempo de não aparecer offline); dali em diante espaça
                hb_errors = hb_ok ? 0 : hb_errors + 1;
                next_hb_ms = NowSteadyMs() + CloudBackoffMs(PresenceHeartbeatDelayMs(hb_ok),
                                                            hb_errors > 1 ? hb_errors - 1 : 0, jitter(rng));
            }

            // 2. Amigos, pedidos e servidores salvos. Com a aba Amigos aberta, também quem está online; ao abrir a
            //    aba, o que estiver velho é buscado na hora
            const bool details = FriendsDetailsWanted(window_visible_.load(std::memory_order_relaxed),
                                                      friends_view_open_.load(std::memory_order_relaxed));
            const bool details_stale = details && (last_details_ms == 0 || (now_ms - last_details_ms) >= poll_interval_ms);
            // Aviso do servidor de que uma amizade mudou: confere já (juntando avisos seguidos). No máximo 5 seguidos e
            // depois 1 por minuto: avisos de mais (alguém insistindo) não gastam a cota do Supabase
            event_tokens = std::min(5.0, event_tokens + static_cast<double>(now_ms - event_tokens_ms) / 60000.0);
            event_tokens_ms = now_ms;
            uint32_t event_ms = friends_event_ms_.load();
            if (event_ms != 0 && event_tokens < 1.0) {
                friends_event_ms_.compare_exchange_strong(event_ms, 0u); // fica para a próxima consulta normal
                event_ms = 0;
            }
            const bool event_due = event_ms != 0 && (last_poll_ms == 0 || (now_ms - last_poll_ms) >= kFriendEventMinGapMs);
            if (event_due) event_tokens -= 1.0;
            if (can_poll && (poll_now || last_poll_ms == 0 || (now_ms - last_poll_ms) >= poll_interval_ms || details_stale ||
                             event_due)) {
                if (event_ms != 0) {
                    uint32_t ev = event_ms;
                    friends_event_ms_.compare_exchange_strong(ev, 0u); // aviso novo durante a consulta continua valendo
                }
                std::vector<std::string> saved_codes;
                // No modo de servidor oficial único a barra não mostra servidores salvos: nem pergunta por eles
                if (!kSingleOfficialServerMode) {
                    std::lock_guard<std::recursive_mutex> ck(config_mtx_);
                    for (const auto& bm : config_.recent_servers) {
                        InviteLinkData d{};
                        if (DecodeInviteLink(bm.link, d) && !d.invite_code.empty()) {
                            if (std::find(saved_codes.begin(), saved_codes.end(), d.invite_code) == saved_codes.end()) {
                                saved_codes.push_back(d.invite_code);
                            }
                        }
                    }
                }
                SupabaseFriendsWant want;
                want.online = details;
                want.profiles = details;
                if (details) {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    if (conn_state_ == ConnectionState::Connected) {
                        for (const auto& p : peers_) if (p.account_id != 0) want.live_accounts.insert(p.account_id);
                    }
                }
                SupabaseFriendsResult fr = SupabaseFetchFriends(cfg_copy, tok, uuid, &friends_cache, &want);
                if (fr.ok && details) last_details_ms = now_ms;
                poll_errors = fr.ok ? 0 : poll_errors + 1;
                poll_jitter = jitter(rng);
                // Token recusado (venceu com o PC dormindo, relógio mudado): renova já, em vez de insistir com o
                // vencido até a hora marcada. No máximo uma vez a cada 5 min.
                if (fr.http_status == 401 && (!forced_refresh || (now_ms - forced_refresh_ms) >= 300000u)) {
                    forced_refresh = true;
                    forced_refresh_ms = now_ms;
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    if (cloud_access_token_ == tok) cloud_token_refresh_at_ms_ = 1;
                    cloud_friends_poll_now_.store(true); // refaz a consulta logo depois da renovação
                }
                if (fr.ok) {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    // Quase sempre volta tudo igual: só acorda a interface quando algo mudou
                    const bool changed = ApplyFriendsLocked(std::move(fr.friends), std::move(fr.requests));
                    if (changed) BumpStateVersion();
                }
                if (!saved_codes.empty() && (poll_now || last_srv_poll_ms == 0 || (now_ms - last_srv_poll_ms) >= 25000u)) {
                    std::unordered_set<std::string> online_set;
                    if (SupabaseCheckServersOnline(cfg_copy, tok, saved_codes, online_set)) {
                        std::lock_guard<std::mutex> lk(state_mtx_);
                        online_saved_codes_ = std::move(online_set);
                        BumpStateVersion();
                    }
                    last_srv_poll_ms = now_ms;
                }
                last_poll_ms = now_ms;
                poll_interval_ms = CloudBackoffMs(FriendsPollIntervalMs(window_visible_.load(std::memory_order_relaxed),
                                                                        friends_view_open_.load(std::memory_order_relaxed),
                                                                        friend_events),
                                                  poll_errors, poll_jitter);
            }
            // Dorme até o próximo prazo (próxima consulta ou renovação do token), em vez de acordar 4x por segundo.
            // RefreshCloudFriendsAsync e StopCloudFriendsLoop acordam na hora.
            uint32_t wait_ms = 60000u;
            {
                const uint32_t now2 = NowSteadyMs();
                const uint32_t iv = poll_interval_ms;
                const uint32_t since = now2 - last_poll_ms;
                // Sem token ainda não há o que consultar: quem marca o próximo acordar é a renovação
                if (can_poll) wait_ms = std::min(wait_ms, since >= iv ? 250u : (iv - since));
                if (can_poll && friends_event_ms_.load() != 0) {
                    wait_ms = std::min(wait_ms, since >= kFriendEventMinGapMs ? 250u : (kFriendEventMinGapMs - since));
                }
                if (const uint32_t d = cloud_profile_dirty_ms_.load(); can_poll && d != 0) {
                    const int32_t in = static_cast<int32_t>(d + kProfilePushDelayMs - now2);
                    wait_ms = std::min(wait_ms, in <= 250 ? 250u : static_cast<uint32_t>(in));
                }
                if (can_poll && hb_needed) {
                    const int32_t hb_in = static_cast<int32_t>(next_hb_ms - now2);
                    wait_ms = std::min(wait_ms, hb_in <= 250 ? 250u : static_cast<uint32_t>(hb_in));
                } else if (can_poll && !invisible) {
                    wait_ms = std::min(wait_ms, kServerLiveRecheckMs); // nota a queda do servidor e volta o sinal
                }
                int64_t refresh_at = 0;
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    refresh_at = cloud_token_refresh_at_ms_;
                }
                if (refresh_at > 0) {
                    const int64_t d = refresh_at - NowEpochMs();
                    wait_ms = std::min<uint32_t>(wait_ms, d <= 250 ? 250u : static_cast<uint32_t>(std::min<int64_t>(d, 60000)));
                }
                wait_ms = std::max(wait_ms, 250u);
            }
            {
                std::unique_lock<std::mutex> wk(cloud_friends_wake_mtx_);
                cloud_friends_wake_cv_.wait_for(wk, std::chrono::milliseconds(wait_ms), [&] {
                    return !cloud_friends_running_.load() || cloud_friends_poll_now_.load() || cloud_friends_recheck_.load();
                });
            }
        }
        // Fechando o app logo depois de editar: grava antes de sair
        if (cloud_profile_dirty_ms_.exchange(0) != 0 && PushCloudProfile(profile_sent)) {
            EditConfig([](ClientConfig& c) { c.profile_pending = false; });
        }
    });
}

bool ClientCore::PushCloudProfile(CloudProfileSent& last) {
    AuthServerConfig cfg;
    std::string tok, uuid;
    CloudProfileSent now;
    bool mark_seen = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        cfg = auth_config_;
        tok = cloud_access_token_;
        uuid = self_account_.cloud_uuid;
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        now = CloudProfileSent{true, config_.username, config_.accent_color & 0xFFFFFFu, config_.banner_color & 0xFFFFFFu,
                               config_.custom_status, config_.bio};
        mark_seen = config_.presence_status != PresenceStatus::Invisible;
    }
    if (!cfg.HasSupabaseConfigured() || tok.empty() || uuid.empty()) return false;
    if (now == last) return true; // salvou sem mudar nada
    if (!SupabaseUpdateCloudProfile(cfg, tok, uuid, now.name, now.accent, now.banner, now.status, now.bio, mark_seen)) {
        return false;
    }
    last = std::move(now);
    return true;
}

void ClientCore::RecheckCloudFriendsPace() {
    {
        std::lock_guard<std::mutex> wk(cloud_friends_wake_mtx_);
        cloud_friends_recheck_.store(true);
    }
    cloud_friends_wake_cv_.notify_all();
}

void ClientCore::TreatServerAsOfficialForTests(bool on) { g_official_for_tests.store(on); }

void ClientCore::PingFriendChange(const std::string& other_uuid) {
    if (other_uuid.empty()) return;
    SendControl({{"type", "friend_ping"}, {"account_id", UuidToAccountId(other_uuid)}}); // servidor antigo ignora
}

void ClientCore::SyncStreamVideoPause() {
    if (!server_stream_pause_.load(std::memory_order_relaxed)) return; // servidor antigo: manda o vídeo sempre
    if (watching_streamer_id_.load(std::memory_order_relaxed) == 0) return;
    // Critério conservador: corta só com a transmissão fora do palco ou a janela minimizada/na bandeja. Tapada por
    // outra janela continua recebendo (a conta de "tapada" pode errar e a pessoa estar vendo no outro monitor).
    // Voltando da bandeja, a liberação espera o palco aparecer de fato (stream_video_visible_), como antes: liberado
    // mais cedo, o quadro-chave chegava antes da hora, era jogado fora e a imagem demorava
    const bool paused = !stream_video_visible_.load(std::memory_order_relaxed) &&
                        !(stream_on_stage_.load(std::memory_order_relaxed) &&
                          window_covered_.load(std::memory_order_relaxed));
    if (stream_video_paused_sent_.load(std::memory_order_relaxed) == paused) return;
    if (SendControl({{"type", "stream_video"}, {"enabled", !paused}})) {
        stream_video_paused_sent_.store(paused, std::memory_order_relaxed);
    }
}

bool ClientCore::ApplyFriendsLocked(std::vector<FriendEntry> friends, std::vector<FriendRequestEntry> requests) {
    const bool changed = friends != friends_ || requests != friend_requests_;
    if (changed) {
        const FriendNews news = DiffFriends(friends_, friend_requests_, friends, requests);
        bool dnd = false;
        {
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            dnd = config_.presence_status == PresenceStatus::Dnd;
        }
        if (!news.incoming.empty() && !dnd) {
            // Com a janela fechada na bandeja vale também o pedido que chegou enquanto o app estava desligado
            pending_flash_title_ = "GABCORD — Novo pedido de amizade";
            pending_flash_body_ = news.incoming.size() == 1
                                      ? news.incoming[0] + " quer ser seu amigo."
                                      : std::to_string(news.incoming.size()) + " pessoas querem ser suas amigas.";
            has_pending_flash_ = true;
        }
        if (friends_known_ && !dnd) {
            for (const auto& n : news.incoming) pending_notifications_.push_back(n + " quer ser seu amigo. Veja em Amigos, Pendentes.");
            for (const auto& n : news.accepted) pending_notifications_.push_back(n + " aceitou seu pedido de amizade.");
        }
        friends_ = std::move(friends);
        friend_requests_ = std::move(requests);
    }
    friends_known_ = true;
    return changed;
}

void ClientCore::SetFriendsViewOpen(bool open) {
    const bool prev = friends_view_open_.exchange(open, std::memory_order_relaxed);
    if (open && !prev) RecheckCloudFriendsPace();
}

void ClientCore::RefreshCloudFriendsAsync() {
    {
        std::lock_guard<std::mutex> wk(cloud_friends_wake_mtx_);
        cloud_friends_poll_now_.store(true);
    }
    cloud_friends_wake_cv_.notify_all();
}

bool ClientCore::SendUdpSafe(const void* data, size_t len, const Endpoint& ep) {
    if (!data || len == 0 || !ep.valid) return false;
    // Voz, vídeo e controle do SFU (tipos 1..7) só saem cifrados com a chave da sessão; nunca em texto puro
    const uint8_t first = static_cast<const uint8_t*>(data)[0];
    uint8_t sealed[kMaxUdpDatagramBytes + 64];
    if (first >= static_cast<uint8_t>(UdpPacketType::Hello) && first <= static_cast<uint8_t>(UdpPacketType::VideoPli)) {
        std::shared_ptr<UdpCipher> c;
        uint32_t pid = 0;
        {
            std::lock_guard<std::mutex> clk(udp_cipher_mtx_);
            c = udp_cipher_;
            pid = udp_cipher_pid_;
        }
        if (!c) return false;
        const size_t sn = c->Seal(kUdpDirClientToServer, pid, static_cast<const uint8_t*>(data), len, sealed, sizeof(sealed));
        if (sn == 0) return false;
        data = sealed;
        len = sn;
    }
    uint32_t rsid = 0;
    if (IsRelayEndpoint(ep, rsid)) {
        std::shared_ptr<SupabaseRelaySession> relay;
        {
            std::lock_guard<std::mutex> rlk(rudp_mtx_);
            relay = relay_client_;
        }
        return relay ? relay->SendPacket(static_cast<const uint8_t*>(data), len) : false;
    }
    std::lock_guard<std::mutex> lk(udp_send_mtx_);
    return udp_.SendTo(data, len, ep);
}

void ClientCore::TriggerCloudHostPublishNow() {
    cloud_host_publish_now_.store(true);
}

bool ClientCore::FlushDirtyCloudWorkOnce(const AuthServerConfig& cfg,
                                         const std::string& tok,
                                         const std::string& uuid) {
    if (!cfg.HasSupabaseConfigured() || tok.empty() || uuid.empty() || !local_server_.IsRunning()) {
        return true;
    }
    std::vector<std::string> dirty_guilds;
    std::vector<VeloxServer::DirtyCloudMessage> dirty_msgs;
    if (!local_server_.PopDirtyCloudWork(dirty_guilds, dirty_msgs)) {
        return true;
    }

    std::vector<std::string> failed_guilds;
    std::vector<VeloxServer::DirtyCloudMessage> failed_msgs;

    // 1. Faz upsert dos snapshots de guild modificados PRIMEIRO, para a FK de cloud_messages sempre existir
    for (const auto& code : dirty_guilds) {
        std::string st_json, sname;
        uint32_t acc = 0x5865F2;
        int64_t rev = 1;
        std::vector<ChatMessage> unused_all;
        if (!local_server_.ExportGuildCloudSnapshot(code, st_json, sname, acc, rev, unused_all)) continue;
        CloudGuildRecord cg{};
        cg.invite_code = code;
        cg.owner_user_id = uuid;
        cg.server_name = sname;
        cg.accent_color = acc;
        cg.state_json = std::move(st_json);
        cg.state_rev = rev;
        if (!SupabaseUpsertCloudGuild(cfg, tok, cg)) {
            failed_guilds.push_back(code);
        }
    }

    // 2. Faz upsert das mensagens de chat modificadas (novas, editadas, fixadas, com reação ou com exclusão lógica)
    if (!dirty_msgs.empty()) {
        std::vector<CloudMessageRow> rows;
        rows.reserve(dirty_msgs.size());
        for (const auto& dm : dirty_msgs) {
            CloudMessageRow r{};
            r.invite_code = dm.invite_code;
            r.channel_id = dm.channel_id;
            r.message_id = dm.msg.id;
            r.message = dm.msg;
            r.deleted = dm.deleted;
            rows.push_back(std::move(r));
        }
        if (!SupabaseUpsertCloudMessages(cfg, tok, rows)) {
            failed_msgs = std::move(dirty_msgs);
        }
    }

    if (!failed_guilds.empty() || !failed_msgs.empty()) {
        local_server_.RequeueDirtyCloudWork(failed_guilds, failed_msgs);
        return false;
    }
    return true;
}

void ClientCore::StopCloudHostRendezvousLoop() {
    cloud_host_running_.store(false);
    if (cloud_host_thread_.joinable() && cloud_host_thread_.get_id() != std::this_thread::get_id()) {
        cloud_host_thread_.join();
    }
    std::vector<std::string> codes;
    {
        std::lock_guard<std::mutex> lk(published_codes_mtx_);
        codes.swap(published_host_codes_);
    }

    AuthServerConfig cfg_copy;
    std::string tok, uuid;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        cfg_copy = auth_config_;
        tok = cloud_access_token_;
        uuid = self_account_.cloud_uuid;
    }
    if (cfg_copy.HasSupabaseConfigured() && !tok.empty()) {
        // Flush síncrono final ENQUANTO ainda temos a concessão ativa em server_hosts (o RLS permite as gravações!)
        if (!uuid.empty() && local_server_.IsRunning()) {
            FlushDirtyCloudWorkOnce(cfg_copy, tok, uuid);
        }
        if (!codes.empty()) {
            SupabaseDeleteServerHosts(cfg_copy, tok, codes);
        }
    }
}

void ClientCore::StartCloudHostRendezvousLoop() {
    StopCloudHostRendezvousLoop();
    if (!local_server_.IsRunning()) return;
    cloud_host_running_.store(true);
    cloud_host_publish_now_.store(true);
    cloud_host_thread_ = std::thread([this]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        uint32_t last_pub_ms = 0;
        uint32_t last_poll_ms = 0;
        uint32_t last_dirty_ms = 0;
        uint32_t dirty_backoff_until_ms = NowSteadyMs();
        bool waited_initial_stun = false;
        std::unordered_set<int64_t> handled_signals;
        std::unordered_set<std::string> cloud_bootstrapped_codes;

        while (cloud_host_running_.load() && local_server_.IsRunning()) {
            const uint32_t now_ms = NowSteadyMs();
            AuthServerConfig cfg_copy;
            std::string tok, uuid;
            bool upnp_ok = false;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                if (authenticated_ && !cloud_access_token_.empty() && !self_account_.cloud_uuid.empty()) {
                    cfg_copy = auth_config_;
                    tok = cloud_access_token_;
                    uuid = self_account_.cloud_uuid;
                }
                upnp_ok = (nat_result_.upnp_tcp_mapped && nat_result_.upnp_udp_mapped && !nat_result_.cgnat_detected);
            }

            if (!cfg_copy.HasSupabaseConfigured() || tok.empty() || uuid.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                continue;
            }

            // 1. Renova periodicamente o mapeamento STUN no socket UDP ativo do VeloxServer e reivindica/renova de forma atômica a concessão de host 24/7
            const bool pub_due = cloud_host_publish_now_.exchange(false) ||
                                 last_pub_ms == 0 || (now_ms - last_pub_ms) >= 12000u;
            if (pub_due) {
                local_server_.SendStunRefreshProbe();
                if (!waited_initial_stun) {
                    waited_initial_stun = true;
                    for (int w = 0; w < 10 && cloud_host_running_.load(); ++w) {
                        std::string sip; uint16_t sp = 0;
                        if (local_server_.GetStunPublicEndpoint(sip, sp)) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }

                std::string stun_ip;
                uint16_t stun_port = 0;
                local_server_.GetStunPublicEndpoint(stun_ip, stun_port);
                std::string lan4 = GetPreferredLanIPv4();
                std::string pub6;
                uint16_t pub6_port = 0;
                if (!local_server_.GetStunPublicIPv6(pub6, pub6_port) || pub6.empty()) {
                    pub6 = GetPreferredOutboundIPv6();
                    if (pub6.empty()) {
                        auto v6s = GetGlobalIPv6Addresses();
                        if (!v6s.empty()) pub6 = v6s[0];
                    }
                }
                auto guilds = local_server_.GetHostedGuildSummaries();

                std::vector<std::string> claimed_codes;
                claimed_codes.reserve(guilds.size());
                std::string handoff_link;

                for (const auto& g : guilds) {
                    if (g.invite_code.empty()) continue;
                    CloudServerHostRecord r{};
                    r.invite_code = g.invite_code;
                    r.host_user_id = uuid;
                    r.server_name = g.name;
                    r.accent_color = g.accent_color;
                    r.tcp_port = local_server_.TcpPort();
                    r.lan_ipv4 = lan4;
                    r.public_ipv6 = pub6;
                    r.stun_ipv4 = stun_ip;
                    r.stun_port = stun_port;
                    r.upnp_ready = upnp_ok;

                    CloudHostLeaseResult lease = SupabaseClaimServerHostLease(cfg_copy, tok, r, 35);
                    if (lease.ok) {
                        if (lease.claimed) {
                            claimed_codes.push_back(g.invite_code);
                        } else if (lease.host.online && !lease.host.host_user_id.empty() &&
                                   lease.host.host_user_id != uuid && handoff_link.empty()) {
                            // Outro membro JÁ está hospedando ativamente este servidor 24/7 agora mesmo (ex.: amigos em call
                            // enquanto nosso PC estava desligado!). Entra na sessão ativa deles sem emendas, em vez de criar uma sala dividida!
                            InviteLinkData inv{};
                            inv.server_name = lease.host.server_name.empty() ? g.name : lease.host.server_name;
                            inv.invite_code = g.invite_code;
                            inv.port = lease.host.tcp_port ? lease.host.tcp_port : kDefaultPort;
                            inv.lan_ipv4 = lease.host.lan_ipv4;
                            inv.public_ipv4 = lease.host.upnp_ready ? lease.host.stun_ipv4 : std::string{};
                            inv.public_ipv6 = lease.host.public_ipv6;
                            handoff_link = EncodeInviteLink(inv);
                        }
                    } else {
                        // Alternativa caso o RPC esteja temporariamente inacessível
                        if (SupabaseUpsertServerHosts(cfg_copy, tok, {r})) {
                            claimed_codes.push_back(g.invite_code);
                        }
                    }
                }

                if (!handoff_link.empty() && claimed_codes.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(state_mtx_);
                        if (pending_handoff_link_.empty()) {
                            pending_handoff_link_ = handoff_link;
                        }
                    }
                    break;
                }

                if (!claimed_codes.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(published_codes_mtx_);
                        published_host_codes_ = claimed_codes;
                    }

                    // 1b. Inicializa a sincronização 24/7 com a nuvem uma vez por guild hospedada:
                    //     Puxa as mensagens/edições feitas durante a noite enquanto nosso PC estava desligado E envia qualquer estado que só existe localmente!
                    for (const auto& code : claimed_codes) {
                        if (cloud_bootstrapped_codes.count(code) > 0) continue;
                        if (host_is_failover_.load()) {
                            cloud_bootstrapped_codes.insert(code);
                            continue;
                        }

                        CloudGuildRecord remote_cg{};
                        bool remote_missing = false;
                        if (SupabaseFetchCloudGuild(cfg_copy, tok, code, remote_cg, &remote_missing)) {
                            std::vector<CloudMessageRow> remote_rows;
                            if (SupabaseFetchCloudMessages(cfg_copy, tok, code, remote_rows)) {
                                std::vector<std::pair<ChatMessage, bool>> pairs;
                                pairs.reserve(remote_rows.size());
                                for (auto& rr : remote_rows) pairs.push_back({std::move(rr.message), rr.deleted});
                                std::vector<ChatMessage> local_only;
                                bool local_newer = false;
                                if (local_server_.ImportGuildCloudSnapshot(code, remote_cg.state_json, remote_cg.state_rev,
                                                                           pairs, local_only, local_newer)) {
                                    if (local_newer) {
                                        std::string sj, sn; uint32_t ac = 0x5865F2; int64_t rv = 1;
                                        std::vector<ChatMessage> unused_m;
                                        if (local_server_.ExportGuildCloudSnapshot(code, sj, sn, ac, rv, unused_m)) {
                                            CloudGuildRecord upd{};
                                            upd.invite_code = code;
                                            upd.owner_user_id = uuid;
                                            upd.server_name = sn;
                                            upd.accent_color = ac;
                                            upd.state_json = std::move(sj);
                                            upd.state_rev = rv;
                                            SupabaseUpsertCloudGuild(cfg_copy, tok, upd);
                                        }
                                    }
                                    if (!local_only.empty()) {
                                        std::vector<CloudMessageRow> up_rows;
                                        up_rows.reserve(local_only.size());
                                        for (auto& lm : local_only) {
                                            CloudMessageRow r{};
                                            r.invite_code = code;
                                            r.channel_id = lm.channel_id;
                                            r.message_id = lm.id;
                                            r.message = std::move(lm);
                                            r.deleted = false;
                                            up_rows.push_back(std::move(r));
                                        }
                                        SupabaseUpsertCloudMessages(cfg_copy, tok, up_rows);
                                    }
                                    cloud_bootstrapped_codes.insert(code);
                                }
                            }
                        } else if (remote_missing) {
                            // Só semeia quando o Supabase confirmou que a guild não existe lá. Numa falha de rede
                            // a semeadura gravava o estado local por cima do da nuvem (que pode ser mais novo,
                            // vindo de um host de failover): agora espera a próxima volta e tenta buscar de novo
                            // Guild local nova ou anterior à v2.4 -> semeia agora cloud_guilds + todas as mensagens existentes!
                            std::string sj, sn; uint32_t ac = 0x5865F2; int64_t rv = 1;
                            std::vector<ChatMessage> all_msgs;
                            if (local_server_.ExportGuildCloudSnapshot(code, sj, sn, ac, rv, all_msgs)) {
                                CloudGuildRecord seed{};
                                seed.invite_code = code;
                                seed.owner_user_id = uuid;
                                seed.server_name = sn;
                                seed.accent_color = ac;
                                seed.state_json = std::move(sj);
                                seed.state_rev = rv;
                                if (SupabaseUpsertCloudGuild(cfg_copy, tok, seed)) {
                                    if (!all_msgs.empty()) {
                                        std::vector<CloudMessageRow> up_rows;
                                        up_rows.reserve(all_msgs.size());
                                        for (auto& m : all_msgs) {
                                            CloudMessageRow r{};
                                            r.invite_code = code;
                                            r.channel_id = m.channel_id;
                                            r.message_id = m.id;
                                            r.message = std::move(m);
                                            r.deleted = false;
                                            up_rows.push_back(std::move(r));
                                        }
                                        SupabaseUpsertCloudMessages(cfg_copy, tok, up_rows);
                                    }
                                    cloud_bootstrapped_codes.insert(code);
                                }
                            }
                        }
                    }
                }
                last_pub_ms = NowSteadyMs();
            }

            // 1c. Flush incremental de durabilidade 24/7 na nuvem (~250ms de latência, sem nenhum impacto em áudio/vídeo/interface!)
            // Diferença com sinal: o relógio de 32 bits volta a zero a cada ~49 dias de PC ligado e um
            // "now >= prazo" ficaria travado até a próxima volta (a nuvem parava de receber o estado)
            if (static_cast<int32_t>(now_ms - dirty_backoff_until_ms) >= 0 && (now_ms - last_dirty_ms) >= 250u &&
                local_server_.HasDirtyCloudWork()) {
                if (!FlushDirtyCloudWorkOnce(cfg_copy, tok, uuid)) {
                    dirty_backoff_until_ms = NowSteadyMs() + 2000u;
                }
                last_dirty_ms = NowSteadyMs();
            }

            // 2. Consulta os pedidos de NAT Hole Punch recebidos a cada 600ms
            if (last_poll_ms == 0 || (now_ms - last_poll_ms) >= 600u) {
                std::vector<std::string> codes;
                {
                    std::lock_guard<std::mutex> lk(published_codes_mtx_);
                    codes = published_host_codes_;
                }
                if (!codes.empty()) {
                    std::vector<CloudNatSignalRecord> sigs;
                    if (SupabasePollNatSignalsForHost(cfg_copy, tok, codes, sigs)) {
                        std::string h_stun_ip;
                        uint16_t h_stun_port = 0;
                        local_server_.GetStunPublicEndpoint(h_stun_ip, h_stun_port);
                        std::string h_v6;
                        uint16_t h_v6_port = 0;
                        if (!local_server_.GetStunPublicIPv6(h_v6, h_v6_port) || h_v6.empty()) {
                            h_v6 = GetPreferredOutboundIPv6();
                            if (h_v6.empty()) {
                                auto v6s = GetGlobalIPv6Addresses();
                                if (!v6s.empty()) h_v6 = v6s[0];
                            }
                            h_v6_port = local_server_.UdpPort();
                        }

                        for (const auto& sig : sigs) {
                            if (handled_signals.count(sig.id) > 0) continue;
                            handled_signals.insert(sig.id);
                            if (handled_signals.size() > 256) handled_signals.clear();

                            // Handshake do Cloud Relay estágio 3 sobre TLS 443 (quando TCP direto + UDP P2P estão bloqueados)
                            if (sig.client_stun_ipv4 == "RELAY") {
                                if (local_server_.StartCloudRelayHostSession(cfg_copy, tok, sig.session_nonce)) {
                                    SupabaseAckNatSignal(cfg_copy, tok, sig.id, "RELAY_READY", 443, "", 0);
                                }
                                continue;
                            }

                            std::vector<std::pair<std::string, uint16_t>> eps;
                            if (!sig.client_ipv6.empty() && sig.client_ipv6_port != 0) {
                                eps.push_back({sig.client_ipv6, sig.client_ipv6_port});
                            }
                            if (!sig.client_lan_ipv4.empty() && sig.client_ipv6_port != 0) {
                                eps.push_back({sig.client_lan_ipv4, sig.client_ipv6_port});
                            }
                            if (!sig.client_stun_ipv4.empty() && sig.client_stun_port != 0) {
                                eps.push_back({sig.client_stun_ipv4, sig.client_stun_port});
                            }

                            local_server_.InitiateNatPunch(sig.session_nonce, eps);
                            SupabaseAckNatSignal(cfg_copy, tok, sig.id, h_stun_ip, h_stun_port,
                                                 h_v6, h_v6_port != 0 ? h_v6_port : local_server_.UdpPort());
                        }
                    }
                }
                last_poll_ms = NowSteadyMs();
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
    });
}

// Guarda a foto e o banner da conta que saiu e põe os da que entrou (nenhum, se ela nunca usou este PC)
void ClientCore::SwapProfileMedia(const std::string& from_uuid, const std::string& to_uuid) {
    auto file = [](const std::string& uuid, const char* kind) {
        std::string safe;
        for (char c : uuid) if (std::isalnum(static_cast<unsigned char>(c)) || c == '-') safe.push_back(c);
        return safe.empty() ? std::string{} : GetAccountMediaDirUtf8() + "/" + safe + "_" + kind + ".dat";
    };
    std::lock_guard<std::mutex> lk(media_mtx_);
    auto swap = [&](const char* kind, const std::string& live_path, std::string& hash, std::vector<uint8_t>& bytes) {
        if (const std::string out = file(from_uuid, kind); !out.empty()) WriteOrDeleteBinaryFile(out, bytes);
        bytes.clear();
        if (const std::string in = file(to_uuid, kind); !in.empty()) ReadBinaryFile(in, kMaxProfileGifBytes, bytes);
        WriteOrDeleteBinaryFile(live_path, bytes);
        hash = bytes.empty() ? std::string{} : ComputeMediaHashHex(bytes.data(), bytes.size());
    };
    swap("avatar", GetAvatarCachePath(), self_avatar_hash_, self_avatar_bytes_);
    swap("banner", GetBannerCachePath(), self_banner_hash_, self_banner_bytes_);
}

void ClientCore::ApplySupabaseAuthResult(const SupabaseAuthResult& r, bool silent_refresh) {
    ProfileMerge merge;
    if (r.ok && !r.needs_verification) {
        {
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            merge = MergeCloudProfile(config_, r);
        }
        if (merge.other_account) {
            ForgetAccountLeftovers();
            SwapProfileMedia(merge.previous_owner, r.user_uuid); // antes de "logado": a conexão já manda a foto certa
        }
    }
    bool start_friends = false;
    bool start_email_listener = false;
    bool stop_email_listener = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = false;
        if (!r.ok) {
            if (silent_refresh) {
                // Só desloga o usuário se o Supabase recusou explicitamente o refresh token (400/401/403).
                // Em quedas passageiras de Wi-Fi / DNS durante a inicialização, fica direto no app principal e tenta de novo!
                if (r.http_status == 400 || r.http_status == 401 || r.http_status == 403) {
                    authenticated_ = false;
                    cloud_access_token_.clear();
                    cloud_token_refresh_at_ms_ = 0;
                    self_account_ = AccountProfile{};
                    EditConfig([](ClientConfig& c) {
                        if (c.profile_uuid.empty()) c.profile_uuid = c.cached_cloud_uuid;
                        c.supabase_refresh_token.clear();
                        c.cached_account_id = 0;
                        c.cached_cloud_uuid.clear();
                        c.cached_handle.clear();
                        c.cached_is_app_owner = false;
                    });
                    auth_feedback_msg_ = "Sua sessão expirou. Faça login novamente.";
                    auth_feedback_is_error_ = true;
                    BumpStateVersion();
                } else {
                    // Queda passageira: mantém o usuário no app principal, agenda nova tentativa em segundo plano em 12s e ainda retoma o servidor local!
                    cloud_token_refresh_at_ms_ = NowEpochMs() + 12000LL;
                    start_friends = true;
                    if (conn_state_ == ConnectionState::Disconnected) {
                        auto_resume_pending_.store(true);
                    }
                    BumpStateVersion();
                }
                goto post_lock;
            }
            auth_needs_verification_ = r.needs_verification;
            if (!r.email.empty()) auth_pending_email_ = r.email;
            auth_feedback_msg_ = r.error.empty() ? "Falha na autenticação." : r.error;
            auth_feedback_is_error_ = true;
            start_email_listener = r.needs_verification;
            goto post_lock;
        }

        if (r.needs_verification) {
            auth_needs_verification_ = true;
            if (!r.email.empty()) auth_pending_email_ = r.email;
            auth_feedback_msg_ = r.message;
            auth_feedback_is_error_ = false;
            start_email_listener = true;
            goto post_lock;
        }

        authenticated_ = true;
        auth_needs_verification_ = false;
        auth_feedback_msg_.clear();
        auth_feedback_is_error_ = false;
        cloud_access_token_ = r.access_token;
        {
            const int delay_sec = std::clamp((r.expires_in * 3) / 4, 240, 2700);
            cloud_token_refresh_at_ms_ = NowEpochMs() + static_cast<int64_t>(delay_sec) * 1000LL;
        }

        self_account_.account_id = UuidToAccountId(r.user_uuid);
        self_account_.cloud_uuid = r.user_uuid;
        self_account_.email = r.email;
        self_account_.handle = r.handle;
        self_account_.display_name = merge.username;
        self_account_.email_verified = r.email_verified;
        self_account_.is_app_owner = merge.is_app_owner; // vem do perfil no banco
        self_account_.has_google = r.has_google;

        EditConfig([r, merge, acc = self_account_](ClientConfig& c) {
            c.username = merge.username;
            c.accent_color = merge.accent_color;
            c.banner_color = merge.banner_color;
            c.custom_status = merge.custom_status;
            c.bio = merge.bio;
            if (merge.other_account) c.profile_pending = false;
            c.profile_uuid = acc.cloud_uuid;
            c.saved_email = r.email;
            if (!r.refresh_token.empty()) {
                c.supabase_refresh_token = r.refresh_token;
                c.sealed_refresh_token.clear(); // login novo: o antigo que não abria sai
            }
            c.cached_account_id = acc.account_id;
            c.cached_cloud_uuid = acc.cloud_uuid;
            c.cached_handle = acc.handle;
            c.cached_is_app_owner = acc.is_app_owner;
        });

        if (!silent_refresh && !r.message.empty()) {
            pending_notifications_.push_back(r.message);
        }
        start_friends = true;
        stop_email_listener = true;
        if (conn_state_ == ConnectionState::Disconnected && !local_server_.IsRunning()) {
            auto_resume_pending_.store(true);
        }
        BumpStateVersion();
    }
post_lock:
    BumpStateVersion();
    if (stop_email_listener) {
        StopEmailConfirmListener();
    } else if (start_email_listener) {
        StartEmailConfirmListener();
    }
    if (start_friends) {
        StartCloudFriendsLoop();
    }
    if (local_server_.IsRunning() && r.ok) {
        TriggerCloudHostPublishNow();
    }
}

void ClientCore::JoinConnectThread() {
    if (connect_thread_.joinable()) {
        connect_thread_.join();
    }
}

void ClientCore::JoinNatThread() {
    if (nat_thread_.joinable()) {
        nat_thread_.join();
    }
}

void ClientCore::ApplyAudioConfig() {
    audio_.UpdateSettings(config_.audio);
}

void ClientCore::SaveConfig() {
    SaveConfigIfLoaded();
}

void ClientCore::UpdateProfile(const std::string& username, uint32_t accent_color,
                               uint32_t banner_color, const std::string& custom_status,
                               const std::string& bio) {
    {
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        config_.username = username.empty() ? "Jogador" : username;
        config_.accent_color = accent_color & 0xFFFFFFu;
        config_.banner_color = banner_color & 0xFFFFFFu;
        config_.custom_status = custom_status;
        config_.bio = bio;
        config_.profile_pending = true;
    }
    SaveConfigIfLoaded();

    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        self_account_.display_name = config_.username;
        for (auto& p : peers_) {
            if (p.id == self_peer_id_) {
                p.username = config_.username;
                p.accent_color = config_.accent_color;
                p.banner_color = config_.banner_color;
                p.custom_status = config_.custom_status;
                p.bio = config_.bio;
                break;
            }
        }
        BumpStateVersion();
    }

    // A thread da nuvem grava o perfil; mudanças seguidas (arrastar a cor, trocar a foto e o nome) viram um pedido só
    cloud_profile_dirty_ms_.store(std::max<uint32_t>(1u, NowSteadyMs()));
    RecheckCloudFriendsPace();

    if (net_running_.load()) {
        SendControl({
            {"type", "update_profile"},
            {"username", config_.username},
            {"accent_color", config_.accent_color},
            {"banner_color", config_.banner_color},
            {"custom_status", config_.custom_status},
            {"bio", config_.bio}
        });
    }
}

bool ClientCore::SetLocalAvatar(const std::vector<uint8_t>& bytes) {
    if (bytes.size() > kMaxProfileGifBytes) return false;
    std::string hash = bytes.empty() ? std::string{} : ComputeMediaHashHex(bytes.data(), bytes.size());
    WriteOrDeleteBinaryFile(GetAvatarCachePath(), bytes);

    {
        std::lock_guard<std::mutex> lk(media_mtx_);
        self_avatar_hash_ = hash;
        self_avatar_bytes_ = bytes; // a própria foto fica só aqui (sem segunda cópia no mapa)
    }
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        for (auto& p : peers_) {
            if (p.id == self_peer_id_) {
                p.avatar_hash = hash;
                break;
            }
        }
        BumpStateVersion();
    }
    if (net_running_.load()) {
        SendControl({
            {"type", "set_profile_media"},
            {"kind", "avatar"},
            {"hash", hash},
            {"data_b64", bytes.empty() ? std::string{} : MediaBase64Encode(bytes.data(), bytes.size())}
        });
    }
    return true;
}

bool ClientCore::SetLocalBanner(const std::vector<uint8_t>& bytes) {
    if (bytes.size() > kMaxProfileGifBytes) return false;
    std::string hash = bytes.empty() ? std::string{} : ComputeMediaHashHex(bytes.data(), bytes.size());
    WriteOrDeleteBinaryFile(GetBannerCachePath(), bytes);

    {
        std::lock_guard<std::mutex> lk(media_mtx_);
        self_banner_hash_ = hash;
        self_banner_bytes_ = bytes;
    }
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        for (auto& p : peers_) {
            if (p.id == self_peer_id_) {
                p.banner_hash = hash;
                break;
            }
        }
        BumpStateVersion();
    }
    if (net_running_.load()) {
        SendControl({
            {"type", "set_profile_media"},
            {"kind", "banner"},
            {"hash", hash},
            {"data_b64", bytes.empty() ? std::string{} : MediaBase64Encode(bytes.data(), bytes.size())}
        });
    }
    return true;
}

std::string ClientCore::GetSelfAvatarHash() const {
    std::lock_guard<std::mutex> lk(media_mtx_);
    return self_avatar_hash_;
}

std::string ClientCore::GetSelfBannerHash() const {
    std::lock_guard<std::mutex> lk(media_mtx_);
    return self_banner_hash_;
}

// Orçamento total de vídeo que o servidor repassa (somando todos os espectadores de uma transmissão)
static constexpr uint32_t kServerVideoBudgetKbps = 36000u;

// Cache em disco das fotos/banners dos outros: %LOCALAPPDATA%\GABCORD\media\peers\<hash>.bin
static std::filesystem::path PeerMediaCacheFile(const std::string& hash) {
    for (char c : hash) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return {};
    }
    if (hash.size() < 8 || hash.size() > 128) return {};
    return PathFromUtf8(GetAppDataDirUtf8()) / "media" / "peers" / (hash + ".bin");
}

static void SavePeerMediaToDisk(const std::string& hash, const std::vector<uint8_t>& bytes) {
    const std::filesystem::path f = PeerMediaCacheFile(hash);
    if (f.empty() || bytes.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(f.parent_path(), ec);
    {
        std::ofstream o(f, std::ios::binary | std::ios::trunc);
        if (!o.is_open()) return;
        o.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    // Teto de 300 arquivos / 64 MB: apaga os mais antigos
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    uintmax_t total = 0;
    for (const auto& e : std::filesystem::directory_iterator(f.parent_path(), ec)) {
        if (!e.is_regular_file(ec)) continue;
        total += e.file_size(ec);
        files.push_back({e.last_write_time(ec), e.path()});
    }
    if (files.size() <= 300 && total <= 64ull * 1024 * 1024) return;
    std::sort(files.begin(), files.end());
    // Conta o que sobra: files.size() nunca diminui, e com ele no teste o laço apagava o cache inteiro
    size_t remaining = files.size();
    for (const auto& [t, p] : files) {
        if (remaining <= 300 && total <= 64ull * 1024 * 1024) break;
        if (p == f) continue;
        uintmax_t sz = std::filesystem::file_size(p, ec);
        if (ec) sz = 0;
        if (std::filesystem::remove(p, ec)) {
            total -= std::min(total, sz);
            --remaining;
        }
    }
}

bool ClientCore::CanLoadMedia(const std::string& hash) const {
    if (hash.empty()) return false;
    std::lock_guard<std::mutex> lk(media_mtx_);
    if ((hash == self_avatar_hash_ && !self_avatar_bytes_.empty()) || (hash == self_banner_hash_ && !self_banner_bytes_.empty())) return true;
    auto it = media_bytes_.find(hash);
    if (it != media_bytes_.end()) return !it->second.empty();
    return media_on_disk_.count(hash) != 0 || media_requested_.count(hash) == 0; // já pedida pela rede: espera chegar
}

bool ClientCore::TryGetMediaBytes(const std::string& hash, std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    if (hash.empty()) return false;

    bool had_on_disk = false;
    {
        std::lock_guard<std::mutex> lk(media_mtx_);
        if (hash == self_avatar_hash_ && !self_avatar_bytes_.empty()) { out_bytes = self_avatar_bytes_; return true; }
        if (hash == self_banner_hash_ && !self_banner_bytes_.empty()) { out_bytes = self_banner_bytes_; return true; }
        auto it = media_bytes_.find(hash);
        if (it != media_bytes_.end()) {
            if (it->second.empty()) return false;
            out_bytes = it->second;
            return true;
        }
        had_on_disk = media_on_disk_.count(hash) != 0;
        // Primeira vez que esta imagem é pedida: tenta o cache do disco antes de pedir pela rede
        if (!had_on_disk && !media_requested_.insert(hash).second) return false;
    }

    // Lê o disco sem segurar a trava: num HD lento a interface e a rede ficavam esperando por ela
    std::vector<uint8_t> disk;
    const std::filesystem::path f = PeerMediaCacheFile(hash);
    const auto u8 = f.u8string();
    const bool ok = !f.empty() && ReadBinaryFile(std::string(u8.begin(), u8.end()), kMaxProfileGifBytes, disk) && !disk.empty() &&
                    ComputeMediaHashHex(disk.data(), disk.size()) == hash;
    bool should_fetch = false;
    {
        std::lock_guard<std::mutex> lk(media_mtx_);
        if (ok) {
            media_on_disk_.insert(hash); // já está no disco: não precisa de outra cópia na RAM
            out_bytes = std::move(disk);
            return true;
        }
        media_on_disk_.erase(hash); // arquivo sumiu (limpeza do cache): busca pela rede
        if (net_running_.load()) {
            media_requested_.insert(hash);
            should_fetch = true;
        } else {
            media_requested_.erase(hash);
        }
    }
    if (should_fetch) {
        SendControl({
            {"type", "get_peer_media"},
            {"hash", hash}
        });
    }
    return false;
}

void ClientCore::ReleaseMediaBytes(const std::string& hash) {
    if (hash.empty()) return;
    std::lock_guard<std::mutex> lk(media_mtx_);
    auto it = media_bytes_.find(hash);
    if (it == media_bytes_.end() || it->second.empty()) return;
    std::error_code ec;
    const std::filesystem::path f = PeerMediaCacheFile(hash);
    if (f.empty() || !std::filesystem::exists(f, ec)) return; // sem cópia no disco: mantém na RAM
    media_bytes_.erase(it);
    media_on_disk_.insert(hash);
}

bool ClientCore::PopNotification(std::string& out_msg) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    if (pending_notifications_.empty()) return false;
    out_msg = std::move(pending_notifications_.front());
    pending_notifications_.pop_front();
    return true;
}

bool ClientCore::ConsumeFlashRequest(std::string& out_title, std::string& out_body) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    if (!has_pending_flash_) return false;
    has_pending_flash_ = false;
    out_title = std::move(pending_flash_title_);
    out_body = std::move(pending_flash_body_);
    return true;
}

void ClientCore::OnSystemResume() {
    AppendAppLog("[Client] Sistema retomado da suspensão — revalidando sessão, nuvem e conexão.");
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (cloud_token_refresh_at_ms_ > 0) {
            cloud_token_refresh_at_ms_ = 1; // Força a verificação imediata da saúde do token
        }
        if (reconnect_waiting_) {
            next_reconnect_ms_ = NowSteadyMs(); // "agora" (com a conta à prova da volta do relógio, 0 não serve)
        }
        BumpStateVersion();
    }
    RefreshCloudFriendsAsync();
    if (local_server_.IsRunning()) {
        TriggerCloudHostPublishNow();
    }
}

void ClientCore::SetPresenceStatus(PresenceStatus status) {
    bool left_invisible = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        {
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            left_invisible = config_.presence_status == PresenceStatus::Invisible && status != PresenceStatus::Invisible;
        }
        EditConfig([status](ClientConfig& c) { c.presence_status = status; });
        for (auto& p : peers_) {
            if (p.id == self_peer_id_) {
                p.presence = status;
                break;
            }
        }
        BumpStateVersion();
    }
    if (net_running_.load()) {
        SendControl({
            {"type", "set_presence"},
            {"presence", static_cast<int>(status)}
        });
    }
    if (left_invisible) RefreshCloudFriendsAsync();
}

void ClientCore::SetPeerVolumePersistent(uint32_t peer_id, uint64_t account_id, float volume) {
    float clamped = std::clamp(volume, 0.0f, 2.0f);
    audio_.SetPeerVolume(peer_id, clamped);
    if (account_id != 0) {
        EditConfig([account_id, clamped](ClientConfig& c) {
            if (std::fabs(clamped - 1.0f) < 0.01f) {
                c.peer_volumes.erase(account_id);
            } else {
                c.peer_volumes[account_id] = clamped;
            }
        });
    }
}

void ClientCore::SetPeerMutePersistent(uint32_t peer_id, uint64_t account_id, bool muted) {
    audio_.SetPeerLocalMute(peer_id, muted);
    if (account_id != 0) {
        EditConfig([account_id, muted](ClientConfig& c) {
            if (muted) c.peer_mutes[account_id] = true;
            else c.peer_mutes.erase(account_id);
        });
    }
}

void ClientCore::ApplySavedPeerAudioPrefsLocked() {
    std::lock_guard<std::recursive_mutex> ck(config_mtx_);
    for (const auto& p : peers_) {
        if (p.id == 0 || p.id == self_peer_id_ || p.account_id == 0) continue;
        auto vit = config_.peer_volumes.find(p.account_id);
        if (vit != config_.peer_volumes.end()) {
            audio_.SetPeerVolume(p.id, vit->second);
        }
        auto mit = config_.peer_mutes.find(p.account_id);
        if (mit != config_.peer_mutes.end()) {
            audio_.SetPeerLocalMute(p.id, mit->second);
        }
    }
}

void ClientCore::RunNatDiscoveryWorker(uint16_t tcp_port, uint16_t udp_port) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    NatDiscoveryResult res = SetupHostConnectivity(tcp_port, udp_port);
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        nat_result_ = std::move(res);
        nat_discovering_ = false;
        BumpStateVersion();
    }
    TriggerCloudHostPublishNow();
}

void ClientCore::StopFailoverHostIfRunning() {
    if (!host_is_failover_.load()) return;
    StopLocalHost(false);
    host_is_failover_.store(false);
    std::lock_guard<std::mutex> lk(state_mtx_);
    failover_invite_code_.clear();
}

bool ClientCore::StartLocalHost(uint16_t port, const std::string& server_name, uint32_t accent_color) {
    if (kSingleOfficialServerMode && config_loaded_ && kCompiledDedicatedInviteLink[0] != '\0') {
        return JoinByInviteLink(kCompiledDedicatedInviteLink, false);
    }
    StopFailoverHostIfRunning();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        reconnect_waiting_ = false;
        reconnect_target_link_.clear();
        reconnect_target_name_.clear();
        active_remote_link_.clear();
    }

    // Se o nosso servidor hub embutido já está rodando e conectado localmente, cria a guild nova sem emendas
    // sem derrubar a sessão de login autenticada do usuário!
    if (local_server_.IsRunning() && net_running_.load()) {
        bool already_on_local = false;
        bool need_nat = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            already_on_local = (connected_host_ == "127.0.0.1" || connected_host_ == "::1");
            need_nat = (!nat_discovering_ && nat_result_.lan_ipv4.empty());
        }
        if (already_on_local) {
            if (need_nat) {
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    nat_discovering_ = true;
                    nat_result_ = NatDiscoveryResult{};
                }
                JoinNatThread();
                nat_thread_ = std::thread(&ClientCore::RunNatDiscoveryWorker, this,
                                          local_server_.TcpPort(), local_server_.UdpPort());
            }
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                EditConfig([server_name](ClientConfig& c) {
                    c.auto_host_local = true;
                    c.active_server_mode = "local";
                    c.host_server_name = server_name;
                });
                has_saved_local_server_ = true;
            }
            CreateGuild(server_name, accent_color, true);
            if (!cloud_host_running_.load()) StartCloudHostRendezvousLoop();
            else TriggerCloudHostPublishNow();
            return true;
        }
    }

    StopLocalHost(false);
    local_server_.SetAuthConfig(auth_config_);
    if (!local_server_.Start(port, GetServerStatePath(), server_name, accent_color, true)) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        status_message_ = "Porta " + std::to_string(port) + " ocupada.";
        pending_notifications_.push_back("Não foi possível iniciar o servidor (porta ocupada).");
        BumpStateVersion();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        EditConfig([server_name, tp = local_server_.TcpPort()](ClientConfig& c) {
            c.host_port = tp;
            c.host_server_name = server_name;
            c.auto_host_local = true;
            c.active_server_mode = "local";
        });
        has_saved_local_server_ = true;

        nat_discovering_ = true;
        nat_result_ = NatDiscoveryResult{};
        nat_result_.summary = "Configurando UPnP no roteador e registrando rota global na nuvem...";
    }
    JoinNatThread();
    nat_thread_ = std::thread(&ClientCore::RunNatDiscoveryWorker, this, local_server_.TcpPort(), local_server_.UdpPort());
    StartCloudHostRendezvousLoop();

    ConnectAsync("127.0.0.1", local_server_.TcpPort(), "");
    return true;
}

bool ClientCore::ResumeSavedLocalHost(bool connect_client) {
    if (kSingleOfficialServerMode && config_loaded_ && kCompiledDedicatedInviteLink[0] != '\0') {
        return connect_client ? JoinByInviteLink(kCompiledDedicatedInviteLink, false) : true;
    }
    StopFailoverHostIfRunning();
    if (!HasSavedLocalServerFile()) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        has_saved_local_server_ = false;
        return false;
    }

    if (connect_client) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        reconnect_waiting_ = false;
        reconnect_target_link_.clear();
        reconnect_target_name_.clear();
        active_remote_link_.clear();
    }

    if (!local_server_.IsRunning()) {
        local_server_.SetAuthConfig(auth_config_);
        uint16_t want_port = kDefaultPort;
        std::string sname;
        uint32_t s_accent = 0;
        {
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            want_port = config_.host_port ? config_.host_port : kDefaultPort;
            sname = config_.host_server_name.empty() ? "GABCORD" : config_.host_server_name;
            s_accent = config_.accent_color;
        }
        // ensure_named_guild = false -> carrega as guilds salvas SEM criar duplicatas!
        if (!local_server_.Start(want_port, GetServerStatePath(), sname, s_accent, false)) {
            if (!local_server_.Start(0, GetServerStatePath(), sname, s_accent, false)) {
                return false;
            }
        }
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            EditConfig([tp = local_server_.TcpPort()](ClientConfig& c) { c.host_port = tp; }, false);
            has_saved_local_server_ = true;
            nat_discovering_ = true;
            nat_result_ = NatDiscoveryResult{};
            nat_result_.summary = "Abrindo servidor salvo (Nuvem + UPnP / IPv6 / LAN)...";
        }
        JoinNatThread();
        nat_thread_ = std::thread(&ClientCore::RunNatDiscoveryWorker, this, local_server_.TcpPort(), local_server_.UdpPort());
        StartCloudHostRendezvousLoop();
    } else if (!cloud_host_running_.load()) {
        StartCloudHostRendezvousLoop();
    }

    if (connect_client) {
        bool already_local = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            EditConfig([](ClientConfig& c) {
                c.auto_host_local = true;
                c.active_server_mode = "local";
            });
            has_saved_local_server_ = true;
            already_local = (conn_state_ == ConnectionState::Connected &&
                             !using_rudp_tunnel_ &&
                             (connected_host_ == "127.0.0.1" || connected_host_ == "::1"));
        }
        if (!already_local) {
            ConnectAsync("127.0.0.1", local_server_.TcpPort(), "");
        }
    }
    return true;
}

void ClientCore::StopLocalHost(bool disable_auto_host) {
    StopCloudHostRendezvousLoop();
    JoinNatThread();
    if (disable_auto_host) {
        EditConfig([](ClientConfig& c) {
            c.auto_host_local = false;
            if (c.active_server_mode == "local") c.active_server_mode.clear();
        });
    }
    if (local_server_.IsRunning()) {
        NatDiscoveryResult nat_copy;
        uint16_t tp = local_server_.TcpPort();
        uint16_t up = local_server_.UdpPort();
        bool was_local = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            nat_copy = nat_result_;
            was_local = !using_rudp_tunnel_ && (connected_host_ == "127.0.0.1" || connected_host_ == "::1");
            nat_result_ = NatDiscoveryResult{};
            nat_discovering_ = false;
        }
        if (was_local) {
            Disconnect();
        }
        TeardownUpnpMappings(nat_copy, tp, up);
        local_server_.Stop();
    }
    host_is_failover_.store(false);
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        failover_invite_code_.clear();
        BumpStateVersion();
    }
}

void ClientCore::LeaveCurrentServer() {
    if (kSingleOfficialServerMode && config_loaded_) {
        return;
    }
    StopFailoverHostIfRunning();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        reconnect_waiting_ = false;
        reconnect_target_link_.clear();
        reconnect_target_name_.clear();
        active_remote_link_.clear();
        EditConfig([](ClientConfig& c) {
            if (c.active_server_mode == "remote") {
                c.active_server_mode.clear();
                c.last_invite_link.clear();
            }
        });
    }
    Disconnect();
}

void ClientCore::CancelAutoReconnect() {
    connect_gen_.fetch_add(1);
    std::lock_guard<std::mutex> lk(state_mtx_);
    reconnect_waiting_ = false;
    reconnect_target_link_.clear();
    reconnect_target_name_.clear();
    if (conn_state_ == ConnectionState::Connecting) {
        conn_state_ = ConnectionState::Disconnected;
    }
    status_message_ = "Pronto — crie um servidor ou cole um link de convite";
    BumpStateVersion();
}

void ClientCore::RetryAutoReconnectNow() {
    std::string target;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        target = reconnect_target_link_;
        next_reconnect_ms_ = NowSteadyMs();
    }
    if (!target.empty()) {
        JoinByInviteLink(target, true);
    }
}

void ClientCore::SetLastSelectedGuild(uint64_t guild_id) {
    if (guild_id == 0) return;
    bool changed = false;
    {
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        changed = (config_.last_selected_guild_id != guild_id);
    }
    if (changed) EditConfig([guild_id](ClientConfig& c) { c.last_selected_guild_id = guild_id; });
}

void ClientCore::ConnectAsync(const std::string& host, uint16_t port, const std::string& auto_join_code) {
    Disconnect(false);
    JoinConnectThread();

    uint64_t gen = connect_gen_.fetch_add(1) + 1;
    std::vector<std::pair<std::string, uint16_t>> cands = {{host, port}};
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        conn_state_ = ConnectionState::Connecting;
        status_message_ = "Conectando em " + host + ":" + std::to_string(port) + "...";
        BumpStateVersion();
    }
    connect_thread_ = std::thread(&ClientCore::ConnectCandidatesWorker, this, gen,
                                  std::move(cands), auto_join_code, host, std::string{}, false, false);
}

bool ClientCore::JoinByInviteLink(const std::string& link_or_addr, bool is_auto_reconnect) {
    std::string effective_link = link_or_addr;
    if (kSingleOfficialServerMode && config_loaded_ && kCompiledDedicatedServerHost[0] != '\0') {
        effective_link = kCompiledDedicatedInviteLink;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            const bool already_connected = (conn_state_ == ConnectionState::Connected &&
                                            connected_host_ == kCompiledDedicatedServerHost &&
                                            connected_port_ == kCompiledDedicatedServerPort);
            const bool already_connecting = (conn_state_ == ConnectionState::Connecting &&
                                             active_remote_link_ == kCompiledDedicatedInviteLink);
            if (already_connected || already_connecting) {
                return true;
            }
        }
    }

    InviteLinkData data;
    if (!DecodeInviteLink(effective_link, data)) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        status_message_ = "Link de convite inválido. Cole um link gabcord://join/... ou IP:porta.";
        return false;
    }

    auto candidates = data.BuildCandidates();
    // Trava automaticamente no servidor dedicado 24/7 de Vinhedo sempre que entrar no GABCORD Squad (atualiza links legados com IP de casa!)
    bool upgraded_to_dedicated = false;
    if ((data.invite_code == kCompiledDedicatedInviteCode || (kSingleOfficialServerMode && config_loaded_)) &&
        kCompiledDedicatedServerHost[0] != '\0') {
        candidates.clear();
        candidates.push_back({kCompiledDedicatedServerHost, kCompiledDedicatedServerPort});
        upgraded_to_dedicated = true;
    }
    if (candidates.empty()) {
        // Código de guild puro como GAB-XXXXXX: se já está conectado localmente/no mesmo servidor, entra na guild;
        // senão, se o login na nuvem do Supabase está ativo, resolve o host dinamicamente a partir de server_hosts!
        if (!data.invite_code.empty()) {
            if (net_running_.load()) {
                JoinGuild(data.invite_code);
                return true;
            }
            bool has_cloud = false;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                std::lock_guard<std::recursive_mutex> ck(config_mtx_);
                has_cloud = auth_config_.HasSupabaseConfigured() &&
                            (!cloud_access_token_.empty() || !config_.supabase_refresh_token.empty());
            }
            if (!has_cloud) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                status_message_ = "Conecte a um servidor ou cole o link completo gabcord://join/...";
                return false;
            }
        } else {
            std::lock_guard<std::mutex> lk(state_mtx_);
            status_message_ = "Conecte a um servidor ou cole o link completo gabcord://join/...";
            return false;
        }
    }

    StopFailoverHostIfRunning();
    Disconnect(is_auto_reconnect);
    JoinConnectThread();

    std::string raw_link = upgraded_to_dedicated ? std::string(kCompiledDedicatedInviteLink)
                         : ((link_or_addr.rfind("gabcord://", 0) == 0) ? link_or_addr
                            : (candidates.empty() ? data.invite_code : EncodeInviteLink(data)));
    std::string disp_name = data.server_name.empty() ? (data.invite_code.empty() ? "servidor GABCORD" : data.invite_code)
                                                     : data.server_name;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        last_joined_link_ = data;
        reconnect_target_link_ = raw_link;
        reconnect_target_name_ = disp_name;
        active_remote_link_ = raw_link;
        conn_state_ = ConnectionState::Connecting;
        status_message_ = (is_auto_reconnect ? "Reconectando em " : "Conectando em ") + disp_name + "...";
        if (!raw_link.empty()) {
            EditConfig([disp_name, raw_link](ClientConfig& c) {
                c.RememberServer(disp_name, raw_link);
                c.active_server_mode = "remote";
                c.last_invite_link = raw_link;
            });
        }
        BumpStateVersion();
    }

    uint64_t gen = connect_gen_.fetch_add(1) + 1;
    connect_thread_ = std::thread(&ClientCore::ConnectCandidatesWorker, this, gen,
                                  std::move(candidates), data.invite_code,
                                  disp_name, raw_link, false, is_auto_reconnect);
    return true;
}

bool ClientCore::TryNatPunchConnect(uint64_t gen,
                                    const AuthServerConfig& sb_cfg,
                                    const std::string& sb_tok,
                                    const std::string& self_uuid,
                                    const CloudServerHostRecord& cloud_host,
                                    const std::string& invite_code,
                                    UdpSocket& out_udp,
                                    Endpoint& out_host_ep,
                                    uint32_t& out_session_id,
                                    std::atomic<bool>* cancel_early) {
    auto cancelled = [&]() -> bool {
        return gen != connect_gen_.load() || (cancel_early && cancel_early->load());
    };
    out_host_ep = Endpoint{};
    out_session_id = 0;
    if (!sb_cfg.HasSupabaseConfigured() || sb_tok.empty() || self_uuid.empty() || invite_code.empty() || cancelled()) {
        return false;
    }

    UdpSocket u;
    if (!u.Bind(0, "", kClientUdpBufferBytes)) return false;
    const uint16_t local_udp_port = u.BoundPort();

    // 1. Descobre os NOSSOS endpoints externos STUN exatos IPv4 + IPv6 usando ESTE mesmo UdpSocket, para as 4-tuplas de NAT/firewall baterem!
    uint8_t stun_req[20]{};
    BuildStunBindingRequest(stun_req);
    const std::pair<const char*, uint16_t> stun_srvs[] = {
        {"stun.l.google.com", 19302},
        {"stun.cloudflare.com", 3478}
    };
    const std::string local_out_v6 = GetPreferredOutboundIPv6();
    for (const auto& [sh, sp] : stun_srvs) {
        Endpoint sep4;
        if (ResolveEndpoint(sh, sp, sep4, AF_INET)) {
            u.SendTo(stun_req, sizeof(stun_req), sep4);
        }
        if (!local_out_v6.empty()) {
            Endpoint sep6;
            if (ResolveEndpoint(sh, sp, sep6, AF_INET6)) {
                u.SendTo(stun_req, sizeof(stun_req), sep6);
            }
        }
    }

    std::string cli_stun_ip;
    uint16_t cli_stun_port = 0;
    std::string cli_stun_v6;
    uint16_t cli_stun_v6_port = 0;
    uint8_t rxbuf[512]{};
    const uint32_t stun_deadline = NowSteadyMs() + 550u;
    // Prazos por diferença com sinal: aguentam o relógio de 32 bits voltando a zero no meio da espera
    while (static_cast<int32_t>(NowSteadyMs() - stun_deadline) < 0 && !cancelled()) {
        Endpoint from;
        int n = u.RecvFrom(rxbuf, sizeof(rxbuf), from, 50);
        if (n > 0 && IsStunBindingResponse(rxbuf, static_cast<size_t>(n)) &&
            StunResponseMatchesTx(rxbuf, static_cast<size_t>(n), stun_req + 8)) {
            std::string sip;
            uint16_t sport = 0;
            if (ParseStunBindingResponse(rxbuf, static_cast<size_t>(n), sip, sport) && !sip.empty() && sport != 0) {
                if (sip.find(':') != std::string::npos) {
                    if (cli_stun_v6.empty()) {
                        cli_stun_v6 = sip;
                        cli_stun_v6_port = sport;
                    }
                } else {
                    if (cli_stun_ip.empty()) {
                        cli_stun_ip = sip;
                        cli_stun_port = sport;
                    }
                }
                const bool v6_done = local_out_v6.empty() || !cli_stun_v6.empty();
                if (!cli_stun_ip.empty() && v6_done) break;
            }
        }
    }
    if (cancelled()) return false;

    const std::string cli_lan4 = GetPreferredLanIPv4();
    std::string cli_v6 = !cli_stun_v6.empty() ? cli_stun_v6 : local_out_v6;
    if (cli_v6.empty()) {
        auto cli_v6s = GetGlobalIPv6Addresses();
        if (!cli_v6s.empty()) cli_v6 = cli_v6s[0];
    }
    const uint16_t cli_v6_port = (cli_stun_v6_port != 0) ? cli_stun_v6_port : local_udp_port;

    // 2. Gera um nonce de sessão criptográfico de 128 bits e publica a linha em nat_signals no Supabase
    const std::string nonce_hex = GenerateRandomHexToken(16); // 32 caracteres hex
    uint64_t nonce_lo = 0, nonce_hi = 0;
    uint32_t session_id = 0;
    if (!ParseHexNonce128(nonce_hex, nonce_lo, nonce_hi, session_id)) return false;

    CloudNatSignalRecord sig{};
    sig.invite_code = invite_code;
    sig.from_user_id = self_uuid;
    sig.session_nonce = nonce_hex;
    sig.client_lan_ipv4 = cli_lan4;
    sig.client_ipv6 = cli_v6;
    sig.client_ipv6_port = cli_v6_port;
    sig.client_stun_ipv4 = cli_stun_ip;
    sig.client_stun_port = cli_stun_port;

    int64_t sig_id = 0;
    if (!SupabasePostNatSignal(sb_cfg, sb_tok, sig, sig_id) || sig_id <= 0) {
        return false;
    }

    // 3. Monta os alvos de punch UDP do host a partir de cloud_host (e atualiza quando o host confirma o sinal!)
    std::vector<Endpoint> host_targets;
    auto add_target = [&](const std::string& ip, uint16_t port) {
        if (ip.empty() || port == 0) return;
        Endpoint ep;
        if (!ResolveEndpoint(ip, port, ep, AF_UNSPEC)) return;
        for (const auto& ex : host_targets) if (ex.Equals(ep)) return;
        host_targets.push_back(ep);
    };
    add_target(cloud_host.lan_ipv4, cloud_host.tcp_port);
    add_target(cloud_host.public_ipv6, cloud_host.tcp_port);
    add_target(cloud_host.stun_ipv4, cloud_host.stun_port);

    UdpNatPunchPacket punch_pkt{};
    punch_pkt.type = UdpPacketType::NatPunch;
    punch_pkt.role = 1; // cliente -> host
    punch_pkt.session_id = session_id;
    punch_pkt.nonce_lo = nonce_lo;
    punch_pkt.nonce_hi = nonce_hi;
    uint8_t punch_wire[kUdpNatPunchPacketSize]{};
    SerializeUdpNatPunch(punch_pkt, punch_wire);

    const uint32_t punch_deadline = NowSteadyMs() + 3000u;
    uint32_t last_burst_ms = 0;
    uint32_t last_sig_poll_ms = 0;
    bool host_acked = false;
    bool bridge_ready = false;
    Endpoint winner_ep{};

    while (static_cast<int32_t>(NowSteadyMs() - punch_deadline) < 0 && !cancelled()) {
        const uint32_t now_ms = NowSteadyMs();

        if (!host_acked && (last_sig_poll_ms == 0 || (now_ms - last_sig_poll_ms) >= 280u)) {
            last_sig_poll_ms = now_ms;
            CloudNatSignalRecord updated{};
            if (SupabaseGetNatSignal(sb_cfg, sb_tok, sig_id, updated) && updated.host_acked) {
                host_acked = true;
                add_target(updated.host_ipv6, updated.host_port);
                add_target(updated.host_stun_ipv4, updated.host_stun_port);
                last_burst_ms = 0; // Dispara na hora usando os endpoints que o host acabou de confirmar!
            }
        }

        if (!host_targets.empty() && (last_burst_ms == 0 || (now_ms - last_burst_ms) >= 100u)) {
            last_burst_ms = now_ms;
            for (const auto& ep : host_targets) {
                u.SendTo(punch_wire, sizeof(punch_wire), ep);
            }
        }

        Endpoint from;
        int n = u.RecvFrom(rxbuf, sizeof(rxbuf), from, 50);
        if (n <= 0) continue;
        if (IsStunBindingResponse(rxbuf, static_cast<size_t>(n))) continue;

        UdpNatPunchPacket rxp{};
        if (DeserializeUdpNatPunch(rxbuf, static_cast<size_t>(n), rxp) &&
            rxp.session_id == session_id && rxp.nonce_lo == nonce_lo && rxp.nonce_hi == nonce_hi) {
            winner_ep = from;
            bool known = false;
            for (const auto& ex : host_targets) if (ex.Equals(from)) { known = true; break; }
            if (!known) host_targets.push_back(from);

            UdpNatPunchPacket ack = punch_pkt;
            ack.type = UdpPacketType::NatPunchAck;
            uint8_t ack_wire[kUdpNatPunchPacketSize]{};
            SerializeUdpNatPunch(ack, ack_wire);
            for (int i = 0; i < 3; ++i) u.SendTo(ack_wire, sizeof(ack_wire), winner_ep);

            // O host só envia NatPunchAck DEPOIS de criar a ponte de host RudpPeer para esta sessão!
            if (rxp.type == UdpPacketType::NatPunchAck) {
                bridge_ready = true;
                break;
            }
        }
    }

    SupabaseDeleteNatSignal(sb_cfg, sb_tok, sig_id);

    if (!bridge_ready || !winner_ep.valid || cancelled()) {
        return false;
    }

    out_udp = std::move(u);
    out_host_ep = winner_ep;
    out_session_id = session_id;
    return true;
}

bool ClientCore::TryCloudRelayConnect(uint64_t gen,
                                      const AuthServerConfig& sb_cfg,
                                      const std::string& sb_tok,
                                      const std::string& self_uuid,
                                      const std::string& invite_code,
                                      std::shared_ptr<SupabaseRelaySession>& out_relay,
                                      Endpoint& out_host_ep,
                                      uint32_t& out_session_id,
                                      std::atomic<bool>* cancel_early) {
    auto cancelled = [&]() -> bool {
        return gen != connect_gen_.load() || (cancel_early && cancel_early->load());
    };
    out_relay.reset();
    out_host_ep = Endpoint{};
    out_session_id = 0;
    if (!sb_cfg.HasSupabaseConfigured() || sb_tok.empty() || self_uuid.empty() || invite_code.empty() || cancelled()) {
        return false;
    }

    const std::string nonce_hex = GenerateRandomHexToken(16); // 32 caracteres hex (segredo da sala de 128 bits)
    uint64_t nonce_lo = 0, nonce_hi = 0;
    uint32_t session_id = 0;
    if (!ParseHexNonce128(nonce_hex, nonce_lo, nonce_hi, session_id) || session_id == 0) return false;
    const Endpoint virt_ep = MakeRelayEndpoint(session_id);

    auto relay = std::make_shared<SupabaseRelaySession>();
    bool joined = relay->Start(
        sb_cfg, sb_tok, nonce_hex, session_id,
        [this, virt_ep](const uint8_t* data, size_t len) {
            if (!data || len == 0 || !net_running_.load()) return;
            // Entrega os quadros RUDP direto no RudpPeer, para a latência mínima de TCP/chat/arquivos;
            // enfileira os quadros de tempo real Voice/Video/Pong/PLI para o UdpRecvLoop de thread única.
            if (static_cast<UdpPacketType>(data[0]) == UdpPacketType::RudpPacket) {
                std::shared_ptr<RudpPeer> bridge;
                {
                    std::lock_guard<std::mutex> rlk(rudp_mtx_);
                    bridge = rudp_client_;
                }
                if (bridge) bridge->OnUdpPacket(data, len, virt_ep);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(relay_rx_mtx_);
                if (relay_rx_queue_.size() >= 512) relay_rx_queue_.pop_front();
                relay_rx_queue_.emplace_back(virt_ep, std::vector<uint8_t>(data, data + len));
            }
            relay_rx_cv_.notify_one();
        },
        4500);
    if (!joined || cancelled()) {
        relay->Stop();
        return false;
    }

    CloudNatSignalRecord sig{};
    sig.invite_code = invite_code;
    sig.from_user_id = self_uuid;
    sig.session_nonce = nonce_hex;
    sig.client_stun_ipv4 = "RELAY";
    sig.client_stun_port = 443;

    int64_t sig_id = 0;
    if (!SupabasePostNatSignal(sb_cfg, sb_tok, sig, sig_id) || sig_id <= 0) {
        relay->Stop();
        return false;
    }

    const uint32_t deadline = NowSteadyMs() + 5000u;
    bool host_ready = false;
    while (static_cast<int32_t>(NowSteadyMs() - deadline) < 0 && !cancelled() && relay->IsConnected()) {
        CloudNatSignalRecord updated{};
        if (SupabaseGetNatSignal(sb_cfg, sb_tok, sig_id, updated) &&
            updated.host_acked && updated.host_stun_ipv4 == "RELAY_READY") {
            host_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(160));
    }

    SupabaseDeleteNatSignal(sb_cfg, sb_tok, sig_id);

    if (!host_ready || !relay->IsConnected() || cancelled()) {
        relay->Stop();
        return false;
    }

    out_relay = std::move(relay);
    out_host_ep = virt_ep;
    out_session_id = session_id;
    return true;
}

void ClientCore::ConnectCandidatesWorker(uint64_t gen,
                                         std::vector<std::pair<std::string, uint16_t>> candidates,
                                         std::string auto_join_code,
                                         std::string display_name,
                                         std::string raw_link,
                                         bool auth_handshake_only,
                                         bool is_auto_reconnect) {
    // 0. Consulta o diretório de servidores na nuvem do Supabase atrás de endpoints de host recentes (sobrevive à troca de IP pelo provedor!)
    // Se o app abriu instantaneamente com uma sessão em cache enquanto a renovação silenciosa ainda está terminando (~300ms),
    // espera um pouco para que o diretório na nuvem / P2P / Relay e o hello com JWT já tenham o access token novo.
    AuthServerConfig sb_cfg;
    std::string sb_tok, self_uuid;
    for (int wait_i = 0; wait_i < 60; ++wait_i) {
        bool has_ref = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            sb_cfg = auth_config_;
            sb_tok = cloud_access_token_;
            self_uuid = self_account_.cloud_uuid;
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            has_ref = !config_.supabase_refresh_token.empty();
        }
        if (!sb_cfg.HasSupabaseConfigured() || !sb_tok.empty() || !has_ref || gen != connect_gen_.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }

    // Servidor oficial dedicado 24/7 de Vinhedo: conecta estritamente direto (NUNCA deixa concessões P2P/Relay desatualizadas
    // de server_hosts do Supabase nem salas de failover locais separarem os usuários de 144.33.12.173:47890!).
    const bool is_official_dedicated =
        (kCompiledDedicatedServerHost[0] != '\0') &&
        ((auto_join_code == kCompiledDedicatedInviteCode) ||
         (!candidates.empty() && candidates[0].first == kCompiledDedicatedServerHost &&
          candidates[0].second == kCompiledDedicatedServerPort));
    if (is_official_dedicated) {
        candidates.clear();
        candidates.push_back({kCompiledDedicatedServerHost, kCompiledDedicatedServerPort});
        if (display_name.empty()) display_name = kCompiledDedicatedServerName;
    }

    CloudServerHostRecord cloud_host{};
    bool has_cloud_host = false;
    if (!is_official_dedicated && !auth_handshake_only && !auto_join_code.empty() && sb_cfg.HasSupabaseConfigured() && !sb_tok.empty()) {
        has_cloud_host = SupabaseLookupServerHost(sb_cfg, sb_tok, auto_join_code, cloud_host);
        if (has_cloud_host) {
            if (!cloud_host.server_name.empty()) display_name = cloud_host.server_name;
            auto add_cand = [&](const std::string& h, uint16_t p) {
                if (h.empty() || p == 0) return;
                for (const auto& [eh, ep] : candidates) if (eh == h && ep == p) return;
                candidates.push_back({h, p});
            };
            // Coloca na frente os endpoints mais recentes vindos da nuvem!
            std::vector<std::pair<std::string, uint16_t>> fresh;
            if (!cloud_host.lan_ipv4.empty() && cloud_host.tcp_port != 0) fresh.push_back({cloud_host.lan_ipv4, cloud_host.tcp_port});
            if (!cloud_host.public_ipv6.empty() && cloud_host.tcp_port != 0) fresh.push_back({cloud_host.public_ipv6, cloud_host.tcp_port});
            if (cloud_host.upnp_ready && !cloud_host.stun_ipv4.empty() && cloud_host.tcp_port != 0) {
                fresh.push_back({cloud_host.stun_ipv4, cloud_host.tcp_port});
            }
            for (const auto& c : candidates) {
                // Pula IPs de CGNAT não roteáveis (100.64.0.0/10) salvos por engano em links de convite antigos
                if (c.first.rfind("100.", 0) == 0 && IsPrivateOrCgnatIPv4Addr(c.first)) continue;
                bool dup = false;
                for (const auto& f : fresh) if (f.first == c.first && f.second == c.second) { dup = true; break; }
                if (!dup) fresh.push_back(c);
            }
            candidates.swap(fresh);
            (void)add_cand;
        }
    }
    if (gen != connect_gen_.load()) return;

    // 1. Corrida paralela de transportes Happy-Eyeballs em menos de 1.5s (TCP direto + punch UDP P2P + Cloud Relay TLS 443)
    //    Guarda em cache o último transporte vencedor por invite_code, para as próximas entradas conectarem quase na hora!
    std::string cached_transport;
    {
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        cached_transport = config_.GetServerTransport(!auto_join_code.empty() ? auto_join_code : raw_link);
    }

    TcpSocket sock;
    std::string winner_host;
    uint16_t winner_port = 0;
    UdpSocket udp_sock;
    std::shared_ptr<SupabaseRelaySession> relay_sess;
    Endpoint punched_ep{};
    uint32_t punched_session_id = 0;
    bool via_rudp = false;
    bool via_relay = false;
    bool ok = false;

    const bool can_parallel_cloud = (!is_official_dedicated && !auth_handshake_only && has_cloud_host && cloud_host.online);
    if (!can_parallel_cloud) {
        const int direct_timeout_ms = is_official_dedicated ? 4500 : (is_auto_reconnect ? 2200 : 3200);
        ok = !candidates.empty() && sock.ConnectBestCandidate(candidates, winner_host, direct_timeout_ms);
        if (gen != connect_gen_.load()) {
            sock.Close();
            return;
        }
        if (ok) {
            winner_port = candidates[0].second;
            for (const auto& [h, p] : candidates) {
                if (h == winner_host) { winner_port = p; break; }
            }
            if (!udp_sock.Bind(0, "", kClientUdpBufferBytes)) {
                sock.Close();
                std::lock_guard<std::mutex> lk(state_mtx_);
                conn_state_ = ConnectionState::Disconnected;
                status_message_ = "Falha ao criar socket UDP dual-stack.";
                BumpStateVersion();
                return;
            }
        }
    } else {
        // Vantagem ultrarrápida de 180ms para LAN / porta aberta antes de disparar os sinais na nuvem (a não ser que o relay tenha vencido da última vez)
        if (cached_transport != "relay" && cached_transport != "p2p" && !candidates.empty()) {
            if (sock.ConnectBestCandidate(candidates, winner_host, 180)) {
                ok = true;
            }
        }
        if (gen != connect_gen_.load()) {
            sock.Close();
            return;
        }

        if (ok) {
            winner_port = candidates[0].second;
            for (const auto& [h, p] : candidates) {
                if (h == winner_host) { winner_port = p; break; }
            }
            if (!udp_sock.Bind(0, "", kClientUdpBufferBytes)) {
                sock.Close();
                ok = false;
            }
        } else {
            // Corrida paralela: TCP direto + punch de NAT P2P + Cloud Relay TLS 443 (começa em t=0 se cached_transport=="relay", senão em t=850ms)
            std::atomic<bool> race_won{false};
            std::mutex race_mtx;

            auto claim_direct = [&](TcpSocket&& s, const std::string& h) {
                UdpSocket u;
                if (!u.Bind(0, "", kClientUdpBufferBytes)) { s.Close(); return; }
                std::lock_guard<std::mutex> rlk(race_mtx);
                if (race_won.exchange(true)) { s.Close(); u.Close(); return; }
                sock = std::move(s);
                udp_sock = std::move(u);
                winner_host = h;
                winner_port = candidates.empty() ? kDefaultPort : candidates[0].second;
                for (const auto& [ch, cp] : candidates) {
                    if (ch == h) { winner_port = cp; break; }
                }
                via_rudp = false;
                via_relay = false;
                ok = true;
            };

            auto claim_p2p = [&](UdpSocket&& u, const Endpoint& ep, uint32_t sid) {
                std::lock_guard<std::mutex> rlk(race_mtx);
                if (race_won.exchange(true)) { u.Close(); return; }
                udp_sock = std::move(u);
                punched_ep = ep;
                punched_session_id = sid;
                via_rudp = true;
                via_relay = false;
                ok = true;
            };

            auto claim_relay = [&](std::shared_ptr<SupabaseRelaySession> rel, const Endpoint& ep, uint32_t sid) {
                std::lock_guard<std::mutex> rlk(race_mtx);
                if (race_won.exchange(true)) { if (rel) rel->Stop(); return; }
                relay_sess = std::move(rel);
                punched_ep = ep;
                punched_session_id = sid;
                via_rudp = true;
                via_relay = true;
                ok = true;
            };

            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                status_message_ = "Conectando rapidamente em " +
                                  (display_name.empty() ? "servidor" : display_name) + "...";
                BumpStateVersion();
            }

            std::thread t_direct;
            if (!candidates.empty()) {
                t_direct = std::thread([&]() {
                    TcpSocket ds;
                    std::string dh;
                    if (!race_won.load() && gen == connect_gen_.load() &&
                        ds.ConnectBestCandidate(candidates, dh, 850)) {
                        claim_direct(std::move(ds), dh);
                    }
                });
            }

            std::thread t_p2p([&]() {
                UdpSocket pu;
                Endpoint pep{};
                uint32_t psid = 0;
                if (TryNatPunchConnect(gen, sb_cfg, sb_tok, self_uuid, cloud_host, auto_join_code,
                                       pu, pep, psid, &race_won)) {
                    claim_p2p(std::move(pu), pep, psid);
                }
            });

            std::thread t_relay([&]() {
                if (cached_transport != "relay") {
                    const uint32_t wait_until = NowSteadyMs() + 850u;
                    while (static_cast<int32_t>(NowSteadyMs() - wait_until) < 0 && !race_won.load() &&
                           gen == connect_gen_.load()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(40));
                    }
                }
                if (race_won.load() || gen != connect_gen_.load()) return;
                std::shared_ptr<SupabaseRelaySession> rel;
                Endpoint rep{};
                uint32_t rsid = 0;
                if (TryCloudRelayConnect(gen, sb_cfg, sb_tok, self_uuid, auto_join_code,
                                         rel, rep, rsid, &race_won)) {
                    claim_relay(std::move(rel), rep, rsid);
                }
            });

            if (t_direct.joinable()) t_direct.join();
            if (t_p2p.joinable()) t_p2p.join();
            if (t_relay.joinable()) t_relay.join();
        }
    }

    if (gen != connect_gen_.load()) {
        if (relay_sess) relay_sess->Stop();
        sock.Close();
        udp_sock.Close();
        return;
    }

    if (!ok && !is_official_dedicated && !auth_handshake_only && !auto_join_code.empty() &&
        sb_cfg.HasSupabaseConfigured() && !sb_tok.empty() && !self_uuid.empty() && gen == connect_gen_.load()) {
        // Failover na nuvem 24/7, sempre ligado:
        // O PC do host original está offline -> acorda a guild direto da nuvem do Supabase (cloud_guilds + TODAS as cloud_messages),
        // elege de forma atômica este cliente como host ativo via claim_server_host_lease e deixa todos os outros amigos conectarem sem emendas!
        CloudGuildRecord cloud_guild{};
        if (SupabaseFetchCloudGuild(sb_cfg, sb_tok, auto_join_code, cloud_guild)) {
            if (!cloud_guild.server_name.empty()) display_name = cloud_guild.server_name;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                status_message_ = "Ativando servidor 24/7 (" +
                                  (display_name.empty() ? auto_join_code : display_name) + ")...";
                BumpStateVersion();
            }
            std::vector<CloudMessageRow> cloud_msgs;
            SupabaseFetchCloudMessages(sb_cfg, sb_tok, auto_join_code, cloud_msgs);

            if (gen == connect_gen_.load()) {
                // Sanitiza o invite_code para o caminho de cache de failover isolado (nunca mexe no server_state.json pessoal do usuário!)
                std::string safe_code;
                for (char ch : auto_join_code) {
                    if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_') {
                        safe_code.push_back(ch);
                    }
                }
                if (safe_code.empty()) safe_code = "guild";
                std::string failover_state = GetAppDataDirUtf8() + "\\failover_" + safe_code + ".json";

                StopLocalHost(false);
                local_server_.SetAuthConfig(sb_cfg);
                if (local_server_.Start(0, failover_state,
                                        display_name.empty() ? "GABCORD" : display_name,
                                        cloud_guild.accent_color, false, true)) {
                    std::vector<std::pair<ChatMessage, bool>> pairs;
                    pairs.reserve(cloud_msgs.size());
                    for (auto& cm : cloud_msgs) pairs.push_back({std::move(cm.message), cm.deleted});
                    std::vector<ChatMessage> unused_local;
                    bool unused_newer = false;
                    local_server_.ImportGuildCloudSnapshot(auto_join_code, cloud_guild.state_json,
                                                           cloud_guild.state_rev, pairs,
                                                           unused_local, unused_newer);

                    // Sondagem STUN rápida (<= 350ms) para a nossa concessão anunciar na hora os endpoints P2P públicos mais recentes
                    local_server_.SendStunRefreshProbe();
                    for (int w = 0; w < 7 && gen == connect_gen_.load(); ++w) {
                        std::string sip; uint16_t sp = 0;
                        if (local_server_.GetStunPublicEndpoint(sip, sp)) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    std::string stun_ip; uint16_t stun_port = 0;
                    local_server_.GetStunPublicEndpoint(stun_ip, stun_port);
                    std::string pub6; uint16_t pub6_port = 0;
                    if (!local_server_.GetStunPublicIPv6(pub6, pub6_port) || pub6.empty()) {
                        pub6 = GetPreferredOutboundIPv6();
                    }

                    CloudServerHostRecord desired{};
                    desired.invite_code = auto_join_code;
                    desired.host_user_id = self_uuid;
                    desired.server_name = display_name.empty() ? "GABCORD" : display_name;
                    desired.accent_color = cloud_guild.accent_color;
                    desired.tcp_port = local_server_.TcpPort();
                    desired.lan_ipv4 = GetPreferredLanIPv4();
                    desired.public_ipv6 = pub6;
                    desired.stun_ipv4 = stun_ip;
                    desired.stun_port = stun_port;
                    desired.upnp_ready = false;

                    CloudHostLeaseResult lease = SupabaseClaimServerHostLease(sb_cfg, sb_tok, desired, 35);
                    if (lease.ok && lease.claimed && gen == connect_gen_.load()) {
                        host_is_failover_.store(true);
                        {
                            std::lock_guard<std::mutex> lk(state_mtx_);
                            failover_invite_code_ = auto_join_code;
                        }
                        {
                            std::lock_guard<std::mutex> lk(published_codes_mtx_);
                            published_host_codes_ = { auto_join_code };
                        }
                        StartCloudHostRendezvousLoop();

                        if (sock.Connect("127.0.0.1", local_server_.TcpPort(), 3000) &&
                            udp_sock.Bind(0, "", kClientUdpBufferBytes)) {
                            winner_host = "127.0.0.1";
                            winner_port = local_server_.TcpPort();
                            via_rudp = false;
                            via_relay = false;
                            ok = true;
                        } else {
                            sock.Close();
                            udp_sock.Close();
                            StopFailoverHostIfRunning();
                        }
                    } else {
                        // Outro amigo reivindicou a concessão 24/7 instantes antes de nós -> desmonta o failover local e conecta NELE!
                        local_server_.Stop();
                        if (lease.ok && lease.host.online && gen == connect_gen_.load()) {
                            std::shared_ptr<SupabaseRelaySession> rel;
                            Endpoint rep{};
                            uint32_t rsid = 0;
                            UdpSocket pu;
                            if (TryNatPunchConnect(gen, sb_cfg, sb_tok, self_uuid, lease.host, auto_join_code,
                                                   pu, rep, rsid, nullptr)) {
                                udp_sock = std::move(pu);
                                punched_ep = rep;
                                punched_session_id = rsid;
                                via_rudp = true;
                                via_relay = false;
                                ok = true;
                            } else if (TryCloudRelayConnect(gen, sb_cfg, sb_tok, self_uuid, auto_join_code,
                                                            rel, rep, rsid, nullptr)) {
                                relay_sess = std::move(rel);
                                punched_ep = rep;
                                punched_session_id = rsid;
                                via_rudp = true;
                                via_relay = true;
                                ok = true;
                            }
                        }
                    }
                }
            }
        }
    }

    if (!ok) {
        if (relay_sess) relay_sess->Stop();
        std::lock_guard<std::mutex> lk(state_mtx_);
        conn_state_ = ConnectionState::Disconnected;
        if (!raw_link.empty() && !auth_handshake_only) {
            std::string target_nm = display_name.empty() ? "servidor" : display_name;
            reconnect_waiting_ = true;
            reconnect_target_link_ = raw_link;
            reconnect_target_name_ = target_nm;
            next_reconnect_ms_ = NowSteadyMs() + NextReconnectDelayMsLocked();
            status_message_ = "Reconectando em " + target_nm + "...";
            if (!is_auto_reconnect) {
                pending_notifications_.push_back(target_nm + " ainda não está sincronizado na nuvem — tentando novamente automaticamente.");
            }
        } else {
            status_message_ = "Não foi possível conectar ao servidor.";
            if (!is_auto_reconnect) {
                pending_notifications_.push_back("Não foi possível conectar ao servidor.");
            }
        }
        BumpStateVersion();
        return;
    }

    // Falha ao montar a ponte local depois de já ter achado o caminho: avisa a interface e, com link, deixa a
    // reconexão automática tentar de novo (antes ficava "Desconectado" sem redesenhar e sem nova tentativa)
    auto fail_bridge_locked = [&](const std::string& msg) {
        conn_state_ = ConnectionState::Disconnected;
        status_message_ = msg;
        if (!raw_link.empty() && !auth_handshake_only) {
            const std::string target_nm = display_name.empty() ? "servidor" : display_name;
            reconnect_waiting_ = true;
            reconnect_target_link_ = raw_link;
            reconnect_target_name_ = target_nm;
            next_reconnect_ms_ = NowSteadyMs() + NextReconnectDelayMsLocked();
        }
        BumpStateVersion();
    };

    if (via_rudp) {
        // Instala o socket UDP com punch OU a sessão do Cloud Relay, inicia a ponte RUDP + UdpRecvLoop ANTES da conexão TCP local!
        if (via_relay) {
            {
                std::lock_guard<std::mutex> qlk(relay_rx_mtx_);
                relay_rx_queue_.clear();
            }
            {
                std::lock_guard<std::mutex> rlk(rudp_mtx_);
                relay_client_ = relay_sess;
            }
            relay_mode_.store(true);
        } else {
            udp_ = std::move(udp_sock);
            relay_mode_.store(false);
        }

        auto bridge = std::make_shared<RudpPeer>();
        uint16_t bridge_port = 0;
        if (!bridge->StartClientBridge(
                punched_session_id, punched_ep,
                [this](const uint8_t* data, size_t len, const Endpoint& dst) {
                    SendUdpSafe(data, len, dst);
                },
                bridge_port)) {
            if (via_relay) {
                std::shared_ptr<SupabaseRelaySession> rel;
                {
                    std::lock_guard<std::mutex> rlk(rudp_mtx_);
                    rel.swap(relay_client_);
                }
                if (rel) rel->Stop();
                relay_mode_.store(false);
            } else {
                udp_.WakeRecv(); // tira o RecvFrom da espera longa
                udp_.Close();
            }
            std::lock_guard<std::mutex> lk(state_mtx_);
            fail_bridge_locked(via_relay ? "Falha ao iniciar túnel Relay local." : "Falha ao iniciar túnel P2P local.");
            return;
        }
        {
            std::lock_guard<std::mutex> rlk(rudp_mtx_);
            rudp_client_ = bridge;
        }
        net_running_.store(true);
        udp_thread_ = std::thread(&ClientCore::UdpRecvLoop, this);

        if (!sock.Connect("127.0.0.1", bridge_port, 5000)) {
            net_running_.store(false);
            relay_rx_cv_.notify_all();
            if (via_relay) {
                std::shared_ptr<SupabaseRelaySession> rel;
                {
                    std::lock_guard<std::mutex> rlk(rudp_mtx_);
                    rel.swap(relay_client_);
                }
                if (rel) rel->Stop();
                relay_mode_.store(false);
            }
            udp_.WakeRecv(); // tira o RecvFrom da espera longa
            udp_.Close();
            if (udp_thread_.joinable()) udp_thread_.join();
            bridge->Stop();
            {
                std::lock_guard<std::mutex> rlk(rudp_mtx_);
                rudp_client_.reset();
            }
            std::lock_guard<std::mutex> lk(state_mtx_);
            fail_bridge_locked(via_relay ? "Falha ao conectar ao túnel Relay." : "Falha ao conectar ao túnel P2P.");
            return;
        }
        winner_host = "127.0.0.1";
        winner_port = bridge_port;
        tcp_ = std::move(sock);
    } else {
        relay_mode_.store(false);
        tcp_ = std::move(sock);
        udp_ = std::move(udp_sock);
    }

    // Canal de controle sempre em TLS. No servidor oficial a chave pública do servidor é conferida (pin),
    // então ninguém no meio do caminho consegue se passar por ele nem ler o token de login.
    {
        const std::string tls_pin = is_official_dedicated ? std::string(kOfficialServerTlsPin) : std::string();
        std::string tls_err;
        if (!tcp_.StartTlsClient(tls_pin, 8000, &tls_err)) {
            AppendAppLog("[TLS] Falha na conexão segura: " + tls_err);
            // Na reconexão automática não perde a volta à call, e tenta de novo com a espera crescente
            Disconnect(is_auto_reconnect);
            std::lock_guard<std::mutex> lk(state_mtx_);
            status_message_ = "Falha na conexão segura com o servidor (TLS). " + tls_err;
            if (!raw_link.empty() && !auth_handshake_only) {
                const std::string target_nm = display_name.empty() ? "servidor" : display_name;
                reconnect_waiting_ = true;
                reconnect_target_link_ = raw_link;
                reconnect_target_name_ = target_nm;
                next_reconnect_ms_ = NowSteadyMs() + NextReconnectDelayMsLocked();
                status_message_ = "Falha na conexão segura (TLS) — tentando de novo em " + target_nm + "...";
            }
            BumpStateVersion();
            return;
        }
    }
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        tls_pin_for_session_ = is_official_dedicated ? std::string(kOfficialServerTlsPin) : std::string();
        on_official_server_.store(is_official_dedicated || g_official_for_tests.load(), std::memory_order_relaxed);
    }

    std::string sess_tok;
    std::string cur_handle;
    std::string hello_username, hello_status, hello_bio;
    uint32_t hello_accent = 0, hello_banner = 0;
    PresenceStatus hello_presence = PresenceStatus::Online;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        connected_host_ = winner_host;
        connected_port_ = winner_port;
        using_rudp_tunnel_ = via_rudp;
        using_cloud_relay_ = via_relay;
        if (via_rudp) {
            server_udp_ep_ = punched_ep;
        }
        pending_auto_join_code_ = auto_join_code;
        reconnect_waiting_ = false;
        {
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            sess_tok = config_.session_token;
            hello_username = config_.username;
            hello_accent = config_.accent_color;
            hello_banner = config_.banner_color;
            hello_status = config_.custom_status;
            hello_bio = config_.bio;
            hello_presence = config_.presence_status;
        }
        sb_tok = cloud_access_token_;
        cur_handle = self_account_.handle;
        if (!raw_link.empty()) {
            active_remote_link_ = raw_link;
            reconnect_target_link_ = raw_link;
            reconnect_target_name_ = display_name.empty() ? winner_host : display_name;
        } else if (!via_rudp && (winner_host == "127.0.0.1" || winner_host == "::1")) {
            active_remote_link_.clear();
        }
        EditConfig([winner_host, winner_port, raw_link, name = (display_name.empty() ? winner_host : display_name),
                    accent = (has_cloud_host ? cloud_host.accent_color : 0x5865F2u),
                    tkey = (!auto_join_code.empty() ? auto_join_code : raw_link),
                    tmode = std::string(via_relay ? "relay" : (via_rudp ? "p2p" : "direct"))](ClientConfig& c) {
            c.last_host = winner_host;
            c.last_port = winner_port;
            if (!raw_link.empty()) {
                c.RememberServer(name, raw_link, accent);
                c.SetServerTransport(tkey, tmode);
                c.active_server_mode = "remote";
                c.last_invite_link = raw_link;
            }
        });
        BumpStateVersion();
    }
    last_tcp_rx_ms_.store(NowSteadyMs());

    if (!via_rudp) {
        net_running_.store(true);
        udp_thread_ = std::thread(&ClientCore::UdpRecvLoop, this);
    }
    control_out_.Start(
        [this](const nlohmann::json& j) { return tcp_.SendJsonFrame(j); },
        [this](const nlohmann::json& j) {
            // Mensagem de chat que não saiu volta para a interface poder oferecer o reenvio
            if (j.value("type", std::string{}) != "send_message") return;
            NoteFailedSend(j.value("guild_id", uint64_t{0}), j.value("channel_id", uint64_t{0}),
                           j.value("content", std::string{}), j.value("reply_to_id", uint64_t{0}));
        });
    tcp_thread_ = std::thread(&ClientCore::TcpRecvLoop, this);

    if (auth_handshake_only) {
        if (!sess_tok.empty()) {
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                auth_busy_ = true;
            }
            SendControl({
                {"type", "auth_session"},
                {"session_token", sess_tok}
            });
        }
        return;
    }

    std::string av_hash, bn_hash;
    {
        std::lock_guard<std::mutex> lk(media_mtx_);
        av_hash = self_avatar_hash_;
        bn_hash = self_banner_hash_;
    }

    SendControl({
        {"type", "hello"},
        {"app_version", kGabcordVersion},
        {"session_token", sess_tok},
        {"supabase_access_token", sb_tok},
        {"handle", cur_handle},
        {"username", hello_username},
        {"accent_color", hello_accent},
        {"banner_color", hello_banner},
        {"custom_status", hello_status},
        {"bio", hello_bio},
        {"avatar_hash", av_hash},
        {"banner_hash", bn_hash},
        {"presence", static_cast<int>(hello_presence)},
        {"protocol_version", kProtocolVersion}
    });
}

void ClientCore::Disconnect(bool preserve_voice_resume) {
    connect_gen_.fetch_add(1);
    StopAllFileTransfers(preserve_voice_resume);
    StopAllCamera();
    StopScreenShare();
    net_running_.store(false);
    relay_mode_.store(false);
    relay_rx_cv_.notify_all();
    control_out_.Drain(200); // a última mensagem antes de fechar o app ainda sai
    tcp_.Close();
    control_out_.Stop();
    udp_.WakeRecv(); // tira o RecvFrom da espera longa
    udp_.Close();

    std::shared_ptr<SupabaseRelaySession> relay;
    {
        std::lock_guard<std::mutex> rlk(rudp_mtx_);
        relay.swap(relay_client_);
    }
    if (relay) relay->Stop();

    if (tcp_thread_.joinable()) tcp_thread_.join();
    if (udp_thread_.joinable()) udp_thread_.join();

    std::shared_ptr<RudpPeer> bridge;
    {
        std::lock_guard<std::mutex> rlk(rudp_mtx_);
        bridge.swap(rudp_client_);
    }
    if (bridge) bridge->Stop();
    {
        std::lock_guard<std::mutex> qlk(relay_rx_mtx_);
        relay_rx_queue_.clear();
    }

    audio_.SetCallActive(false);
    audio_.ClearRemoteStreamAudio();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        conn_state_ = ConnectionState::Disconnected;
        using_rudp_tunnel_ = false;
        using_cloud_relay_ = false;
        self_peer_id_ = 0;
        udp_token_ = 0;
        {
            std::lock_guard<std::mutex> clk(udp_cipher_mtx_);
            udp_cipher_.reset();
            udp_cipher_pid_ = 0;
        }
        server_udp_port_ = 0;
        server_udp_ep_ = Endpoint{};
        active_voice_guild_id_ = 0;
        active_voice_channel_id_ = 0;
        voice_joined_at_ms_ = 0;
        if (!preserve_voice_resume) {
            resume_voice_guild_id_ = 0;
            resume_voice_channel_id_ = 0;
            resume_stream_.store(false);
            resume_camera_.store(false);
        }
        watching_streamer_id_ = 0;
        dismissed_streamer_id_ = 0;
        guilds_.clear();
        peers_.clear();
        messages_.clear();
        cached_channel_msgs_.clear();
        history_has_more_.clear();
        history_older_pending_.clear();
        unread_channels_.clear();
        mention_counts_.clear();
        typing_state_.clear();
        status_message_ = "Desconectado";
        BumpStateVersion();
    }
    RecheckCloudFriendsPace(); // fora do servidor o sinal "estou online" volta a sair
    {
        std::lock_guard<std::mutex> lk(media_mtx_);
        media_requested_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(telem_mtx_);
        telem_ = VideoTelemetry{};
    }
    rtt_ms_.store(0);
    jitter_ms_.store(0);
    packet_loss_pct_.store(0);
    last_tcp_rx_ms_.store(0);
}

std::string ClientCore::BuildShareableInviteLink(uint64_t guild_id) const {
    if (kSingleOfficialServerMode && config_loaded_ && kCompiledDedicatedInviteLink[0] != '\0') {
        return std::string(kCompiledDedicatedInviteLink);
    }
    std::lock_guard<std::mutex> lk(state_mtx_);
    InviteLinkData data;

    for (const auto& g : guilds_) {
        if (g.id == guild_id) {
            data.server_name = g.name;
            data.invite_code = g.invite_code;
            break;
        }
    }
    if (data.server_name.empty()) {
        data.server_name = server_name_.empty() ? "GABCORD" : server_name_;
    }

    const bool on_local_host = local_server_.IsRunning() && !using_rudp_tunnel_ &&
                               (connected_host_.empty() || connected_host_ == "127.0.0.1" || connected_host_ == "::1");
    if (on_local_host) {
        data.port = local_server_.TcpPort();
        // NUNCA vaza o IP WAN privado/de CGNAT do roteador (ex.: 100.64.0.0/10) em public_ipv4!
        if (!nat_result_.upnp_external_ipv4.empty() && !IsPrivateOrCgnatIPv4Addr(nat_result_.upnp_external_ipv4)) {
            data.public_ipv4 = nat_result_.upnp_external_ipv4;
        } else if (!nat_result_.stun_public_ipv4.empty()) {
            data.public_ipv4 = nat_result_.stun_public_ipv4;
        }
        data.public_ipv6 = nat_result_.public_ipv6;
        data.lan_ipv4 = nat_result_.lan_ipv4;
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        data.custom_host = config_.custom_public_host;
    } else if (conn_state_ == ConnectionState::Connected) {
        data.port = (using_rudp_tunnel_ && last_joined_link_.port) ? last_joined_link_.port
                                                                    : (connected_port_ ? connected_port_ : kDefaultPort);
        if (!last_joined_link_.BuildCandidates().empty()) {
            data.public_ipv4 = last_joined_link_.public_ipv4;
            data.public_ipv6 = last_joined_link_.public_ipv6;
            data.lan_ipv4 = last_joined_link_.lan_ipv4;
            data.custom_host = last_joined_link_.custom_host;
        }
        if (!using_rudp_tunnel_) {
            if (connected_host_.find(':') != std::string::npos) {
                if (data.public_ipv6.empty()) data.public_ipv6 = connected_host_;
            } else if (connected_host_ != "127.0.0.1") {
                if (data.custom_host.empty() && data.public_ipv4.empty()) {
                    struct in_addr v4chk{};
                    if (inet_pton(AF_INET, connected_host_.c_str(), &v4chk) == 1) {
                        data.public_ipv4 = connected_host_;
                    } else {
                        data.custom_host = connected_host_;
                    }
                }
            }
        }
    }

    if (data.port == 0 && !data.invite_code.empty()) data.port = kDefaultPort;
    if (data.port == 0 || (data.BuildCandidates().empty() && data.invite_code.empty())) return {};
    return EncodeInviteLink(data);
}

bool ClientCore::SendControl(const nlohmann::json& j) {
    if (!tcp_.IsValid()) return false;
    return control_out_.Push(j);
}

bool ClientCore::SendAction(const nlohmann::json& j) {
    if (SendControl(j)) return true;
    std::lock_guard<std::mutex> lk(state_mtx_);
    const std::string msg = "Sem conexão com o servidor. Tente de novo quando ela voltar.";
    if (std::find(pending_notifications_.begin(), pending_notifications_.end(), msg) == pending_notifications_.end()) {
        pending_notifications_.push_back(msg); // clicou 10 vezes: um aviso
        BumpStateVersion(); // o aviso não faz parte do estado: sem acordar, a janela parada o mostrava até 1 s depois
    }
    return false;
}

void ClientCore::EnsureAuthBackendConnected() {
    if (net_running_.load()) return;

    std::string target_host;
    uint16_t target_port = kDefaultPort;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (!auth_config_.auth_server_host.empty()) {
            target_host = auth_config_.auth_server_host;
            target_port = auth_config_.auth_server_port ? auth_config_.auth_server_port : kDefaultPort;
        }
    }

    if (target_host.empty()) {
        if (!local_server_.IsRunning()) {
            local_server_.SetAuthConfig(auth_config_);
            if (!local_server_.Start(config_.host_port, GetServerStatePath(),
                                     config_.host_server_name.empty() ? "GABCORD" : config_.host_server_name,
                                     config_.accent_color, false)) {
                local_server_.Start(0, GetServerStatePath(), "GABCORD", config_.accent_color, false);
            }
            if (local_server_.IsRunning()) {
                {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    nat_discovering_ = true;
                    nat_result_ = NatDiscoveryResult{};
                }
                JoinNatThread();
                nat_thread_ = std::thread(&ClientCore::RunNatDiscoveryWorker, this,
                                          local_server_.TcpPort(), local_server_.UdpPort());
            }
        }
        target_host = "127.0.0.1";
        target_port = local_server_.TcpPort();
    }

    if (target_port == 0) return;

    JoinConnectThread();
    uint64_t gen = connect_gen_.fetch_add(1) + 1;
    std::vector<std::pair<std::string, uint16_t>> cands = {{target_host, target_port}};
    connect_thread_ = std::thread(&ClientCore::ConnectCandidatesWorker, this, gen,
                                  std::move(cands), std::string{}, target_host, std::string{}, true, false);
}

void ClientCore::AuthRegister(const std::string& email, const std::string& handle,
                              const std::string& display_name, const std::string& password) {
    AuthServerConfig cfg_copy = GetAuthConfig();
    if (cfg_copy.HasSupabaseConfigured()) {
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auth_busy_ = true;
            auth_feedback_msg_.clear();
            auth_feedback_is_error_ = false;
        }
        cloud_auth_thread_.Start([this, cfg_copy, email, handle, display_name, password]() {
            SupabaseAuthResult r = SupabaseSignUp(cfg_copy, email, handle, display_name, password);
            ApplySupabaseAuthResult(r, false);
        });
        return;
    }

    if (!cfg_copy.HasEmailProvider() && cfg_copy.auth_server_host.empty()) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_feedback_msg_ = "Conecte a nuvem Supabase em 'Conectar nuvem' para ativar cadastro e código por e-mail.";
        auth_feedback_is_error_ = true;
        return;
    }

    EnsureAuthBackendConnected();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = true;
        auth_feedback_msg_.clear();
        auth_feedback_is_error_ = false;
    }
    if (!SendControl({
            {"type", "auth_register"},
            {"email", email},
            {"handle", handle},
            {"display_name", display_name},
            {"password", password}
        })) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = false;
        auth_feedback_msg_ = "Conectando ao serviço de contas... tente novamente em 1 segundo.";
        auth_feedback_is_error_ = true;
    }
}

void ClientCore::AuthVerifyCode(const std::string& email, const std::string& code) {
    AuthServerConfig cfg_copy = GetAuthConfig();
    if (cfg_copy.HasSupabaseConfigured()) {
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auth_busy_ = true;
            auth_feedback_msg_.clear();
            auth_feedback_is_error_ = false;
        }
        cloud_auth_thread_.Start([this, cfg_copy, email, code]() {
            SupabaseAuthResult r = SupabaseVerifyEmailOtp(cfg_copy, email, code);
            ApplySupabaseAuthResult(r, false);
        });
        return;
    }

    EnsureAuthBackendConnected();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = true;
        auth_feedback_msg_.clear();
        auth_feedback_is_error_ = false;
    }
    if (!SendControl({
            {"type", "auth_verify_code"},
            {"email", email},
            {"code", code}
        })) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = false;
        auth_feedback_msg_ = "Sem conexão com o servidor de autenticação.";
        auth_feedback_is_error_ = true;
    }
}

void ClientCore::AuthResendCode(const std::string& email) {
    AuthServerConfig cfg_copy = GetAuthConfig();
    if (cfg_copy.HasSupabaseConfigured()) {
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auth_busy_ = true;
            auth_feedback_msg_.clear();
            auth_feedback_is_error_ = false;
        }
        cloud_auth_thread_.Start([this, cfg_copy, email]() {
            SupabaseAuthResult r = SupabaseResendOtp(cfg_copy, email);
            ApplySupabaseAuthResult(r, false);
        });
        return;
    }

    EnsureAuthBackendConnected();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = true;
        auth_feedback_msg_.clear();
        auth_feedback_is_error_ = false;
    }
    SendControl({{"type", "auth_resend_code"}, {"email", email}});
}

void ClientCore::AuthLogin(const std::string& email, const std::string& password) {
    AuthServerConfig cfg_copy = GetAuthConfig();
    if (cfg_copy.HasSupabaseConfigured()) {
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auth_busy_ = true;
            auth_feedback_msg_.clear();
            auth_feedback_is_error_ = false;
        }
        cloud_auth_thread_.Start([this, cfg_copy, email, password]() {
            SupabaseAuthResult r = SupabaseSignInPassword(cfg_copy, email, password);
            ApplySupabaseAuthResult(r, false);
        });
        return;
    }

    if (!cfg_copy.HasEmailProvider() && cfg_copy.auth_server_host.empty()) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_feedback_msg_ = "Conecte a nuvem Supabase em 'Conectar nuvem' para entrar na sua conta.";
        auth_feedback_is_error_ = true;
        return;
    }

    EnsureAuthBackendConnected();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = true;
        auth_feedback_msg_.clear();
        auth_feedback_is_error_ = false;
    }
    if (!SendControl({
            {"type", "auth_login"},
            {"email", email},
            {"password", password}
        })) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = false;
        auth_feedback_msg_ = "Conectando ao serviço de contas... tente novamente em 1 segundo.";
        auth_feedback_is_error_ = true;
    }
}

void ClientCore::AuthStartGoogleLogin(const std::string& desired_handle) {
    if (google_oauth_active_.load()) return;
    AuthServerConfig cfg_copy = GetAuthConfig();

    if (cfg_copy.HasSupabaseConfigured()) {
        StopEmailConfirmListener();
        google_oauth_thread_.Join();
        google_oauth_cancel_.store(false);
        google_oauth_active_.store(true);
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auth_busy_ = true;
            auth_feedback_msg_ = "Escolha sua conta Google na aba aberta no navegador...";
            auth_feedback_is_error_ = false;
        }
        google_oauth_thread_.Start([this, cfg_copy]() {
            SupabaseAuthResult sr = SupabaseSignInWithGoogle(cfg_copy, google_oauth_cancel_, 180);
            google_oauth_active_.store(false);
            ApplySupabaseAuthResult(sr, false);
        });
        return;
    }

    if (!cfg_copy.HasGoogleOAuth()) {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_feedback_msg_ = "Conecte a nuvem Supabase em 'Conectar nuvem' para ativar o login 1-clique com Google.";
        auth_feedback_is_error_ = true;
        return;
    }

    EnsureAuthBackendConnected();
    google_oauth_thread_.Join();
    google_oauth_cancel_.store(false);
    google_oauth_active_.store(true);
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = true;
        auth_feedback_msg_ = "Escolha sua conta Google na aba aberta no navegador...";
        auth_feedback_is_error_ = false;
    }

    google_oauth_thread_.Start([this, cfg_copy, desired_handle]() {
        GoogleOAuthResult gr = RunGoogleOAuthDesktopFlow(cfg_copy, google_oauth_cancel_, 180);
        google_oauth_active_.store(false);
        if (!gr.ok) {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auth_busy_ = false;
            auth_feedback_msg_ = gr.error;
            auth_feedback_is_error_ = true;
            return;
        }
        if (!SendControl({
                {"type", "auth_google"},
                {"access_token", gr.access_token},
                {"desired_handle", desired_handle}
            })) {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auth_busy_ = false;
            auth_feedback_msg_ = "Conexão perdida durante autenticação Google.";
            auth_feedback_is_error_ = true;
        }
    });
}

void ClientCore::AuthCancelGoogleLogin() {
    google_oauth_cancel_.store(true);
}

void ClientCore::AuthLogout() {
    AuthCancelGoogleLogin();
    StopEmailConfirmListener();
    // Espera o login em andamento: terminando depois daqui, ele entrava de novo na conta que acabou de sair
    google_oauth_thread_.Join();
    cloud_auth_thread_.Join();
    StopFriendJobs();
    StopCloudFriendsLoop();
    LeaveVoiceChannel();
    if (net_running_.load()) {
        SendControl({{"type", "auth_logout"}});
    }
    Disconnect();
    StopLocalHost(false);
    ForgetAccountLeftovers();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto_resume_pending_.store(false);
        reconnect_waiting_ = false;
        reconnect_target_link_.clear();
        reconnect_target_name_.clear();
        active_remote_link_.clear();
        authenticated_ = false;
        auth_busy_ = false;
        auth_needs_verification_ = false;
        auth_pending_email_.clear();
        auth_feedback_msg_.clear();
        auth_feedback_is_error_ = false;
        cloud_access_token_.clear();
        cloud_token_refresh_at_ms_ = 0;
        self_account_ = AccountProfile{};
        friends_.clear();
        friend_requests_.clear();
        friends_known_ = false;
        EditConfig([](ClientConfig& c) {
            if (c.profile_uuid.empty()) c.profile_uuid = c.cached_cloud_uuid; // config de versão antiga
            c.session_token.clear();
            c.supabase_refresh_token.clear();
            c.sealed_session_token.clear();
            c.sealed_refresh_token.clear();
            c.cached_account_id = 0;
            c.cached_cloud_uuid.clear();
            c.cached_handle.clear();
            c.cached_is_app_owner = false;
        });
        BumpStateVersion();
    }
}

void ClientCore::ClearAuthFeedback() {
    StopEmailConfirmListener();
    std::lock_guard<std::mutex> lk(state_mtx_);
    auth_feedback_msg_.clear();
    auth_feedback_is_error_ = false;
    auth_needs_verification_ = false;
    BumpStateVersion();
}

AuthServerConfig ClientCore::GetAuthConfig() const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    return auth_config_;
}

void ClientCore::UpdateAuthConfig(const AuthServerConfig& cfg) {
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_config_ = cfg;
        if (config_loaded_) auth_config_.Save();
    }
    local_server_.SetAuthConfig(cfg);
}

void ClientCore::RunFriendJob(std::function<void()> fn) {
    std::erase_if(friend_jobs_, [](const std::unique_ptr<CloudThread>& j) { return j->Done(); });
    friend_jobs_.push_back(std::make_unique<CloudThread>());
    friend_jobs_.back()->Start(std::move(fn));
}

void ClientCore::StopFriendJobs() {
    for (auto& j : friend_jobs_) j->Join();
    friend_jobs_.clear();
}

void ClientCore::SendFriendRequest(const std::string& handle_or_email) {
    if (handle_or_email.empty()) return;
    AuthServerConfig sb_cfg;
    std::string sb_tok, sb_uuid;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        sb_cfg = auth_config_;
        sb_tok = cloud_access_token_;
        sb_uuid = self_account_.cloud_uuid;
    }
    if (sb_cfg.HasSupabaseConfigured() && !sb_tok.empty() && !sb_uuid.empty()) {
        RunFriendJob([this, sb_cfg, sb_tok, sb_uuid, handle_or_email]() {
            std::string msg, target_uuid;
            bool ok = SupabaseSendFriendRequest(sb_cfg, sb_tok, sb_uuid, handle_or_email, msg, &target_uuid);
            if (!msg.empty()) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                pending_notifications_.push_back(msg);
                BumpStateVersion();
            }
            if (ok) {
                PingFriendChange(target_uuid);
                RefreshCloudFriendsAsync();
            }
        });
        return;
    }
    SendAction({{"type", "friend_request"}, {"target", handle_or_email}});
}

void ClientCore::RespondFriendRequest(uint64_t account_id, bool accept) {
    AuthServerConfig sb_cfg;
    std::string sb_tok, sb_uuid, other_uuid;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        sb_cfg = auth_config_;
        sb_tok = cloud_access_token_;
        sb_uuid = self_account_.cloud_uuid;
        for (const auto& r : friend_requests_) {
            if (r.account_id == account_id) { other_uuid = r.cloud_uuid; break; }
        }
    }
    if (sb_cfg.HasSupabaseConfigured() && !sb_tok.empty() && !sb_uuid.empty() && !other_uuid.empty()) {
        RunFriendJob([this, sb_cfg, sb_tok, sb_uuid, other_uuid, accept]() {
            std::string err;
            if (!SupabaseRespondFriendRequest(sb_cfg, sb_tok, sb_uuid, other_uuid, accept, err)) {
                if (!err.empty()) {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    pending_notifications_.push_back(err);
                    BumpStateVersion();
                }
            } else {
                PingFriendChange(other_uuid);
            }
            RefreshCloudFriendsAsync();
        });
        return;
    }
    SendAction({{"type", "friend_respond"}, {"account_id", account_id}, {"accept", accept}});
}

void ClientCore::RemoveFriend(uint64_t account_id) {
    AuthServerConfig sb_cfg;
    std::string sb_tok, sb_uuid, other_uuid;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        sb_cfg = auth_config_;
        sb_tok = cloud_access_token_;
        sb_uuid = self_account_.cloud_uuid;
        for (const auto& f : friends_) {
            if (f.account_id == account_id) { other_uuid = f.cloud_uuid; break; }
        }
    }
    if (sb_cfg.HasSupabaseConfigured() && !sb_tok.empty() && !sb_uuid.empty() && !other_uuid.empty()) {
        RunFriendJob([this, sb_cfg, sb_tok, sb_uuid, other_uuid]() {
            std::string err;
            if (!SupabaseRemoveFriend(sb_cfg, sb_tok, sb_uuid, other_uuid, err)) {
                if (!err.empty()) {
                    std::lock_guard<std::mutex> lk(state_mtx_);
                    pending_notifications_.push_back(err);
                    BumpStateVersion();
                }
            } else {
                PingFriendChange(other_uuid);
            }
            RefreshCloudFriendsAsync();
        });
        return;
    }
    SendAction({{"type", "friend_remove"}, {"account_id", account_id}});
}

void ClientCore::CreateRole(uint64_t guild_id, const std::string& name, uint32_t color, uint32_t permissions, bool hoist) {
    SendControl({
        {"type", "create_role"},
        {"guild_id", guild_id},
        {"name", name},
        {"color", color & 0xFFFFFFu},
        {"permissions", permissions},
        {"hoist", hoist}
    });
}

void ClientCore::UpdateRole(uint64_t guild_id, const RoleInfo& role) {
    SendControl({
        {"type", "update_role"},
        {"guild_id", guild_id},
        {"role_id", role.id},
        {"name", role.name},
        {"color", role.color & 0xFFFFFFu},
        {"permissions", role.permissions},
        {"position", role.position},
        {"hoist", role.hoist}
    });
}

void ClientCore::MoveRole(uint64_t guild_id, uint64_t role_id, int direction) {
    SendControl({{"type", "move_role"}, {"guild_id", guild_id}, {"role_id", role_id}, {"direction", direction}});
}

void ClientCore::DeleteRole(uint64_t guild_id, uint64_t role_id) {
    SendControl({
        {"type", "delete_role"},
        {"guild_id", guild_id},
        {"role_id", role_id}
    });
}

void ClientCore::AssignRole(uint64_t guild_id, uint64_t target_account_id, uint64_t role_id, bool assign) {
    SendControl({
        {"type", "assign_role"},
        {"guild_id", guild_id},
        {"target_account_id", target_account_id},
        {"role_id", role_id},
        {"assign", assign}
    });
}

void ClientCore::ModerateMember(uint64_t guild_id, uint32_t target_peer_id, uint64_t target_account_id,
                                const std::string& action, const std::string& reason) {
    SendControl({
        {"type", "moderate_member"},
        {"guild_id", guild_id},
        {"target_peer_id", target_peer_id},
        {"target_account_id", target_account_id},
        {"action", action},
        {"reason", reason}
    });
}

bool ClientCore::DeleteChatMessage(uint64_t guild_id, uint64_t channel_id, uint64_t message_id) {
    return SendAction({
        {"type", "delete_message"},
        {"guild_id", guild_id},
        {"channel_id", channel_id},
        {"message_id", message_id}
    });
}

void ClientCore::CreateGuild(const std::string& name, uint32_t accent_color, bool open_to_all) {
    if (kSingleOfficialServerMode && config_loaded_) return;
    SendControl({
        {"type", "create_guild"},
        {"name", name},
        {"accent_color", accent_color & 0xFFFFFFu},
        {"open_to_all", open_to_all}
    });
}

void ClientCore::JoinGuild(const std::string& invite_code) {
    SendControl({{"type", "join_guild"}, {"invite_code", invite_code}});
}

void ClientCore::DeleteGuild(uint64_t guild_id) {
    if (kSingleOfficialServerMode && config_loaded_) return;
    SendControl({{"type", "delete_guild"}, {"guild_id", guild_id}});
}

void ClientCore::CreateChannel(uint64_t guild_id, const std::string& name, ChannelType type, const std::string& topic) {
    SendControl({
        {"type", "create_channel"},
        {"guild_id", guild_id},
        {"name", name},
        {"channel_type", static_cast<int>(type)},
        {"topic", topic}
    });
}

void ClientCore::UpdateChannel(uint64_t guild_id, uint64_t channel_id, const std::string& name, const std::string& topic) {
    if (guild_id == 0 || channel_id == 0 || name.empty()) return;
    SendControl({
        {"type", "update_channel"},
        {"guild_id", guild_id},
        {"channel_id", channel_id},
        {"name", name},
        {"topic", topic}
    });
}

void ClientCore::DeleteChannel(uint64_t guild_id, uint64_t channel_id) {
    SendControl({
        {"type", "delete_channel"},
        {"guild_id", guild_id},
        {"channel_id", channel_id}
    });
}

void ClientCore::SendChatMessage(uint64_t guild_id, uint64_t channel_id, const std::string& content, uint64_t reply_to_id) {
    if (content.empty()) return;
    nlohmann::json payload{
        {"type", "send_message"},
        {"guild_id", guild_id},
        {"channel_id", channel_id},
        {"content", content}
    };
    if (reply_to_id != 0) {
        payload["reply_to_id"] = reply_to_id;
    }
    FailedSend sent{guild_id, channel_id, reply_to_id, content};
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        const auto it = messages_.find(channel_id);
        if (it != messages_.end() && !it->second.empty()) sent.after_id = it->second.back().id;
    }
    NoteSent(std::move(sent)); // antes de mandar: a resposta pode chegar primeiro
    if (!SendControl(payload)) NoteFailedSend(guild_id, channel_id, content, reply_to_id); // client_core_extras.cpp
    std::lock_guard<std::mutex> lk(state_mtx_);
    last_typing_channel_ = 0; // a mensagem apaga o "digitando" nos outros; a próxima tecla avisa de novo
}

bool ClientCore::EditChatMessage(uint64_t guild_id, uint64_t channel_id, uint64_t message_id, const std::string& new_content) {
    if (new_content.empty() || message_id == 0) return false;
    return SendAction({
        {"type", "edit_message"},
        {"guild_id", guild_id},
        {"channel_id", channel_id},
        {"message_id", message_id},
        {"content", new_content}
    });
}

bool ClientCore::PinChatMessage(uint64_t guild_id, uint64_t channel_id, uint64_t message_id) {
    if (message_id == 0) return false;
    return SendAction({
        {"type", "pin_message"},
        {"guild_id", guild_id},
        {"channel_id", channel_id},
        {"message_id", message_id}
    });
}

void ClientCore::ToggleMessageReaction(uint64_t guild_id, uint64_t channel_id, uint64_t message_id, const std::string& emoji) {
    if (message_id == 0 || emoji.empty()) return;
    SendAction({
        {"type", "toggle_reaction"},
        {"guild_id", guild_id},
        {"channel_id", channel_id},
        {"message_id", message_id},
        {"emoji", emoji}
    });
}

void ClientCore::SendTypingIndicator(uint64_t guild_id, uint64_t channel_id) {
    if (!net_running_.load() || guild_id == 0 || channel_id == 0) return;
    const uint32_t now_ms = NowSteadyMs();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        // O limite vale por canal: trocar de canal (ou mandar a mensagem e voltar a digitar) avisa na hora
        if (last_typing_channel_ == channel_id && (now_ms - last_typing_sent_ms_) < 2800u) return;
        last_typing_sent_ms_ = now_ms;
        last_typing_channel_ = channel_id;
    }
    SendControl({
        {"type", "typing_start"},
        {"guild_id", guild_id},
        {"channel_id", channel_id}
    });
}

void ClientCore::RequestHistory(uint64_t guild_id, uint64_t channel_id, bool tail_only) {
    bool have_local = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto it = messages_.find(channel_id);
        have_local = it != messages_.end() && !it->second.empty();
        // Canal com mensagens só porque chegaram ao vivo ainda não tem o histórico: esse pede tudo
        if (!tail_only && !history_has_more_.count(channel_id)) have_local = false;
    }
    if (have_local) {
        // Já tem o canal na memória: só as 100 últimas (pega novas, editadas e apagadas recentes)
        SendControl({{"type", "fetch_history"}, {"guild_id", guild_id}, {"channel_id", channel_id},
                     {"limit", 100}, {"merge", true}});
        return;
    }
    SendControl({
        {"type", "fetch_history"},
        {"guild_id", guild_id},
        {"channel_id", channel_id},
        {"all", true},
        {"limit", 0}
    });
}

bool ClientCore::RequestOlderHistory(uint64_t guild_id, uint64_t channel_id) {
    uint64_t before_id = 0;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto mit = history_has_more_.find(channel_id);
        if (mit == history_has_more_.end() || !mit->second) return false;
        if (history_older_pending_.count(channel_id)) return false;
        auto it = messages_.find(channel_id);
        if (it == messages_.end() || it->second.empty()) return false;
        if (it->second.size() >= kMaxChannelMessagesInRam) return false; // já está no teto da memória
        for (const auto& m : it->second) {
            if (m.id != 0) { before_id = m.id; break; }
        }
        if (before_id == 0) return false;
        history_older_pending_.insert(channel_id);
    }
    SendControl({{"type", "fetch_history"}, {"guild_id", guild_id}, {"channel_id", channel_id},
                 {"before_id", before_id}, {"limit", 200}});
    return true;
}

uint32_t ClientCore::NextReconnectDelayMsLocked() {
    const uint32_t base = ReconnectBaseDelayMs(reconnect_attempts_);
    reconnect_attempts_ = std::min<uint32_t>(reconnect_attempts_ + 1u, 64u);
    static thread_local std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<int> jit(-20, 20);
    return static_cast<uint32_t>(static_cast<int64_t>(base) * (100 + jit(rng)) / 100);
}

void ClientCore::StopAllFileTransfers(bool keep_for_reconnect) {
    std::vector<std::shared_ptr<ActiveTransfer>> list;
    std::thread pump;
    {
        std::lock_guard<std::mutex> lk(transfer_mtx_);
        transfer_stop_ = true;
        pump.swap(transfer_pump_);
        for (auto& t : file_transfers_) {
            if (!t->done.load()) t->cancel.store(true);
            list.push_back(t);
        }
        file_transfers_.clear();
        has_file_transfers_.store(false, std::memory_order_release);
    }
    transfer_cv_.notify_all();
    if (pump.joinable()) pump.join();
    for (auto& t : list) {
        if (t->worker.joinable()) {
            t->worker.join();
        }
    }
    if (!keep_for_reconnect) return;
    // A conexão caiu: o que estava na fila ou pela metade continua sozinho quando ela voltar. Sem isto a lista era
    // apagada e a pessoa só descobria depois que o arquivo não foi
    for (auto& t : list) {
        if (t->info.completed) continue;
        std::shared_ptr<ActiveTransfer> n = t;
        if (!t->done.load() || t->cancel.load()) {
            if (t->user_cancel) continue;
            // Já tinha mandado tudo e faltava só a confirmação: pode ter chegado, e repetir postaria duas vezes
            const bool maybe_arrived = t->info.is_upload && t->info.total_bytes > 0 && t->info.bytes_done >= t->info.total_bytes;
            n = RequeueCopy(*t);
            if (!t->info.queued) ++n->attempts;
            if (maybe_arrived || n->attempts > 3) {
                n->info.queued = n->info.active = false;
                n->info.failed = true;
                n->info.error = maybe_arrived ? "A conexão caiu no fim do envio. Veja se ele chegou antes de tentar de novo."
                                              : "A conexão caiu várias vezes.";
                n->done.store(true);
            }
        }
        EnqueueTransfer(n);
    }
}

std::shared_ptr<ClientCore::ActiveTransfer> ClientCore::RequeueCopy(const ActiveTransfer& t) {
    auto n = std::make_shared<ActiveTransfer>();
    n->info = t.info;
    n->info.transfer_id = GenerateRandomHexToken(16);
    if (n->info.is_upload) n->info.file_id.clear();
    n->info.bytes_done = 0;
    n->info.speed_mbps = 0.0f;
    n->info.error.clear();
    n->info.completed = n->info.failed = n->info.cancelled = false;
    n->info.active = n->info.queued = true;
    n->expected_sha256 = t.expected_sha256;
    n->init = t.init;
    n->attempts = t.attempts;
    return n;
}

void ClientCore::EnqueueTransfer(const std::shared_ptr<ActiveTransfer>& tr) {
    {
        std::lock_guard<std::mutex> lk(transfer_mtx_);
        file_transfers_.push_back(tr);
        has_file_transfers_.store(true, std::memory_order_release);
        if (!transfer_pump_.joinable()) {
            transfer_stop_ = false;
            transfer_pump_ = std::thread(&ClientCore::TransferPumpLoop, this);
        }
    }
    transfer_cv_.notify_all();
}

// Começa as transferências da fila, poucas por vez e na ordem em que foram pedidas. Cada uma é uma conexão, e o
// servidor aceita 8 por IP: soltar 15 fotos no chat abria 15 de uma vez e metade falhava
void ClientCore::TransferPumpLoop() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED); // a miniatura é feita aqui
    std::unique_lock<std::mutex> lk(transfer_mtx_);
    while (!transfer_stop_) {
        std::vector<std::shared_ptr<ActiveTransfer>> finished;
        std::shared_ptr<ActiveTransfer> next;
        int running[2] = {0, 0};
        bool waiting = false;
        for (auto it = file_transfers_.begin(); it != file_transfers_.end();) {
            ActiveTransfer& t = **it;
            if (t.done.load() && !t.info.failed) { // terminou ou foi cancelada: sai da lista
                finished.push_back(*it);
                it = file_transfers_.erase(it);
                continue;
            }
            if (!t.done.load() && !t.info.queued) ++running[t.info.is_upload ? 1 : 0];
            ++it;
        }
        for (auto& t : file_transfers_) {
            if (t->done.load()) continue;
            waiting = true;
            if (!next && t->info.queued && running[t->info.is_upload ? 1 : 0] < 2) next = t;
        }
        has_file_transfers_.store(!file_transfers_.empty(), std::memory_order_release);
        if (!finished.empty()) {
            lk.unlock();
            for (auto& t : finished) if (t->worker.joinable()) t->worker.join();
            finished.clear();
            lk.lock();
            continue;
        }
        if (!waiting) {
            transfer_cv_.wait(lk); // nada em andamento: nem acorda
            continue;
        }
        if (next) {
            lk.unlock();
            bool online = false;
            {
                std::lock_guard<std::mutex> slk(state_mtx_);
                online = conn_state_ == ConnectionState::Connected;
            }
            if (online) StartQueuedTransfer(next);
            lk.lock();
            if (online) continue;
        }
        transfer_cv_.wait_for(lk, std::chrono::milliseconds(150));
    }
    lk.unlock();
    if (SUCCEEDED(com)) CoUninitialize();
}

void ClientCore::StartQueuedTransfer(const std::shared_ptr<ActiveTransfer>& tr) {
    nlohmann::json init;
    {
        std::lock_guard<std::mutex> lk(transfer_mtx_);
        if (tr->done.load() || tr->cancel.load()) return;
        tr->info.queued = false;
        init = tr->init;
        init["client_req_id"] = tr->info.transfer_id;
    }
    // Abrir e reduzir a foto leva de dezenas a centenas de ms: feito na interface, travava a janela a cada anexo
    if (init.value("is_image", false) && !init.contains("thumb_hash")) {
        std::vector<uint8_t> preview;
        std::string hash, b64;
        if (PrepareChatPreviewForUpload(tr->info.local_path, preview) && !preview.empty()) {
            hash = ComputeMediaHashHex(preview.data(), preview.size());
            b64 = MediaBase64Encode(preview.data(), preview.size());
            std::lock_guard<std::mutex> mlk(media_mtx_);
            media_bytes_[hash] = std::move(preview);
        }
        init["thumb_hash"] = hash;
        init["thumb_b64"] = std::move(b64);
    }
    if (tr->cancel.load()) return;
    // A conexão caiu bem agora: volta para a fila
    if (!SendControl(init)) {
        std::lock_guard<std::mutex> lk(transfer_mtx_);
        if (!tr->done.load()) tr->info.queued = true;
    }
}

bool ClientCore::RetryFileTransfer(const std::string& transfer_id) {
    std::shared_ptr<ActiveTransfer> old;
    {
        std::lock_guard<std::mutex> lk(transfer_mtx_);
        for (auto it = file_transfers_.begin(); it != file_transfers_.end(); ++it) {
            if ((*it)->info.transfer_id == transfer_id && (*it)->done.load() && (*it)->info.failed) {
                old = *it;
                file_transfers_.erase(it);
                break;
            }
        }
    }
    if (!old) return false;
    if (old->worker.joinable()) old->worker.join(); // já terminou: não espera
    auto n = RequeueCopy(*old);
    n->attempts = 0;
    if (n->info.is_upload) {
        std::string err;
        if (!CheckUploadFile(n->info.local_path, n->info.total_bytes, err)) { // ainda com problema: diz qual é agora
            n->info.queued = n->info.active = false;
            n->info.failed = true;
            n->info.error = err;
            n->done.store(true);
        }
        n->init["size_bytes"] = n->info.total_bytes;
    }
    const bool ok = !n->done.load();
    EnqueueTransfer(n);
    return ok;
}

// Dá para enviar este arquivo? out_error diz em português o que fazer quando não dá
bool ClientCore::CheckUploadFile(const std::string& local_path, uint64_t& out_size, std::string& out_error) {
    out_size = 0;
    const std::filesystem::path p = PathFromUtf8(local_path);
    const std::string name = SanitizeAttachmentFilename(local_path);
    HANDLE hf = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        const DWORD attr = GetFileAttributesW(p.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) out_error = name + " é uma pasta. Compacte em .zip para enviar.";
        else if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) out_error = name + " não existe mais nesta pasta.";
        else if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION) out_error = name + " está aberto em outro programa. Feche e tente de novo.";
        else if (e == ERROR_ACCESS_DENIED) out_error = "O Windows não deixou ler " + name + ".";
        else out_error = "Não deu para abrir " + name + ".";
        return false;
    }
    LARGE_INTEGER li{};
    const bool got = GetFileSizeEx(hf, &li) != FALSE && li.QuadPart >= 0;
    CloseHandle(hf);
    if (!got) { out_error = "Não deu para abrir " + name + "."; return false; }
    if (li.QuadPart == 0) { out_error = name + " está vazio."; return false; }
    out_size = static_cast<uint64_t>(li.QuadPart);
    // Mesmo limite do servidor: avisa na hora, sem ler o arquivo nem pedir o envio
    if (out_size > 100ULL * 1024ULL * 1024ULL) { out_error = name + " é grande demais: o máximo é 100 MB."; return false; }
    return true;
}

// A conexão caiu com pedidos sem resposta: o servidor novo não os conhece, então voltam para a fila
void ClientCore::RequeueWaitingTransfers() {
    std::lock_guard<std::mutex> lk(transfer_mtx_);
    for (auto& t : file_transfers_) {
        if (!t->done.load() && !t->worker.joinable()) t->info.queued = true;
    }
}

std::string ClientCore::UploadChatFile(uint64_t guild_id, uint64_t channel_id,
                                       const std::string& local_path, const std::string& caption) {
    if (!net_running_.load() || guild_id == 0 || channel_id == 0 || local_path.empty()) return {};

    uint64_t size_bytes = 0;
    if (std::string err; !CheckUploadFile(local_path, size_bytes, err)) {
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            pending_notifications_.push_back(err);
        }
        BumpStateVersion(); // acorda a interface para mostrar o aviso já
        return {};
    }
    const std::string filename = SanitizeAttachmentFilename(local_path);

    std::string ext;
    size_t dot = filename.rfind('.');
    if (dot != std::string::npos) {
        ext = filename.substr(dot);
        for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    const bool is_gif = (ext == ".gif");
    const bool is_image = IsImageFilename(filename);
    std::string mime = "application/octet-stream";
    if (is_gif) mime = "image/gif";
    else if (ext == ".png") mime = "image/png";
    else if (ext == ".jpg" || ext == ".jpeg" || ext == ".jfif") mime = "image/jpeg";
    else if (ext == ".bmp") mime = "image/bmp";
    else if (ext == ".webp") mime = "image/webp";
    else if (ext == ".mp4") mime = "video/mp4";
    else if (ext == ".mkv") mime = "video/x-matroska";
    else if (ext == ".webm") mime = "video/webm";
    else if (ext == ".mp3") mime = "audio/mpeg";
    else if (ext == ".wav") mime = "audio/wav";
    else if (ext == ".pdf") mime = "application/pdf";
    else if (ext == ".zip") mime = "application/zip";

    const std::string req_id = GenerateRandomHexToken(16);
    auto tr = std::make_shared<ActiveTransfer>();
    tr->info.transfer_id = req_id;
    tr->info.guild_id = guild_id;
    tr->info.channel_id = channel_id;
    tr->info.filename = filename;
    tr->info.local_path = local_path;
    tr->info.is_upload = true;
    tr->info.bytes_done = 0;
    tr->info.total_bytes = size_bytes;
    tr->info.active = tr->info.queued = true;
    tr->init = {
        {"type", "file_upload_init"},
        {"guild_id", guild_id},
        {"channel_id", channel_id},
        {"filename", filename},
        {"size_bytes", size_bytes},
        {"mime_type", mime},
        {"caption", caption},
        {"is_image", is_image},
        {"is_gif", is_gif}
    };
    EnqueueTransfer(tr);
    return req_id;
}

std::string ClientCore::DownloadChatFile(const ChatAttachment& att, const std::string& custom_dest_path) {
    if (!net_running_.load() || att.file_id.empty()) return {};

    // Nomes que os downloads em andamento vão usar: o arquivo final só aparece no fim, e dois "print.png" pedidos
    // juntos iam para o mesmo lugar
    std::unordered_set<std::wstring> taken;
    {
        std::lock_guard<std::mutex> lk(transfer_mtx_);
        for (const auto& t : file_transfers_) {
            if (t->info.is_upload || t->done.load()) continue;
            if (t->info.file_id == att.file_id && custom_dest_path.empty()) return t->info.transfer_id; // já está baixando
            taken.insert(PathFromUtf8(t->info.local_path).wstring());
        }
    }
    const auto in_use = [&](const std::filesystem::path& p) { return taken.count(p.wstring()) != 0 || std::filesystem::exists(p); };

    std::string dest = custom_dest_path;
    if (dest.empty()) {
        std::string safe = SanitizeAttachmentFilename(att.filename);
        std::filesystem::path base_dir = PathFromUtf8(GetDownloadsDirUtf8());
        std::filesystem::path cand = base_dir / PathFromUtf8(safe);
        if (in_use(cand)) {
            std::string stem = safe;
            std::string ext;
            size_t dot = safe.rfind('.');
            if (dot != std::string::npos && dot > 0) {
                stem = safe.substr(0, dot);
                ext = safe.substr(dot);
            }
            for (int n = 1; n < 1000; ++n) {
                cand = base_dir / PathFromUtf8(stem + " (" + std::to_string(n) + ")" + ext);
                if (!in_use(cand)) break;
            }
        }
        int wn = WideCharToMultiByte(CP_UTF8, 0, cand.wstring().c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (wn > 1) {
            dest.resize(static_cast<size_t>(wn - 1));
            WideCharToMultiByte(CP_UTF8, 0, cand.wstring().c_str(), -1, dest.data(), wn, nullptr, nullptr);
        }
    }
    if (dest.empty()) return {};

    const std::string req_id = GenerateRandomHexToken(16);
    auto tr = std::make_shared<ActiveTransfer>();
    tr->info.transfer_id = req_id;
    tr->info.file_id = att.file_id;
    tr->info.filename = att.filename;
    tr->info.local_path = dest;
    tr->info.is_upload = false;
    tr->info.bytes_done = 0;
    tr->info.total_bytes = att.size_bytes;
    tr->info.active = tr->info.queued = true;
    tr->expected_sha256 = att.sha256;
    tr->init = {{"type", "file_download_init"}, {"file_id", att.file_id}};
    EnqueueTransfer(tr);
    return req_id;
}

void ClientCore::CancelFileTransfer(const std::string& transfer_id) {
    std::lock_guard<std::mutex> lk(transfer_mtx_);
    for (auto& t : file_transfers_) {
        if (t->info.transfer_id == transfer_id) {
            t->cancel.store(true);
            t->user_cancel = true;
            t->info.cancelled = true;
            // Ainda esperando a resposta do servidor (sem thread): ninguém mais marcaria como terminada, e a
            // transferência cancelada ficava na lista sem poder ser dispensada
            if (!t->worker.joinable() && !t->done.load()) {
                t->info.active = false;
                t->done.store(true);
            }
            break;
        }
    }
}

void ClientCore::DismissFileTransfer(const std::string& transfer_id) {
    std::shared_ptr<ActiveTransfer> to_join;
    {
        std::lock_guard<std::mutex> lk(transfer_mtx_);
        for (auto it = file_transfers_.begin(); it != file_transfers_.end(); ++it) {
            if ((*it)->info.transfer_id == transfer_id && (*it)->done.load()) {
                to_join = *it;
                file_transfers_.erase(it);
                has_file_transfers_.store(!file_transfers_.empty(), std::memory_order_release);
                break;
            }
        }
    }
    if (to_join && to_join->worker.joinable()) {
        to_join->worker.join();
    }
}

std::vector<FileTransferProgress> ClientCore::GetFileTransfers() const {
    if (!has_file_transfers_.load(std::memory_order_acquire)) return {};
    std::lock_guard<std::mutex> lk(transfer_mtx_);
    std::vector<FileTransferProgress> out;
    out.reserve(file_transfers_.size());
    for (const auto& t : file_transfers_) {
        out.push_back(t->info);
    }
    return out;
}

std::string ClientCore::GetDownloadedFilePath(const std::string& file_id, bool verify_on_disk) const {
    if (file_id.empty() || !has_downloaded_files_.load(std::memory_order_acquire)) return {};
    std::lock_guard<std::mutex> lk(transfer_mtx_);
    auto it = downloaded_files_.find(file_id);
    if (it == downloaded_files_.end()) return {};
    if (verify_on_disk) {
        std::error_code ec;
        if (!std::filesystem::exists(PathFromUtf8(it->second), ec)) {
            return {};
        }
    }
    return it->second;
}

void ClientCore::StartUploadStreamWorker(const std::string& req_id, const std::string& token, const std::string& file_id) {
    std::string host;
    uint16_t port = 0;
    std::string tls_pin;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        host = connected_host_;
        port = connected_port_;
        tls_pin = tls_pin_for_session_;
    }

    std::lock_guard<std::mutex> tlk(transfer_mtx_);
    std::shared_ptr<ActiveTransfer> tr;
    for (auto& t : file_transfers_) {
        if (t->info.transfer_id == req_id) {
            t->info.file_id = file_id;
            tr = t;
            break;
        }
    }
    if (!tr || tr->cancel.load() || !net_running_.load() || tr->worker.joinable()) return;

    tr->worker = std::thread([this, tr, host, port, tls_pin, token, file_id]() {
        auto finish_err = [&](const std::string& err) {
            {
                std::lock_guard<std::mutex> lk(transfer_mtx_);
                tr->info.active = false;
                tr->info.failed = !tr->cancel.load();
                tr->info.cancelled = tr->cancel.load();
                tr->info.error = err;
            }
            tr->done.store(true);
            if (!err.empty() && !tr->cancel.load()) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                pending_notifications_.push_back(err);
            }
            BumpStateVersion();
        };

        if (host.empty() || port == 0 || token.size() != 64) {
            finish_err("Sem conexão ativa para enviar o arquivo.");
            return;
        }

        HANDLE hf = CreateFileW(PathFromUtf8(tr->info.local_path).c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            finish_err("Falha ao abrir arquivo local para envio.");
            return;
        }

        TcpSocket sock;
        if (!sock.Connect(host, port, 8000) || !sock.StartTlsClient(tls_pin, 8000)) {
            sock.Close();
            CloseHandle(hf);
            finish_err("Não foi possível abrir canal seguro de envio de arquivo.");
            return;
        }

        uint8_t hdr[72]{};
        uint32_t magic = kTcpFileMagic;
        std::memcpy(hdr, &magic, 4);
        hdr[4] = 1; // Upload
        std::memcpy(hdr + 8, token.data(), 64);
        if (!sock.SendAll(hdr, sizeof(hdr))) {
            CloseHandle(hf);
            sock.Close();
            finish_err("Falha ao iniciar envio de arquivo.");
            return;
        }

        std::vector<uint8_t> buf(kFileStreamChunkBytes);
        uint64_t total = tr->info.total_bytes;
        uint64_t sent = 0;
        auto t_start = std::chrono::steady_clock::now();
        auto last_ui = t_start;
        bool ok = true;

        while (sent < total && !tr->cancel.load() && net_running_.load()) {
            DWORD want = static_cast<DWORD>(std::min<uint64_t>(total - sent, buf.size()));
            DWORD got = 0;
            if (!ReadFile(hf, buf.data(), want, &got, nullptr) || got == 0) {
                ok = false;
                break;
            }
            if (!sock.SendAll(buf.data(), static_cast<size_t>(got))) {
                ok = false;
                break;
            }
            sent += static_cast<uint64_t>(got);

            auto now = std::chrono::steady_clock::now();
            if (sent == total || std::chrono::duration_cast<std::chrono::milliseconds>(now - last_ui).count() >= 60) {
                double sec = std::max(0.001, std::chrono::duration<double>(now - t_start).count());
                float mbps = static_cast<float>((static_cast<double>(sent) / (1024.0 * 1024.0)) / sec);
                std::lock_guard<std::mutex> lk(transfer_mtx_);
                tr->info.bytes_done = sent;
                tr->info.speed_mbps = mbps;
                last_ui = now;
            }
        }
        CloseHandle(hf);

        if (tr->cancel.load()) {
            sock.Close();
            finish_err("Envio cancelado.");
            return;
        }
        if (!ok || sent != total) {
            sock.Close();
            finish_err("Envio interrompido antes de concluir.");
            return;
        }

        uint8_t ack[65]{};
        if (!sock.RecvExact(ack, sizeof(ack), 30000) || ack[0] != 1) {
            sock.Close();
            finish_err("O servidor não confirmou o recebimento do arquivo.");
            return;
        }
        sock.Close();

        {
            std::lock_guard<std::mutex> lk(transfer_mtx_);
            tr->info.bytes_done = total;
            tr->info.active = false;
            tr->info.completed = true;
            downloaded_files_[file_id] = tr->info.local_path;
            has_downloaded_files_.store(true, std::memory_order_release);
        }
        tr->done.store(true);
        BumpStateVersion();
    });
}

void ClientCore::StartDownloadStreamWorker(const std::string& req_id, const std::string& token,
                                           const std::string& file_id, uint64_t expected_size,
                                           const std::string& expected_sha) {
    std::string host;
    uint16_t port = 0;
    std::string tls_pin;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        host = connected_host_;
        port = connected_port_;
        tls_pin = tls_pin_for_session_;
    }

    std::lock_guard<std::mutex> tlk(transfer_mtx_);
    std::shared_ptr<ActiveTransfer> tr;
    for (auto& t : file_transfers_) {
        if (t->info.transfer_id == req_id) {
            if (expected_size > 0) t->info.total_bytes = expected_size;
            if (!expected_sha.empty()) t->expected_sha256 = expected_sha;
            tr = t;
            break;
        }
    }
    if (!tr || tr->cancel.load() || !net_running_.load() || tr->worker.joinable()) return;

    tr->worker = std::thread([this, tr, host, port, tls_pin, token, file_id]() {
        std::filesystem::path dst_p = PathFromUtf8(tr->info.local_path);
        std::filesystem::path part_p = dst_p;
        part_p += L".part";

        auto finish_err = [&](const std::string& err) {
            DeleteFileW(part_p.c_str());
            {
                std::lock_guard<std::mutex> lk(transfer_mtx_);
                tr->info.active = false;
                tr->info.failed = !tr->cancel.load();
                tr->info.cancelled = tr->cancel.load();
                tr->info.error = err;
            }
            tr->done.store(true);
            if (!err.empty() && !tr->cancel.load()) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                pending_notifications_.push_back(err);
            }
            BumpStateVersion();
        };

        if (host.empty() || port == 0 || token.size() != 64) {
            finish_err("Sem conexão ativa para baixar o arquivo.");
            return;
        }

        TcpSocket sock;
        if (!sock.Connect(host, port, 8000) || !sock.StartTlsClient(tls_pin, 8000)) {
            sock.Close();
            finish_err("Falha ao abrir canal seguro de download.");
            return;
        }

        uint8_t hdr[72]{};
        uint32_t magic = kTcpFileMagic;
        std::memcpy(hdr, &magic, 4);
        hdr[4] = 2; // Download
        std::memcpy(hdr + 8, token.data(), 64);
        if (!sock.SendAll(hdr, sizeof(hdr))) {
            sock.Close();
            finish_err("Falha ao solicitar arquivo.");
            return;
        }

        uint8_t resp[9]{};
        if (!sock.RecvExact(resp, sizeof(resp), 15000) || resp[0] != 1) {
            sock.Close();
            finish_err("Arquivo indisponível no servidor.");
            return;
        }
        uint64_t total = 0;
        std::memcpy(&total, resp + 1, sizeof(total));
        {
            std::lock_guard<std::mutex> lk(transfer_mtx_);
            tr->info.total_bytes = total;
        }

        if (dst_p.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(dst_p.parent_path(), ec);
            // Confere o espaço antes: um arquivo grande só falhava depois de baixar até encher o disco
            const auto sp = std::filesystem::space(dst_p.parent_path(), ec);
            if (!ec && sp.available < total) {
                sock.Close();
                finish_err("Disco cheio: faltam " + std::to_string((total - sp.available) / (1024u * 1024u) + 1) +
                           " MB para baixar " + tr->info.filename + ".");
                return;
            }
        }
        HANDLE hf = CreateFileW(part_p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            sock.Close();
            finish_err("Não foi possível salvar na pasta escolhida (sem permissão ou arquivo em uso).");
            return;
        }

        StreamingSha256 hasher;
        hasher.Init();

        std::vector<uint8_t> buf(kFileStreamChunkBytes);
        uint64_t recvd = 0;
        auto t_start = std::chrono::steady_clock::now();
        auto last_ui = t_start;
        bool ok = true;
        std::string disk_err;

        while (recvd < total && !tr->cancel.load() && net_running_.load()) {
            size_t want = static_cast<size_t>(std::min<uint64_t>(total - recvd, buf.size()));
            int got = sock.RecvSome(buf.data(), want, 15000);
            if (got <= 0) {
                ok = false;
                break;
            }
            DWORD written = 0;
            if (!WriteFile(hf, buf.data(), static_cast<DWORD>(got), &written, nullptr) ||
                written != static_cast<DWORD>(got)) {
                disk_err = GetLastError() == ERROR_DISK_FULL ? "Disco cheio: libere espaço para baixar " + tr->info.filename + "."
                                                             : "Falha ao gravar o arquivo no disco.";
                ok = false;
                break;
            }
            hasher.Update(buf.data(), static_cast<size_t>(got));
            recvd += static_cast<uint64_t>(got);

            auto now = std::chrono::steady_clock::now();
            if (recvd == total || std::chrono::duration_cast<std::chrono::milliseconds>(now - last_ui).count() >= 60) {
                double sec = std::max(0.001, std::chrono::duration<double>(now - t_start).count());
                float mbps = static_cast<float>((static_cast<double>(recvd) / (1024.0 * 1024.0)) / sec);
                std::lock_guard<std::mutex> lk(transfer_mtx_);
                tr->info.bytes_done = recvd;
                tr->info.speed_mbps = mbps;
                last_ui = now;
            }
        }
        CloseHandle(hf);
        sock.Close();

        if (tr->cancel.load()) {
            finish_err("Download cancelado.");
            return;
        }
        if (!ok || recvd != total) {
            finish_err(disk_err.empty() ? "Download interrompido antes de concluir." : disk_err);
            return;
        }

        std::string got_sha;
        hasher.FinalHex(got_sha);
        if (!tr->expected_sha256.empty() && !got_sha.empty() && got_sha != tr->expected_sha256) {
            finish_err("Falha na verificação de integridade SHA-256 do arquivo.");
            return;
        }

        if (!MoveFileExW(part_p.c_str(), dst_p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            finish_err("Falha ao finalizar salvamento do arquivo.");
            return;
        }
        MarkFileFromInternet(tr->info.local_path);

        {
            std::lock_guard<std::mutex> lk(transfer_mtx_);
            tr->info.bytes_done = total;
            tr->info.active = false;
            tr->info.completed = true;
            downloaded_files_[file_id] = tr->info.local_path;
            has_downloaded_files_.store(true, std::memory_order_release);
        }
        {
            // Áudio do chat baixa para tocar na hora: o próprio cartão já mostra que ficou pronto
            const bool quiet = (IsVoiceAudioFilename(tr->info.filename) || IsChatMusicFilename(tr->info.filename)) && tr->info.local_path.rfind(GetDownloadsDirUtf8(), 0) == 0;
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (!quiet) pending_notifications_.push_back("Download concluído: " + tr->info.filename);
        }
        tr->done.store(true);
        BumpStateVersion();
    });
}

void ClientCore::JoinVoiceChannel(uint64_t guild_id, uint64_t channel_id) {
    uint32_t auto_watch_id = 0;
    bool changed_channel = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (conn_state_ != ConnectionState::Connected) return;
        changed_channel = (active_voice_channel_id_ != channel_id);
        active_voice_guild_id_ = guild_id;
        active_voice_channel_id_ = channel_id;
        if (changed_channel || voice_joined_at_ms_ == 0) {
            voice_joined_at_ms_ = NowSteadyMs();
        }
        dismissed_streamer_id_ = 0;
        BumpStateVersion();
        if (watching_streamer_id_ == 0 && !streaming_active_.load()) {
            for (const auto& p : peers_) {
                if (p.voice_channel_id == channel_id && p.streaming && p.id != self_peer_id_) {
                    auto_watch_id = p.id;
                    break;
                }
            }
        }
    }
    {
        // Servidor novo (reconexão) ou canal novo: a interface avisa de novo que a grade de câmeras está à vista
        std::lock_guard<std::mutex> vlk(cam_view_mtx_);
        cam_view_key_ = 0;
    }
    audio_.SetCallActive(true);
    if (changed_channel) {
        audio_.PlaySoundCue(SoundCue::CallJoin);
    }
    SendControl({
        {"type", "join_voice"},
        {"guild_id", guild_id},
        {"channel_id", channel_id}
    });
    SendControl({
        {"type", "voice_state"},
        {"muted", audio_.IsMuted()},
        {"deafened", audio_.IsDeafened()},
        {"speaking", false}
    });
    if (auto_watch_id != 0) {
        WatchStream(auto_watch_id);
    }
}

void ClientCore::LeaveVoiceChannel() {
    resume_stream_.store(false);
    resume_camera_.store(false);
    StopAllCamera();
    StopScreenShare();
    WatchStream(0);
    bool was_in_call = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        was_in_call = (active_voice_channel_id_ != 0);
        active_voice_guild_id_ = 0;
        active_voice_channel_id_ = 0;
        voice_joined_at_ms_ = 0;
        resume_voice_guild_id_ = 0;
        resume_voice_channel_id_ = 0;
        dismissed_streamer_id_ = 0;
        BumpStateVersion();
    }
    audio_.SetCallActive(false);
    if (was_in_call) {
        audio_.PlaySoundCue(SoundCue::CallLeave);
    }
    SendControl({{"type", "leave_voice"}});
}

void ClientCore::SetMuted(bool muted) {
    bool changed = (audio_.IsMuted() != muted);
    audio_.SetMuted(muted);
    if (changed) {
        audio_.PlaySoundCue(muted ? SoundCue::Mute : SoundCue::Unmute);
        BumpStateVersion(); // atalho global com a janela ao lado do jogo: o ícone e a dica da bandeja trocam na hora
    }
    SendControl({
        {"type", "voice_state"},
        {"muted", muted},
        {"deafened", audio_.IsDeafened()},
        {"speaking", false}
    });
}

void ClientCore::SetDeafened(bool deafened) {
    bool changed = (audio_.IsDeafened() != deafened);
    audio_.SetDeafened(deafened);
    if (changed) {
        audio_.PlaySoundCue(deafened ? SoundCue::Deafen : SoundCue::Undeafen);
        BumpStateVersion();
    }
    SendControl({
        {"type", "voice_state"},
        {"muted", audio_.IsMuted()},
        {"deafened", deafened},
        {"speaking", false}
    });
}

// Monitor que existe, tamanho de saída e limites de quadros e bitrate
static StreamSettings ResolveStream(const StreamSettings& settings) {
    StreamSettings resolved = settings;
    auto monitors = ScreenCapture::EnumerateMonitors();
    uint32_t nat_w = 1920, nat_h = 1080;
    if (!monitors.empty()) {
        int idx = std::clamp(resolved.monitor_index, 0, static_cast<int>(monitors.size()) - 1);
        resolved.monitor_index = idx;
        nat_w = monitors[static_cast<size_t>(idx)].width;
        nat_h = monitors[static_cast<size_t>(idx)].height;
    }
    ResolvePresetDimensions(resolved.preset, nat_w, nat_h, resolved.width, resolved.height);
    resolved.fps = std::clamp(resolved.fps, 15u, 120u);
    resolved.bitrate_kbps = std::clamp(resolved.bitrate_kbps, 1500u, 80000u);
    return resolved;
}

void ClientCore::StartStreamAudio() {
    struct StreamRoute {
        uint32_t pid = 0, tok = 0;
        Endpoint ep;
    };
    audio_.StartLoopbackCapture([this, route = StreamRoute{}](const uint8_t* opus, size_t len, uint32_t seq, bool) mutable {
        if (!net_running_.load() || !streaming_active_.load()) return;
        // Bloqueio com zero espectadores: pula totalmente o envio do áudio do jogo quando ninguém está assistindo o stream!
        if (remote_stream_viewers_.load(std::memory_order_relaxed) == 0) return;
        // Mesma regra do microfone: nunca espera a trava do estado na thread de som
        if (std::unique_lock<std::mutex> lk(state_mtx_, std::try_to_lock); lk.owns_lock()) {
            route.pid = self_peer_id_;
            route.tok = udp_token_;
            route.ep = server_udp_ep_;
        }
        const uint32_t pid = route.pid, tok = route.tok;
        const Endpoint& ep = route.ep;
        if (!ep.valid) return;
        UdpAudioPacketHeader hdr{};
        hdr.type = UdpPacketType::StreamAudio;
        hdr.flags = 1;
        hdr.payload_len = static_cast<uint16_t>(len);
        hdr.sender_id = pid;
        hdr.udp_token = tok;
        hdr.seq = seq;
        hdr.timestamp_ms = NowSteadyMs();
        uint8_t pkt[kMaxUdpDatagramBytes];
        const size_t pkt_len = SerializeUdpAudioInto(hdr, opus, len, pkt, sizeof(pkt));
        if (pkt_len > 0) {
            SendUdpSafe(pkt, pkt_len, ep);
        }
    });
}

bool ClientCore::ChangeScreenShare(const StreamSettings& settings) {
    std::lock_guard<std::mutex> ctl(stream_ctl_mtx_);
    if (!streaming_active_.load()) return false;
    StreamSettings next = ResolveStream(settings);
    bool had_audio = false;
    EditConfig([&](ClientConfig& c) {
        had_audio = c.stream.capture_system_audio;
        c.stream.capture_system_audio = next.capture_system_audio;
    });
    if (next.capture_system_audio != had_audio) {
        if (next.capture_system_audio) StartStreamAudio();
        else audio_.StopLoopbackCapture();
    }
    {
        // Quem reabre o encoder é a própria thread da transmissão, entre um quadro e outro
        std::lock_guard<std::mutex> lk(stream_wake_mtx_);
        stream_change_ = next;
        stream_change_pending_.store(true);
        stream_wake_cv_.notify_all();
    }
    return true;
}

bool ClientCore::StartScreenShare(const StreamSettings& settings, std::string* why) {
    std::lock_guard<std::mutex> ctl(stream_ctl_mtx_);
    StopScreenShareLocked();

    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (conn_state_ != ConnectionState::Connected || active_voice_channel_id_ == 0) {
            status_message_ = "Entre em um canal de voz antes de compartilhar tela.";
            if (why) *why = status_message_;
            return false;
        }
        // O servidor recusa quem não tem a permissão, mas aqui a captura ligava assim mesmo: a pessoa se via
        // "AO VIVO", gastando placa de vídeo, e ninguém recebia nada
        for (const auto& g : guilds_) {
            if (g.id != active_voice_guild_id_ || self_account_.account_id == 0) continue;
            if (!GuildMemberHasPermission(g, self_account_.account_id, self_account_.is_app_owner, Perm_StreamVideo)) {
                status_message_ = "Seu cargo não permite compartilhar a tela neste servidor.";
                if (why) *why = status_message_;
                return false;
            }
        }
    }

    StreamSettings resolved = ResolveStream(settings);

    {
        EditConfig([resolved](ClientConfig& c) { c.stream = resolved; });
    }
    if (relay_mode_.load()) {
        // Mantém o bitrate suavemente dentro do orçamento de vazão do Cloud Relay TLS 443 sem alterar a preferência salva de P2P/LAN
        resolved.bitrate_kbps = std::min(resolved.bitrate_kbps, 3800u);
        resolved.fps = std::min(resolved.fps, 60u);
    }
    {
        std::lock_guard<std::mutex> dlk(decode_q_mtx_);
        decode_queue_.clear();
        decode_wait_keyframe_ = false;
    }
    {
        std::lock_guard<std::mutex> tlk(telem_mtx_);
        telem_.stream_error.clear();
    }

    remote_stream_viewers_.store(0, std::memory_order_relaxed);
        remote_stream_video_viewers_.store(0, std::memory_order_relaxed);
    stream_change_pending_.store(false);
    streaming_active_.store(true);
    local_preview_enabled_.store(resolved.local_preview);
    force_keyframe_.store(true);

    if (resolved.local_preview) {
        WatchStream(0);
    }

    SendControl({
        {"type", "start_stream"},
        {"stream_info", resolved}
    });

    if (resolved.capture_system_audio) {
        StartStreamAudio();
    }

    stream_thread_ = std::thread(&ClientCore::StreamCaptureLoop, this, resolved);
    return true;
}

void ClientCore::StopScreenShare() {
    std::lock_guard<std::mutex> ctl(stream_ctl_mtx_);
    StopScreenShareLocked();
}

void ClientCore::StopScreenShareLocked() {
    bool was_streaming = streaming_active_.exchange(false);
    local_preview_enabled_.store(false);
    remote_stream_viewers_.store(0, std::memory_order_relaxed);
        remote_stream_video_viewers_.store(0, std::memory_order_relaxed);
    audio_.StopLoopbackCapture();
    WakeStreamThread();
    if (stream_thread_.joinable()) {
        stream_thread_.join();
    }
    if (was_streaming) {
        SendControl({{"type", "stop_stream"}});
    }
    {
        std::lock_guard<std::mutex> lk(telem_mtx_);
        telem_.streaming_out = false;
        telem_.encode_fps = 0.0f;
        telem_.tx_bitrate_mbps = 0.0f;
        if (telem_.is_local_preview) {
            telem_.active = false;
            telem_.is_local_preview = false;
        }
    }
}

void ClientCore::WatchStream(uint32_t streamer_id) {
    watch_gen_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (streamer_id == self_peer_id_) {
            local_preview_enabled_.store(streaming_active_.load());
            watching_streamer_id_ = 0;
            dismissed_streamer_id_ = 0;
            force_keyframe_.store(true);
            WakeStreamThread();
            return;
        }
        if (streamer_id == 0) {
            if (watching_streamer_id_ != 0) dismissed_streamer_id_ = watching_streamer_id_;
        } else {
            dismissed_streamer_id_ = 0;
        }
        watching_streamer_id_ = streamer_id;
        BumpStateVersion();
    }

    if (streamer_id != 0) {
        local_preview_enabled_.store(false);
    }
    const uint32_t now_watch_ms = NowSteadyMs();
    watching_started_ms_.store(streamer_id != 0 ? now_watch_ms : 0u, std::memory_order_relaxed);
    last_video_rx_ms_.store(0u, std::memory_order_relaxed);
    last_video_decoded_ms_.store(0u, std::memory_order_relaxed);
    audio_.ClearRemoteStreamAudio();
    {
        std::lock_guard<std::mutex> lk(decode_q_mtx_);
        decode_queue_.clear();
        decode_wait_keyframe_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(telem_mtx_);
        telem_.active = (streamer_id != 0);
        telem_.is_local_preview = false;
        telem_.decode_fps = 0.0f;
        telem_.rx_bitrate_mbps = 0.0f;
        telem_.dropped_frames = 0;
        telem_.stream_error.clear();
    }

    SyncStreamVideoPause(); // escondida desde já: o servidor nem começa a mandar o vídeo
    SendControl({
        {"type", "watch_stream"},
        {"streamer_id", streamer_id}
    });
    if (streamer_id != 0) {
        // Atualiza o nosso endpoint UDP de NAT ativo no SFU imediatamente ANTES de pedir o primeiro keyframe!
        uint32_t pid = 0, tok = 0;
        Endpoint ep;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            pid = self_peer_id_;
            tok = udp_token_;
            ep = server_udp_ep_;
        }
        if (ep.valid && pid != 0) {
            UdpControlPacket hello{};
            hello.type = UdpPacketType::Hello;
            hello.peer_id = pid;
            hello.udp_token = tok;
            hello.timestamp_us = NowSteadyUs();
            uint8_t out[kUdpControlPacketSize];
            SerializeUdpControl(hello, out);
            SendUdpSafe(out, sizeof(out), ep);
        }
        SendVideoPli(streamer_id);
    }
}

void ClientCore::ReleaseHiddenMemory() {
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        cached_channel_msgs_.clear(); // refeitas na hora ao reabrir a janela
    }
    // Fotos e banners que já estão no disco voltam de lá quando a janela reabrir
    std::vector<std::string> loaded;
    {
        std::lock_guard<std::mutex> lk(media_mtx_);
        for (const auto& [hash, bytes] : media_bytes_) if (!bytes.empty()) loaded.push_back(hash);
    }
    for (const auto& hash : loaded) ReleaseMediaBytes(hash);
}

void ClientCore::SetWindowVisible(bool visible, bool only_covered) {
    const bool prev = window_visible_.exchange(visible, std::memory_order_relaxed);
    // Tapada fica marcada até o palco aparecer de novo (ApplyStreamVisibility): entre a janela voltar e o quadro
    // seguinte da interface o servidor não corta nem libera nada à toa
    if (!visible) window_covered_.store(only_covered, std::memory_order_relaxed);
    if (prev && !visible) ReleaseHiddenMemory();
    if (!visible) {
        SetCameraGridVisible(false); // janela escondida: não recebe nem decodifica câmeras
        ApplyStreamVisibility();     // para de decodificar; só minimizada/na bandeja o servidor corta o vídeo
    }
    if (visible && !prev) RecheckCloudFriendsPace();
    if (!prev && visible && streaming_active_.load() && local_preview_enabled_.load()) {
        force_keyframe_.store(true);
        WakeStreamThread();
    }
    // O quadro-chave para a imagem voltar quem pede é SetStreamVideoVisible, quando a tela da call aparece de fato.
    // Pedido aqui ele podia chegar antes disso, ser jogado fora, e o segundo pedido ficava preso nos 600 ms
}

void ClientCore::SetStreamVideoVisible(bool visible) {
    stream_on_stage_.store(visible, std::memory_order_relaxed);
    ApplyStreamVisibility();
}

void ClientCore::ApplyStreamVisibility() {
    const bool visible = stream_on_stage_.load(std::memory_order_relaxed) && window_visible_.load(std::memory_order_relaxed);
    if (stream_video_visible_.exchange(visible, std::memory_order_relaxed) == visible) {
        if (!visible) SyncStreamVideoPause(); // tapada -> minimizada: agora sim o servidor corta
        return;
    }
    if (visible) window_covered_.store(false, std::memory_order_relaxed);
    if (!visible) {
        {
            std::lock_guard<std::mutex> lk(decode_q_mtx_);
            decode_queue_.clear();
            decode_wait_keyframe_ = true;
        }
        SyncStreamVideoPause(); // ninguém vê: o servidor para de mandar o vídeo (o som continua)
        return;
    }
    // Voltou para a tela: sem os quadros pulados não dá para continuar do meio, então pede um quadro-chave. Se o
    // vídeo estava parado no servidor, quem pede é ele, logo depois de liberar (pedido daqui podia chegar antes)
    const bool server_asks = stream_video_paused_sent_.load(std::memory_order_relaxed);
    SyncStreamVideoPause();
    if (watching_streamer_id_.load(std::memory_order_relaxed) != 0) {
        if (server_asks && !stream_video_paused_sent_.load(std::memory_order_relaxed)) {
            const uint32_t now = std::max<uint32_t>(1u, NowSteadyMs());
            last_decode_pli_ms_.store(now, std::memory_order_relaxed); // conta como pedido feito
            last_video_rx_ms_.store(now, std::memory_order_relaxed);   // o vigia espera a imagem chegar
        } else {
            RequestStreamKeyframeThrottled();
        }
    }
    if (streaming_active_.load() && local_preview_enabled_.load()) {
        force_keyframe_.store(true);
        WakeStreamThread();
    }
}

void ClientCore::WakeStreamThread() {
    std::lock_guard<std::mutex> lk(stream_wake_mtx_);
    stream_wake_cv_.notify_all();
}

void ClientCore::SendVideoPli(uint32_t streamer_id) {
    if (streamer_id == 0) return;
    uint32_t pid = 0, tok = 0;
    Endpoint ep;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        pid = self_peer_id_;
        tok = udp_token_;
        ep = server_udp_ep_;
    }
    if (ep.valid) {
        UdpControlPacket pli{};
        pli.type = UdpPacketType::VideoPli;
        pli.peer_id = pid;
        pli.udp_token = tok;
        pli.target_id = streamer_id;
        pli.timestamp_us = NowSteadyUs();
        uint8_t out[kUdpControlPacketSize];
        SerializeUdpControl(pli, out);
        SendUdpSafe(out, sizeof(out), ep);
    }
    SendControl({{"type", "request_keyframe"}, {"streamer_id", streamer_id}});
}

void ClientCore::TcpRecvLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); // keepalive e controle da call com a CPU cheia
    last_tcp_rx_ms_.store(NowSteadyMs());
    // O keepalive sai daqui, e não da thread de UDP: com a rede engasgada o envio TCP pode esperar segundos,
    // e lá isso calava a voz de todo mundo
    uint32_t last_ka_ms = NowSteadyMs();
    LinkWatchdog stall;
    while (net_running_.load()) {
        const uint32_t now_ms = NowSteadyMs();
        if (stall.Tick(now_ms)) last_ka_ms = now_ms - 8000u; // o PC travou: pergunta já se o servidor está aí
        if ((now_ms - last_ka_ms) >= 8000u) {
            last_ka_ms = now_ms;
            SendControl({{"type", "keepalive"}});
        }
        nlohmann::json msg;
        // Mensagem nova (ou o fechamento do socket) acorda na hora; o prazo só serve para o keepalive
        int r = tcp_.RecvJsonFrame(msg, 1000);
        if (r == 0) continue;
        if (r < 0) break;
        last_tcp_rx_ms_.store(NowSteadyMs());
        if (msg.is_object()) {
            try {
                HandleControlMessage(msg);
            } catch (const std::exception& e) {
                AppendAppLog(std::string("[Client] Exceção em HandleControlMessage: ") + e.what());
            } catch (...) {
                AppendAppLog("[Client] Exceção desconhecida em HandleControlMessage.");
            }
        }
    }

    control_out_.Break();

    if (net_running_.load()) {
        RequeueWaitingTransfers();
        UnconfirmedToFailed();
        // Lembra o que estava ligado para religar quando a reconexão devolver o usuário à call
        const bool had_stream = streaming_active_.load();
        const bool had_camera = (camera_mode_.load() == kCameraModeCall);
        streaming_active_.store(false);
        local_preview_enabled_.store(false);
        remote_stream_viewers_.store(0, std::memory_order_relaxed);
        remote_stream_video_viewers_.store(0, std::memory_order_relaxed);
        watch_gen_.fetch_add(1);
        audio_.StopLoopbackCapture();
        audio_.ClearRemoteStreamAudio();
        std::string drop_log;
        bool dropped_from_call = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            conn_state_ = ConnectionState::Disconnected;
            // Lembra o canal de voz ativo para a reconexão automática devolver o usuário à call do CS2 sem emendas!
            if (active_voice_guild_id_ != 0 && active_voice_channel_id_ != 0) {
                dropped_from_call = true;
                resume_voice_guild_id_ = active_voice_guild_id_;
                resume_voice_channel_id_ = active_voice_channel_id_;
                resume_stream_.store(had_stream);
                resume_camera_.store(had_camera);
            }
            active_voice_guild_id_ = 0;
            active_voice_channel_id_ = 0;
            voice_joined_at_ms_ = 0;
            watching_streamer_id_ = 0;
            dismissed_streamer_id_ = 0;
            if (!active_remote_link_.empty() || (kSingleOfficialServerMode && config_loaded_ && authenticated_)) {
                reconnect_waiting_ = true;
                reconnect_target_link_ = !active_remote_link_.empty() ? active_remote_link_ : std::string(kCompiledDedicatedInviteLink);
                if (reconnect_target_name_.empty()) {
                    reconnect_target_name_ = server_name_.empty() ? std::string(kCompiledDedicatedServerName) : server_name_;
                }
                // Versão bloqueada: o servidor derruba toda vez, então a espera cresce em vez de bater nele a cada 2 s
                if (!update_required_) reconnect_attempts_ = 0;
                next_reconnect_ms_ = NowSteadyMs() + NextReconnectDelayMsLocked();
                status_message_ = "Reconectando automaticamente em " + reconnect_target_name_ + "...";
                pending_notifications_.push_back("Conexão oscilou — reconectando automaticamente na call...");
                drop_log = "[Client] Queda inesperada em " + reconnect_target_name_ +
                           " (relay=" + std::string(using_cloud_relay_ ? "1" : "0") +
                           " rudp=" + std::string(using_rudp_tunnel_ ? "1" : "0") +
                           " resume_voice=" + std::to_string(resume_voice_channel_id_) + ")";
            } else {
                status_message_ = "Conexão perdida com o servidor.";
                pending_notifications_.push_back("Conexão encerrada pelo servidor.");
                drop_log = "[Client] Conexão local encerrada pelo servidor.";
            }
            BumpStateVersion();
        }
        audio_.SetCallActive(false);
        if (dropped_from_call) audio_.PlaySoundCue(SoundCue::CallLeave);
        if (!drop_log.empty()) AppendAppLog(drop_log);
        RecheckCloudFriendsPace(); // fora do servidor o sinal "estou online" volta a sair
    }
    net_running_.store(false);
}

void ClientCore::HandleControlMessage(const nlohmann::json& msg) {
    const std::string type = msg.value("type", std::string{});
    if (type == "keepalive_ack") return;
    if (type.rfind("soundboard_", 0) == 0) {
        HandleSoundboardMessage(type, msg);
        return;
    }
    if (HandleExtrasMessage(type, msg)) return; // client_core_extras.cpp

    if (type == "friends_changed") {
        friends_event_ms_.store(std::max<uint32_t>(1u, NowSteadyMs()));
        RecheckCloudFriendsPace();
        return;
    }

    if (type == "auth_result") {
        bool ok = msg.value("ok", false);
        bool needs_ver = msg.value("needs_verification", false);
        bool expired = msg.value("session_expired", false);
        std::string em = msg.value("email", std::string{});
        std::string fmsg = msg.value("message", std::string{});
        std::string stok = msg.value("session_token", std::string{});

        std::lock_guard<std::mutex> lk(state_mtx_);
        auth_busy_ = false;
        auth_needs_verification_ = needs_ver;
        if (!em.empty()) auth_pending_email_ = em;
        auth_feedback_msg_ = fmsg;
        auth_feedback_is_error_ = !ok;

        if (expired) {
            authenticated_ = false;
            EditConfig([](ClientConfig& c) { c.session_token.clear(); });
            auth_feedback_msg_.clear();
            auth_feedback_is_error_ = false;
        }

        if (ok && !needs_ver && msg.contains("account") && msg["account"].is_object()) {
            self_account_ = msg["account"].get<AccountProfile>();
            authenticated_ = true;
            auth_needs_verification_ = false;
            auth_feedback_msg_.clear();
            auth_feedback_is_error_ = false;
            EditConfig([acc = self_account_, stok](ClientConfig& c) {
                if (!acc.display_name.empty()) c.username = acc.display_name;
                c.saved_email = acc.email;
                if (!stok.empty()) {
                    c.session_token = stok;
                    c.sealed_session_token.clear();
                }
            });
            if (!fmsg.empty()) pending_notifications_.push_back(fmsg);
        }
        BumpStateVersion();
        return;
    }

    if (type == "friends_sync") {
        std::lock_guard<std::mutex> lk(state_mtx_);
        std::vector<FriendEntry> friends = friends_;
        std::vector<FriendRequestEntry> requests = friend_requests_;
        if (msg.contains("friends") && msg["friends"].is_array()) {
            friends = msg["friends"].get<std::vector<FriendEntry>>();
        }
        if (msg.contains("requests") && msg["requests"].is_array()) {
            requests = msg["requests"].get<std::vector<FriendRequestEntry>>();
        }
        ApplyFriendsLocked(std::move(friends), std::move(requests));
        BumpStateVersion();
        return;
    }

    if (type == "message_deleted") {
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        uint64_t mid = msg.value("message_id", uint64_t{0});
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto it = messages_.find(cid);
        if (it != messages_.end()) {
            auto& vec = it->second;
            vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const ChatMessage& m) { return m.id == mid; }), vec.end());
            InvalidateChannelMsgCacheLocked(cid);
        }
        BumpStateVersion();
        return;
    }

    if (type == "message_updated") {
        if (!msg.contains("message") || !msg["message"].is_object()) return;
        ChatMessage updated = msg["message"].get<ChatMessage>();
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto it = messages_.find(updated.channel_id);
        if (it != messages_.end()) {
            for (auto& m : it->second) {
                if (m.id == updated.id) {
                    m = std::move(updated);
                    InvalidateChannelMsgCacheLocked(m.channel_id);
                    break;
                }
            }
        }
        BumpStateVersion();
        return;
    }

    if (type == "typing_indicator") {
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        uint32_t pid = msg.value("peer_id", 0u);
        std::string uname = msg.value("username", std::string{});
        if (cid == 0 || pid == 0 || uname.empty()) return;
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (pid == self_peer_id_) return;
        auto& list = typing_state_[cid];
        const uint32_t exp = NowSteadyMs() + 4200u;
        bool updated = false;
        for (auto& e : list) {
            if (e.peer_id == pid) {
                e.username = uname;
                e.expires_ms = exp;
                updated = true;
                break;
            }
        }
        if (!updated && list.size() < 8) {
            list.push_back(TypingEntry{pid, uname, exp});
        }
        BumpStateVersion();
        return;
    }

    if (type == "force_voice_disconnect") {
        std::string fmsg = msg.value("message", std::string{"Você foi desconectado da call."});
        StopAllCamera();
        StopScreenShare();
        WatchStream(0);
        bool was_in_call = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            was_in_call = (active_voice_channel_id_ != 0);
            active_voice_guild_id_ = 0;
            active_voice_channel_id_ = 0;
            voice_joined_at_ms_ = 0;
            resume_voice_guild_id_ = 0;
            resume_voice_channel_id_ = 0;
            pending_notifications_.push_back(fmsg);
            BumpStateVersion();
        }
        audio_.SetCallActive(false);
        if (was_in_call) audio_.PlaySoundCue(SoundCue::CallLeave);
        return;
    }

    if (type == "welcome") {
        server_friend_events_.store(msg.value("friend_events", false), std::memory_order_relaxed);
        server_stream_pause_.store(msg.value("stream_video_pause", false), std::memory_order_relaxed);
        stream_video_paused_sent_.store(false, std::memory_order_relaxed); // sessão nova no servidor: vídeo liberado
        uint32_t pid = msg.value("peer_id", 0u);
        uint32_t tok = msg.value("udp_token", 0u);
        {
            // Recursos novos do servidor (o 1.9.1 não manda o campo: fica vazio e o app esconde o que ele não entende)
            std::vector<std::string> feats;
            if (msg.contains("recursos") && msg["recursos"].is_array()) {
                for (const auto& f : msg["recursos"]) {
                    if (f.is_string() && feats.size() < 32) feats.push_back(f.get<std::string>().substr(0, 32));
                }
            }
            std::lock_guard<std::mutex> lk(state_mtx_);
            server_features_ = std::move(feats);
        }
        {
            auto cipher = UdpCipher::FromHex(msg.value("udp_key", std::string{}));
            std::lock_guard<std::mutex> clk(udp_cipher_mtx_);
            udp_cipher_ = std::move(cipher);
            udp_cipher_pid_ = msg.value("peer_id", 0u);
        }
        uint16_t uport = msg.value("udp_port", kDefaultPort);
        std::string sname = msg.value("server_name", std::string{"GABCORD Server"});

        Endpoint uep;
        std::string auto_code;
        // DNS fora da trava: resolver o host pode levar centenas de ms e travaria a interface e o UDP
        Endpoint resolved_udp_ep;
        bool resolve_udp = false;
        bool resolved_ok = false;
        {
            std::string host_copy;
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                resolve_udp = !using_rudp_tunnel_;
                host_copy = connected_host_;
            }
            if (resolve_udp) resolved_ok = ResolveEndpoint(host_copy, uport, resolved_udp_ep, AF_UNSPEC);
        }
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            self_peer_id_ = pid;
            udp_token_ = tok;
            server_udp_port_ = uport;
            server_name_ = sname;
            conn_state_ = ConnectionState::Connected;
            status_message_ = using_cloud_relay_
                ? ("Conectado pela nuvem em " + sname)
                : (using_rudp_tunnel_ ? ("Conectado direto entre PCs em " + sname) : ("Conectado em " + sname));
            if (resolve_udp && resolved_ok && !using_rudp_tunnel_) {
                server_udp_ep_ = resolved_udp_ep;
            }
            uep = server_udp_ep_;
            auto_code = pending_auto_join_code_;
            pending_auto_join_code_.clear();

            if (msg.contains("guilds") && msg["guilds"].is_array()) {
                guilds_ = msg["guilds"].get<std::vector<GuildInfo>>();
            }
            if (msg.contains("peers") && msg["peers"].is_array()) {
                peers_ = msg["peers"].get<std::vector<PeerInfo>>();
                ApplySavedPeerAudioPrefsLocked();
            }
            reconnect_waiting_ = false;
            reconnect_attempts_ = 0;
            if (!active_remote_link_.empty() && !guilds_.empty()) {
                const GuildInfo* best_g = &guilds_[0];
                if (!auto_code.empty()) {
                    for (const auto& g : guilds_) {
                        if (g.invite_code == auto_code) { best_g = &g; break; }
                    }
                }
                EditConfig([n = best_g->name, l = active_remote_link_, a = best_g->accent_color](ClientConfig& c) {
                    c.RememberServer(n, l, a);
                });
                reconnect_target_name_ = best_g->name;
            }
            BumpStateVersion();
        }

        if (uep.valid) {
            UdpControlPacket hello{};
            hello.type = UdpPacketType::Hello;
            hello.peer_id = pid;
            hello.udp_token = tok;
            hello.timestamp_us = NowSteadyUs();
            uint8_t out[kUdpControlPacketSize];
            SerializeUdpControl(hello, out);
            for (int i = 0; i < 3; ++i) {
                SendUdpSafe(out, sizeof(out), uep);
            }
        }

        if (!auto_code.empty()) {
            JoinGuild(auto_code);
        }

        // Envia o avatar e o banner locais para os peers conectados poderem buscá-los sob demanda
        {
            std::string av_h, bn_h;
            std::vector<uint8_t> av_b, bn_b;
            {
                std::lock_guard<std::mutex> lk(media_mtx_);
                av_h = self_avatar_hash_;
                av_b = self_avatar_bytes_;
                bn_h = self_banner_hash_;
                bn_b = self_banner_bytes_;
            }
            // Manda só o hash; o servidor pede a imagem (profile_media_needed) apenas se ainda não tiver
            if (!av_h.empty() && !av_b.empty()) {
                SendControl({{"type", "set_profile_media"}, {"kind", "avatar"}, {"hash", av_h}, {"hash_only", true}});
            }
            if (!bn_h.empty() && !bn_b.empty()) {
                SendControl({{"type", "set_profile_media"}, {"kind", "banner"}, {"hash", bn_h}, {"hash_only", true}});
            }
        }

        std::vector<std::pair<uint64_t, uint64_t>> channels_to_fetch;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            for (const auto& g : guilds_) {
                for (const auto& ch : g.channels) {
                    if (ch.type == ChannelType::Text) {
                        channels_to_fetch.push_back({g.id, ch.id});
                    }
                }
            }
        }
        for (const auto& [gid, cid] : channels_to_fetch) {
            RequestHistory(gid, cid, true);
        }

        // Se está reconectando depois de uma queda curta, volta automaticamente para o mesmo canal de voz!
        uint64_t rg = 0, rc = 0;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (resume_voice_guild_id_ != 0 && resume_voice_channel_id_ != 0) {
                for (const auto& g : guilds_) {
                    if (g.id != resume_voice_guild_id_) continue;
                    for (const auto& ch : g.channels) {
                        if (ch.id == resume_voice_channel_id_ && ch.type == ChannelType::Voice) {
                            rg = g.id;
                            rc = ch.id;
                            break;
                        }
                    }
                    if (rc != 0) break;
                }
                resume_voice_guild_id_ = 0;
                resume_voice_channel_id_ = 0;
            }
        }
        if (rg != 0 && rc != 0) {
            AppendAppLog("[Client] Retornando automaticamente à call (guild=" + std::to_string(rg) +
                         ", ch=" + std::to_string(rc) + ").");
            JoinVoiceChannel(rg, rc);
        }
        return;
    }

    if (type == "state_sync") {
        bool guild_list_changed = false;
        uint32_t auto_watch_id = 0;
        bool play_peer_join = false;
        bool play_peer_leave = false;
        std::vector<std::pair<uint64_t, uint64_t>> new_text_channels;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (msg.contains("guilds") && msg["guilds"].is_array()) {
                size_t old_n = guilds_.size();
                guilds_ = msg["guilds"].get<std::vector<GuildInfo>>();
                guild_list_changed = (guilds_.size() != old_n);
                for (const auto& g : guilds_) {
                    for (const auto& ch : g.channels) {
                        if (ch.type == ChannelType::Text && messages_.find(ch.id) == messages_.end()) {
                            new_text_channels.push_back({g.id, ch.id});
                        }
                    }
                }
            }
            if (msg.contains("peers") && msg["peers"].is_array()) {
                std::unordered_set<uint32_t> old_call_peers;
                if (active_voice_channel_id_ != 0) {
                    for (const auto& op : peers_) {
                        if (op.id != self_peer_id_ && op.voice_channel_id == active_voice_channel_id_) {
                            old_call_peers.insert(op.id);
                        }
                    }
                }
                peers_ = msg["peers"].get<std::vector<PeerInfo>>();
                ApplySavedPeerAudioPrefsLocked();
                if (active_voice_channel_id_ != 0) {
                    std::unordered_set<uint32_t> new_call_peers;
                    for (const auto& np : peers_) {
                        if (np.id != self_peer_id_ && np.voice_channel_id == active_voice_channel_id_) {
                            new_call_peers.insert(np.id);
                            if (old_call_peers.find(np.id) == old_call_peers.end()) play_peer_join = true;
                        }
                    }
                    for (uint32_t oid : old_call_peers) {
                        if (new_call_peers.find(oid) == new_call_peers.end()) play_peer_leave = true;
                    }
                }
            }
            if (active_voice_channel_id_ != 0 && watching_streamer_id_ == 0 && !streaming_active_.load()) {
                for (const auto& p : peers_) {
                    if (p.voice_channel_id == active_voice_channel_id_ && p.streaming &&
                        p.id != self_peer_id_ && p.id != dismissed_streamer_id_) {
                        auto_watch_id = p.id;
                        break;
                    }
                }
            }
            BumpStateVersion();
        }
        if (play_peer_join) audio_.PlaySoundCue(SoundCue::PeerJoin);
        else if (play_peer_leave) audio_.PlaySoundCue(SoundCue::PeerLeave);
        if (guild_list_changed && local_server_.IsRunning()) {
            TriggerCloudHostPublishNow();
        }
        for (const auto& [ngid, ncid] : new_text_channels) {
            RequestHistory(ngid, ncid);
        }
        if (auto_watch_id != 0) {
            WatchStream(auto_watch_id);
        }
        return;
    }

    if (type == "peer_update") {
        if (!msg.contains("peer") || !msg["peer"].is_object()) return;
        PeerInfo p = msg["peer"].get<PeerInfo>();
        {
            std::lock_guard<std::mutex> mlk(media_mtx_);
            if (!p.avatar_hash.empty() && media_bytes_.find(p.avatar_hash) == media_bytes_.end() &&
                !media_on_disk_.count(p.avatar_hash)) {
                media_requested_.erase(p.avatar_hash);
            }
            if (!p.banner_hash.empty() && media_bytes_.find(p.banner_hash) == media_bytes_.end() &&
                !media_on_disk_.count(p.banner_hash)) {
                media_requested_.erase(p.banner_hash);
            }
        }
        bool stop_watch = false;
        uint32_t auto_watch_id = 0;
        bool play_peer_join = false;
        bool play_peer_leave = false;
        bool play_stream_start = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            bool found = false;
            bool was_streaming = false;
            uint64_t prev_vch = 0;
            for (auto& existing : peers_) {
                if (existing.id == p.id) {
                    was_streaming = existing.streaming;
                    prev_vch = existing.voice_channel_id;
                    existing = p;
                    found = true;
                    break;
                }
            }
            if (!found) {
                peers_.push_back(p);
                ApplySavedPeerAudioPrefsLocked();
            }
            BumpStateVersion();
            if (p.id != self_peer_id_ && active_voice_channel_id_ != 0) {
                if (prev_vch != active_voice_channel_id_ && p.voice_channel_id == active_voice_channel_id_) {
                    play_peer_join = true;
                } else if (prev_vch == active_voice_channel_id_ && p.voice_channel_id != active_voice_channel_id_) {
                    play_peer_leave = true;
                } else if (p.voice_channel_id == active_voice_channel_id_ && p.streaming && !was_streaming) {
                    play_stream_start = true;
                }
            }
            if (!p.streaming && dismissed_streamer_id_ == p.id) {
                dismissed_streamer_id_ = 0;
            }
            if (watching_streamer_id_ == p.id && !p.streaming) {
                watching_streamer_id_ = 0;
                stop_watch = true;
            }
            // Abre sozinho o stream ao vivo no palco da call de voz para todos os amigos do mesmo canal de voz (estilo Discord!)
            if (p.streaming && !was_streaming && p.id != self_peer_id_ &&
                active_voice_channel_id_ != 0 && p.voice_channel_id == active_voice_channel_id_ &&
                watching_streamer_id_ == 0 && !streaming_active_.load()) {
                dismissed_streamer_id_ = 0;
                auto_watch_id = p.id;
            }
        }
        if (play_peer_join) audio_.PlaySoundCue(SoundCue::PeerJoin);
        else if (play_peer_leave) audio_.PlaySoundCue(SoundCue::PeerLeave);
        else if (play_stream_start) audio_.PlaySoundCue(SoundCue::StreamStart);
        if (stop_watch) {
            watch_gen_.fetch_add(1);
            audio_.ClearRemoteStreamAudio();
            {
                std::lock_guard<std::mutex> dlk(decode_q_mtx_);
                decode_queue_.clear();
                decode_wait_keyframe_ = false;
            }
            std::lock_guard<std::mutex> lk(telem_mtx_);
            telem_.active = false;
            telem_.decode_fps = 0.0f;
            telem_.rx_bitrate_mbps = 0.0f;
        }
        if (auto_watch_id != 0) {
            WatchStream(auto_watch_id);
        }
        return;
    }

    if (type == "chat_message") {
        if (!msg.contains("message") || !msg["message"].is_object()) return;
        ChatMessage cm = msg["message"].get<ChatMessage>();
        NoteArrived(cm.channel_id, {cm});
        bool play_msg_snd = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            auto& vec = messages_[cm.channel_id];
            bool dup = false;
            for (auto it = vec.rbegin(); it != vec.rend(); ++it) {
                if (it->id == cm.id) { dup = true; break; }
                if (vec.size() > 64 && static_cast<size_t>(it - vec.rbegin()) > 64) break;
            }
            if (!dup) {
                vec.push_back(cm);
                if (vec.size() > kMaxChannelMessagesInRam) {
                    vec.erase(vec.begin(), vec.begin() + static_cast<ptrdiff_t>(vec.size() - kMaxChannelMessagesInRam));
                    history_has_more_[cm.channel_id] = true;
                }
                InvalidateChannelMsgCacheLocked(cm.channel_id);
            }
            // Limpa na hora o indicador de digitação deste autor
            auto tit = typing_state_.find(cm.channel_id);
            if (tit != typing_state_.end()) {
                auto& tl = tit->second;
                tl.erase(std::remove_if(tl.begin(), tl.end(),
                                        [&](const TypingEntry& e) { return e.peer_id == cm.author_id; }),
                         tl.end());
            }
            if (cm.author_id != self_peer_id_) {
                std::lock_guard<std::recursive_mutex> ck(config_mtx_);
                // Som/balão: menção por palavra inteira, canal silenciado, canal aberto em foco e modo partida
                bool mentioned = false;
                const ChatNotifyResult nr = DecideIncomingChatNotifyLocked(cm, mentioned);
                if (nr.mark_unread) unread_channels_[cm.channel_id] = true;
                if (nr.mark_unread && mentioned) ++mention_counts_[cm.channel_id];
                play_msg_snd = nr.play_sound;
                if (nr.flash) {
                    const bool by_reply = cm.reply_to_id != 0 &&
                                          !MessageMentionsSelf(cm.content, self_account_.handle, config_.username);
                    pending_flash_title_ = "GABCORD — " + cm.author_name + (by_reply ? " respondeu você" : " mencionou você");
                    pending_flash_body_ = NotificationBodyFor(cm);
                    has_pending_flash_ = true;
                }
            }
            BumpStateVersion();
        }
        if (play_msg_snd) audio_.PlaySoundCue(SoundCue::MessageNotify, 0.7f);
        return;
    }

    if (type == "file_upload_ready") {
        std::string req_id = msg.value("client_req_id", std::string{});
        bool ok = msg.value("ok", false);
        if (!ok) {
            std::string err = msg.value("error", std::string{"Falha ao iniciar envio de arquivo."});
            {
                std::lock_guard<std::mutex> lk(transfer_mtx_);
                for (auto& t : file_transfers_) {
                    if (t->info.transfer_id == req_id) {
                        t->info.active = false;
                        t->info.failed = true;
                        t->info.error = err;
                        t->done.store(true);
                        break;
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                pending_notifications_.push_back(err);
            }
            BumpStateVersion(); // acorda a interface: sem isto o aviso esperava a próxima novidade
            return;
        }
        StartUploadStreamWorker(req_id, msg.value("transfer_token", std::string{}), msg.value("file_id", std::string{}));
        return;
    }

    if (type == "file_download_ready") {
        std::string req_id = msg.value("client_req_id", std::string{});
        bool ok = msg.value("ok", false);
        if (!ok) {
            std::string err = msg.value("error", std::string{"Falha ao iniciar download."});
            {
                std::lock_guard<std::mutex> lk(transfer_mtx_);
                for (auto& t : file_transfers_) {
                    if (t->info.transfer_id == req_id) {
                        t->info.active = false;
                        t->info.failed = true;
                        t->info.error = err;
                        t->done.store(true);
                        break;
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lk(state_mtx_);
                pending_notifications_.push_back(err);
            }
            BumpStateVersion(); // acorda a interface: sem isto o aviso esperava a próxima novidade
            return;
        }
        StartDownloadStreamWorker(req_id,
                                  msg.value("transfer_token", std::string{}),
                                  msg.value("file_id", std::string{}),
                                  msg.value("size_bytes", uint64_t{0}),
                                  msg.value("sha256", std::string{}));
        return;
    }

    if (type == "cloud_history_synced") {
        uint64_t gid = msg.value("guild_id", uint64_t{0});
        std::vector<std::pair<uint64_t, uint64_t>> to_fetch;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            for (const auto& g : guilds_) {
                if (gid != 0 && g.id != gid) continue;
                for (const auto& ch : g.channels) {
                    if (ch.type == ChannelType::Text) to_fetch.push_back({g.id, ch.id});
                }
            }
        }
        for (const auto& [fg, fc] : to_fetch) {
            RequestHistory(fg, fc);
        }
        return;
    }

    if (type == "chat_history") {
        uint64_t cid = msg.value("channel_id", uint64_t{0});
        if (cid == 0 || !msg.contains("messages") || !msg["messages"].is_array()) return;
        auto incoming = msg["messages"].get<std::vector<ChatMessage>>();
        const bool append = msg.value("append", false);
        NoteArrived(cid, incoming);
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto& dst = messages_[cid];
        // Servidor com paginação manda has_more; respostas de página antiga (before_id) chegam com append
        if (msg.contains("has_more") && !msg.value("merge", false)) {
            history_has_more_[cid] = msg.value("has_more", false);
        }
        if (append) history_older_pending_.erase(cid);
        if (msg.value("merge", false)) {
            // Janela das últimas mensagens: tudo daqui pra frente passa a ser o que o servidor mandou
            if (incoming.empty()) {
                if (msg.value("total_count", 0) == 0) dst.clear();
            } else {
                uint64_t min_id = incoming.front().id;
                for (const auto& m : incoming) if (m.id != 0) min_id = std::min(min_id, m.id);
                dst.erase(std::remove_if(dst.begin(), dst.end(), [&](const ChatMessage& m) { return m.id >= min_id; }),
                          dst.end());
                for (auto& nm : incoming) dst.push_back(std::move(nm));
                std::stable_sort(dst.begin(), dst.end(),
                                 [](const ChatMessage& a, const ChatMessage& b) { return a.id < b.id; });
            }
        } else if (!append) {
            dst = std::move(incoming);
        } else if (!incoming.empty()) {
            std::unordered_set<uint64_t> existing_ids;
            existing_ids.reserve(dst.size() + incoming.size());
            for (const auto& em : dst) existing_ids.insert(em.id);
            for (auto& nm : incoming) {
                if (nm.id == 0 || existing_ids.insert(nm.id).second) {
                    dst.push_back(std::move(nm));
                }
            }
            std::stable_sort(dst.begin(), dst.end(),
                             [](const ChatMessage& a, const ChatMessage& b) { return a.id < b.id; });
        }
        if (dst.size() > kMaxChannelMessagesInRam) {
            // Teto na memória: fica com as mais novas
            dst.erase(dst.begin(), dst.begin() + static_cast<ptrdiff_t>(dst.size() - kMaxChannelMessagesInRam));
        }
        InvalidateChannelMsgCacheLocked(cid);
        BumpStateVersion();
        return;
    }

    if (type == "profile_media_needed") {
        // O servidor não tem nossa imagem guardada: manda a completa uma vez
        const std::string kind = msg.value("kind", std::string{});
        std::string h;
        std::vector<uint8_t> b;
        {
            std::lock_guard<std::mutex> lk(media_mtx_);
            if (kind == "avatar") { h = self_avatar_hash_; b = self_avatar_bytes_; }
            else if (kind == "banner") { h = self_banner_hash_; b = self_banner_bytes_; }
        }
        if (!h.empty() && !b.empty()) {
            SendControl({{"type", "set_profile_media"}, {"kind", kind}, {"hash", h},
                         {"data_b64", MediaBase64Encode(b.data(), b.size())}});
        }
        return;
    }

    if (type == "peer_media") {
        std::string hash = msg.value("hash", std::string{});
        std::string data_b64 = msg.value("data_b64", std::string{});
        if (hash.empty()) return;
        std::vector<uint8_t> decoded;
        if (!data_b64.empty() && MediaBase64Decode(data_b64, decoded) && !decoded.empty()) {
            if (decoded.size() <= kMaxProfileGifBytes && ComputeMediaHashHex(decoded.data(), decoded.size()) == hash) {
                SavePeerMediaToDisk(hash, decoded);
            }
            {
                std::lock_guard<std::mutex> lk(media_mtx_);
                media_bytes_[hash] = std::move(decoded);
            }
            media_arrivals_.fetch_add(1, std::memory_order_release);
            BumpStateVersion(); // acorda a janela: parada, ela só mostrava a foto no próximo quadro ocioso
        }
        return;
    }

    if (type == "keyframe_requested") {
        OnStreamKeyframeRequested();
        return;
    }

    if (type == "stream_codec_fallback") {
        const uint8_t req_codec = static_cast<uint8_t>(msg.value("codec", static_cast<int>(VideoCodec::H264)));
        if (req_codec == static_cast<uint8_t>(VideoCodec::H264)) {
            fallback_h264_requested_.store(true, std::memory_order_release);
            force_keyframe_.store(true);
        }
        return;
    }

    if (type == "camera_viewers") {
        const uint32_t cnt = msg.value("count", 0u);
        const uint32_t prev = camera_viewers_.exchange(cnt, std::memory_order_relaxed);
        if (cnt > prev) camera_force_kf_.store(true);
        return;
    }

    if (type == "camera_denied") {
        // Sem permissão no servidor: o thread da câmera vê o modo desligado e fecha o dispositivo sozinho
        int expected = kCameraModeCall;
        camera_mode_.compare_exchange_strong(expected, kCameraModeOff);
        return;
    }

    if (type == "stream_viewers") {
        const uint32_t cnt = msg.value("count", 0u);
        const uint32_t vcnt = std::min(cnt, msg.value("video_count", cnt)); // servidor antigo não manda
        const uint32_t prev = remote_stream_viewers_.exchange(cnt, std::memory_order_relaxed);
        const uint32_t vprev = remote_stream_video_viewers_.exchange(vcnt, std::memory_order_relaxed);
        if (cnt > prev || vcnt > vprev) {
            force_keyframe_.store(true); // alguém começou a ver: precisa de um quadro-chave para abrir a imagem
        }
        if (cnt != prev || vcnt != vprev) WakeStreamThread();
        return;
    }

    if (type == "update_available" || type == "update_required") {
        const std::string ver = msg.value("version", std::string{});
        const std::string url = msg.value("url", std::string{});
        const std::string sha = msg.value("sha256", std::string{});
        // Só aceita versão mais nova, da release oficial no GitHub, com SHA-256 para conferir o arquivo
        // A versão vira o nome do arquivo baixado: só dígitos e pontos, nada de ".." escapando da pasta
        if (!IsPlainVersionString(ver) || CompareVersions(kGabcordVersion, ver) >= 0 ||
            !IsOfficialUpdateUrl(url) || !IsSha256Hex(sha)) {
            return;
        }
        bool start = false;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            // Só o servidor oficial (chave conferida pelo pin) manda atualizar. Um servidor de amigo, ou alguém no meio
            // da conexão sem pin, não escolhe qual exe da release o app baixa e instala
            if (tls_pin_for_session_.empty()) return;
            if (type == "update_required") update_required_ = true;
            if (update_state_.load() == 1 || update_state_.load() == 2) { BumpStateVersion(); return; }
            if (update_version_ != ver) update_dismissed_ = false;
            update_version_ = ver;
            update_url_ = url;
            update_sha_ = sha;
            update_notes_ = TruncateUtf8(msg.value("notes", std::string{}), 300);
            // Obrigatória e o download falhou (internet caiu no meio): tenta de novo sozinho, sem esperar um clique.
            // Falha ao INSTALAR não entra aqui: repetir abriria o pedido de administrador do Windows sem parar.
            const bool retry = update_required_ && update_state_.load() == 3 && update_retry_at_ms_ != 0 &&
                               static_cast<int32_t>(NowSteadyMs() - update_retry_at_ms_) >= 0;
            start = update_state_.load() == 0 || retry;
            BumpStateVersion();
        }
        // Atualiza sozinho assim que o servidor avisa: baixa, confere e reabre na versão nova
        if (start) StartAppUpdate();
        return;
    }

    if (type == "error") {
        std::lock_guard<std::mutex> lk(state_mtx_);
        std::string emsg = msg.value("message", std::string{"Erro do servidor"});
        status_message_ = emsg;
        pending_notifications_.push_back(emsg);
        BumpStateVersion();
        return;
    }
}

void ClientCore::UdpRecvLoop() {
    // Toda voz que chega passa por aqui: em ABOVE_NORMAL um jogo em prioridade Alta segurava esta thread por
    // centenas de ms e a voz dos outros sumia e voltava em rajada, mesmo com a saída de som em dia
    const RealtimeThreadScope realtime(RealtimeThreadScope::Use::Network);
    constexpr int kRecvBatch = 16;
    constexpr size_t kSlotBytes = kMaxUdpDatagramBytes + 64;
    std::vector<uint8_t> buf(kSlotBytes * kRecvBatch);
    UdpSocket::BatchRecvSlot slots[kRecvBatch];
    for (int i = 0; i < kRecvBatch; ++i) {
        slots[i].data = buf.data() + static_cast<size_t>(i) * kSlotBytes;
        slots[i].cap = kSlotBytes;
    }
    VideoReassembler reassembler;
    uint32_t active_watch_id = 0;
    uint32_t active_watch_gen = watch_gen_.load();

    uint64_t rx_bytes_window = 0;
    uint32_t rx_window_start_ms = NowSteadyMs();

    // Acompanhamento real de jitter (EWMA) + % de perda de pacotes numa janela móvel de 20 pings
    struct PingSlot {
        uint32_t seq = 0;
        uint32_t sent_ms = 0;
        bool acked = false;
    };
    std::deque<PingSlot> ping_window;
    uint32_t ping_seq = 0;
    uint32_t prev_rtt_ms = 0;
    bool has_prev_rtt = false;
    float jitter_ewma = 0.0f;

    auto process_datagram = [&](const uint8_t* data, size_t n, const Endpoint& from) {
        if (!data || n == 0) return;
        if (IsStunBindingResponse(data, n)) return;

        // Pacotes do SFU chegam dentro do envelope AES-GCM; o que vier em texto puro com tipo de SFU é descartado
        uint8_t dec_buf[kMaxUdpDatagramBytes + 64];
        bool from_secure = false;
        if (UdpCipher::IsEnvelope(data, n)) {
            std::shared_ptr<UdpCipher> c;
            {
                std::lock_guard<std::mutex> clk(udp_cipher_mtx_);
                c = udp_cipher_;
            }
            if (!c) return;
            const size_t pn = c->Open(kUdpDirServerToClient, data, n, dec_buf, sizeof(dec_buf));
            if (pn == 0) return;
            data = dec_buf;
            n = pn;
            from_secure = true;
        }

        const auto ptype = static_cast<UdpPacketType>(data[0]);
        if (ptype == UdpPacketType::RudpPacket) {
            std::shared_ptr<RudpPeer> bridge;
            {
                std::lock_guard<std::mutex> rlk(rudp_mtx_);
                bridge = rudp_client_;
            }
            if (bridge) {
                bridge->OnUdpPacket(data, n, from);
            }
            return;
        }
        if (ptype == UdpPacketType::NatPunch) {
            UdpNatPunchPacket p{};
            if (DeserializeUdpNatPunch(data, n, p)) {
                p.type = UdpPacketType::NatPunchAck;
                p.role = 1;
                uint8_t wire[kUdpNatPunchPacketSize]{};
                SerializeUdpNatPunch(p, wire);
                SendUdpSafe(wire, sizeof(wire), from);
            }
            return;
        }
        if (ptype == UdpPacketType::NatPunchAck) return;
        if (!from_secure) return;

        if (ptype == UdpPacketType::Pong) {
            UdpControlPacket ctrl;
            if (DeserializeUdpControl(data, n, ctrl)) {
                uint64_t now_us = NowSteadyUs();
                if (now_us >= ctrl.timestamp_us) {
                    uint32_t ms = static_cast<uint32_t>((now_us - ctrl.timestamp_us) / 1000ULL);
                    rtt_ms_.store(ms);
                    if (has_prev_rtt) {
                        uint32_t diff = (ms >= prev_rtt_ms) ? (ms - prev_rtt_ms) : (prev_rtt_ms - ms);
                        jitter_ewma = jitter_ewma * 0.75f + static_cast<float>(diff) * 0.25f;
                        jitter_ms_.store(static_cast<uint32_t>(jitter_ewma + 0.5f));
                    } else {
                        has_prev_rtt = true;
                    }
                    prev_rtt_ms = ms;
                }
                if (ctrl.target_id != 0) {
                    for (auto& slot : ping_window) {
                        if (slot.seq == ctrl.target_id) {
                            slot.acked = true;
                            break;
                        }
                    }
                }
            }
            return;
        }

        if (ptype == UdpPacketType::VideoPli) {
            UdpControlPacket pli_pkt{};
            if (DeserializeUdpControl(data, n, pli_pkt) && (pli_pkt.flags & kPliFlagCamera)) {
                HandleCameraPli();
                return;
            }
            OnStreamKeyframeRequested();
            return;
        }

        if (ptype == UdpPacketType::VoiceAudio) {
            UdpAudioPacketHeader hdr;
            if (DeserializeUdpAudioHeader(data, n, hdr)) {
                if (voice_rx_tap_) voice_rx_tap_(hdr.sender_id, hdr.seq, data + kUdpAudioHeaderSize, hdr.payload_len);
                audio_.PushRemoteVoicePacket(hdr.sender_id, hdr.seq,
                                             data + kUdpAudioHeaderSize, hdr.payload_len,
                                             (hdr.flags & kAudioFlagStereo) != 0);
            }
            return;
        }

        if (ptype == UdpPacketType::StreamAudio) {
            UdpAudioPacketHeader hdr;
            if (DeserializeUdpAudioHeader(data, n, hdr)) {
                const uint32_t watch_id = watching_streamer_id_.load(std::memory_order_relaxed); // sem trava a cada pacote
                if (watch_id == hdr.sender_id) {
                    audio_.PushRemoteStreamAudioPacket(hdr.seq, data + kUdpAudioHeaderSize, hdr.payload_len);
                }
            }
            return;
        }

        if (ptype == UdpPacketType::VideoFragment) {
            UdpVideoFragmentHeader hdr;
            if (!DeserializeUdpVideoFragmentHeader(data, n, hdr)) return;
            if (hdr.kind == kVideoKindCamera) {
                HandleCameraFragment(hdr, data + kUdpVideoFragmentHeaderSize, n - kUdpVideoFragmentHeaderSize);
                return;
            }

            const uint32_t watch_id = watching_streamer_id_.load(std::memory_order_relaxed); // sem trava a cada fragmento
            if (watch_id == 0) {
                if (active_watch_id != 0) {
                    reassembler.Reset();
                    active_watch_id = 0;
                }
                return;
            }
            if (watch_id != hdr.sender_id) return;

            const uint32_t cur_watch_gen = watch_gen_.load();
            if (active_watch_id != watch_id || active_watch_gen != cur_watch_gen) {
                reassembler.Reset();
                active_watch_id = watch_id;
                active_watch_gen = cur_watch_gen;
            }

            rx_bytes_window += static_cast<uint64_t>(n);
            const uint32_t now_ms = NowSteadyMs();
            last_video_rx_ms_.store(now_ms, std::memory_order_relaxed);
            if (now_ms - rx_window_start_ms >= 500) {
                float mbps = static_cast<float>(rx_bytes_window * 8.0) /
                             static_cast<float>((now_ms - rx_window_start_ms) * 1000.0);
                std::lock_guard<std::mutex> lk(telem_mtx_);
                telem_.rx_bitrate_mbps = mbps;
                telem_.dropped_frames = reassembler.DroppedFrames();
                rx_bytes_window = 0;
                rx_window_start_ms = now_ms;
            }

            AssembledVideoFrame frame;
            bool need_pli = false;
            reassembler.SetNetworkProfile(relay_mode_.load(std::memory_order_relaxed),
                                          rtt_ms_.load(std::memory_order_relaxed));
            if (reassembler.PushFragment(hdr, data + kUdpVideoFragmentHeaderSize,
                                         n - kUdpVideoFragmentHeaderSize,
                                         now_ms, frame, need_pli)) {
                EnqueueVideoForDecode(std::move(frame));
            }
            // Pelo mesmo limite de 600 ms do decodificador: uma perda só gerava dois pedidos, um de cada lado
            if (need_pli && stream_video_visible_.load(std::memory_order_relaxed)) RequestStreamKeyframeThrottled();
        }
    };

    uint32_t last_udp_ping_ms = NowSteadyMs();
    uint32_t last_watch_recovery_ms = 0;
    LinkWatchdog watchdog;

    auto pump_keepalives = [&]() {
        const uint32_t now_ms = NowSteadyMs();
        watchdog.Tick(now_ms);
        const bool need_udp = (now_ms - last_udp_ping_ms) >= 1000u;
        if (!need_udp) return;

        bool connected = false;
        uint32_t pid = 0, tok = 0, watch_id = 0;
        Endpoint ep;
        {
            // A voz de todo mundo passa por esta thread: ela não espera a interface soltar o estado, tenta de novo na
            // próxima volta
            std::unique_lock<std::mutex> lk(state_mtx_, std::try_to_lock);
            if (!lk.owns_lock()) return;
            connected = (conn_state_ == ConnectionState::Connected);
            pid = self_peer_id_;
            tok = udp_token_;
            ep = server_udp_ep_;
            watch_id = watching_streamer_id_;
        }
        if (!connected) return;
        // Depois de reconectar ou trocar de transmissão o servidor começa mandando o vídeo: acerta se está escondida
        if (watch_id != 0) SyncStreamVideoPause();

        // Watchdog de espectador com vários peers: se está assistindo um stream e nenhum pacote nem quadro decodificado chegou em >1.3s,
        // renova o endpoint UDP de NAT (Hello) e pede um keyframe IDR novo, para NENHUM espectador ficar preso numa tela preta!
        // Vídeo parado no servidor de propósito (transmissão escondida): não é travamento
        if (watch_id != 0 && !local_preview_enabled_.load(std::memory_order_relaxed) &&
            !stream_video_paused_sent_.load(std::memory_order_relaxed) &&
            (last_watch_recovery_ms == 0 || (now_ms - last_watch_recovery_ms) >= 1300u)) {
            const uint32_t start_ms = watching_started_ms_.load(std::memory_order_relaxed);
            const uint32_t rx_ms = last_video_rx_ms_.load(std::memory_order_relaxed);
            const uint32_t dec_ms = last_video_decoded_ms_.load(std::memory_order_relaxed);
            const uint32_t ref_rx = (rx_ms != 0) ? rx_ms : start_ms;
            const uint32_t ref_dec = (dec_ms != 0) ? dec_ms : start_ms;
            const bool stalled_rx = (ref_rx != 0 && (now_ms - ref_rx) >= 1100u);
            // Janela escondida não decodifica de propósito: isso não é travamento
            const bool on_screen = stream_video_visible_.load(std::memory_order_relaxed);
            const bool stalled_dec = on_screen && (ref_dec != 0 && (now_ms - ref_dec) >= 1500u);
            if (stalled_rx || stalled_dec) {
                last_watch_recovery_ms = now_ms;
                if (stalled_rx && ep.valid && pid != 0) {
                    UdpControlPacket hello{};
                    hello.type = UdpPacketType::Hello;
                    hello.peer_id = pid;
                    hello.udp_token = tok;
                    hello.timestamp_us = NowSteadyUs();
                    uint8_t out[kUdpControlPacketSize];
                    SerializeUdpControl(hello, out);
                    SendUdpSafe(out, sizeof(out), ep);
                }
                if (on_screen) RequestStreamKeyframeThrottled(); // ninguém vendo: um quadro-chave só gastaria rede
            }
        }

        // Detecção real de link morto alinhada à janela de 25s de reconexão automática in-place do WebSocket do Relay:
        // Direct/P2P = 26s, Cloud Relay TLS 443 = 36s, para a recuperação do WS sem emendas NUNCA derrubar o TCP no meio da call!
        const bool in_relay = relay_mode_.load(std::memory_order_relaxed);
        const uint32_t dead_link_ms = in_relay ? 36000u : 26000u;
        const uint32_t last_rx = last_tcp_rx_ms_.load();
        if (watchdog.Dead(now_ms, last_rx, dead_link_ms)) {
            AppendAppLog("[Client] Dead-link TCP detectado (>" + std::to_string(dead_link_ms / 1000u) +
                         "s sem keepalive_ack) — reiniciando túnel automaticamente.");
            tcp_.Close();
            return;
        }

        if (ep.valid) {
            last_udp_ping_ms = now_ms;
            // Recalcula a % de perda de pacotes móvel a partir das sondagens de ping concluídas (com mais de 1.2s)
            uint32_t completed = 0, lost = 0;
            for (const auto& slot : ping_window) {
                if (slot.acked || (now_ms - slot.sent_ms) >= 1200u) {
                    ++completed;
                    if (!slot.acked) ++lost;
                }
            }
            if (completed >= 3) {
                packet_loss_pct_.store(static_cast<uint8_t>(std::min<uint32_t>(100u, (lost * 100u) / completed)));
            }
            audio_.SetNetworkHint(jitter_ms_.load(std::memory_order_relaxed),
                                  packet_loss_pct_.load(std::memory_order_relaxed),
                                  in_relay);

            uint32_t seq_num = ++ping_seq;
            if (seq_num == 0) seq_num = ++ping_seq;
            ping_window.push_back(PingSlot{seq_num, now_ms, false});
            while (ping_window.size() > 20) ping_window.pop_front();

            UdpControlPacket ping{};
            ping.type = UdpPacketType::Ping;
            ping.peer_id = pid;
            ping.udp_token = tok;
            ping.target_id = seq_num;
            ping.timestamp_us = NowSteadyUs();
            uint8_t out[kUdpControlPacketSize];
            SerializeUdpControl(ping, out);
            SendUdpSafe(out, sizeof(out), ep);
        }
    };

    // Espera até o próximo ping (no máximo 1 s) em vez de acordar a cada 15/25 ms fora de call.
    // Se o ping está atrasado (ainda sem welcome), revisa a cada 50 ms.
    auto next_wait_ms = [&]() -> int {
        const uint32_t el = NowSteadyMs() - last_udp_ping_ms;
        if (el >= 1000u) return 50;
        return static_cast<int>(std::clamp<uint32_t>(1000u - el, 1u, 1000u));
    };

    uint32_t recv_errors = 0;
    while (net_running_.load()) {
        pump_keepalives();

        if (relay_mode_.load()) {
            std::deque<std::pair<Endpoint, std::vector<uint8_t>>> batch;
            {
                std::unique_lock<std::mutex> lk(relay_rx_mtx_);
                if (relay_rx_queue_.empty()) {
                    relay_rx_cv_.wait_for(lk, std::chrono::milliseconds(next_wait_ms()), [&] {
                        return !net_running_.load() || !relay_rx_queue_.empty();
                    });
                }
                batch.swap(relay_rx_queue_);
            }
            for (const auto& [ep, pkt] : batch) {
                if (!pkt.empty()) process_datagram(pkt.data(), pkt.size(), ep);
            }
            continue;
        }

        const int got = udp_.RecvBatch(slots, kRecvBatch, next_wait_ms());
        // Erro que persiste (placa de rede sumiu, socket inválido) volta na hora: sem a pausa o laço gastaria um
        // núcleo inteiro. Um erro solto (pacote vazio ou grande demais) não atrasa a voz
        recv_errors = got < 0 ? recv_errors + 1 : 0;
        if (recv_errors >= 64) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        for (int i = 0; i < got; ++i) process_datagram(slots[i].data, slots[i].len, slots[i].from);
    }
}

void ClientCore::OnStreamKeyframeRequested() {
    if (!kf_request_merger_.OnRequest(NowSteadyMs())) return;
    force_keyframe_.store(true);
    pli_rx_count_.fetch_add(1, std::memory_order_relaxed);
}

void ClientCore::RequestStreamKeyframeThrottled() {
    const uint32_t now = NowSteadyMs();
    const uint32_t last = last_decode_pli_ms_.load(std::memory_order_relaxed);
    if (last != 0 && (now - last) < 600u) return;
    last_decode_pli_ms_.store(now == 0 ? 1u : now, std::memory_order_relaxed);
    const uint32_t sid = watching_streamer_id_.load(std::memory_order_relaxed);
    if (sid != 0) SendVideoPli(sid);
}

void ClientCore::EnqueueVideoForDecode(AssembledVideoFrame&& frame) {
    if (!stream_video_visible_.load(std::memory_order_relaxed)) {
        // Ninguém vê (janela na bandeja, chat aberto): não gasta decodificador. Conta como "em dia" para o
        // vigia de transmissão travada não ficar pedindo quadro-chave a quem transmite
        last_video_decoded_ms_.store(NowSteadyMs(), std::memory_order_relaxed);
        return;
    }
    bool need_kf = false;
    {
        std::lock_guard<std::mutex> lk(decode_q_mtx_);
        // Teto apertado de 3 quadros mantém a latência do espectador mínima; keyframes IDR novos descartam na hora os quadros velhos
        const uint32_t now_ms = NowSteadyMs();
        bool drop = false;
        if (frame.keyframe) {
            decode_queue_.clear();
            decode_wait_keyframe_ = false;
            decode_backlog_.OnKeyframe();
        } else if (decode_wait_keyframe_) {
            drop = true; // quadro P sem a referência: decodificar daria imagem quebrada
        } else if (decode_backlog_.Full(decode_queue_.size())) {
            // Decodificação atrasou: jogar fora um quadro P quebra os seguintes. Como na câmera:
            // limpa a fila e espera o próximo quadro-chave
            decode_queue_.clear();
            decode_wait_keyframe_ = true;
            drop = true;
            // PC que não dá conta: cada quadro-chave pedido é mais um quadro grande para atrasar, e 3 pedidos em
            // 3,5 s fazem quem transmite baixar a qualidade para todos. Repetiu, espaça.
            decode_kf_pacer_.OnOverflow(now_ms);
        }
        if (drop) {
            need_kf = decode_kf_pacer_.ShouldRequest(now_ms);
        } else {
            decode_queue_.push_back(std::move(frame));
            decode_q_cv_.notify_one();
        }
    }
    if (need_kf) RequestStreamKeyframeThrottled();
}

void ClientCore::StreamCaptureLoop(StreamSettings settings) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // Abre captura e encoder na frente da fila (~0,3 s de CPU, uma vez só): na prioridade baixa, com todos os núcleos
    // ocupados, isso levava mais de 20 s e quem assistia ficava com a tela vazia. Depois de aberta, a prioridade é menor
    // que a dos jogos (ex.: CS2) para o compartilhamento de tela NUNCA roubar quadros de CPU do jogo ativo!
    VideoThreadPriority priority;
    // Timer de 1 ms do Windows só enquanto codifica (ele deixa o sistema inteiro acordando mais vezes)
    bool timer_1ms = false;
    auto period_on = [&]() { if (!timer_1ms) { timeBeginPeriod(1); timer_1ms = true; } };
    auto period_off = [&]() { if (timer_1ms) { timeEndPeriod(1); timer_1ms = false; } };

    // Timer esperável de alta resolução do Windows elimina 100% do gasto de CPU com spin-wait num núcleo durante o pacing!
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    HANDLE pace_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!pace_timer) {
        pace_timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
    auto sleep_precise_us = [&](int64_t us) {
        if (us <= 0) return;
        if (pace_timer) {
            LARGE_INTEGER due{};
            due.QuadPart = -(us * 10LL); // intervalos relativos de 100ns
            if (SetWaitableTimer(pace_timer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(pace_timer, static_cast<DWORD>(us / 1000 + 25));
                return;
            }
        }
        if (us >= 1000) std::this_thread::sleep_for(std::chrono::microseconds(us));
    };

    ScreenCapture capture;
    GpuVideoProcessor vproc;
    MfVideoEncoder encoder;

    auto report_err = [&](const std::string& e) {
        {
            std::lock_guard<std::mutex> lk(telem_mtx_);
            telem_.stream_error = e;
            telem_.streaming_out = false;
            if (telem_.is_local_preview) {
                telem_.active = false;
                telem_.is_local_preview = false;
            }
        }
        streaming_active_.store(false);
        local_preview_enabled_.store(false);
        remote_stream_viewers_.store(0, std::memory_order_relaxed);
        remote_stream_video_viewers_.store(0, std::memory_order_relaxed);
        audio_.StopLoopbackCapture();
        if (net_running_.load()) {
            SendControl({{"type", "stop_stream"}});
        }
    };

    if (!capture.Init(settings.monitor_index)) {
        report_err("Captura DXGI falhou: " + capture.LastError());
        if (pace_timer) CloseHandle(pace_timer);
        CoUninitialize();
        return;
    }

    uint32_t vproc_in_w = capture.Width();
    uint32_t vproc_in_h = capture.Height();
    uint32_t out_w = 0, out_h = 0;
    ResolvePresetDimensions(settings.preset, vproc_in_w, vproc_in_h, out_w, out_h);

    if (!vproc.Init(capture.Device(), capture.Context(), vproc_in_w, vproc_in_h, out_w, out_h)) {
        report_err("VideoProcessor GPU falhou: " + vproc.LastError());
        if (pace_timer) CloseHandle(pace_timer);
        CoUninitialize();
        return;
    }

    uint32_t user_max_fps = std::clamp(settings.fps, 15u, 120u);
    uint32_t user_max_kbps = std::clamp(settings.bitrate_kbps, 1000u, 80000u);
    const bool init_relay = relay_mode_.load(std::memory_order_relaxed);
    uint32_t effective_max_kbps = init_relay ? std::min(user_max_kbps, 3800u) : user_max_kbps;
    uint32_t effective_max_fps = init_relay ? std::min(user_max_fps, 60u) : user_max_fps;
    uint32_t cur_bitrate_kbps = effective_max_kbps;
    uint32_t applied_bitrate_kbps = cur_bitrate_kbps;
    uint32_t cur_target_fps = effective_max_fps;

    fallback_h264_requested_.store(false, std::memory_order_relaxed);
    pli_rx_count_.store(0u, std::memory_order_relaxed);

    if (!encoder.Init(settings.codec, out_w, out_h, effective_max_fps, cur_bitrate_kbps, capture.Device())) {
        report_err("Encoder MF falhou: " + encoder.EncoderName() + " " + encoder.LastError());
        if (pace_timer) CloseHandle(pace_timer);
        CoUninitialize();
        return;
    }
    VideoCodec active_codec = encoder.ActiveCodec();

    {
        std::lock_guard<std::mutex> lk(telem_mtx_);
        telem_.streaming_out = true;
        telem_.encoder_name = encoder.EncoderName();
        telem_.codec_label = VideoCodecLabel(active_codec);
        telem_.stream_error.clear();
        if (settings.local_preview) {
            telem_.active = true;
            telem_.is_local_preview = true;
        }
    }

    uint32_t frame_id = 1;
    uint64_t last_pts_100ns = 0;
    std::vector<EncodedVideoFrame> encoded_frames;
    std::vector<std::vector<uint8_t>> udp_packets;
    std::vector<uint8_t> cpu_nv12;

    uint32_t stat_frames = 0;
    uint64_t stat_bytes = 0;
    auto stat_t0 = std::chrono::steady_clock::now();
    const auto stream_start_tp = stat_t0;
    uint32_t last_encoded_ms = 0;
    uint32_t last_keyframe_ms = NowSteadyMs();
    uint32_t pli_window_start_ms = last_keyframe_ms;
    uint32_t pli_window_base = 0;
    int clean_net_ticks = 0;
    bool sent_followup_kf = false;
    auto followup_base_tp = stream_start_tp; // o reforço sai 450 ms depois do começo ou da última troca de qualidade
    auto next_tick = stat_t0;
    int open_monitor = settings.monitor_index;
    constexpr int kMonitorFechado = -1000; // força reabrir a captura no próximo reopen
    uint32_t lost_since_ms = 0, last_reopen_try_ms = 0;
    bool viewer_needs_h264 = false;

    // Reabre captura, escala e encoder com outras opções. A numeração dos quadros continua, então quem assiste
    // só vê a imagem mudar de tamanho no próximo quadro-chave
    auto reopen = [&](const StreamSettings& s) {
        encoder.Shutdown();
        vproc.Shutdown();
        if (s.monitor_index != open_monitor) {
            capture.Shutdown();
            open_monitor = -1;
            if (!capture.Init(s.monitor_index)) return false;
            open_monitor = s.monitor_index;
        }
        vproc_in_w = capture.Width();
        vproc_in_h = capture.Height();
        ResolvePresetDimensions(s.preset, vproc_in_w, vproc_in_h, out_w, out_h);
        if (!vproc.Init(capture.Device(), capture.Context(), vproc_in_w, vproc_in_h, out_w, out_h)) return false;
        user_max_fps = std::clamp(s.fps, 15u, 120u);
        user_max_kbps = std::clamp(s.bitrate_kbps, 1000u, 80000u);
        const bool relay = relay_mode_.load(std::memory_order_relaxed);
        effective_max_kbps = relay ? std::min(user_max_kbps, 3800u) : user_max_kbps;
        effective_max_fps = relay ? std::min(user_max_fps, 60u) : user_max_fps;
        cur_bitrate_kbps = applied_bitrate_kbps = effective_max_kbps;
        cur_target_fps = effective_max_fps;
        if (!encoder.Init(viewer_needs_h264 ? VideoCodec::H264 : s.codec, out_w, out_h, effective_max_fps,
                          cur_bitrate_kbps, capture.Device())) return false;
        active_codec = encoder.ActiveCodec();
        force_keyframe_.store(true);
        sent_followup_kf = false;
        followup_base_tp = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(telem_mtx_);
        telem_.encoder_name = encoder.EncoderName();
        telem_.codec_label = VideoCodecLabel(active_codec);
        return true;
    };

    // PC sem folga: baixa fps e depois resolução sozinho, e volta quando sobra (nada de fila acumulando)
    VideoLoadGuard load_guard;
    uint32_t applied_scale_pct = 100;
    bool boost_logged = false;
    auto reopen_at = [&](uint32_t w, uint32_t h) -> bool {
        priority.Idle(); // reabrir acontece justo com o PC afogado: também na frente da fila
        encoder.Shutdown();
        if (!vproc.Init(capture.Device(), capture.Context(), vproc_in_w, vproc_in_h, w, h) ||
            !encoder.Init(active_codec, w, h, effective_max_fps, cur_bitrate_kbps, capture.Device())) {
            return false;
        }
        out_w = w;
        out_h = h;
        active_codec = encoder.ActiveCodec();
        applied_bitrate_kbps = cur_bitrate_kbps;
        force_keyframe_.store(true);
        return true;
    };

    while (streaming_active_.load()) {
        if (stream_change_pending_.exchange(false)) {
            StreamSettings next;
            {
                std::lock_guard<std::mutex> lk(stream_wake_mtx_);
                next = stream_change_;
            }
            if (reopen(next)) {
                settings = next;
                EditConfig([next](ClientConfig& c) { c.stream = next; });
                SendControl({{"type", "start_stream"}, {"stream_info", next}}); // já no ar: só atualiza o que os outros veem
            } else if (reopen(settings)) {
                std::lock_guard<std::mutex> lk(state_mtx_);
                pending_notifications_.push_back("Não consegui usar essa qualidade. A transmissão segue como estava.");
                BumpStateVersion();
            } else {
                report_err("Não consegui reabrir a captura: " + capture.LastError() + " " + encoder.LastError());
                break;
            }
            load_guard = VideoLoadGuard{}; // a medida de folga era da qualidade anterior
            applied_scale_pct = 100;
            next_tick = std::chrono::steady_clock::now();
        }

        const bool guard_changed = load_guard.Evaluate(NowSteadyMs());
        priority.Working(NowSteadyMs());
        if (load_guard.CpuStarved()) priority.Starved();
        if (load_guard.TakeProbe()) priority.Probe();
        if (priority.Boosted() && !boost_logged) {
            boost_logged = true;
            AppendAppLog("[Stream] CPU toda ocupada: captura da tela subiu de prioridade.");
        }
        if (guard_changed) {
            AppendAppLog("[Stream] Folga do PC mudou: degrau " + std::to_string(load_guard.level()) + " (" +
                         std::to_string(load_guard.FpsCap(effective_max_fps)) + " fps, " +
                         std::to_string(load_guard.ScalePct()) + "% da resolução).");
            if (load_guard.ScalePct() != applied_scale_pct) {
                const uint32_t pct = load_guard.ScalePct();
                uint32_t base_w = 0, base_h = 0;
                ResolvePresetDimensions(settings.preset, vproc_in_w, vproc_in_h, base_w, base_h);
                const uint32_t old_w = out_w, old_h = out_h;
                // Múltiplo de 16 na largura: o encoder não precisa de borda e a conversão fica alinhada
                const uint32_t w = std::max<uint32_t>(320u, (base_w * pct / 100u) & ~15u);
                const uint32_t h = std::max<uint32_t>(180u, (base_h * pct / 100u) & ~1u);
                if (reopen_at(pct == 100u ? base_w : w, pct == 100u ? base_h : h)) {
                    applied_scale_pct = pct;
                } else if (!reopen_at(old_w, old_h)) {
                    report_err("Encoder MF falhou: " + encoder.LastError());
                    break;
                }
            }
        }
        // Fallback automático de codec ao vivo: se QUALQUER espectador não decodifica HEVC, troca sem emendas para H.264!
        if (fallback_h264_requested_.exchange(false, std::memory_order_acq_rel) &&
            active_codec != VideoCodec::H264) {
            const VideoCodec prev_codec = active_codec;
            priority.Idle();
            viewer_needs_h264 = true;
            encoder.Shutdown();
            if (encoder.Init(VideoCodec::H264, out_w, out_h, cur_target_fps, cur_bitrate_kbps, capture.Device())) {
                active_codec = encoder.ActiveCodec();
                applied_bitrate_kbps = cur_bitrate_kbps;
                sent_followup_kf = false;
                force_keyframe_.store(true);
                AppendAppLog("[Stream] Fallback automático de HEVC para H.264 ativado por compatibilidade de espectador.");
                std::lock_guard<std::mutex> lk(telem_mtx_);
                telem_.encoder_name = encoder.EncoderName();
                telem_.codec_label = VideoCodecLabel(active_codec);
            } else {
                encoder.Init(prev_codec, out_w, out_h, cur_target_fps, cur_bitrate_kbps, capture.Device());
                active_codec = encoder.ActiveCodec();
                force_keyframe_.store(true);
            }
        }

        // Só codifica e manda vídeo se alguém está vendo a imagem; quem escondeu a transmissão recebe só o som
        const bool has_viewers = (remote_stream_video_viewers_.load(std::memory_order_relaxed) > 0);
        const bool want_preview = local_preview_enabled_.load(std::memory_order_relaxed) &&
                                  window_visible_.load(std::memory_order_relaxed) &&
                                  stream_video_visible_.load(std::memory_order_relaxed);

        // Modo ocioso com zero espectadores + janela escondida/minimizada/em jogo:
        // ZERO acquire no DXGI, ZERO conversão NV12 na GPU, ZERO encode NVENC e ZERO upload!
        if (!has_viewers && !want_preview) {
            // Sem ninguém assistindo: dorme até alguém chegar (antes acordava ~28x/s)
            period_off();
            priority.Idle();
            load_guard.Pause();
            {
                std::unique_lock<std::mutex> wlk(stream_wake_mtx_);
                stream_wake_cv_.wait_for(wlk, std::chrono::milliseconds(1000), [&] {
                    return !streaming_active_.load() || stream_change_pending_.load() ||
                           remote_stream_video_viewers_.load(std::memory_order_relaxed) > 0 ||
                           (local_preview_enabled_.load(std::memory_order_relaxed) &&
                            window_visible_.load(std::memory_order_relaxed) &&
                            stream_video_visible_.load(std::memory_order_relaxed));
                });
            }
            next_tick = std::chrono::steady_clock::now();
            auto stat_now = next_tick;
            if (std::chrono::duration<double>(stat_now - stat_t0).count() >= 0.5) {
                std::lock_guard<std::mutex> lk(telem_mtx_);
                telem_.encode_fps = 0.0f;
                telem_.tx_bitrate_mbps = 0.0f;
                stat_frames = 0;
                stat_bytes = 0;
                stat_t0 = stat_now;
            }
            continue;
        }

        period_on();
        // Modo só com prévia local (0 espectadores remotos) limita suavemente a 30 FPS, para deixar a GPU de jogo bem leve
        const uint32_t wanted_fps = has_viewers ? cur_target_fps : std::min<uint32_t>(cur_target_fps, 30u);
        const uint32_t active_fps = load_guard.FpsCap(wanted_fps);
        const uint64_t eff_interval_us = 1000000ULL / std::max<uint32_t>(15u, active_fps);
        const uint64_t duration_100ns = 10000000ULL / std::max<uint32_t>(15u, active_fps);

        auto now = std::chrono::steady_clock::now();
        const auto ready_at = std::max(now, next_tick); // atraso do próprio trabalho não conta como falta de CPU
        if (now < next_tick) {
            int64_t wait_us = std::chrono::duration_cast<std::chrono::microseconds>(next_tick - now).count();
            sleep_precise_us(wait_us);
            now = std::chrono::steady_clock::now();
        }
        const float late_ms = std::chrono::duration<float, std::milli>(now - ready_at).count();
        next_tick += std::chrono::microseconds(eff_interval_us);
        if (next_tick < now - std::chrono::milliseconds(50)) {
            next_tick = now + std::chrono::microseconds(eff_interval_us);
        }

        ID3D11Texture2D* bgra = nullptr;
        bool new_frame = false;
        if (!capture.AcquireFrame(&bgra, 4, new_frame) || !bgra) {
            // Placa de vídeo reiniciada (driver atualizado, travou e voltou) ou monitor desligado: a captura não volta
            // sozinha. Antes a transmissão congelava sem aviso; agora reabre tudo (no monitor pedido ou no principal),
            // tentando 1x por segundo, e só desiste depois de 20 s
            if (capture.NeedsReopen()) {
                const uint32_t t = NowSteadyMs();
                if (lost_since_ms == 0) {
                    lost_since_ms = t;
                    AppendAppLog("[Stream] A placa de vídeo ou o monitor mudou: reabrindo a captura.");
                }
                if (last_reopen_try_ms == 0 || t - last_reopen_try_ms >= 1000u) {
                    last_reopen_try_ms = t;
                    open_monitor = kMonitorFechado;
                    if (reopen(settings)) {
                        AppendAppLog("[Stream] Captura reaberta em " + std::to_string(t - lost_since_ms) + " ms.");
                        lost_since_ms = last_reopen_try_ms = 0;
                        load_guard = VideoLoadGuard{};
                        applied_scale_pct = 100;
                        next_tick = std::chrono::steady_clock::now();
                    } else if (t - lost_since_ms >= 20000u) {
                        report_err("A placa de vídeo ou o monitor mudou e não consegui reabrir a captura: " + capture.LastError());
                        break;
                    }
                }
            }
            continue;
        }

        const uint32_t now_ms = NowSteadyMs();
        if (!sent_followup_kf && has_viewers &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - followup_base_tp).count() >= 450) {
            sent_followup_kf = true;
            force_keyframe_.store(true);
        }
        if (has_viewers && (now_ms - last_keyframe_ms) >= 5500u && new_frame) {
            force_keyframe_.store(true);
        }
        const bool force_kf = force_keyframe_.load() || (frame_id == 1);

        // Pula tela estática / desktop sem mudança:
        // Quando o DXGI não informa nenhuma área alterada no desktop, pula totalmente a escala NV12, o encode NVENC e o upload pela rede
        // (mandando só um refresh leve de keepalive a cada 280ms quando há espectadores assistindo)!
        const bool periodic_refresh = has_viewers && (last_encoded_ms == 0 || (now_ms - last_encoded_ms) >= 280u);
        if (!new_frame && !force_kf && !periodic_refresh) {
            auto stat_now = std::chrono::steady_clock::now();
            double dt_s = std::chrono::duration<double>(stat_now - stat_t0).count();
            if (dt_s >= 0.5) {
                std::lock_guard<std::mutex> lk(telem_mtx_);
                telem_.encode_fps = static_cast<float>(stat_frames / dt_s);
                telem_.tx_bitrate_mbps = static_cast<float>((stat_bytes * 8.0) / (dt_s * 1e6));
                stat_frames = 0;
                stat_bytes = 0;
                stat_t0 = stat_now;
            }
            continue;
        }

        {
            D3D11_TEXTURE2D_DESC bd{};
            bgra->GetDesc(&bd);
            if (bd.Width > 0 && bd.Height > 0 && (bd.Width != vproc_in_w || bd.Height != vproc_in_h)) {
                if (vproc.Init(capture.Device(), capture.Context(), bd.Width, bd.Height, out_w, out_h)) {
                    vproc_in_w = bd.Width;
                    vproc_in_h = bd.Height;
                }
            }
        }

        const auto work_t0 = std::chrono::steady_clock::now();
        ID3D11Texture2D* nv12_tex = vproc.ProcessBgraToNv12(bgra);
        if (!nv12_tex) continue;

        uint64_t pts_100ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - stream_start_tp).count() / 100LL);
        if (pts_100ns <= last_pts_100ns) pts_100ns = last_pts_100ns + 10000ULL;

        encoded_frames.clear();
        bool enc_ok = false;

        if (encoder.UsesD3D11Input()) {
            enc_ok = encoder.EncodeD3D11Texture(nv12_tex, pts_100ns, duration_100ns, force_kf, encoded_frames);
        } else {
            uint32_t stride = 0;
            if (vproc.ReadbackNv12ToCpu(nv12_tex, cpu_nv12, stride)) {
                enc_ok = encoder.EncodeCpuNv12(cpu_nv12.data(), stride, pts_100ns, duration_100ns, force_kf, encoded_frames);
            }
        }
        load_guard.OnFrame(std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - work_t0).count(),
                           late_ms, !enc_ok, static_cast<float>(eff_interval_us) / 1000.0f);
        // Mesmo recusando este quadro, o encoder pode ter devolvido os anteriores: sem eles a imagem de quem assiste
        // quebraria até o próximo quadro-chave
        if (!enc_ok && encoded_frames.empty()) continue;
        if (enc_ok) {
            if (force_kf) force_keyframe_.store(false);
            last_pts_100ns = pts_100ns;
            last_encoded_ms = now_ms;
        }

        uint32_t pid = 0, tok = 0;
        Endpoint ep;
        if (has_viewers) {
            std::lock_guard<std::mutex> lk(state_mtx_);
            pid = self_peer_id_;
            tok = udp_token_;
            ep = server_udp_ep_;
        }

        const bool in_relay = relay_mode_.load(std::memory_order_relaxed);
        const uint32_t ts_ms = NowSteadyMs();
        for (auto& ef : encoded_frames) {
            if (ef.data.empty()) continue;
            if (ef.keyframe) last_keyframe_ms = ts_ms;
            stat_frames++;

            if (has_viewers && ep.valid && net_running_.load()) {
                stat_bytes += ef.data.size();
                if (VideoPacketizer::Packetize(pid, tok, frame_id, active_codec, ef.keyframe,
                                               static_cast<uint16_t>(out_w), static_cast<uint16_t>(out_h),
                                               ts_ms, ef.data.data(), ef.data.size(), udp_packets)) {
                    const size_t total_pkts = udp_packets.size();
                    // Pelo Cloud Relay, o TxLoop já cuida do pacing agrupado de 36ms -> manda direto para a fila!
                    // Pelo UDP Direct/P2P, espaça os keyframes com calma (rajadas de 4 pacotes em até 12ms) para roteadores Wi-Fi domésticos NUNCA perderem IDRs!
                    const size_t no_pace_limit = ef.keyframe ? 8u : 12u;
                    if (in_relay || total_pkts <= no_pace_limit) {
                        for (size_t i = 0; i < total_pkts; ++i) {
                            SendUdpSafe(udp_packets[i].data(), udp_packets[i].size(), ep);
                        }
                    } else {
                        const size_t burst_step = ef.keyframe ? 4u : 6u;
                        const uint64_t pace_budget_us = ef.keyframe
                            ? std::min<uint64_t>(std::max<uint64_t>(eff_interval_us * 55 / 100, 6000ULL), 12000ULL)
                            : std::min<uint64_t>(eff_interval_us * 35 / 100, 5000ULL);
                        const uint64_t num_steps = (total_pkts - 1) / burst_step;
                        const int64_t step_us = (num_steps > 0)
                            ? static_cast<int64_t>(std::min<uint64_t>(1000ULL, pace_budget_us / num_steps))
                            : 0;
                        for (size_t i = 0; i < total_pkts; ++i) {
                            SendUdpSafe(udp_packets[i].data(), udp_packets[i].size(), ep);
                            if (step_us >= 250 && ((i + 1) % burst_step) == 0 && (i + 1) < total_pkts) {
                                sleep_precise_us(step_us);
                            }
                        }
                    }
                }
            }

            if (want_preview) {
                AssembledVideoFrame preview_frame;
                preview_frame.frame_id = frame_id;
                preview_frame.codec = active_codec;
                preview_frame.keyframe = ef.keyframe;
                preview_frame.width = static_cast<uint16_t>(out_w);
                preview_frame.height = static_cast<uint16_t>(out_h);
                preview_frame.timestamp_ms = ts_ms;
                preview_frame.bitstream = std::move(ef.data);
                EnqueueVideoForDecode(std::move(preview_frame));
            }

            frame_id++;
        }

        // A cada 500ms: atualiza a telemetria + roda o controle de congestionamento AIMD adaptativo de bitrate e FPS
        auto stat_now = std::chrono::steady_clock::now();
        double dt_s = std::chrono::duration<double>(stat_now - stat_t0).count();
        if (dt_s >= 0.5) {
            {
                std::lock_guard<std::mutex> lk(telem_mtx_);
                telem_.encode_fps = static_cast<float>(stat_frames / dt_s);
                telem_.tx_bitrate_mbps = static_cast<float>((stat_bytes * 8.0) / (dt_s * 1e6));
            }
            stat_frames = 0;
            stat_bytes = 0;
            stat_t0 = stat_now;

            if (has_viewers) {
                effective_max_kbps = in_relay ? std::min(user_max_kbps, 3800u) : user_max_kbps;
                // O servidor repassa o vídeo uma vez por espectador e a VM grátis tem ~50 Mbps de rede no total:
                // divide um orçamento de 36 Mbps entre quem assiste (mínimo 2,5 Mbps, que ainda é 1080p decente)
                {
                    const uint32_t viewers = std::max<uint32_t>(1u, remote_stream_video_viewers_.load(std::memory_order_relaxed));
                    const uint32_t share_kbps = std::max<uint32_t>(2500u, kServerVideoBudgetKbps / viewers);
                    effective_max_kbps = std::min(effective_max_kbps, share_kbps);
                }
                effective_max_fps = in_relay ? std::min(user_max_fps, 60u) : user_max_fps;
                const uint32_t floor_kbps = std::max<uint32_t>(800u, std::min<uint32_t>(effective_max_kbps / 3u, 1800u));

                const uint8_t loss = packet_loss_pct_.load(std::memory_order_relaxed);
                const uint32_t rtt = rtt_ms_.load(std::memory_order_relaxed);
                const uint32_t jitter = jitter_ms_.load(std::memory_order_relaxed);

                // Proteção contra congestionamento por tempestade de PLI vinda dos espectadores: se algum espectador fica pedindo keyframes
                // (>=3 PLIs em 3.5s), reduz o bitrate suavemente para até espectadores com Wi-Fi mais fraco engatarem limpo!
                const uint32_t stat_now_ms = NowSteadyMs();
                const uint32_t cur_plis = pli_rx_count_.load(std::memory_order_relaxed);
                bool pli_storm = false;
                if ((stat_now_ms - pli_window_start_ms) >= 3500u) {
                    if ((cur_plis - pli_window_base) >= 3u) {
                        pli_storm = true;
                    }
                    pli_window_start_ms = stat_now_ms;
                    pli_window_base = cur_plis;
                }

                if (pli_storm || loss >= 10u || rtt >= 260u || jitter >= 65u) {
                    clean_net_ticks = 0;
                    cur_bitrate_kbps = std::max(floor_kbps, (cur_bitrate_kbps * 74u) / 100u);
                    if (!pli_storm) cur_target_fps = std::max<uint32_t>(20u, effective_max_fps / 2u);
                } else if (loss >= 4u || rtt >= 170u || jitter >= 40u) {
                    clean_net_ticks = 0;
                    cur_bitrate_kbps = std::max(floor_kbps, (cur_bitrate_kbps * 88u) / 100u);
                    cur_target_fps = std::min<uint32_t>(effective_max_fps, 30u);
                } else if (loss <= 1u && rtt < 140u && jitter < 30u) {
                    ++clean_net_ticks;
                    if (clean_net_ticks >= 3) {
                        const uint32_t step = std::max<uint32_t>(250u, effective_max_kbps / 14u);
                        cur_bitrate_kbps = std::min(effective_max_kbps, cur_bitrate_kbps + step);
                        cur_target_fps = effective_max_fps;
                    }
                }
                cur_bitrate_kbps = std::clamp(cur_bitrate_kbps, floor_kbps, effective_max_kbps);
                const uint32_t diff = (cur_bitrate_kbps >= applied_bitrate_kbps)
                    ? (cur_bitrate_kbps - applied_bitrate_kbps)
                    : (applied_bitrate_kbps - cur_bitrate_kbps);
                if (diff >= std::max<uint32_t>(200u, applied_bitrate_kbps / 20u)) {
                    if (encoder.SetBitrate(cur_bitrate_kbps)) {
                        applied_bitrate_kbps = cur_bitrate_kbps;
                    }
                }
            }
        }
    }

    encoder.Shutdown();
    vproc.Shutdown();
    capture.Shutdown();
    if (pace_timer) CloseHandle(pace_timer);
    period_off();
    CoUninitialize();
}

void ClientCore::VideoDecodeLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    VideoThreadPriority priority;

    MfVideoDecoder decoder;
    bool dec_ready = false;
    VideoCodec dec_codec = VideoCodec::H264;
    uint32_t dec_w = 0;
    uint32_t dec_h = 0;
    std::vector<DecodedNv12Frame> decoded;

    uint32_t fps_frames = 0;
    auto fps_t0 = std::chrono::steady_clock::now();
    uint32_t last_fallback_req_ms = 0;

    while (decode_running_.load()) {
        AssembledVideoFrame frame;
        {
            std::unique_lock<std::mutex> lk(decode_q_mtx_);
            if (!dec_ready) {
                priority.Idle();
                // Standby profundo sem nenhum despertar quando não há decoder de vídeo ativo!
                decode_q_cv_.wait(lk, [&] {
                    return !decode_running_.load() || !decode_queue_.empty();
                });
            } else {
                // Libera sozinho o dispositivo D3D11 do DXVA + as texturas de staging depois de 3s sem quadros de vídeo (~30-60 MB liberados!)
                bool got = decode_q_cv_.wait_for(lk, std::chrono::milliseconds(3000), [&] {
                    return !decode_running_.load() || !decode_queue_.empty();
                });
                if (!got && decode_running_.load() && decode_queue_.empty()) {
                    lk.unlock();
                    decoder.Shutdown();
                    dec_ready = false;
                    dec_w = dec_h = 0;
                    std::vector<DecodedNv12Frame>().swap(decoded);
                    {
                        std::lock_guard<std::mutex> flk(latest_frame_mtx_);
                        latest_frame_ = DecodedNv12Frame{};
                        has_new_frame_ = false;
                    }
                    continue;
                }
            }
            if (!decode_running_.load()) break;
            if (decode_queue_.empty()) continue;
            frame = std::move(decode_queue_.front());
            decode_queue_.pop_front();
            decode_backlog_.OnTaken(frame.keyframe, decode_queue_.size());
        }

        const uint32_t want_w = frame.width ? frame.width : 1920u;
        const uint32_t want_h = frame.height ? frame.height : 1080u;
        const bool dim_changed = frame.keyframe && frame.width > 0 && frame.height > 0 &&
                                 (frame.width != dec_w || frame.height != dec_h);
        if (!dec_ready || dec_codec != frame.codec || dim_changed) {
            decoder.Shutdown();
            dec_ready = decoder.Init(frame.codec, want_w, want_h);
            dec_codec = frame.codec;
            dec_w = want_w;
            dec_h = want_h;
            std::lock_guard<std::mutex> lk(telem_mtx_);
            telem_.codec_label = VideoCodecLabel(frame.codec);
            telem_.decoder_name = dec_ready ? decoder.DecoderName() : decoder.LastError();
            if (!dec_ready) {
                telem_.stream_error = (frame.codec == VideoCodec::HEVC)
                    ? "Compatibilizando vídeo para H.264..."
                    : ("Falha no decodificador: " + decoder.LastError());
            } else {
                telem_.stream_error.clear();
            }
        }

        if (!dec_ready) {
            if (frame.codec == VideoCodec::HEVC) {
                const uint32_t now_fb_ms = NowSteadyMs();
                if (last_fallback_req_ms == 0 || (now_fb_ms - last_fallback_req_ms) >= 1800u) {
                    uint32_t watch_id = 0;
                    {
                        std::lock_guard<std::mutex> slk(state_mtx_);
                        watch_id = watching_streamer_id_;
                    }
                    if (watch_id != 0) {
                        last_fallback_req_ms = now_fb_ms;
                        SendControl({
                            {"type", "stream_codec_fallback"},
                            {"streamer_id", watch_id},
                            {"codec", static_cast<int>(VideoCodec::H264)}
                        });
                    }
                }
            }
            continue;
        }

        decoder.SetSharedOutput(gpu_frame_sharing_.load(std::memory_order_relaxed));
        auto t0 = std::chrono::steady_clock::now();
        size_t n_dec = 0;
        // Pool reaproveitado: os planos Y/UV voltam da interface por troca (sem ~3 MB novos por quadro)
        const bool dec_ok = decoder.DecodeInto(frame.bitstream.data(), frame.bitstream.size(),
                                               static_cast<uint64_t>(frame.timestamp_ms) * 10000ULL, decoded, n_dec);
        auto t1 = std::chrono::steady_clock::now();
        float dec_ms = std::chrono::duration<float, std::milli>(t1 - t0).count();
        priority.Working(NowSteadyMs());

        if (!dec_ok) {
            // Placa de vídeo reiniciada: o decodificador (e o anel de texturas compartilhadas com a interface) é
            // aberto de novo no próximo quadro-chave. Sem isto, todo quadro falhava até mudar o codec ou o tamanho
            if (decoder.DeviceLost()) {
                AppendAppLog("[Video] Placa de vídeo reiniciada no decodificador: abrindo de novo.");
                decoder.Shutdown();
                dec_ready = false;
                std::lock_guard<std::mutex> flk(latest_frame_mtx_); // o quadro na fila é do anel que acabou de sair
                if (latest_frame_.gpu_shared) {
                    latest_frame_ = DecodedNv12Frame{};
                    has_new_frame_ = false;
                }
            }
            // Quadro quebrado: não decodifica mais nada até o próximo quadro-chave
            {
                std::lock_guard<std::mutex> qlk(decode_q_mtx_);
                decode_queue_.clear();
                decode_wait_keyframe_ = true;
            }
            RequestStreamKeyframeThrottled();
            continue;
        }

        if (n_dec > 0) {
            last_video_decoded_ms_.store(NowSteadyMs(), std::memory_order_relaxed);
            auto& latest = decoded[n_dec - 1];
            uint32_t w = latest.width;
            uint32_t h = latest.height;
            {
                std::lock_guard<std::mutex> lk(latest_frame_mtx_);
                std::swap(latest_frame_, latest); // o quadro antigo volta para o pool
                has_new_frame_ = true;
            }
            if (video_frame_event_) SetEvent(video_frame_event_);
            fps_frames += static_cast<uint32_t>(n_dec);

            auto now = std::chrono::steady_clock::now();
            double dt = std::chrono::duration<double>(now - fps_t0).count();
            std::lock_guard<std::mutex> lk(telem_mtx_);
            telem_.active = true;
            telem_.stream_error.clear();
            telem_.width = w;
            telem_.height = h;
            telem_.decode_ms = telem_.decode_ms * 0.8f + dec_ms * 0.2f;
            if (dt >= 0.5) {
                telem_.decode_fps = static_cast<float>(fps_frames / dt);
                fps_frames = 0;
                fps_t0 = now;
            }
        }
    }

    decoder.Shutdown();
    CoUninitialize();
}

void ClientCore::RunAutoResumeIfNeeded() {
    if (!auto_resume_pending_.exchange(false)) return;

    bool is_auth = false;
    bool already_conn = false;
    bool want_auto_host = false;
    std::string mode;
    std::string last_link;
    std::string first_recent;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        is_auth = authenticated_;
        already_conn = (conn_state_ != ConnectionState::Disconnected);
        want_auto_host = config_.auto_host_local;
        mode = config_.active_server_mode;
        last_link = config_.last_invite_link;
        if (!config_.recent_servers.empty()) first_recent = config_.recent_servers[0].link;
    }
    if (!is_auth || already_conn) return;

    // Modo de servidor oficial único 24/7: todo usuário autenticado conecta obrigatoriamente ao GABCORD Squad (Vinhedo)
    if (kSingleOfficialServerMode && config_loaded_ && kCompiledDedicatedInviteLink[0] != '\0') {
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            has_saved_local_server_ = false;
        }
        JoinByInviteLink(kCompiledDedicatedInviteLink, false);
        return;
    }

    const bool has_saved_local = HasSavedLocalServerFile();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        has_saved_local_server_ = has_saved_local;
    }

    if (mode == "remote" && !last_link.empty()) {
        // Se este usuário TAMBÉM hospeda o próprio servidor local, inicia ele em silêncio em segundo plano para os amigos poderem entrar!
        if (want_auto_host && has_saved_local && !local_server_.IsRunning()) {
            ResumeSavedLocalHost(false);
        }
        JoinByInviteLink(last_link, true);
        return;
    }

    if ((want_auto_host || mode == "local") && has_saved_local) {
        ResumeSavedLocalHost(true);
        return;
    }

    if (!last_link.empty()) {
        JoinByInviteLink(last_link, true);
        return;
    }

    if (!first_recent.empty()) {
        JoinByInviteLink(first_recent, true);
        return;
    }

    // Inicialização em 1 clique sem configuração: conecta direto ao servidor dedicado 24/7 de Vinhedo no primeiro login!
    if (kCompiledDedicatedInviteLink[0] != '\0') {
        JoinByInviteLink(kCompiledDedicatedInviteLink, false);
    }
}

// Depois de uma queda: quando a reconexão devolve o usuário à call, religa câmera e compartilhamento.
// Se a volta à call não deu certo (ou o usuário desconectou), esquece.
void ClientCore::RestoreMediaAfterReconnect() {
    if (!resume_stream_.load(std::memory_order_relaxed) && !resume_camera_.load(std::memory_order_relaxed)) return;
    bool ready = false, give_up = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (conn_state_ == ConnectionState::Connected) {
            if (active_voice_channel_id_ != 0) ready = true;
            else if (resume_voice_channel_id_ == 0) give_up = true; // não voltou para a call
        } else if (conn_state_ == ConnectionState::Disconnected && !reconnect_waiting_) {
            give_up = true;
        }
    }
    if (give_up) {
        resume_stream_.store(false);
        resume_camera_.store(false);
        return;
    }
    if (!ready) return;
    if (resume_stream_.exchange(false)) {
        StreamSettings ss;
        {
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            ss = config_.stream;
        }
        if (StartScreenShare(ss)) AppendAppLog("[Client] Compartilhamento de tela religado depois da reconexão.");
    }
    if (resume_camera_.exchange(false)) {
        if (StartCamera()) AppendAppLog("[Client] Câmera religada depois da reconexão.");
    }
}

void ClientCore::HotkeyToggleMute() { SetMuted(!IsMuted()); }
void ClientCore::HotkeyToggleDeafen() { SetDeafened(!IsDeafened()); }

void ClientCore::TickUi() {
    const uint32_t now_ms = NowSteadyMs();

    // Mudanças de config pedidas pelas threads de fundo + gravação pendente (fora de qualquer trava)
    ApplyPendingConfigEdits();
    // Arrastar um controle suja o config a cada quadro: no máximo uma gravação a cada 0,5 s, e em outra thread
    if (config_loaded_ && config_dirty_.load(std::memory_order_acquire) && (now_ms - config_posted_ms_) >= 500u) {
        config_posted_ms_ = now_ms;
        config_dirty_.store(false, std::memory_order_release);
        file_writer_.Post(GetClientConfigPath(), config_.ToText());
    }
    if (const bool stuck = file_writer_.Stuck(); stuck != save_stuck_warned_) {
        save_stuck_warned_ = stuck;
        if (stuck) {
            AppendAppLog("[Config] Não consigo gravar em " + GetAppDataDirUtf8() + " (disco cheio ou sem permissão).");
            std::lock_guard<std::mutex> lk(state_mtx_);
            pending_notifications_.push_back("Não consigo salvar suas configurações: disco cheio ou pasta sem permissão.");
            BumpStateVersion();
        }
    }

    RestoreMediaAfterReconnect();

    // Os avisos só saem da fila quando a janela desenha (um por quadro). Na bandeja ou minimizado nada
    // desenha, e dias de quedas/reconexões enchiam a fila sem limite e despejavam centenas de avisos
    // velhos ao abrir a janela: guarda só os mais recentes
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        while (pending_notifications_.size() > 16) pending_notifications_.pop_front();
    }

    // Inicia sozinho o servidor local salvo e/ou reconecta ao último servidor de amigo logo depois da autenticação!
    RunAutoResumeIfNeeded();

    // Passagem sem emendas se outro membro JÁ está hospedando ativamente o nosso servidor 24/7 agora mesmo
    // (evita criar uma sala dividida quando o dono original volta a ficar online no meio da call!)
    {
        std::string handoff_link;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (!pending_handoff_link_.empty()) {
                handoff_link = std::move(pending_handoff_link_);
                pending_handoff_link_.clear();
            }
        }
        if (!handoff_link.empty()) {
            StopLocalHost(false);
            JoinByInviteLink(handoff_link, true);
        }
    }

    // Reconexão leve em segundo plano enquanto espera o PC host de um amigo ficar online
    // (prazo comparado pela diferença com sinal: com "now >= prazo", um prazo marcado logo antes do relógio
    // de 32 bits voltar a zero deixava a reconexão parada por ~49 dias)
    {
        std::string retry_link;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            if (authenticated_ && reconnect_waiting_ && conn_state_ == ConnectionState::Disconnected &&
                !reconnect_target_link_.empty() && static_cast<int32_t>(now_ms - next_reconnect_ms_) >= 0) {
                retry_link = reconnect_target_link_;
                next_reconnect_ms_ = now_ms + 15000; // trava de segurança; a falha remarca com a espera crescente
            }
        }
        if (!retry_link.empty()) {
            JoinByInviteLink(retry_link, true);
        }
    }

    int hk_mute = 0;
    int hk_deafen = 0;
    int hk_leave = 0;
    bool is_auth_now = false;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        is_auth_now = authenticated_;
        hk_mute = config_.hotkey_mute_vk;
        hk_deafen = config_.hotkey_deafen_vk;
        hk_leave = config_.hotkey_leave_call_vk;

        // Remove de forma limpa os indicadores de digitação expirados
        bool pruned_typing = false;
        for (auto it = typing_state_.begin(); it != typing_state_.end(); ) {
            auto& vec = it->second;
            size_t before = vec.size();
            vec.erase(std::remove_if(vec.begin(), vec.end(),
                                     [&](const TypingEntry& e) { return static_cast<int32_t>(now_ms - e.expires_ms) >= 0; }),
                      vec.end());
            if (vec.size() != before) pruned_typing = true;
            if (vec.empty()) it = typing_state_.erase(it);
            else ++it;
        }
        if (pruned_typing) BumpStateVersion();
    }
    // Atalhos globais: toques contados pelo Raw Input (global_keys), então nenhum toque rápido se perde
    // mesmo com o TickUi espaçado na bandeja. Para acrescentar um atalho, veja src/common/global_keys.hpp.
    {
        struct GlobalHotkey {
            int vk;
            void (ClientCore::*action)();
        };
        const GlobalHotkey table[] = {
            {hk_mute, &ClientCore::HotkeyToggleMute},
            {hk_deafen, &ClientCore::HotkeyToggleDeafen},
            {hk_leave, &ClientCore::LeaveVoiceChannel},
        };
        global_keys::RevalidateStuckKeys();
        for (const auto& hk : table) {
            if (hk.vk <= 0) continue;
            const bool pressed = global_keys::ConsumePress(hk.vk); // consome mesmo deslogado (não dispara atrasado)
            if (is_auth_now && pressed) (this->*hk.action)();
        }
    }

    if (net_running_.load()) {
        if (relay_mode_.load()) {
            std::shared_ptr<SupabaseRelaySession> rel;
            {
                std::lock_guard<std::mutex> rlk(rudp_mtx_);
                rel = relay_client_;
            }
            // Só derruba o TCP se o relay esgotou todos os 25s de tentativas de reconexão automática in-place do WS sem emendas!
            if (rel && rel->IsPermanentlyDead()) {
                tcp_.Close();
            }
        }

        bool connected = false;
        uint64_t vch = 0;
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            connected = (conn_state_ == ConnectionState::Connected);
            vch = active_voice_channel_id_;
        }

        if (connected && vch != 0) {
            bool speaking = audio_.IsLocalSpeaking();
            if (speaking != last_reported_speaking_) {
                last_reported_speaking_ = speaking;
                SendControl({
                    {"type", "voice_state"},
                    {"muted", audio_.IsMuted()},
                    {"deafened", audio_.IsDeafened()},
                    {"speaking", speaking}
                });
            }
        }
    }

    TickExtras(now_ms); // client_core_extras.cpp

    if (window_visible_.load(std::memory_order_relaxed) && (now_ms - last_mem_check_ms_ >= 1000)) {
        last_mem_check_ms_ = now_ms;
        PROCESS_MEMORY_COUNTERS pmc{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
            mem_mb_.store(static_cast<float>(pmc.WorkingSetSize) / (1024.0f * 1024.0f));
        }
        FILETIME ft_create{}, ft_exit{}, ft_kern{}, ft_user{}, ft_now{};
        if (GetProcessTimes(GetCurrentProcess(), &ft_create, &ft_exit, &ft_kern, &ft_user)) {
            GetSystemTimeAsFileTime(&ft_now);
            auto to_u64 = [](const FILETIME& ft) -> uint64_t {
                return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            };
            uint64_t proc_cpu = to_u64(ft_kern) + to_u64(ft_user);
            uint64_t wall_now = to_u64(ft_now);
            if (prev_sys_time_100ns_ != 0 && wall_now > prev_sys_time_100ns_) {
                SYSTEM_INFO si{};
                GetSystemInfo(&si);
                uint64_t ncpu = std::max<uint64_t>(1, si.dwNumberOfProcessors);
                double pct = 100.0 * static_cast<double>(proc_cpu - prev_proc_cpu_100ns_) /
                             (static_cast<double>(wall_now - prev_sys_time_100ns_) * static_cast<double>(ncpu));
                cpu_pct_.store(static_cast<float>(std::clamp(pct, 0.0, 100.0)));
            }
            prev_proc_cpu_100ns_ = proc_cpu;
            prev_sys_time_100ns_ = wall_now;
        }
    }
}

std::shared_ptr<const ClientSnapshot> ClientCore::GetSnapshotPtr() const {
    const uint64_t cur_ver = state_version_.load(std::memory_order_acquire);
    const uint32_t cur_rtt = rtt_ms_.load(std::memory_order_relaxed);
    const uint32_t cur_jit = jitter_ms_.load(std::memory_order_relaxed);
    const uint8_t cur_loss = packet_loss_pct_.load(std::memory_order_relaxed);
    const bool cur_stream = streaming_active_.load(std::memory_order_relaxed);
    const bool cur_prev = local_preview_enabled_.load(std::memory_order_relaxed);
    const bool cur_google = google_oauth_active_.load(std::memory_order_relaxed);
    const bool cur_host = local_server_.IsRunning();
    const bool cur_failover = host_is_failover_.load(std::memory_order_relaxed);
    const uint16_t cur_hport = local_server_.TcpPort();
    const bool cur_muted_spk = audio_.IsSpeakingWhileMuted();
    const bool cur_cap_missing = audio_.IsCaptureDeviceMissing();
    const bool cur_ren_missing = audio_.IsRenderDeviceMissing();

    std::shared_ptr<const ClientSnapshot> prev;
    {
        std::lock_guard<std::mutex> clk(snap_cache_mtx_);
        // rtt/jitter/perda ficam fora da chave: mudam a cada ping e refariam o snapshot inteiro (a interface lê ao vivo)
        if (cached_snap_ && cached_snap_ver_ == cur_ver &&
            cached_snap_->capture_device_missing == cur_cap_missing &&
            cached_snap_->render_device_missing == cur_ren_missing &&
            cached_snap_->local_streaming == cur_stream &&
            cached_snap_->local_preview == cur_prev &&
            cached_snap_->auth_google_waiting == cur_google &&
            cached_snap_->host_running == cur_host &&
            cached_snap_->host_is_failover == cur_failover &&
            cached_snap_->host_port == cur_hport &&
            cached_snap_->speaking_while_muted == cur_muted_spk) {
            return cached_snap_;
        }
        prev = cached_snap_;
    }

    auto s = std::make_shared<ClientSnapshot>();
    {
        // Se o jogo tirar a CPU da interface no meio desta cópia, a rede e o controle da call param junto
        RealtimeLock lk(state_mtx_);
        s->conn_state = conn_state_;
        s->server_name = server_name_;
        s->status_message = status_message_;
        s->connected_endpoint = connected_host_;
        const bool is_local = (conn_state_ == ConnectionState::Connected &&
                               !using_rudp_tunnel_ &&
                               (connected_host_ == "127.0.0.1" || connected_host_ == "::1"));
        if (conn_state_ == ConnectionState::Connected) {
            if (is_local) s->transport_mode = cur_failover ? "Nuvem 24/7 (Host)" : "Local (24/7)";
            else if (using_cloud_relay_) s->transport_mode = "Relay TLS 443";
            else if (using_rudp_tunnel_) s->transport_mode = "P2P";
            else s->transport_mode = "Direto";
        }
        s->self_peer_id = self_peer_id_;
        s->rtt_ms = cur_rtt;
        s->jitter_ms = cur_jit;
        s->packet_loss_pct = cur_loss;
        s->capture_device_missing = cur_cap_missing;
        s->render_device_missing = cur_ren_missing;
        s->active_voice_guild_id = active_voice_guild_id_;
        s->active_voice_channel_id = active_voice_channel_id_;
        s->voice_joined_at_ms = voice_joined_at_ms_;
        s->speaking_while_muted = cur_muted_spk;
        {
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            s->presence_status = config_.presence_status;
        }
        s->watching_streamer_id = watching_streamer_id_;
        s->local_streaming = cur_stream;
        s->local_camera_on = (camera_mode_.load(std::memory_order_relaxed) == kCameraModeCall);
        s->local_preview = cur_prev;
        s->host_running = cur_host;
        s->host_is_failover = cur_failover;
        s->host_port = cur_hport;
        s->has_saved_local_server = has_saved_local_server_;
        s->connected_is_local = is_local;
        s->reconnect_waiting = reconnect_waiting_;
        s->update_available = !update_version_.empty() && (!update_dismissed_ || update_required_);
        s->update_required = update_required_ && !update_version_.empty();
        s->update_version = update_version_;
        s->update_notes = update_notes_;
        s->update_state = update_state_.load();
        s->update_progress = update_progress_.load();
        s->update_error = update_error_;
        s->reconnect_target_name = reconnect_target_name_;
        s->active_remote_link = active_remote_link_;
        s->nat_discovering = nat_discovering_;
        s->nat = nat_result_;
        s->authenticated = authenticated_;
        s->auth_busy = auth_busy_;
        s->auth_google_waiting = cur_google;
        s->auth_needs_verification = auth_needs_verification_;
        s->auth_pending_email = auth_pending_email_;
        s->auth_feedback_msg = auth_feedback_msg_;
        s->auth_feedback_is_error = auth_feedback_is_error_;
        s->has_supabase = auth_config_.HasSupabaseConfigured();
        s->has_email_provider = auth_config_.HasEmailProvider();
        s->has_google_oauth = auth_config_.HasGoogleOAuth();
        s->self_account = self_account_;
        s->friends.Set(friends_, prev ? &prev->friends : nullptr);
        s->friend_requests.Set(friend_requests_, prev ? &prev->friend_requests : nullptr);
        s->online_saved_codes = online_saved_codes_;
        for (const auto& [cid, list] : typing_state_) {
            auto& dst = s->typing_users[cid];
            dst.reserve(list.size());
            for (const auto& e : list) dst.push_back(e.username);
        }
        s->guilds.Set(guilds_, prev ? &prev->guilds : nullptr);
        s->peers = peers_;
    }

    {
        std::lock_guard<std::mutex> clk(snap_cache_mtx_);
        cached_snap_ = s;
        cached_snap_ver_ = cur_ver;
    }
    return s;
}

ClientSnapshot ClientCore::GetSnapshot() const {
    return *GetSnapshotPtr();
}

void ClientCore::SetUiWakeWindow(HWND hwnd, uint32_t wake_msg) {
    wake_msg_.store(wake_msg, std::memory_order_release);
    wake_hwnd_.store(hwnd, std::memory_order_release);
    wake_posted_.store(false, std::memory_order_release);
}

void ClientCore::ClearUiWakePending() {
    wake_posted_.store(false, std::memory_order_release);
}

void ClientCore::BumpStateVersion() {
    state_version_.fetch_add(1, std::memory_order_release);
    PostUiWake();
}

void ClientCore::InvalidateChannelMsgCacheLocked(uint64_t channel_id) {
    cached_channel_msgs_.erase(channel_id);
    ++channel_msg_ver_seq_;
}

std::shared_ptr<const ChannelMessageSnapshot> ClientCore::GetChannelMessagesPtr(uint64_t channel_id) const {
    static const std::shared_ptr<const ChannelMessageSnapshot> kEmptySnap =
        std::make_shared<const ChannelMessageSnapshot>();
    static const std::shared_ptr<const ChannelMessageSnapshot> kLoadingSnap = [] {
        auto s = std::make_shared<ChannelMessageSnapshot>();
        s->loading = true;
        return s;
    }();
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        auto cit = cached_channel_msgs_.find(channel_id);
        if (cit != cached_channel_msgs_.end() && cit->second) return cit->second;
    }
    // Mensagem nova: copiar um canal cheio (2000 mensagens) leva uns 0,6 ms com a trava na mão
    RealtimeLock lk(state_mtx_);
    if (!messages_.count(channel_id)) return kLoadingSnap; // a resposta cria a entrada, mesmo com o canal vazio
    auto it = messages_.find(channel_id);
    if (it == messages_.end() || it->second.empty()) {
        return kEmptySnap;
    }
    // Cada cópia repete todas as mensagens do canal: guarda só as dos últimos canais abertos
    if (cached_channel_msgs_.size() >= 2) cached_channel_msgs_.clear();
    auto snap = std::make_shared<ChannelMessageSnapshot>();
    snap->version = channel_msg_ver_seq_;
    {
        auto mit = history_has_more_.find(channel_id);
        snap->has_more_older = (mit != history_has_more_.end() && mit->second) &&
                               it->second.size() < kMaxChannelMessagesInRam;
    }
    snap->messages = it->second;
    for (const auto& m : snap->messages) {
        if (m.pinned) ++snap->pinned_count;
        snap->files_count += static_cast<int>(m.attachments.size());
    }
    cached_channel_msgs_[channel_id] = snap;
    return snap;
}

std::vector<ChatMessage> ClientCore::GetChannelMessages(uint64_t channel_id) const {
    return GetChannelMessagesPtr(channel_id)->messages;
}

uint32_t ClientCore::MentionCount(uint64_t channel_id) const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    auto it = mention_counts_.find(channel_id);
    return it != mention_counts_.end() ? it->second : 0u;
}

bool ClientCore::ConsumeHasUnread(uint64_t channel_id) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    mention_counts_.erase(channel_id);
    auto it = unread_channels_.find(channel_id);
    if (it != unread_channels_.end() && it->second) {
        it->second = false;
        return true;
    }
    return false;
}

int ClientCore::MarkChannelsRead(const std::vector<uint64_t>& channel_ids) {
    int had = 0;
    std::vector<std::pair<uint64_t, uint64_t>> last_ids; // canal -> última mensagem na memória
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        for (const uint64_t cid : channel_ids) {
            auto uit = unread_channels_.find(cid);
            const bool unread = uit != unread_channels_.end() && uit->second;
            if (unread || mention_counts_.count(cid)) ++had;
            if (uit != unread_channels_.end()) uit->second = false;
            mention_counts_.erase(cid);
            auto mit = messages_.find(cid);
            if (mit != messages_.end() && !mit->second.empty()) last_ids.emplace_back(cid, mit->second.back().id);
        }
        if (had > 0) BumpStateVersion();
    }
    for (const auto& [cid, mid] : last_ids) SetLastReadId(cid, mid); // extras_mtx_ fora da trava do estado
    return had;
}

std::vector<std::string> ClientCore::ServerFeatures() const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    return server_features_;
}

bool ClientCore::ServerHasFeature(const char* name) const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    return name && std::find(server_features_.begin(), server_features_.end(), name) != server_features_.end();
}

bool ClientCore::HasUnread(uint64_t channel_id) const {
    std::lock_guard<std::mutex> lk(state_mtx_);
    auto it = unread_channels_.find(channel_id);
    return (it != unread_channels_.end() && it->second);
}

bool ClientCore::ConsumeLatestVideoFrame(DecodedNv12Frame& out_frame) {
    std::lock_guard<std::mutex> lk(latest_frame_mtx_);
    if (!has_new_frame_) return false;
    // Troca em vez de mover: os buffers que a interface já usou voltam para o decodificador reaproveitar
    std::swap(out_frame, latest_frame_);
    has_new_frame_ = false;
    return true;
}

VideoTelemetry ClientCore::GetVideoTelemetry() const {
    std::lock_guard<std::mutex> lk(telem_mtx_);
    return telem_;
}

} // namespace velox

namespace velox {

void ClientCore::StartAppUpdate() {
    std::string url, sha, ver;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (update_version_.empty() || update_state_.load() == 1 || update_state_.load() == 2) return;
        url = update_url_;
        sha = update_sha_;
        ver = update_version_;
        update_error_.clear();
        update_retry_at_ms_ = 0;
        update_state_.store(1);
        update_progress_.store(0);
        BumpStateVersion();
    }
    if (update_thread_.joinable()) update_thread_.join();
    update_cancel_.Reset();
    update_thread_ = std::thread([this, url, sha, ver]() {
        std::error_code ec;
        const std::filesystem::path dir = PathFromUtf8(GetAppDataDirUtf8()) / "update";
        std::filesystem::create_directories(dir, ec);
        const auto u8 = (dir / ("GABCORD-" + ver + ".exe")).u8string();
        const std::string dest(u8.begin(), u8.end());
        std::string err;
        std::atomic<int>& prog = update_progress_;
        const bool ok = DownloadVerifiedUpdate(url, sha, dest, prog, err, &update_cancel_);
        AppendAppLog(ok ? "[Update] Versão " + ver + " baixada e conferida (SHA-256)."
                        : "[Update] Falha ao baixar a versão " + ver + ": " + err);
        std::lock_guard<std::mutex> lk(state_mtx_);
        if (ok) {
            update_ready_path_ = dest;
            update_state_.store(2);
        } else {
            update_error_ = err;
            update_retry_at_ms_ = std::max<uint32_t>(NowSteadyMs() + 60000u, 1u);
            update_state_.store(3);
        }
        BumpStateVersion();
    });
}

void ClientCore::DismissAppUpdate() {
    std::lock_guard<std::mutex> lk(state_mtx_);
    if (update_state_.load() == 1) return;
    update_dismissed_ = true;
    BumpStateVersion();
}

bool ClientCore::TakeReadyUpdate(std::string& out_exe_path) {
    std::lock_guard<std::mutex> lk(state_mtx_);
    if (update_state_.load() != 2 || update_ready_path_.empty()) return false;
    out_exe_path = update_ready_path_;
    update_ready_path_.clear();
    return true;
}

void ClientCore::ReportUpdateInstallFailure(const std::string& err) {
    AppendAppLog("[Update] Falha ao instalar: " + err);
    std::lock_guard<std::mutex> lk(state_mtx_);
    update_error_ = err;
    update_state_.store(3);
    BumpStateVersion();
}

} // namespace velox
