// Recursos extras do núcleo do app: preferências em recursos.json, decisão de som/balão das mensagens
// e o resto dos complementos (jogo aberto, enquete, bot, ping da call...).
// Fica fora do client_core.cpp para não misturar com a parte de rede/stream.

#include "client/client_core.hpp"
#include "common/chat_extras.hpp"

#include <windows.h>

#include <algorithm>

namespace velox {

void ClientCore::InitExtras() {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    extras_.Load();
}

void ClientCore::ShutdownExtras() {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    if (extras_dirty_) {
        extras_.Save();
        extras_dirty_ = false;
    }
}

ExtrasConfig ClientCore::ExtrasSnapshot() const {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    return extras_;
}

void ClientCore::UpdateExtras(const std::function<void(ExtrasConfig&)>& fn, bool save_now) {
    if (!fn) return;
    std::lock_guard<std::mutex> lk(extras_mtx_);
    fn(extras_);
    if (save_now) {
        extras_.Save();
        extras_dirty_ = false;
    } else {
        extras_dirty_ = true;
    }
}

void ClientCore::FlushExtrasIfDirty() {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    if (!extras_dirty_) return;
    extras_.Save();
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

bool ClientCore::IsStreamerMode() const {
    std::lock_guard<std::mutex> lk(extras_mtx_);
    return extras_.streamer_mode;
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
    if (body.size() > 140) body = body.substr(0, 137) + "...";
    return body;
}

} // namespace velox
