#include "client/client_config.hpp"
#include "common/app_paths.hpp"
#include "common/nat_traversal.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#endif

namespace velox {

// Token de sessão e de renovação do login no client.json: cifrados com a DPAPI do Windows (só a mesma conta do Windows
// neste PC abre). Antes ficavam em texto puro: qualquer programa ou cópia da pasta levava a conta junto
namespace {
constexpr const char kProtectedPrefix[] = "dpapi1:";

std::string ToHex(const uint8_t* p, size_t n) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(kHex[p[i] >> 4]);
        out.push_back(kHex[p[i] & 15]);
    }
    return out;
}

bool FromHex(const std::string& s, size_t from, std::string& out) {
    if ((s.size() - from) % 2 != 0) return false;
    out.clear();
    out.reserve((s.size() - from) / 2);
    const auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = from; i + 1 < s.size(); i += 2) {
        const int hi = nib(s[i]), lo = nib(s[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}
} // namespace

std::string ProtectConfigSecret(const std::string& plain) {
    if (plain.empty()) return {};
#ifdef _WIN32
    DATA_BLOB in{static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
    DATA_BLOB out{};
    if (CryptProtectData(&in, L"GABCORD", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out) && out.pbData) {
        std::string r = std::string(kProtectedPrefix) + ToHex(out.pbData, out.cbData);
        LocalFree(out.pbData);
        return r;
    }
#endif
    return plain; // sem DPAPI (não acontece no Windows): fica como antes para não deslogar a pessoa a cada abertura
}

std::string UnprotectConfigSecret(const std::string& stored) {
    const size_t plen = sizeof(kProtectedPrefix) - 1;
    if (stored.compare(0, plen, kProtectedPrefix) != 0) return stored; // client.json antigo, em texto puro
#ifdef _WIN32
    std::string blob;
    if (!FromHex(stored, plen, blob) || blob.empty()) return {};
    DATA_BLOB in{static_cast<DWORD>(blob.size()), reinterpret_cast<BYTE*>(blob.data())};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out) || !out.pbData) {
        return {}; // copiado de outro PC/usuário: não abre, e a pessoa só precisa entrar de novo
    }
    std::string r(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return r;
#else
    return {};
#endif
}

bool HasSavedLocalServerFile(const std::string& state_path) {
    const std::string resolved = state_path.empty() ? GetServerStatePath() : state_path;
    std::ifstream f(PathFromUtf8(resolved), std::ios::binary);
    if (!f.is_open()) return false;
    try {
        nlohmann::json j;
        f >> j;
        return j.is_object() && j.contains("guilds") && j["guilds"].is_array() && !j["guilds"].empty();
    } catch (...) {
        return false;
    }
}

void ClientConfig::RememberServer(const std::string& name, const std::string& link, uint32_t accent_color) {
    if (link.empty()) return;
    InviteLinkData incoming{};
    const bool has_code = DecodeInviteLink(link, incoming) && !incoming.invite_code.empty();
    uint32_t preserved_color = accent_color & 0xFFFFFFu;
    std::string preserved_transport;
    bool preserved_pinned = false;

    recent_servers.erase(
        std::remove_if(recent_servers.begin(), recent_servers.end(),
                       [&](const SavedServerBookmark& b) {
                           bool match = (b.link == link);
                           if (!match && has_code) {
                               InviteLinkData existing{};
                               if (DecodeInviteLink(b.link, existing) &&
                                   !existing.invite_code.empty() &&
                                   existing.invite_code == incoming.invite_code) {
                                   match = true;
                               }
                           }
                           if (match) {
                               if (preserved_color == 0x5865F2u && b.accent_color != 0 && b.accent_color != 0x5865F2u) {
                                   preserved_color = b.accent_color;
                               }
                               if (preserved_transport.empty() && !b.last_transport.empty()) {
                                   preserved_transport = b.last_transport;
                               }
                               if (b.pinned) preserved_pinned = true;
                           }
                           return match;
                       }),
        recent_servers.end());

    SavedServerBookmark entry{};
    entry.name = name.empty() ? "Servidor GABCORD" : name;
    entry.link = link;
    entry.accent_color = preserved_color;
    entry.last_transport = preserved_transport;
    entry.pinned = preserved_pinned;

    // Insere no começo do seu grupo (fixados ficam no topo, não fixados logo depois dos fixados)
    auto insert_it = recent_servers.begin();
    if (!entry.pinned) {
        while (insert_it != recent_servers.end() && insert_it->pinned) {
            ++insert_it;
        }
    }
    recent_servers.insert(insert_it, std::move(entry));
    if (recent_servers.size() > 24) recent_servers.resize(24);
}

static bool BookmarkMatchesKey(const SavedServerBookmark& b, const std::string& code_or_link) {
    if (code_or_link.empty()) return false;
    if (b.link == code_or_link) return true;
    InviteLinkData bm_data{};
    if (DecodeInviteLink(b.link, bm_data) && !bm_data.invite_code.empty()) {
        if (bm_data.invite_code == code_or_link) return true;
        InviteLinkData key_data{};
        if (DecodeInviteLink(code_or_link, key_data) && !key_data.invite_code.empty() &&
            key_data.invite_code == bm_data.invite_code) {
            return true;
        }
    }
    return false;
}

void ClientConfig::SetServerTransport(const std::string& code_or_link, const std::string& transport) {
    if (code_or_link.empty()) return;
    for (auto& b : recent_servers) {
        if (BookmarkMatchesKey(b, code_or_link)) {
            b.last_transport = transport;
            return;
        }
    }
}

std::string ClientConfig::GetServerTransport(const std::string& code_or_link) const {
    if (code_or_link.empty()) return {};
    for (const auto& b : recent_servers) {
        if (BookmarkMatchesKey(b, code_or_link)) {
            return b.last_transport;
        }
    }
    return {};
}

void ClientConfig::TogglePinServer(const std::string& link) {
    if (link.empty()) return;
    for (auto& b : recent_servers) {
        if (b.link == link) {
            b.pinned = !b.pinned;
            break;
        }
    }
    std::stable_sort(recent_servers.begin(), recent_servers.end(),
                     [](const SavedServerBookmark& a, const SavedServerBookmark& b) {
                         return a.pinned > b.pinned;
                     });
}

void ClientConfig::RemoveSavedServer(const std::string& link) {
    if (link.empty()) return;
    recent_servers.erase(
        std::remove_if(recent_servers.begin(), recent_servers.end(),
                       [&](const SavedServerBookmark& b) { return b.link == link; }),
        recent_servers.end());
    if (last_invite_link == link) {
        last_invite_link.clear();
        if (active_server_mode == "remote") active_server_mode.clear();
    }
}

namespace {

// Tira os campos null de todos os objetos: um float NaN é salvo como null, e j.value() com null lança
// exceção, o que abortava o Load inteiro no primeiro campo assim (o resto ficava no padrão e o próximo
// Save apagava as preferências e a sessão). Sem o campo, value() usa o padrão só daquele item.
void DropNullFields(nlohmann::json& j) {
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end();) {
            if (it->is_null()) {
                it = j.erase(it);
            } else {
                DropNullFields(*it);
                ++it;
            }
        }
    } else if (j.is_array()) {
        for (auto& e : j) DropNullFields(e);
    }
}

} // namespace

