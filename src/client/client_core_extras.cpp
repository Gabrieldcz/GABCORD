// Recursos extras do núcleo do app: preferências em recursos.json, decisão de som/balão das mensagens
// e o resto dos complementos (jogo aberto, enquete, bot, ping da call...).
// Fica fora do client_core.cpp para não misturar com a parte de rede/stream.

#include "client/client_core.hpp"
#include "common/global_keys.hpp"
#include "common/app_paths.hpp"
#include "common/chat_extras.hpp"

#include <chrono>
#include <future>
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>

namespace velox {

void ClientCore::InitExtras() {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    extras_.Load();
    audio_.SetPttExtras(extras_.ptt_release_ms, extras_.ptt_beep);
}

void ClientCore::ShutdownExtras() {
    file_writer_.Stop(); // o que já estava na fila sai antes: o Save daqui é o mais novo
    std::lock_guard<std::mutex> lk(extras_mtx_);
    if (extras_dirty_) {
        extras_.Save();
        extras_dirty_ = false;
    }
}

std::string ClientCore::JoinSoundKey() const {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    return extras_.join_sound_key;
}

ExtrasConfig ClientCore::ExtrasSnapshot() const {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    return extras_;
}

void ClientCore::UpdateExtras(const std::function<void(ExtrasConfig&)>& fn, bool save_now) {
    if (!fn) return;
    std::lock_guard<std::mutex> lk(extras_mtx_);
    fn(extras_);
    audio_.SetPttExtras(extras_.ptt_release_ms, extras_.ptt_beep);
    if (save_now) {
        file_writer_.Post(ExtrasConfig::DefaultPath(), extras_.ToText());
        extras_dirty_ = false;
    } else {
        extras_dirty_ = true;
    }
}

void ClientCore::FlushExtrasIfDirty() {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    if (!extras_dirty_) return;
    file_writer_.Post(ExtrasConfig::DefaultPath(), extras_.ToText());
    extras_dirty_ = false;
}

int ClientCore::ChannelNotifyMode(uint64_t channel_id) const {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    return extras_.NotifyModeFor(channel_id);
}

void ClientCore::SetChannelNotifyMode(uint64_t channel_id, int mode) {
    if (channel_id == 0) return;
    UpdateExtras([&](ExtrasConfig& e) {
        if (mode == kNotifyAll) e.channel_notify.erase(channel_id);
        else e.channel_notify[channel_id] = std::clamp(mode, 0, 2);
    });
}

void ClientCore::SetViewedChannel(uint64_t channel_id) {
    viewed_channel_id_.store(channel_id, std::memory_order_relaxed);
}

bool ClientCore::IsMatchModeActive() const {
    if (game_name_cache_empty_.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lk(extras_mtx_);
    return extras_.match_mode;
}

bool ClientCore::ModoLeveAtivo(bool janela_em_uso) const {
    return config_.modo_leve ||
           (config_.modo_leve_com_jogo && !janela_em_uso && !game_name_cache_empty_.load(std::memory_order_relaxed));
}

bool ClientCore::IsStreamerMode() const {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    return extras_.streamer_mode;
}

bool ReplyIsToSelf(const std::vector<ChatMessage>& channel_msgs, const ChatMessage& reply, uint64_t self_account_id,
                   uint32_t self_peer_id, const std::string& self_name) {
    if (reply.reply_to_id == 0) return false;
    if (self_account_id != 0 && reply.author_account_id == self_account_id) return false; // respondeu a si mesmo
    for (auto it = channel_msgs.rbegin(); it != channel_msgs.rend(); ++it) {
        if (it->id != reply.reply_to_id) continue;
        if (self_account_id != 0) return it->author_account_id == self_account_id;
        return self_peer_id != 0 && it->author_id == self_peer_id;
    }
    // A respondida é antiga e não está na memória: o servidor manda o nome de quem escreveu
    return !self_name.empty() && reply.reply_author == self_name;
}

// Chamado com state_mtx_ travado (ordem dos locks: state_mtx_ -> extras_mtx_)
ChatNotifyResult ClientCore::DecideIncomingChatNotifyLocked(const ChatMessage& cm, bool& out_mentioned) {
    ChatNotifyInput in;
    in.from_self = (cm.author_id == self_peer_id_) ||
                   (self_account_.account_id != 0 && cm.author_account_id == self_account_.account_id);
    in.is_system = cm.is_system;
    in.dnd = (config_.presence_status == PresenceStatus::Dnd);
    in.sounds_enabled = config_.chat_sounds_enabled;
    in.mentioned = !cm.is_system && MessageMentionsSelf(cm.content, self_account_.handle, config_.username);
    if (!in.mentioned && !cm.is_system && cm.reply_to_id != 0) {
        auto mit = messages_.find(cm.channel_id);
        static const std::vector<ChatMessage> kNone;
        in.mentioned = ReplyIsToSelf(mit != messages_.end() ? mit->second : kNone, cm, self_account_.account_id,
                                     self_peer_id_, config_.username);
    }
    out_mentioned = in.mentioned;
    const HWND hw = wake_hwnd_.load();
    const bool focused = hw && window_visible_.load(std::memory_order_relaxed) && GetForegroundWindow() == hw && !IsIconic(hw);
    in.viewing_channel_focused = focused && viewed_channel_id_.load(std::memory_order_relaxed) == cm.channel_id;
    {
        std::lock_guard<std::mutex> lk(extras_mtx_);
        in.channel_mode = extras_.NotifyModeFor(cm.channel_id);
        in.match_mode_active = extras_.match_mode && !game_name_cache_empty_.load(std::memory_order_relaxed);
    }
    return DecideChatNotify(in);
}

std::string ClientCore::NotificationBodyFor(const ChatMessage& cm) const {
    if (IsStreamerMode()) return "Nova menção no chat (modo streamer: texto escondido)";
    std::string body = MaskSpoilers(cm.content);
    for (char& c : body) if (c == '\r' || c == '\n') c = ' ';
    return EllipsizeUtf8(body, 140); // corta sem partir acento/emoji (senão o balão mostra lixo)
}

// ============================================================================
// Jogo aberto, atividade, ping da call, ausente automático
// ============================================================================

namespace {

// Nomes dos processos abertos (minúsculas, só ASCII): ~1-2 ms com o PC livre, chamado a cada 15 s
std::vector<std::string> ListProcessNamesLower() {
    std::vector<std::string> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            std::string n;
            for (const wchar_t* w = pe.szExeFile; *w && n.size() < 64; ++w) {
                const wchar_t c = *w;
                n.push_back(c < 128 ? static_cast<char>(std::tolower(static_cast<int>(c))) : '?');
            }
            out.push_back(std::move(n));
        } while (Process32NextW(snap, &pe) && out.size() < 4096);
    }
    CloseHandle(snap);
    return out;
}

} // namespace

