#pragma once

#include "audio/wasapi_audio.hpp"
#include "common/types.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace velox {

struct SavedServerBookmark {
    std::string name;
    std::string link;
    uint32_t accent_color = 0x5865F2;
    std::string last_transport; // "", "direct", "p2p", "relay"
    bool pinned = false;
};

// Returns true if %LOCALAPPDATA%\GABCORD\server_state.json exists and contains >= 1 saved guild.
bool HasSavedLocalServerFile(const std::string& state_path = "");

struct ClientConfig {
    std::string username = "Player";
    uint32_t accent_color = 0x5865F2;
    uint32_t banner_color = 0x5865F2;
    std::string custom_status;
    std::string bio;
    std::string saved_email;
    std::string session_token;
    std::string supabase_refresh_token;
    // Cached authenticated account identity for instant 0ms startup into main app
    uint64_t cached_account_id = 0;
    std::string cached_cloud_uuid;
    std::string cached_handle;
    bool cached_is_app_owner = false;
    std::string last_host = "127.0.0.1";
    uint16_t last_port = kDefaultPort;
    uint16_t host_port = kDefaultPort;
    std::string host_server_name = "GABCORD Squad";
    std::string custom_public_host; // Optional domain/relay host override

    // Seamless Discord-like auto-open & auto-reconnect persistence
    bool auto_host_local = false;
    std::string active_server_mode; // "", "local", or "remote"
    std::string last_invite_link;   // Full gabcord://join/... link of last joined remote server
    uint64_t last_selected_guild_id = 0;

    // Performance, tray, presence & appearance preferences (v2.0 / v2.4)
    int config_version = 24;
    bool low_power_mode = false;
    bool minimize_to_tray = true;
    PresenceStatus presence_status = PresenceStatus::Online;
    int ui_theme = 0;                    // 0=Obsidian, 1=Midnight AMOLED, 2=Nordic Slate, 3=Crimson Dark
    float ui_scale = 1.0f;               // 0.90f .. 1.20f user UI zoom multiplier
    bool chat_sounds_enabled = true;     // Independent notification sound for incoming chat messages
    bool sync_server_theme_colors = true; // Sync un-pictured server icons & fades with active theme accent

    AudioEngineSettings audio{};
    StreamSettings stream{};

    int hotkey_mute_vk = 0x78;       // F9
    int hotkey_deafen_vk = 0x79;     // F10
    int hotkey_leave_call_vk = 0;    // Unbound by default

    // Persistent per-account audio preferences (account_id -> volume [0..2] / local mute)
    std::unordered_map<uint64_t, float> peer_volumes;
    std::unordered_map<uint64_t, bool> peer_mutes;

    std::vector<SavedServerBookmark> recent_servers;

    void RememberServer(const std::string& name, const std::string& link, uint32_t accent_color = 0x5865F2);
    void SetServerTransport(const std::string& code_or_link, const std::string& transport);
    std::string GetServerTransport(const std::string& code_or_link) const;
    void TogglePinServer(const std::string& link);
    void RemoveSavedServer(const std::string& link);
    bool Load(const std::string& path = "");
    bool Save(const std::string& path = "") const;
};

} // namespace velox
