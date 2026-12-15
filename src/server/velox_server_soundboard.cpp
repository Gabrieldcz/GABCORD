// Soundboard do grupo: sons personalizados (Opus mono curto) guardados no servidor e vistos por todos do grupo.
// Os sons tocam na call saindo do microfone de quem clicou (mixados no cliente); o servidor só guarda e distribui.

#include "server/velox_server.hpp"
#include "common/app_paths.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <system_error>

namespace velox {

namespace {

std::string CleanSoundName(const std::string& s, size_t max_chars) {
    std::string out;
    size_t chars = 0;
    for (size_t i = 0; i < s.size() && chars < max_chars;) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = 1;
        if (c >= 0xF0) len = 4;
        else if (c >= 0xE0) len = 3;
        else if (c >= 0xC0) len = 2;
        if (i + len > s.size()) break;
        if (len == 1 && (c < 0x20 || c == 0x7F)) { ++i; continue; }
        out.append(s, i, len);
        i += len;
        ++chars;
    }
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool IsHexId(const std::string& s) {
    if (s.size() != 16) return false;
    return std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

} // namespace

std::string VeloxServer::SoundboardDirLocked() const {
    return state_file_ + ".soundboard";
}

void VeloxServer::EnsureSoundboardLoadedLocked() {
    if (soundboard_loaded_) return;
    soundboard_loaded_ = true;
    soundboard_.clear();
    std::ifstream f(PathFromUtf8(state_file_ + ".soundboard.json"), std::ios::binary);
    if (!f.is_open()) return;
    bool bad = false;
    try {
        nlohmann::json j;
        f >> j;
        if (j.contains("guilds") && j["guilds"].is_object()) {
            for (auto it = j["guilds"].begin(); it != j["guilds"].end(); ++it) {
                const uint64_t gid = std::strtoull(it.key().c_str(), nullptr, 10);
                if (gid == 0 || !it.value().is_array()) continue;
                auto& vec = soundboard_[gid];
                for (const auto& sj : it.value()) try {
                    SoundboardSoundInfo si = sj.get<SoundboardSoundInfo>();
                    if (IsHexId(si.id)) vec.push_back(std::move(si));
                } catch (const std::exception&) {
                    bad = true; // um item ruim não leva os outros sons junto
                }
            }
        }
    } catch (...) {
        Log("[Soundboard] Índice corrompido; começando vazio.");
        soundboard_.clear();
        bad = true;
    }
    if (bad) { // a próxima gravação trocaria o arquivo: o original fica guardado para dar para recuperar
        std::error_code ec;
        std::filesystem::copy_file(PathFromUtf8(state_file_ + ".soundboard.json"),
                                   PathFromUtf8(state_file_ + ".soundboard.json.corrupt-" + std::to_string(NowEpochMs())), ec);
    }
}

void VeloxServer::SaveSoundboardIndexLocked() {
    nlohmann::json guilds = nlohmann::json::object();
    for (const auto& [gid, vec] : soundboard_) {
        if (vec.empty()) continue;
        guilds[std::to_string(gid)] = vec;
    }
    const std::string path = state_file_ + ".soundboard.json";
    const std::string payload =
        nlohmann::json{{"version", 1}, {"guilds", guilds}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    if (WriteFileAtomicUtf8(path, payload)) {
        soundboard_index_dirty_ = false;
        return;
    }
    // Fica marcado e a thread de manutenção tenta de novo (o som já está na memória e no disco)
    if (!soundboard_index_dirty_) Log("[Soundboard] ERRO: não consegui gravar o índice; vou tentar de novo.");
    soundboard_index_dirty_ = true;
}

void VeloxServer::DeleteSoundboardForGuildLocked(uint64_t guild_id) {
    EnsureSoundboardLoadedLocked();
    auto it = soundboard_.find(guild_id);
    if (it == soundboard_.end()) return;
    std::error_code ec;
    for (const auto& s : it->second) {
        std::filesystem::remove(PathFromUtf8(SoundboardDirLocked() + "/" + s.id + ".gsb"), ec);
    }
    soundboard_.erase(it);
    SaveSoundboardIndexLocked();
}

void VeloxServer::HandleSoundboardMessageLocked(const std::shared_ptr<ClientSession>& session, const std::string& type,
                                                const nlohmann::json& msg) {
    const uint64_t gid = msg.value("guild_id", uint64_t{0});
    auto git = guilds_.find(gid);
    if (git == guilds_.end() || !CanAccessGuildLocked(*session, gid)) {
        SendToClient(session, {{"type", "error"}, {"message", "Sem acesso a este grupo."}});
        return;
    }
    EnsureSoundboardLoadedLocked();
    auto& sounds = soundboard_[gid];
    const GuildInfo& ginfo = git->second.info;

    auto list_json = [&]() {
        return nlohmann::json{{"guild_id", gid}, {"sounds", sounds}};
    };
    auto broadcast_list = [&]() {
        nlohmann::json j = list_json();
        j["type"] = "soundboard_changed";
        BroadcastToGuildMembersLocked(gid, j);
    };

    if (type == "soundboard_list") {
        nlohmann::json j = list_json();
        j["type"] = "soundboard_list";
        SendToClient(session, j);
        return;
    }

    if (type == "soundboard_get") {
        const std::string sid = msg.value("sound_id", std::string{});
        auto sit = std::find_if(sounds.begin(), sounds.end(), [&](const SoundboardSoundInfo& s) { return s.id == sid; });
        if (sit == sounds.end()) {
            SendToClient(session, {{"type", "soundboard_sound"}, {"guild_id", gid}, {"sound_id", sid}, {"ok", false}});
            return;
        }
        std::ifstream f(PathFromUtf8(SoundboardDirLocked() + "/" + sid + ".gsb"), std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        uint32_t dur = 0;
        const bool ok = !data.empty() &&
                        ValidateSoundClip(reinterpret_cast<const uint8_t*>(data.data()), data.size(), dur);
        SendToClient(session, {
            {"type", "soundboard_sound"}, {"guild_id", gid}, {"sound_id", sid}, {"ok", ok},
            {"data_b64", ok ? SoundClipBase64Encode(reinterpret_cast<const uint8_t*>(data.data()), data.size()) : std::string{}}
        });
        return;
    }

    if (type == "soundboard_add") {
        const std::string req = TruncateUtf8(msg.value("client_req_id", std::string{}), 40);
        auto fail = [&](const std::string& why) {
            SendToClient(session, {{"type", "soundboard_add_result"}, {"guild_id", gid}, {"client_req_id", req},
                                   {"ok", false}, {"error", why}});
        };
        // Quem pode falar e mandar mensagem no grupo pode adicionar som
        if (session->authenticated &&
            (!GuildMemberHasPermission(ginfo, session->account_id, session->info.is_app_owner, Perm_SendMessages) ||
             !GuildMemberHasPermission(ginfo, session->account_id, session->info.is_app_owner, Perm_ConnectVoice))) {
            fail("Sem permissão para adicionar sons neste grupo.");
            return;
        }
        const std::string name = CleanSoundName(msg.value("name", std::string{}), 24);
        const std::string emoji = CleanSoundName(msg.value("emoji", std::string{}), 2);
        if (name.empty()) { fail("Dê um nome para o som."); return; }
        if (sounds.size() >= kSoundboardMaxPerGuild) {
            fail("O soundboard do grupo está cheio (" + std::to_string(kSoundboardMaxPerGuild) + " sons).");
            return;
        }
        std::string raw;
        uint32_t dur = 0;
        if (!SoundClipBase64Decode(msg.value("data_b64", std::string{}), raw, kSoundClipMaxBytes) ||
            !ValidateSoundClip(reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), dur)) {
            fail("Arquivo de som inválido (máximo de 5 s).");
            return;
        }
        SoundboardSoundInfo si;
        {
            static std::mt19937_64 rng{std::random_device{}()};
            char hex[17];
            std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(rng()));
            si.id = hex;
        }
        si.name = name;
        si.emoji = emoji;
        si.owner_account_id = session->account_id;
        si.owner_peer_id = session->account_id == 0 ? session->peer_id : 0u;
        si.owner_name = session->info.username;
        si.duration_ms = dur;
        si.created_ms = NowEpochMs();

        std::error_code ec;
        std::filesystem::create_directories(PathFromUtf8(SoundboardDirLocked()), ec);
        {
            std::ofstream f(PathFromUtf8(SoundboardDirLocked() + "/" + si.id + ".gsb"), std::ios::binary | std::ios::trunc);
            if (!f.is_open() || !f.write(raw.data(), static_cast<std::streamsize>(raw.size()))) {
                fail("O servidor não conseguiu salvar o som.");
                return;
            }
        }
        sounds.push_back(si);
        SaveSoundboardIndexLocked();
        SendToClient(session, {{"type", "soundboard_add_result"}, {"guild_id", gid}, {"client_req_id", req},
                               {"ok", true}, {"sound", si}});
        broadcast_list();
        Log("[Soundboard] " + si.owner_name + " adicionou \"" + si.name + "\" (guild " + std::to_string(gid) + ")");
        return;
    }

    if (type == "soundboard_delete") {
        const std::string sid = msg.value("sound_id", std::string{});
        auto sit = std::find_if(sounds.begin(), sounds.end(), [&](const SoundboardSoundInfo& s) { return s.id == sid; });
        if (sit == sounds.end()) return;
        const bool own = (sit->owner_account_id != 0 && sit->owner_account_id == session->account_id) ||
                         (sit->owner_account_id == 0 && session->account_id == 0 && sit->owner_peer_id == session->peer_id);
        const bool can_manage = session->info.is_app_owner ||
                                GuildMemberHasPermission(ginfo, session->account_id, session->info.is_app_owner, Perm_ManageMessages);
        if (!own && !can_manage) {
            SendToClient(session, {{"type", "error"}, {"message", "Sem permissão para apagar este som."}});
            return;
        }
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(SoundboardDirLocked() + "/" + sid + ".gsb"), ec);
        sounds.erase(sit);
        SaveSoundboardIndexLocked();
        broadcast_list();
        return;
    }
}

} // namespace velox