std::string ClientCore::CurrentGameName() const {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    return extras_game_;
}

std::string ClientCore::CurrentActivity() const {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    return extras_activity_;
}

void ClientCore::TickExtras(uint32_t now_ms) {
    bool game_detect = true, match_mode = true, auto_away = true;
    uint32_t away_min = 10;
    {
        std::lock_guard<std::mutex> lk(extras_mtx_);
        game_detect = extras_.game_detect;
        match_mode = extras_.match_mode;
        auto_away = extras_.auto_away;
        away_min = extras_.auto_away_minutes;
    }

    // Resposta da procura por jogo que rodou em segundo plano
    bool game_scanned = false;
    std::string game;
    if (extras_game_scan_.valid() && extras_game_scan_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        game = extras_game_scan_.get();
        game_scanned = true;
    }
    // 1) Jogo aberto: a cada 15 s olha a lista de processos (só se a detecção, o modo partida ou o modo leve
    //    automático estiverem ligados)
    if (static_cast<int32_t>(now_ms - extras_next_game_check_ms_) >= 0) {
        extras_next_game_check_ms_ = now_ms + 15000;
        // Com o PC no limite a lista de processos demora dezenas de ms: fora da thread da interface
        if (game_detect || match_mode || config_.modo_leve_com_jogo) {
            if (!extras_game_scan_.valid()) {
                extras_game_scan_ = std::async(std::launch::async, [] {
                    return DetectGameFromProcesses(ListProcessNamesLower(), DefaultGameList());
                });
            }
        } else {
            game.clear();
            game_scanned = true;
        }
    }
    if (game_scanned) {
        std::string activity = (game_detect && !game.empty()) ? ("Jogando " + game) : std::string{};
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(extras_rt_mtx_);
            if (game != extras_game_ || activity != extras_activity_) {
                extras_game_ = game;
                extras_activity_ = activity;
                changed = true;
            }
        }
        game_name_cache_empty_.store(game.empty(), std::memory_order_relaxed);
        if (changed) BumpStateVersion();
    }

    bool connected = false, authed = false;
    uint64_t vch = 0, vguild = 0;
    PresenceStatus presence = PresenceStatus::Online;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        connected = conn_state_ == ConnectionState::Connected;
        authed = authenticated_;
        vch = active_voice_channel_id_;
        vguild = active_voice_guild_id_;
        std::lock_guard<std::recursive_mutex> ck(config_mtx_);
        presence = config_.presence_status;
    }
    if (!connected) {
        extras_was_connected_ = false;
        extras_sent_activity_.clear(); // ao reconectar o servidor começa sem atividade: manda de novo
        extras_last_ping_sent_ = 0;
    } else {
        extras_was_connected_ = true;
        // 2) Atividade: só manda quando muda
        const std::string act = CurrentActivity();
        if (authed && act != extras_sent_activity_) {
            if (SendControl({{"type", "set_activity"}, {"activity", act}})) extras_sent_activity_ = act;
        }
        // 3) Ping na call: a cada 5 s, só se mudou bastante (o servidor ainda segura o repasse)
        if (vch != 0 && static_cast<int32_t>(now_ms - extras_next_ping_ms_) >= 0) {
            extras_next_ping_ms_ = now_ms + 5000;
            const uint32_t rtt = rtt_ms_.load(std::memory_order_relaxed);
            const uint32_t old = extras_last_ping_sent_;
            const uint32_t diff = rtt > old ? rtt - old : old - rtt;
            if (rtt > 0 && (old == 0 || diff >= std::max<uint32_t>(25, old / 4))) {
                if (SendControl({{"type", "voice_ping"}, {"ms", rtt}})) extras_last_ping_sent_ = rtt;
            }
        }
        if (vch == 0) extras_last_ping_sent_ = 0;
    }

    // 4) Ausente automático: 10 min sem mexer no PC -> "Ausente"; mexeu -> volta ao "Online"
    if (static_cast<int32_t>(now_ms - extras_next_idle_check_ms_) >= 0) {
        extras_next_idle_check_ms_ = now_ms + 10000;
        LASTINPUTINFO lii{};
        lii.cbSize = sizeof(lii);
        if (authed && GetLastInputInfo(&lii)) {
            const uint32_t idle_ms = GetTickCount() - lii.dwTime;
            if (auto_away && !extras_auto_away_active_ && presence == PresenceStatus::Online &&
                idle_ms >= away_min * 60000u && game_name_cache_empty_.load(std::memory_order_relaxed)) {
                extras_auto_away_active_ = true;
                SetPresenceStatus(PresenceStatus::Idle);
            } else if (extras_auto_away_active_ && (idle_ms < 30000u || !auto_away)) {
                extras_auto_away_active_ = false;
                if (presence == PresenceStatus::Idle) SetPresenceStatus(PresenceStatus::Online);
            } else if (extras_auto_away_active_ && presence != PresenceStatus::Idle) {
                extras_auto_away_active_ = false; // a pessoa trocou o status na mão
            }
        }
    }

    // 5) Grava as preferências mudadas aos poucos (última mensagem lida etc.) no máximo a cada 30 s
    if (static_cast<int32_t>(now_ms - extras_next_flush_ms_) >= 0) {
        extras_next_flush_ms_ = now_ms + 30000;
        FlushExtrasIfDirty();
    }

    // 6) Atalhos de som do soundboard
    TickSoundboardHotkeys(authed);

    // 7) Som de entrada: mixado na sua voz como um som do soundboard (não passa pelo servidor)
    if (JoinSoundTick(extras_join_sound_, connected ? vch : 0, now_ms,
                      audio_.IsCallActive() && !audio_.IsMuted() && !audio_.IsDeafened())) {
        std::string key;
        uint64_t sgid = 0;
        {
            std::lock_guard<std::mutex> lk(extras_mtx_);
            key = extras_.join_sound_key;
            sgid = extras_.join_sound_guild;
        }
        // Som do grupo só toca nas calls daquele grupo; os padrão servem em qualquer uma
        if (!key.empty() && (key.rfind("builtin:", 0) == 0 || sgid == vguild)) PlaySoundboard(vguild, key);
    }
}