bool ClientConfig::Load(const std::string& path) {
    const std::string resolved = path.empty() ? GetClientConfigPath() : path;
    if (RefuseRealUserDataInTestMode(resolved)) return false; // modo de teste: o client.json de quem usa o PC, nunca
    std::ifstream f(PathFromUtf8(resolved), std::ios::binary);
    if (!f.is_open()) {
        // client.json novo, mas se o usuário já tem um server_state.json local salvo, ativa a retomada automática!
        if (path.empty() && HasSavedLocalServerFile()) {
            auto_host_local = true;
            active_server_mode = "local";
        }
        return false;
    }
    try {
        nlohmann::json j;
        f >> j;
        if (!j.is_object()) return false;
        DropNullFields(j);
        username = j.value("username", username);
        accent_color = j.value("accent_color", accent_color) & 0xFFFFFFu;
        banner_color = j.value("banner_color", accent_color) & 0xFFFFFFu;
        custom_status = j.value("custom_status", custom_status);
        bio = j.value("bio", bio);
        saved_email = j.value("saved_email", saved_email);
        {
            // Cifrado que não abriu: guarda como veio (a gravação seguinte não apaga) e o app avisa
            const auto open_secret = [](const std::string& stored, std::string& plain, std::string& sealed) {
                plain = UnprotectConfigSecret(stored);
                sealed = (plain.empty() && stored.rfind(kProtectedPrefix, 0) == 0) ? stored : std::string{};
            };
            open_secret(j.value("session_token", session_token), session_token, sealed_session_token);
            open_secret(j.value("supabase_refresh_token", supabase_refresh_token), supabase_refresh_token,
                        sealed_refresh_token);
        }
        cached_account_id = j.value("cached_account_id", uint64_t{0});
        cached_cloud_uuid = j.value("cached_cloud_uuid", std::string{});
        cached_handle = j.value("cached_handle", std::string{});
        profile_uuid = j.value("profile_uuid", std::string{});
        profile_pending = j.value("profile_pending", false);
        cached_is_app_owner = j.value("cached_is_app_owner", false);
        last_host = j.value("last_host", last_host);
        last_port = j.value("last_port", last_port);
        host_port = j.value("host_port", host_port);
        host_server_name = j.value("host_server_name", host_server_name);
        custom_public_host = j.value("custom_public_host", custom_public_host);
        hotkey_mute_vk = j.value("hotkey_mute_vk", hotkey_mute_vk);
        hotkey_deafen_vk = j.value("hotkey_deafen_vk", hotkey_deafen_vk);
        hotkey_leave_call_vk = j.value("hotkey_leave_call_vk", hotkey_leave_call_vk);
        int loaded_ver = j.value("config_version", 0);
        config_version = 24;
        low_power_mode = j.value("low_power_mode", false);
        modo_leve = j.value("modo_leve", low_power_mode); // quem já usava o "Modo PC Fraco" continua com ele ligado
        modo_leve_com_jogo = j.value("modo_leve_com_jogo", true);
        // Migra de forma limpa as configs anteriores à v2.4 para que clicar no X minimize para a bandeja do sistema por padrão (comportamento do Discord)
        minimize_to_tray = (loaded_ver < 24) ? true : j.value("minimize_to_tray", true);
        presence_status = static_cast<PresenceStatus>(std::clamp(j.value("presence_status", 0), 0, 3));
        ui_theme = std::clamp(j.value("ui_theme", 0), 0, 3);
        ui_scale = std::clamp(j.value("ui_scale", 1.0f), 0.90f, 1.50f);
        chat_sounds_enabled = j.value("chat_sounds_enabled", true);
        sync_server_theme_colors = j.value("sync_server_theme_colors", true);

        peer_volumes.clear();
        if (j.contains("peer_volumes") && j["peer_volumes"].is_object()) {
            for (auto it = j["peer_volumes"].begin(); it != j["peer_volumes"].end(); ++it) {
                try {
                    uint64_t aid = std::stoull(it.key());
                    if (aid != 0 && it.value().is_number()) {
                        peer_volumes[aid] = std::clamp(it.value().get<float>(), 0.0f, 2.0f);
                    }
                } catch (...) {}
            }
        }
        peer_mutes.clear();
        if (j.contains("peer_mutes") && j["peer_mutes"].is_object()) {
            for (auto it = j["peer_mutes"].begin(); it != j["peer_mutes"].end(); ++it) {
                try {
                    uint64_t aid = std::stoull(it.key());
                    if (aid != 0 && it.value().is_boolean() && it.value().get<bool>()) {
                        peer_mutes[aid] = true;
                    }
                } catch (...) {}
            }
        }

        if (j.contains("auto_host_local")) {
            auto_host_local = j.value("auto_host_local", false);
        } else if (path.empty() && HasSavedLocalServerFile()) {
            // Migra os usuários que já tinham criado um servidor local antes da retomada automática!
            auto_host_local = true;
        }
        active_server_mode = j.value("active_server_mode", std::string{});
        last_invite_link = j.value("last_invite_link", std::string{});
        last_selected_guild_id = j.value("last_selected_guild_id", uint64_t{0});

        recent_servers.clear();
        if (j.contains("recent_servers") && j["recent_servers"].is_array()) {
            for (const auto& item : j["recent_servers"]) {
                if (!item.is_object()) continue;
                SavedServerBookmark bm;
                bm.name = item.value("name", std::string{"Servidor GABCORD"});
                bm.link = item.value("link", std::string{});
                bm.accent_color = item.value("accent_color", 0x5865F2u) & 0xFFFFFFu;
                bm.last_transport = item.value("last_transport", std::string{});
                bm.pinned = item.value("pinned", false);
                if (!bm.link.empty()) recent_servers.push_back(std::move(bm));
            }
            std::stable_sort(recent_servers.begin(), recent_servers.end(),
                             [](const SavedServerBookmark& a, const SavedServerBookmark& b) {
                                 return a.pinned > b.pinned;
                             });
        }
        if (active_server_mode.empty()) {
            if (!last_invite_link.empty()) active_server_mode = "remote";
            else if (auto_host_local) active_server_mode = "local";
            else if (!recent_servers.empty()) {
                active_server_mode = "remote";
                last_invite_link = recent_servers[0].link;
            }
        }

        if (j.contains("audio") && j["audio"].is_object()) {
            const auto& a = j["audio"];
            audio.capture_device_id = a.value("capture_device_id", audio.capture_device_id);
            audio.render_device_id = a.value("render_device_id", audio.render_device_id);
            audio.voice_bitrate_kbps = std::clamp(a.value("voice_bitrate_kbps", 96), 32, 128);
            audio.master_output_volume = std::clamp(a.value("master_output_volume", 1.0f), 0.0f, 1.5f);
            audio.stream_output_volume = std::clamp(a.value("stream_output_volume", 0.85f), 0.0f, 1.5f);
            audio.call_sounds_enabled = a.value("call_sounds_enabled", true);
            audio.call_sounds_volume = std::clamp(a.value("call_sounds_volume", 0.85f), 0.0f, 1.5f);
            audio.soundboard_volume = std::clamp(a.value("soundboard_volume", 0.8f), 0.0f, 1.5f);
            audio.ptt_virtual_key = a.value("ptt_virtual_key", 0x56);
            audio.echo_cancellation = a.value("echo_cancellation", false);
            audio.dsp.input_gain = std::clamp(a.value("input_gain", 1.0f), 0.0f, 3.0f);
            audio.dsp.high_pass_enabled = a.value("high_pass_enabled", true);
            audio.dsp.noise_suppression_enabled = a.value("noise_suppression_enabled", true);
            if (a.contains("noise_suppression_mode")) {
                audio.dsp.noise_suppression_mode = std::clamp(a.value("noise_suppression_mode", 1), 0, 2);
                audio.dsp.noise_suppression_enabled = (audio.dsp.noise_suppression_mode > 0);
            } else {
                audio.dsp.noise_suppression_mode = audio.dsp.noise_suppression_enabled ? 1 : 0;
            }
            audio.dsp.voice_clarity_eq_enabled = a.value("voice_clarity_eq_enabled", true);
            audio.dsp.agc_enabled = a.value("agc_enabled", true);
            audio.dsp.use_push_to_talk = a.value("use_push_to_talk", false);
            audio.dsp.auto_vad_sensitivity = a.value("auto_vad_sensitivity", false);
            audio.dsp.vad_threshold_db = std::clamp(a.value("vad_threshold_db", -42.0f), -70.0f, -10.0f);
            audio.dsp.vad_hold_ms = std::clamp(a.value("vad_hold_ms", 340.0f), 80.0f, 1200.0f);
        }
        if (j.contains("stream") && j["stream"].is_object()) {
            stream = j["stream"].get<StreamSettings>();
        }
        if (j.contains("camera") && j["camera"].is_object()) {
            const auto& c = j["camera"];
            camera.device_id = c.value("device_id", std::string{});
            camera.device_name = c.value("device_name", std::string{});
            camera.preset = std::clamp(c.value("preset", 1), 0, 2);
            camera.fps = std::clamp(c.value("fps", 30u), 15u, 30u);
        }
        return true;
    } catch (...) {
        // Arquivo existe mas está quebrado (queda de energia no meio da gravação, edição à mão): o próximo
        // Save vai regravar por cima com o padrão, então guarda uma cópia para dar para recuperar a sessão,
        // os servidores salvos e as preferências
        f.close();
        std::error_code ec;
        const std::filesystem::path src = PathFromUtf8(resolved);
        std::filesystem::path bad = src;
        bad += ".corrompido";
        std::filesystem::copy_file(src, bad, std::filesystem::copy_options::overwrite_existing, ec);
        AppendAppLog("[Config] client.json ilegível; cópia guardada em client.json.corrompido.");
        return false;
    }
}

