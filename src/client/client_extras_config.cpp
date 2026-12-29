#include "client/client_extras_config.hpp"

#include "common/app_paths.hpp"
#include "common/chat_extras.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace velox {

std::string ExtrasConfig::DefaultPath() {
    return GetAppDataDirUtf8() + "\\recursos.json";
}

int ExtrasConfig::NotifyModeFor(uint64_t channel_id) const {
    auto it = channel_notify.find(channel_id);
    return it == channel_notify.end() ? kNotifyAll : it->second;
}

bool ExtrasConfig::Load(const std::string& path_in) {
    const std::string path = path_in.empty() ? DefaultPath() : path_in;
    if (RefuseRealUserDataInTestMode(path)) return false;
    std::ifstream f(PathFromUtf8(path), std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    const nlohmann::json j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;

    auto read_map = [&](const char* key, auto& out, auto conv) {
        out.clear();
        if (!j.contains(key) || !j[key].is_object()) return;
        for (auto it = j[key].begin(); it != j[key].end(); ++it) {
            try {
                const uint64_t id = std::stoull(it.key());
                if (id != 0 && it.value().is_number()) conv(id, it.value());
            } catch (...) {}
            if (out.size() >= 4096) break;
        }
    };
    read_map("channel_notify", channel_notify, [&](uint64_t id, const nlohmann::json& v) {
        const int m = std::clamp(v.get<int>(), 0, 2);
        if (m != kNotifyAll) channel_notify[id] = m;
    });
    read_map("last_read", last_read, [&](uint64_t id, const nlohmann::json& v) {
        last_read[id] = v.get<uint64_t>();
    });

    match_mode = j.value("match_mode", true);
    game_detect = j.value("game_detect", true);
    cs2_gsi = j.value("cs2_gsi", false);
    cs2_gsi_token = j.value("cs2_gsi_token", std::string{}).substr(0, 64);
    cs2_gsi_port = static_cast<uint16_t>(std::clamp(j.value("cs2_gsi_port", 0), 0, 65535));
    auto_away = j.value("auto_away", true);
    auto_away_minutes = static_cast<uint32_t>(std::clamp(j.value("auto_away_minutes", 10), 1, 120));
    start_minimized = j.value("start_minimized", true);
    ptt_release_ms = std::clamp(j.value("ptt_release_ms", 200), 0, 2000);
    ptt_beep = j.value("ptt_beep", false);
    streamer_mode = j.value("streamer_mode", false);

    sb_hotkeys.clear();
    if (j.contains("sb_hotkeys") && j["sb_hotkeys"].is_array()) {
        for (const auto& h : j["sb_hotkeys"]) {
            if (!h.is_object()) continue;
            SoundboardHotkey hk;
            hk.vk = std::clamp(h.value("vk", 0), 0, 255);
            hk.guild_id = h.value("guild_id", uint64_t{0});
            hk.sound_key = h.value("key", std::string{}).substr(0, 96);
            hk.label = h.value("label", std::string{}).substr(0, 64);
            if (hk.vk > 0 && !hk.sound_key.empty()) sb_hotkeys.push_back(std::move(hk));
            if (sb_hotkeys.size() >= 32) break;
        }
    }
    join_sound_key = j.value("join_sound_key", std::string{}).substr(0, 96);
    join_sound_guild = j.value("join_sound_guild", uint64_t{0});
    join_sound_label = j.value("join_sound_label", std::string{}).substr(0, 64);
    return true;
}

bool ExtrasConfig::Save(const std::string& path_in) const {
    return WriteFileAtomicUtf8(path_in.empty() ? DefaultPath() : path_in, ToText());
}

std::string ExtrasConfig::ToText() const {
    nlohmann::json cn = nlohmann::json::object();
    for (const auto& [id, m] : channel_notify) {
        if (m != kNotifyAll) cn[std::to_string(id)] = m;
    }
    nlohmann::json lr = nlohmann::json::object();
    for (const auto& [id, mid] : last_read) lr[std::to_string(id)] = mid;
    nlohmann::json hks = nlohmann::json::array();
    for (const auto& h : sb_hotkeys) {
        hks.push_back({{"vk", h.vk}, {"guild_id", h.guild_id}, {"key", h.sound_key}, {"label", h.label}});
    }
    const nlohmann::json j = {
        {"channel_notify", cn},
        {"last_read", lr},
        {"match_mode", match_mode},
        {"game_detect", game_detect},
        {"cs2_gsi", cs2_gsi},
        {"cs2_gsi_token", cs2_gsi_token},
        {"cs2_gsi_port", cs2_gsi_port},
        {"auto_away", auto_away},
        {"auto_away_minutes", auto_away_minutes},
        {"start_minimized", start_minimized},
        {"ptt_release_ms", ptt_release_ms},
        {"ptt_beep", ptt_beep},
        {"streamer_mode", streamer_mode},
        {"sb_hotkeys", hks},
        {"join_sound_key", join_sound_key},
        {"join_sound_guild", join_sound_guild},
        {"join_sound_label", join_sound_label},
    };
    return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
}

} // namespace velox