bool JoinSoundTick(JoinSoundState& st, uint64_t vc, uint32_t now_ms, bool call_ready) {
    if (vc != st.last_vc) {
        st.last_vc = vc;
        const bool reconnect = vc != 0 && vc == st.played_vc && now_ms - st.played_ms < 60000u;
        st.armed = vc != 0 && !reconnect;
        st.joined_ms = now_ms;
        st.due_ms = now_ms + 1200u;
    }
    if (!st.armed || static_cast<int32_t>(now_ms - st.due_ms) < 0) return false;
    if (call_ready) {
        st.armed = false;
        st.played_vc = vc;
        st.played_ms = now_ms;
        return true;
    }
    if (now_ms - st.joined_ms > 8000u) st.armed = false; // mutado ou a voz não ficou pronta: deixa pra lá
    else st.due_ms = now_ms + 300u;
    return false;
}

// ============================================================================
// Chamar a galera, enquete, GABBOT
// ============================================================================

void ClientCore::SendCallPing() {
    SendControl({{"type", "call_ping"}});
}

bool ClientCore::GetCallInvite(CallInvite& out) const {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    if (extras_call_invite_.channel_id == 0 ||
        static_cast<int32_t>(NowSteadyMs() - extras_call_invite_.until_ms) >= 0) return false;
    out = extras_call_invite_;
    return true;
}