bool ClientConfig::Save(const std::string& path) const {
    if (RefuseRealUserDataInTestMode(path.empty() ? GetClientConfigPath() : path)) return false;
    const std::string text = ToText();
    return !text.empty() && WriteFileAtomicUtf8(path.empty() ? GetClientConfigPath() : path, text);
}

std::string ClientConfig::ToText() const {
    try {
        nlohmann::json j;
        j["username"] = username;
        j["accent_color"] = accent_color;
        j["banner_color"] = banner_color;
        j["custom_status"] = custom_status;
        j["bio"] = bio;
        j["saved_email"] = saved_email;
        j["session_token"] = session_token.empty() ? sealed_session_token : ProtectConfigSecret(session_token);
        j["supabase_refresh_token"] =
            supabase_refresh_token.empty() ? sealed_refresh_token : ProtectConfigSecret(supabase_refresh_token);
        j["cached_account_id"] = cached_account_id;
        j["cached_cloud_uuid"] = cached_cloud_uuid;
        j["cached_handle"] = cached_handle;
        j["profile_uuid"] = profile_uuid;
        j["profile_pending"] = profile_pending;
        j["cached_is_app_owner"] = cached_is_app_owner;
        j["last_host"] = last_host;
        j["last_port"] = last_port;
        j["host_port"] = host_port;
        j["host_server_name"] = host_server_name;
        j["custom_public_host"] = custom_public_host;
        j["hotkey_mute_vk"] = hotkey_mute_vk;
        j["hotkey_deafen_vk"] = hotkey_deafen_vk;
        j["hotkey_leave_call_vk"] = hotkey_leave_call_vk;
        j["config_version"] = config_version;
        j["low_power_mode"] = low_power_mode;
        j["modo_leve"] = modo_leve;
        j["modo_leve_com_jogo"] = modo_leve_com_jogo;
        j["minimize_to_tray"] = minimize_to_tray;
        j["presence_status"] = static_cast<int>(presence_status);
        j["ui_theme"] = std::clamp(ui_theme, 0, 3);
        j["ui_scale"] = std::clamp(ui_scale, 0.90f, 1.50f);
        j["chat_sounds_enabled"] = chat_sounds_enabled;
        j["sync_server_theme_colors"] = sync_server_theme_colors;
        j["auto_host_local"] = auto_host_local;
        j["active_server_mode"] = active_server_mode;
        j["last_invite_link"] = last_invite_link;
        j["last_selected_guild_id"] = last_selected_guild_id;

        nlohmann::json pv = nlohmann::json::object();
        for (const auto& [aid, vol] : peer_volumes) {
            if (aid != 0) pv[std::to_string(aid)] = vol;
        }
        j["peer_volumes"] = std::move(pv);
        nlohmann::json pm = nlohmann::json::object();
        for (const auto& [aid, muted] : peer_mutes) {
            if (aid != 0 && muted) pm[std::to_string(aid)] = true;
        }
        j["peer_mutes"] = std::move(pm);

        nlohmann::json rec = nlohmann::json::array();
        for (const auto& bm : recent_servers) {
            rec.push_back({
                {"name", bm.name},
                {"link", bm.link},
                {"accent_color", bm.accent_color},
                {"last_transport", bm.last_transport},
                {"pinned", bm.pinned}
            });
        }
        j["recent_servers"] = std::move(rec);

        j["audio"] = {
            {"capture_device_id", audio.capture_device_id},
            {"render_device_id", audio.render_device_id},
            {"voice_bitrate_kbps", audio.voice_bitrate_kbps},
            {"master_output_volume", audio.master_output_volume},
            {"stream_output_volume", audio.stream_output_volume},
            {"call_sounds_enabled", audio.call_sounds_enabled},
            {"call_sounds_volume", audio.call_sounds_volume},
            {"soundboard_volume", audio.soundboard_volume},
            {"ptt_virtual_key", audio.ptt_virtual_key},
            {"echo_cancellation", audio.echo_cancellation},
            {"input_gain", audio.dsp.input_gain},
            {"high_pass_enabled", audio.dsp.high_pass_enabled},
            {"noise_suppression_enabled", audio.dsp.noise_suppression_enabled},
            {"noise_suppression_mode", audio.dsp.noise_suppression_mode},
            {"voice_clarity_eq_enabled", audio.dsp.voice_clarity_eq_enabled},
            {"agc_enabled", audio.dsp.agc_enabled},
            {"use_push_to_talk", audio.dsp.use_push_to_talk},
            {"auto_vad_sensitivity", audio.dsp.auto_vad_sensitivity},
            {"vad_threshold_db", audio.dsp.vad_threshold_db},
            {"vad_hold_ms", audio.dsp.vad_hold_ms}
        };
        j["stream"] = stream;
        j["camera"] = {
            {"device_id", camera.device_id},
            {"device_name", camera.device_name},
            {"preset", camera.preset},
            {"fps", camera.fps}
        };

        // replace: um texto com UTF-8 quebrado fazia o dump lançar e o client.json nunca mais era gravado
        return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
        return {};
    }
}

} // namespace velox
