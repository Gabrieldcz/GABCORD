// Soundboard no cliente: lista de sons do grupo, envio de som novo (Media Foundation -> Opus) e disparo na call.

#include "client/client_core.hpp"

#include <algorithm>

namespace velox {

void ClientCore::RequestSoundboard(uint64_t guild_id) {
    if (guild_id == 0) return;
    SendControl({{"type", "soundboard_list"}, {"guild_id", guild_id}});
}

bool ClientCore::HasSoundboardList(uint64_t guild_id) const {
    std::lock_guard<std::mutex> lk(sb_mtx_);
    return sb_lists_.count(guild_id) > 0;
}

std::vector<SoundboardSoundInfo> ClientCore::GetSoundboardSounds(uint64_t guild_id) const {
    std::lock_guard<std::mutex> lk(sb_mtx_);
    auto it = sb_lists_.find(guild_id);
    return it == sb_lists_.end() ? std::vector<SoundboardSoundInfo>{} : it->second;
}

bool ClientCore::AddSoundboardSound(uint64_t guild_id, const std::string& file_utf8, const std::string& name,
                                    const std::string& emoji, std::string& out_error) {
    out_error.clear();
    if (guild_id == 0) { out_error = "Abra um grupo primeiro."; return false; }
    if (name.empty()) { out_error = "Dê um nome para o som."; return false; }
    std::vector<float> pcm;
    if (!DecodeAudioFileToMono48k(file_utf8, kSoundClipMaxMs, pcm, out_error)) return false;
    const std::vector<uint8_t> clip = EncodeSoundClip(pcm);
    if (clip.empty()) { out_error = "Não consegui comprimir o som."; return false; }
    std::string req;
    {
        std::lock_guard<std::mutex> lk(sb_mtx_);
        req = "sb" + std::to_string(++sb_req_seq_) + "_" + std::to_string(NowSteadyMs());
        sb_pending_add_pcm_[req] = std::make_shared<const std::vector<float>>(std::move(pcm));
    }
    if (!SendControl({{"type", "soundboard_add"}, {"guild_id", guild_id}, {"client_req_id", req}, {"name", name},
                      {"emoji", emoji}, {"data_b64", SoundClipBase64Encode(clip.data(), clip.size())}})) {
        std::lock_guard<std::mutex> lk(sb_mtx_);
        sb_pending_add_pcm_.erase(req);
        out_error = "Sem conexão com o servidor.";
        return false;
    }
    return true;
}

void ClientCore::DeleteSoundboardSound(uint64_t guild_id, const std::string& sound_id) {
    SendControl({{"type", "soundboard_delete"}, {"guild_id", guild_id}, {"sound_id", sound_id}});
}

static std::string SoundboardResultText(AudioEngine::SoundboardResult r, uint32_t wait_ms) {
    switch (r) {
    case AudioEngine::SoundboardResult::Ok: return {};
    case AudioEngine::SoundboardResult::NotInCall: return "Entre numa call para tocar sons.";
    case AudioEngine::SoundboardResult::Muted: return "Você está mutado: desmute para tocar sons na call.";
    case AudioEngine::SoundboardResult::Cooldown: {
        const uint32_t s = (wait_ms + 999u) / 1000u;
        return "Calma! Espere " + std::to_string(std::max(1u, s)) + " s para tocar outro som.";
    }
    case AudioEngine::SoundboardResult::Empty: return "Esse som está vazio.";
    }
    return {};
}

std::string ClientCore::PlaySoundboard(uint64_t guild_id, const std::string& key) {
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
            // Ainda não baixado: confere as regras agora (para não baixar à toa) e toca quando chegar
            if (!audio_.IsCallActive()) return "Entre numa call para tocar sons.";
            if (audio_.IsMuted() || audio_.IsDeafened()) return "Você está mutado: desmute para tocar sons na call.";
            const uint32_t wait = audio_.SoundboardCooldownRemainingMs();
            if (wait > 0) return SoundboardResultText(AudioEngine::SoundboardResult::Cooldown, wait);
            {
                std::lock_guard<std::mutex> lk(sb_mtx_);
                sb_pending_play_id_ = key;
                sb_pending_play_ms_ = NowSteadyMs();
            }
            SendControl({{"type", "soundboard_get"}, {"guild_id", guild_id}, {"sound_id", key}});
            return {};
        }
    }
    uint32_t wait = 0;
    const auto r = audio_.PlaySoundboard(std::move(pcm), &wait);
    return SoundboardResultText(r, wait);
}