void ClientCore::DismissCallInvite() {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    extras_call_invite_ = CallInvite{};
}

void ClientCore::VotePoll(uint64_t guild_id, uint64_t channel_id, uint64_t message_id, int option) {
    if (message_id == 0 || option < 0) return;
    SendAction({{"type", "poll_vote"}, {"guild_id", guild_id}, {"channel_id", channel_id},
                 {"message_id", message_id}, {"option", option}});
}

void ClientCore::SendBotControl(uint64_t guild_id, const std::string& action, int volume) {
    nlohmann::json j = {{"type", "bot_control"}, {"guild_id", guild_id}, {"action", action}};
    if (action == "volume") j["volume"] = std::clamp(volume, 0, 200);
    SendControl(j);
}

bool ClientCore::HandleExtrasMessage(const std::string& type, const nlohmann::json& msg) {
    if (type == "call_invite") {
        CallInvite ci;
        ci.guild_id = msg.value("guild_id", uint64_t{0});
        ci.channel_id = msg.value("channel_id", uint64_t{0});
        ci.channel_name = SanitizeActivity(msg.value("channel_name", std::string{}));
        ci.guild_name = SanitizeActivity(msg.value("guild_name", std::string{}));
        ci.from_name = SanitizeActivity(msg.value("from_name", std::string{}));
        ci.until_ms = NowSteadyMs() + 60000;
        if (ci.channel_id == 0) return true;
        {
            std::lock_guard<std::mutex> lk(extras_rt_mtx_);
            extras_call_invite_ = ci;
        }
        {
            std::lock_guard<std::mutex> lk(state_mtx_);
            std::lock_guard<std::recursive_mutex> ck(config_mtx_);
            if (config_.presence_status != PresenceStatus::Dnd) {
                pending_flash_title_ = "GABCORD — " + ci.from_name + " está chamando pra call";
                pending_flash_body_ = "Canal " + ci.channel_name + (ci.guild_name.empty() ? "" : " (" + ci.guild_name + ")") +
                                      ". Abra o GABCORD para entrar.";
                has_pending_flash_ = true;
            }
            BumpStateVersion();
        }
        return true;
    }
    if (type == "call_ping_result") {
        std::lock_guard<std::mutex> lk(state_mtx_);
        const std::string m = SanitizeActivity(msg.value("message", std::string{}));
        if (!m.empty()) {
            pending_notifications_.push_back(m);
            BumpStateVersion();
        }
        return true;
    }
    return false;
}

// ============================================================================
// Soundboard: prévia local e atalhos globais
// ============================================================================

std::string ClientCore::PreviewSoundboard(uint64_t guild_id, const std::string& key) {
    SoundPcm pcm;
    if (key.rfind("builtin:", 0) == 0) {
        const auto& defs = BuiltinSounds();
        for (size_t i = 0; i < defs.size(); ++i) {
            if (key == defs[i].id) { pcm = BuiltinSoundPcm(i); break; }
        }
        if (!pcm) return "Som não encontrado.";
    } else {
        {
            std::lock_guard<std::mutex> lk(sb_mtx_);
            auto it = sb_pcm_cache_.find(key);
            if (it != sb_pcm_cache_.end()) pcm = it->second;
        }
        if (!pcm) {
            // Baixa uma vez (fica guardado) e a pessoa clica de novo
            SendControl({{"type", "soundboard_get"}, {"guild_id", guild_id}, {"sound_id", key}});
            return "Baixando o som... clique de novo em um segundo.";
        }
    }
    audio_.PreviewSoundboard(std::move(pcm));
    return {};
}

