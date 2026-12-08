// Mensagens dos recursos extras: atividade ("Jogando CS2"), ping na call, "chamar a galera pra call",
// voto em enquete e os botões do card do GABBOT. Tudo com limite de tamanho/frequência e checagem de
// grupo/canal/permissão. Chamado com state_mtx_ travado.

#include "server/velox_server.hpp"
#include "common/chat_extras.hpp"

#include <algorithm>
#include <chrono>

namespace velox {

namespace {

uint32_t ExtrasNowMs() {
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

} // namespace

VeloxServer::ExtrasSessionState& VeloxServer::ExtrasStateLocked(uint32_t peer_id) {
    // Limpa de vez em quando o estado de quem já saiu (o mapa nunca cresce sem limite)
    if (extras_sessions_.size() > sessions_.size() * 2 + 32) {
        for (auto it = extras_sessions_.begin(); it != extras_sessions_.end();) {
            if (sessions_.count(it->first) == 0) it = extras_sessions_.erase(it);
            else ++it;
        }
    }
    return extras_sessions_[peer_id];
}

bool VeloxServer::HandleExtrasMessageLocked(const std::shared_ptr<ClientSession>& session, const std::string& type,
                                            const nlohmann::json& msg) {
    if (type != "set_activity" && type != "voice_ping" && type != "call_ping" && type != "poll_vote" &&
        type != "bot_control") {
        return false;
    }
    const uint32_t now = ExtrasNowMs();
    ExtrasSessionState& st = ExtrasStateLocked(session->peer_id);

    // "Jogando CS2 — Mirage 7x5": no máximo 6 trocas por minuto, 64 bytes, sem quebra de linha
    if (type == "set_activity") {
        if (!msg.contains("activity") || !msg["activity"].is_string()) return true;
        const std::string act = SanitizeActivity(msg["activity"].get<std::string>());
        if (act == session->info.activity) return true;
        if (!st.activity_rl.Allow(now)) return true;
        session->info.activity = act;
        BroadcastPeerUpdateLocked(session->info);
        return true;
    }

    // Ping da pessoa na call: só repassa quando muda de verdade e no máximo a cada 10 s
    if (type == "voice_ping") {
        if (session->info.voice_channel_id == 0 || !msg.contains("ms") || !msg["ms"].is_number()) return true;
        const int ms = std::clamp(msg["ms"].get<int>(), 1, 9999);
        const int old = session->info.ping_ms;
        const int diff = std::abs(ms - old);
        const bool big_change = old == 0 || diff >= std::max(25, old / 4);
        if (!big_change && static_cast<uint32_t>(now - st.last_ping_broadcast_ms) < 60000u) return true;
        if (st.last_ping_broadcast_ms != 0 && static_cast<uint32_t>(now - st.last_ping_broadcast_ms) < 10000u) return true;
        st.last_ping_broadcast_ms = now == 0 ? 1 : now;
        session->info.ping_ms = static_cast<uint16_t>(ms);
        BroadcastPeerUpdateLocked(session->info);
        return true;
    }

    // "Chamar a galera pra call": avisa quem está online no grupo e fora da call. 1 vez a cada 2 min por pessoa.
    if (type == "call_ping") {
        const uint64_t gid = session->info.voice_guild_id;
        const uint64_t vcid = session->info.voice_channel_id;
        if (gid == 0 || vcid == 0 || !CanAccessGuildLocked(*session, gid)) {
            SendToClient(session, {{"type", "call_ping_result"}, {"ok", false}, {"message", "Entre num canal de voz primeiro."}});
            return true;
        }
        const uint64_t key = session->account_id != 0 ? session->account_id : (0x8000000000000000ull | session->peer_id);
        auto& last = call_ping_last_ms_[key];
        if (last != 0 && static_cast<uint32_t>(now - last) < 120000u) {
            const uint32_t left_s = (120000u - static_cast<uint32_t>(now - last) + 999u) / 1000u;
            SendToClient(session, {{"type", "call_ping_result"}, {"ok", false},
                                   {"message", "Espere " + std::to_string(left_s) + " s para chamar de novo."}});
            return true;
        }
        last = now == 0 ? 1 : now;
        if (call_ping_last_ms_.size() > 4096) call_ping_last_ms_.clear();

        auto git = guilds_.find(gid);
        if (git == guilds_.end()) return true;
        std::string ch_name;
        for (const auto& ch : git->second.info.channels) {
            if (ch.id == vcid) { ch_name = ch.name; break; }
        }
        const nlohmann::json invite = {
            {"type", "call_invite"}, {"guild_id", gid}, {"channel_id", vcid}, {"channel_name", ch_name},
            {"guild_name", git->second.info.name}, {"from_name", session->info.username}, {"from_id", session->peer_id}};
        int sent = 0;
        std::unordered_set<uint64_t> counted; // a mesma pessoa no PC e no celular conta uma vez só
        for (const auto& [pid, s] : sessions_) {
            if (pid == session->peer_id || !s->alive.load()) continue;
            // O próprio dono do chamado no outro aparelho (PC/celular) não recebe o balão
            if (session->account_id != 0 && s->account_id == session->account_id) continue;
            if (!s->authenticated && !allow_guests_for_testing_) continue;
            if (s->info.voice_channel_id == vcid) continue; // já está na call
            if (s->info.presence == PresenceStatus::Dnd || s->info.presence == PresenceStatus::Invisible) continue;
            if (!CanAccessGuildLocked(*s, gid)) continue;
            SendToClient(s, invite);
            if (s->account_id == 0 || counted.insert(s->account_id).second) ++sent;
        }
        SendToClient(session, {{"type", "call_ping_result"}, {"ok", true}, {"count", sent},
                               {"message", sent > 0 ? "Chamei " + std::to_string(sent) + " pessoa(s) pra call."
                                                    : std::string("Ninguém online fora da call agora.")}});
        return true;
    }

    // Voto em enquete: um voto por pessoa (trocar de opção tira o voto anterior; clicar de novo tira o voto)
    if (type == "poll_vote") {
        const uint64_t gid = msg.value("guild_id", uint64_t{0});
        const uint64_t cid = msg.value("channel_id", uint64_t{0});
        const uint64_t mid = msg.value("message_id", uint64_t{0});
        const int opt = msg.contains("option") && msg["option"].is_number_integer() ? msg["option"].get<int>() : -1;
        if (mid == 0 || opt < 0 || GuildOfChannelLocked(cid) != gid || !CanAccessGuildLocked(*session, gid)) return true;
        if (!st.vote_rl.Allow(now)) return true;
        auto cit = channel_messages_.find(cid);
        if (cit == channel_messages_.end()) return true;
        const uint64_t actor_id = (session->account_id != 0)
            ? session->account_id
            : (0x8000000000000000ull | static_cast<uint64_t>(session->peer_id));
        for (auto& m : cit->second) {
            if (m.id != mid) continue;
            PollSpec ps;
            std::string err;
            if (!ParsePollCommand(m.content, ps, err) || !err.empty()) return true;
            if (static_cast<size_t>(opt) >= ps.options.size()) return true;
            const std::string key = PollVoteKey(static_cast<size_t>(opt));
            bool had_this = false;
            for (auto rit = m.reactions.begin(); rit != m.reactions.end();) {
                if (PollOptionFromKey(rit->emoji) >= 0) {
                    auto ait = std::find(rit->actor_ids.begin(), rit->actor_ids.end(), actor_id);
                    if (ait != rit->actor_ids.end()) {
                        if (rit->emoji == key) had_this = true;
                        rit->actor_ids.erase(ait);
                    }
                }
                if (rit->actor_ids.empty()) rit = m.reactions.erase(rit);
                else ++rit;
            }
            if (!had_this) {
                auto rit = std::find_if(m.reactions.begin(), m.reactions.end(),
                                        [&](const MessageReaction& r) { return r.emoji == key; });
                if (rit == m.reactions.end()) {
                    if (m.reactions.size() >= 24) return true;
                    MessageReaction nr;
                    nr.emoji = key;
                    nr.actor_ids.push_back(actor_id);
                    m.reactions.push_back(std::move(nr));
                } else if (rit->actor_ids.size() < 512) {
                    rit->actor_ids.push_back(actor_id);
                }
            }
            QueueCloudMessageDirtyLocked(gid, cid, m, false);
            MarkStateDirtyLocked();
            BroadcastToGuildMembersLocked(gid, nlohmann::json{
                {"type", "message_updated"}, {"guild_id", gid}, {"channel_id", cid}, {"message", m}});
            return true;
        }
        return true;
    }

    // Botões do card "Tocando agora": mesmas regras dos comandos do chat (precisa estar na call do bot)
    if (type == "bot_control") {
        const uint64_t gid = msg.value("guild_id", uint64_t{0});
        if (gid == 0 || !CanAccessGuildLocked(*session, gid)) return true;
        if (!st.bot_rl.Allow(now)) return true;
        const std::string action = msg.value("action", std::string{});
        ParsedBotCommand cmd;
        if (action == "pause") cmd.cmd = BotCmd::Pause;
        else if (action == "resume") cmd.cmd = BotCmd::Resume;
        else if (action == "skip") cmd.cmd = BotCmd::Skip;
        else if (action == "stop") cmd.cmd = BotCmd::Stop;
        else if (action == "volume") {
            cmd.cmd = BotCmd::Volume;
            const int v = msg.contains("volume") && msg["volume"].is_number() ? msg["volume"].get<int>() : -1;
            if (v < 0) return true;
            cmd.volume = std::clamp(v, 0, kMusicBotMaxVolume);
        } else {
            return true;
        }
        const uint64_t text_cid = MusicBotTextChannelLocked(gid);
        HandleMusicBotCommandLocked(session, gid, text_cid, cmd);
        return true;
    }
    return true;
}

} // namespace velox