bool ClientCore::ConsumeSoundboardNotice(std::string& out_msg, bool& out_is_error) {
    std::lock_guard<std::mutex> lk(sb_mtx_);
    if (sb_notices_.empty()) return false;
    out_msg = std::move(sb_notices_.front().first);
    out_is_error = sb_notices_.front().second;
    sb_notices_.pop_front();
    return true;
}

void ClientCore::HandleSoundboardMessage(const std::string& type, const nlohmann::json& msg) {
    const uint64_t gid = msg.value("guild_id", uint64_t{0});

    if (type == "soundboard_list" || type == "soundboard_changed") {
        std::vector<SoundboardSoundInfo> sounds;
        if (msg.contains("sounds") && msg["sounds"].is_array()) {
            try {
                sounds = msg["sounds"].get<std::vector<SoundboardSoundInfo>>();
            } catch (...) {
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lk(sb_mtx_);
            auto& cur = sb_lists_[gid];
            // Solta da RAM o áudio de sons que foram apagados
            for (const auto& old : cur) {
                const bool still = std::any_of(sounds.begin(), sounds.end(),
                                               [&](const SoundboardSoundInfo& s) { return s.id == old.id; });
                if (!still) sb_pcm_cache_.erase(old.id);
            }
            cur = std::move(sounds);
        }
        BumpStateVersion();
        return;
    }

    if (type == "soundboard_add_result") {
        const std::string req = msg.value("client_req_id", std::string{});
        const bool ok = msg.value("ok", false);
        std::lock_guard<std::mutex> lk(sb_mtx_);
        auto pit = sb_pending_add_pcm_.find(req);
        if (ok && msg.contains("sound") && msg["sound"].is_object()) {
            const std::string id = msg["sound"].value("id", std::string{});
            if (pit != sb_pending_add_pcm_.end() && !id.empty()) sb_pcm_cache_[id] = pit->second;
            sb_notices_.emplace_back("Som \"" + msg["sound"].value("name", std::string{}) + "\" adicionado ao grupo!", false);
        } else {
            sb_notices_.emplace_back(msg.value("error", std::string{"O servidor recusou o som."}), true);
        }
        if (pit != sb_pending_add_pcm_.end()) sb_pending_add_pcm_.erase(pit);
        BumpStateVersion();
        return;
    }

    if (type == "soundboard_sound") {
        const std::string sid = msg.value("sound_id", std::string{});
        std::string raw;
        std::vector<float> pcm;
        const bool ok = msg.value("ok", false) &&
                        SoundClipBase64Decode(msg.value("data_b64", std::string{}), raw, kSoundClipMaxBytes) &&
                        DecodeSoundClip(reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), pcm);
        SoundPcm shared;
        bool play_now = false;
        {
            std::lock_guard<std::mutex> lk(sb_mtx_);
            if (ok) {
                // Cache pequeno: no máximo 32 sons decodificados na RAM (~10 MB no pior caso)
                if (sb_pcm_cache_.size() >= 32) sb_pcm_cache_.erase(sb_pcm_cache_.begin());
                shared = std::make_shared<const std::vector<float>>(std::move(pcm));
                sb_pcm_cache_[sid] = shared;
            }
            if (sb_pending_play_id_ == sid) {
                play_now = ok && (NowSteadyMs() - sb_pending_play_ms_) < 5000u;
                sb_pending_play_id_.clear();
                if (!ok) sb_notices_.emplace_back("Não consegui baixar esse som do servidor.", true);
            }
        }
        if (play_now) {
            uint32_t wait = 0;
            const auto r = audio_.PlaySoundboard(shared, &wait);
            const std::string why = SoundboardResultText(r, wait);
            if (!why.empty()) {
                std::lock_guard<std::mutex> lk(sb_mtx_);
                sb_notices_.emplace_back(why, true);
            }
        }
        BumpStateVersion();
        return;
    }
}

} // namespace velox