void ClientCore::TickSoundboardHotkeys(bool authed) {
    std::vector<SoundboardHotkey> hks;
    {
        std::lock_guard<std::mutex> lk(extras_mtx_);
        if (extras_.sb_hotkeys.empty()) return;
        hks = extras_.sb_hotkeys;
    }
    uint64_t voice_gid = 0;
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        voice_gid = active_voice_guild_id_;
    }
    for (const auto& h : hks) {
        if (h.vk <= 0 || h.vk > 255) continue;
        // Teclado pelo Raw Input (não perde toque rápido com o app na bandeja); botões do mouse pelo jeito antigo
        bool pressed = false;
        if (h.vk <= VK_XBUTTON2 && h.vk != VK_CANCEL) {
            const bool down = (GetAsyncKeyState(h.vk) & 0x8000) != 0;
            pressed = down && !extras_sb_prev_[static_cast<size_t>(h.vk)];
            extras_sb_prev_[static_cast<size_t>(h.vk)] = down;
        } else {
            pressed = global_keys::ConsumePress(h.vk);
        }
        if (!pressed || !authed || voice_gid == 0) continue;
        // Som do grupo só toca na call daquele grupo; sons padrão servem em qualquer call
        if (h.guild_id != 0 && h.guild_id != voice_gid) continue;
        const std::string why = PlaySoundboard(voice_gid, h.sound_key);
        if (!why.empty()) {
            std::lock_guard<std::mutex> lk(sb_mtx_);
            if (sb_notices_.size() < 8) sb_notices_.emplace_back(why, true);
            BumpStateVersion(); // a tecla foi apertada com o jogo na frente: ninguém mais pede o quadro do aviso
        }
    }
}

// ============================================================================
// Iniciar com o Windows
// ============================================================================

namespace {
const wchar_t* const kRunKeyPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* const kRunValueName = L"GABCORD";
} // namespace

bool ClientCore::IsStartWithWindows() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return false;
    DWORD type = 0, size = 0;
    const LONG r = RegQueryValueExW(k, kRunValueName, nullptr, &type, nullptr, &size);
    RegCloseKey(k);
    return r == ERROR_SUCCESS && type == REG_SZ && size > 2;
}

bool ClientCore::SetStartWithWindows(bool enable, bool minimized) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LONG r = ERROR_SUCCESS;
    if (enable) {
        wchar_t exe[1024]{};
        const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
        if (n == 0 || n >= std::size(exe)) {
            RegCloseKey(k);
            return false;
        }
        std::wstring cmd = L"\"" + std::wstring(exe, n) + L"\"";
        if (minimized) cmd += L" --bandeja";
        r = RegSetValueExW(k, kRunValueName, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                           static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, kRunValueName);
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

// ============================================================================
// Última lida e mensagens que não saíram
// ============================================================================

uint64_t ClientCore::LastReadId(uint64_t channel_id) const {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    auto it = extras_.last_read.find(channel_id);
    return it == extras_.last_read.end() ? 0 : it->second;
}

void ClientCore::SetLastReadId(uint64_t channel_id, uint64_t message_id) {
    if (channel_id == 0 || message_id == 0) return;
    std::lock_guard<std::mutex> lk(extras_mtx_);
    uint64_t& cur = extras_.last_read[channel_id];
    if (message_id <= cur) return;
    cur = message_id;
    if (extras_.last_read.size() > 2000) { // não cresce sem limite: fica com os 2000 mais recentes
        std::vector<std::pair<uint64_t, uint64_t>> v(extras_.last_read.begin(), extras_.last_read.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        v.resize(2000);
        extras_.last_read = std::unordered_map<uint64_t, uint64_t>(v.begin(), v.end());
    }
    extras_dirty_ = true; // grava junto no próximo flush (a cada 30 s)
}

void ClientCore::NoteFailedSend(uint64_t guild_id, uint64_t channel_id, const std::string& content, uint64_t reply_to_id) {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    const auto same = [&](const FailedSend& f) { return f.channel_id == channel_id && f.content == content; };
    const auto w = std::find_if(extras_unconfirmed_.begin(), extras_unconfirmed_.end(), [&](const auto& u) { return same(u.first); });
    if (w != extras_unconfirmed_.end()) extras_unconfirmed_.erase(w);
    // A queda já tinha posto esta na lista como "não sei se foi": agora é certo que não
    const auto f = std::find_if(extras_failed_sends_.begin(), extras_failed_sends_.end(), [&](const FailedSend& x) { return x.unsure && same(x); });
    if (f != extras_failed_sends_.end()) {
        f->unsure = false;
        return;
    }
    if (extras_failed_sends_.size() >= 5) extras_failed_sends_.pop_front();
    extras_failed_sends_.push_back({guild_id, channel_id, reply_to_id, content});
}

void ClientCore::NoteSent(FailedSend m) {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    if (extras_unconfirmed_.size() >= 20) extras_unconfirmed_.pop_front();
    extras_unconfirmed_.emplace_back(std::move(m), NowSteadyMs());
}

void ClientCore::NoteArrived(uint64_t channel_id, const std::vector<ChatMessage>& msgs) {
    uint64_t me = 0; // convidado não tem conta, e o número dele muda ao reconectar: vale o texto
    {
        std::lock_guard<std::mutex> lk(state_mtx_);
        me = self_account_.account_id;
    }
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    if (extras_unconfirmed_.empty() && extras_failed_sends_.empty()) return;
    std::vector<uint64_t> used; // "oi" mandado duas vezes: cada um precisa da sua
    const auto arrived = [&](const FailedSend& f) {
        if (f.channel_id != channel_id) return false;
        for (const auto& m : msgs) {
            const bool mine = me == 0 || m.author_account_id == me;
            if (!mine || m.id <= f.after_id || m.content != f.content || std::find(used.begin(), used.end(), m.id) != used.end()) continue;
            used.push_back(m.id);
            return true;
        }
        return false;
    };
    for (auto it = extras_unconfirmed_.begin(); it != extras_unconfirmed_.end();) it = arrived(it->first) ? extras_unconfirmed_.erase(it) : it + 1;
    for (auto it = extras_failed_sends_.begin(); it != extras_failed_sends_.end();) {
        it = it->unsure && arrived(*it) ? extras_failed_sends_.erase(it) : it + 1;
    }
}

void ClientCore::UnconfirmedToFailed() {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    const uint32_t now = NowSteadyMs();
    for (auto& [m, at] : extras_unconfirmed_) {
        if (now - at > 60000u) continue; // sem resposta há um minuto com a conexão viva: o servidor recusou (sem permissão)
        if (extras_failed_sends_.size() >= 5) extras_failed_sends_.pop_front();
        m.unsure = true;
        extras_failed_sends_.push_back(std::move(m));
    }
    extras_unconfirmed_.clear();
}

void ClientCore::ForgetAccountLeftovers() {
    {
        std::lock_guard<std::mutex> lk(extras_rt_mtx_);
        extras_unconfirmed_.clear();
        extras_failed_sends_.clear(); // "Reenviar" mandaria o texto de uma conta com o nome da outra
        extras_call_invite_ = CallInvite{};
    }
    std::lock_guard<std::mutex> lk(state_mtx_);
    pending_notifications_.clear();
    pending_flash_title_.clear();
    pending_flash_body_.clear();
    has_pending_flash_ = false;
}

bool ClientCore::PeekFailedSend(FailedSend& out) const {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    if (extras_failed_sends_.empty()) return false;
    out = extras_failed_sends_.front();
    return true;
}

void ClientCore::DropFailedSend() {
    std::lock_guard<std::mutex> lk(extras_rt_mtx_);
    if (!extras_failed_sends_.empty()) extras_failed_sends_.pop_front();
}

void ClientCore::RetryFailedSend() {
    FailedSend f;
    {
        std::lock_guard<std::mutex> lk(extras_rt_mtx_);
        if (extras_failed_sends_.empty()) return;
        f = extras_failed_sends_.front();
        extras_failed_sends_.pop_front();
    }
    SendChatMessage(f.guild_id, f.channel_id, f.content, f.reply_to_id); // se falhar de novo, volta para a fila
}

} // namespace velox
