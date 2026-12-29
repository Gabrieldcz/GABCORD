#include "common/protocol.hpp"
#include "common/app_paths.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <unordered_map>

namespace velox {

namespace {

template <typename T>
void WriteLE(uint8_t* dst, T v) {
    std::memcpy(dst, &v, sizeof(T));
}

template <typename T>
T ReadLE(const uint8_t* src) {
    T v{};
    std::memcpy(&v, src, sizeof(T));
    return v;
}

} // namespace

void ResolvePresetDimensions(ResolutionPreset preset, uint32_t native_w, uint32_t native_h,
                             uint32_t& out_w, uint32_t& out_h) {
    switch (preset) {
        case ResolutionPreset::HD_720p:   out_w = 1280; out_h = 720;  break;
        case ResolutionPreset::FHD_1080p: out_w = 1920; out_h = 1080; break;
        case ResolutionPreset::QHD_1440p: out_w = 2560; out_h = 1440; break;
        case ResolutionPreset::UHD_4K:    out_w = 3840; out_h = 2160; break;
        case ResolutionPreset::Native:
        default:
            out_w = (native_w >= 320 && native_w <= 7680) ? native_w : 1920;
            out_h = (native_h >= 240 && native_h <= 4320) ? native_h : 1080;
            break;
    }
    // NV12 e os encoders de hardware exigem dimensões pares
    out_w &= ~1u;
    out_h &= ~1u;
}

uint32_t RecommendedBitrateKbps(ResolutionPreset preset, uint32_t fps, VideoCodec codec) {
    uint32_t base_60 = 8000;
    switch (preset) {
        case ResolutionPreset::HD_720p:   base_60 = 4500;  break;
        case ResolutionPreset::FHD_1080p: base_60 = 9000;  break;
        case ResolutionPreset::QHD_1440p: base_60 = 16000; break;
        case ResolutionPreset::UHD_4K:    base_60 = 28000; break;
        case ResolutionPreset::Native:    base_60 = 12000; break;
    }
    double fps_scale = 1.0;
    if (fps <= 30) fps_scale = 0.65;
    else if (fps <= 60) fps_scale = 1.0;
    else if (fps <= 90) fps_scale = 1.35;
    else fps_scale = 1.65; // 120 fps

    double codec_scale = (codec == VideoCodec::HEVC) ? 0.78 : 1.0;
    uint32_t kbps = static_cast<uint32_t>(base_60 * fps_scale * codec_scale);
    return std::clamp(kbps, 1500u, 80000u);
}

const char* ResolutionPresetLabel(ResolutionPreset preset) {
    switch (preset) {
        case ResolutionPreset::HD_720p:   return "HD (720p)";
        case ResolutionPreset::FHD_1080p: return "Full HD (1080p)";
        case ResolutionPreset::QHD_1440p: return "2K / QHD (1440p)";
        case ResolutionPreset::UHD_4K:    return "4K / UHD (2160p)";
        case ResolutionPreset::Native:    return "Nativo (Monitor)";
    }
    return "Full HD (1080p)";
}

const char* VideoCodecLabel(VideoCodec codec) {
    switch (codec) {
        case VideoCodec::H264: return "H.264";
        case VideoCodec::HEVC: return "HEVC (H.265)";
    }
    return "H.264";
}

std::string FormatStreamBadge(const StreamSettings& s) {
    std::string res;
    if (s.height >= 2160) res = "4K";
    else if (s.height >= 1440) res = "2K";
    else if (s.height >= 1080) res = "1080p";
    else if (s.height >= 720) res = "720p";
    else res = std::to_string(s.height) + "p";
    return res + " " + std::to_string(s.fps) + "fps";
}

// Helpers de cargos e permissões
std::vector<const RoleInfo*> GetMemberRolesSorted(const GuildInfo& guild, uint64_t account_id) {
    std::vector<const RoleInfo*> out;
    if (account_id == 0) return out;
    for (const auto& mr : guild.member_roles) {
        if (mr.account_id != account_id) continue;
        for (uint64_t rid : mr.role_ids) {
            for (const auto& r : guild.roles) {
                if (r.id == rid && !r.is_default) {
                    out.push_back(&r);
                    break;
                }
            }
        }
        break;
    }
    std::sort(out.begin(), out.end(), [](const RoleInfo* a, const RoleInfo* b) {
        if (a->position != b->position) return a->position > b->position;
        return a->id < b->id;
    });
    return out;
}

uint32_t ComputeGuildPermissions(const GuildInfo& guild, uint64_t account_id, bool is_app_owner) {
    if (is_app_owner) return kAllRolePerms;
    if (account_id != 0 && guild.owner_account_id != 0 && account_id == guild.owner_account_id) {
        return kAllRolePerms;
    }
    uint32_t perms = 0;
    bool has_default = false;
    for (const auto& r : guild.roles) {
        if (r.is_default) {
            perms |= r.permissions;
            has_default = true;
        }
    }
    if (!has_default) perms = kDefaultEveryonePerms;

    auto assigned = GetMemberRolesSorted(guild, account_id);
    for (const RoleInfo* r : assigned) {
        perms |= r->permissions;
    }
    if (perms & Perm_Administrator) return kAllRolePerms;
    return perms;
}

bool GuildMemberHasPermission(const GuildInfo& guild, uint64_t account_id, bool is_app_owner, uint32_t perm) {
    if (is_app_owner) return true;
    uint32_t p = ComputeGuildPermissions(guild, account_id, false);
    return (p & Perm_Administrator) != 0 || (p & perm) == perm;
}

int32_t GetHighestRolePosition(const GuildInfo& guild, uint64_t account_id, bool is_app_owner) {
    if (is_app_owner) return INT32_MAX;
    if (account_id != 0 && guild.owner_account_id != 0 && account_id == guild.owner_account_id) {
        return INT32_MAX - 1;
    }
    int32_t best = 0;
    for (const RoleInfo* r : GetMemberRolesSorted(guild, account_id)) {
        if (r->position > best) best = r->position;
    }
    return best;
}

bool CanModerateTarget(const GuildInfo& guild, uint64_t actor_account_id, bool actor_is_owner,
                       uint64_t target_account_id, bool target_is_owner, uint32_t required_perm) {
    // REGRA ABSOLUTA: o dono do app NUNCA pode ser moderado por mais ninguém!
    if (target_is_owner && !actor_is_owner) return false;
    // O dono do app pode moderar qualquer um, sem condição!
    if (actor_is_owner) return true;
    if (actor_account_id == 0 || actor_account_id == target_account_id) return false;
    if (!GuildMemberHasPermission(guild, actor_account_id, false, required_perm)) return false;

    int32_t actor_pos = GetHighestRolePosition(guild, actor_account_id, false);
    int32_t target_pos = GetHighestRolePosition(guild, target_account_id, false);
    return actor_pos > target_pos;
}

uint32_t ResolveMemberDisplayColor(const GuildInfo& guild, uint64_t account_id, bool is_app_owner, uint32_t accent_color) {
    if (is_app_owner) return 0xF5B73Bu; // Dourado discreto de assinatura do dono do app
    for (const RoleInfo* r : GetMemberRolesSorted(guild, account_id)) {
        if (r->color != 0 && r->color != 0x99AAB5u) {
            return r->color;
        }
    }
    return accent_color;
}

uint32_t ResolveMemberDisplayColor(const GuildInfo& guild, const PeerInfo& peer) {
    return ResolveMemberDisplayColor(guild, peer.account_id, peer.is_app_owner, peer.accent_color);
}

// Conversões de JSON
void to_json(nlohmann::json& j, const RoleInfo& r) {
    j = nlohmann::json{
        {"id", r.id},
        {"name", r.name},
        {"color", r.color},
        {"position", r.position},
        {"permissions", r.permissions},
        {"hoist", r.hoist},
        {"is_default", r.is_default}
    };
}

void from_json(const nlohmann::json& j, RoleInfo& r) {
    r.id = j.value("id", uint64_t{0});
    r.name = j.value("name", std::string{});
    r.color = j.value("color", 0x99AAB5u) & 0xFFFFFFu;
    r.position = j.value("position", 0);
    r.permissions = j.value("permissions", 0u);
    r.hoist = j.value("hoist", false);
    r.is_default = j.value("is_default", false);
}

void to_json(nlohmann::json& j, const MemberRoleEntry& m) {
    j = nlohmann::json{
        {"account_id", m.account_id},
        {"role_ids", m.role_ids}
    };
}

void from_json(const nlohmann::json& j, MemberRoleEntry& m) {
    m.account_id = j.value("account_id", uint64_t{0});
    if (j.contains("role_ids") && j["role_ids"].is_array()) {
        m.role_ids = j["role_ids"].get<std::vector<uint64_t>>();
    } else {
        m.role_ids.clear();
    }
}

void to_json(nlohmann::json& j, const BannedMemberInfo& b) {
    j = nlohmann::json{
        {"account_id", b.account_id},
        {"handle", b.handle},
        {"display_name", b.display_name},
        {"reason", b.reason}
    };
}

void from_json(const nlohmann::json& j, BannedMemberInfo& b) {
    b.account_id = j.value("account_id", uint64_t{0});
    b.handle = j.value("handle", std::string{});
    b.display_name = j.value("display_name", std::string{});
    b.reason = j.value("reason", std::string{});
}

void to_json(nlohmann::json& j, const AccountProfile& a) {
    j = nlohmann::json{
        {"account_id", a.account_id},
        {"cloud_uuid", a.cloud_uuid},
        {"email", a.email},
        {"handle", a.handle},
        {"display_name", a.display_name},
        {"email_verified", a.email_verified},
        {"is_app_owner", a.is_app_owner},
        {"has_google", a.has_google}
    };
}

void from_json(const nlohmann::json& j, AccountProfile& a) {
    a.account_id = j.value("account_id", uint64_t{0});
    a.cloud_uuid = j.value("cloud_uuid", std::string{});
    a.email = j.value("email", std::string{});
    a.handle = j.value("handle", std::string{});
    a.display_name = j.value("display_name", std::string{});
    a.email_verified = j.value("email_verified", false);
    a.is_app_owner = j.value("is_app_owner", false);
    a.has_google = j.value("has_google", false);
}

void to_json(nlohmann::json& j, const FriendEntry& f) {
    j = nlohmann::json{
        {"account_id", f.account_id},
        {"cloud_uuid", f.cloud_uuid},
        {"handle", f.handle},
        {"display_name", f.display_name},
        {"accent_color", f.accent_color},
        {"banner_color", f.banner_color},
        {"custom_status", f.custom_status},
        {"bio", f.bio},
        {"avatar_hash", f.avatar_hash},
        {"banner_hash", f.banner_hash},
        {"online", f.online},
        {"is_app_owner", f.is_app_owner}
    };
}

void from_json(const nlohmann::json& j, FriendEntry& f) {
    f.account_id = j.value("account_id", uint64_t{0});
    f.cloud_uuid = j.value("cloud_uuid", std::string{});
    f.handle = j.value("handle", std::string{});
    f.display_name = j.value("display_name", std::string{});
    f.accent_color = j.value("accent_color", 0x5865F2u) & 0xFFFFFFu;
    f.banner_color = j.value("banner_color", f.accent_color) & 0xFFFFFFu;
    f.custom_status = j.value("custom_status", std::string{});
    f.bio = j.value("bio", std::string{});
    f.avatar_hash = j.value("avatar_hash", std::string{});
    f.banner_hash = j.value("banner_hash", std::string{});
    f.online = j.value("online", false);
    f.is_app_owner = j.value("is_app_owner", false);
}

void to_json(nlohmann::json& j, const FriendRequestEntry& fr) {
    j = nlohmann::json{
        {"account_id", fr.account_id},
        {"cloud_uuid", fr.cloud_uuid},
        {"handle", fr.handle},
        {"display_name", fr.display_name},
        {"accent_color", fr.accent_color},
        {"avatar_hash", fr.avatar_hash},
        {"incoming", fr.incoming}
    };
}

void from_json(const nlohmann::json& j, FriendRequestEntry& fr) {
    fr.account_id = j.value("account_id", uint64_t{0});
    fr.cloud_uuid = j.value("cloud_uuid", std::string{});
    fr.handle = j.value("handle", std::string{});
    fr.display_name = j.value("display_name", std::string{});
    fr.accent_color = j.value("accent_color", 0x5865F2u) & 0xFFFFFFu;
    fr.avatar_hash = j.value("avatar_hash", std::string{});
    fr.incoming = j.value("incoming", true);
}

void to_json(nlohmann::json& j, const StreamSettings& s) {
    j = nlohmann::json{
        {"preset", static_cast<int>(s.preset)},
        {"width", s.width},
        {"height", s.height},
        {"fps", s.fps},
        {"bitrate_kbps", s.bitrate_kbps},
        {"codec", static_cast<int>(s.codec)},
        {"capture_system_audio", s.capture_system_audio},
        {"monitor_index", s.monitor_index},
        {"local_preview", s.local_preview}
    };
}

void from_json(const nlohmann::json& j, StreamSettings& s) {
    s.preset = static_cast<ResolutionPreset>(j.value("preset", 1));
    s.width = j.value("width", 1920u);
    s.height = j.value("height", 1080u);
    s.fps = std::clamp(j.value("fps", 60u), 15u, 120u);
    s.bitrate_kbps = std::clamp(j.value("bitrate_kbps", 8000u), 1000u, 100000u);
    int c = j.value("codec", static_cast<int>(VideoCodec::H264));
    s.codec = (c == static_cast<int>(VideoCodec::HEVC)) ? VideoCodec::HEVC : VideoCodec::H264;
    s.capture_system_audio = j.value("capture_system_audio", true);
    s.monitor_index = j.value("monitor_index", 0);
    s.local_preview = j.value("local_preview", true);
}

void to_json(nlohmann::json& j, const ChatAttachment& a) {
    j = nlohmann::json{
        {"file_id", a.file_id},
        {"filename", a.filename},
        {"size_bytes", a.size_bytes},
        {"mime_type", a.mime_type},
        {"sha256", a.sha256},
        {"is_image", a.is_image},
        {"is_gif", a.is_gif},
        {"thumb_hash", a.thumb_hash}
    };
}

void from_json(const nlohmann::json& j, ChatAttachment& a) {
    a.file_id = j.value("file_id", std::string{});
    a.filename = j.value("filename", std::string{});
    a.size_bytes = j.value("size_bytes", uint64_t{0});
    a.mime_type = j.value("mime_type", std::string{});
    a.sha256 = j.value("sha256", std::string{});
    a.is_image = j.value("is_image", false);
    a.is_gif = j.value("is_gif", false);
    a.thumb_hash = j.value("thumb_hash", std::string{});
}

void to_json(nlohmann::json& j, const MessageReaction& r) {
    j = nlohmann::json{
        {"emoji", r.emoji},
        {"actor_ids", r.actor_ids}
    };
}

void from_json(const nlohmann::json& j, MessageReaction& r) {
    r.emoji = j.value("emoji", std::string{});
    r.actor_ids.clear();
    if (j.contains("actor_ids") && j["actor_ids"].is_array()) {
        for (const auto& v : j["actor_ids"]) {
            if (v.is_number_unsigned() || v.is_number_integer()) {
                r.actor_ids.push_back(v.get<uint64_t>());
            }
        }
    }
}

void to_json(nlohmann::json& j, const ChatMessage& m) {
    j = nlohmann::json{
        {"id", m.id},
        {"channel_id", m.channel_id},
        {"author_id", m.author_id},
        {"author_account_id", m.author_account_id},
        {"author_name", m.author_name},
        {"author_color", m.author_color},
        {"content", m.content},
        {"timestamp_ms", m.timestamp_ms},
        {"is_system", m.is_system},
        {"reply_to_id", m.reply_to_id},
        {"reply_author", m.reply_author},
        {"reply_preview", m.reply_preview},
        {"edited", m.edited},
        {"pinned", m.pinned},
        {"attachments", m.attachments},
        {"reactions", m.reactions}
    };
}

void from_json(const nlohmann::json& j, ChatMessage& m) {
    m.id = j.value("id", uint64_t{0});
    m.channel_id = j.value("channel_id", uint64_t{0});
    m.author_id = j.value("author_id", 0u);
    m.author_account_id = j.value("author_account_id", uint64_t{0});
    m.author_name = j.value("author_name", std::string{});
    m.author_color = j.value("author_color", 0x5865F2u);
    m.content = j.value("content", std::string{});
    m.timestamp_ms = j.value("timestamp_ms", int64_t{0});
    m.is_system = j.value("is_system", false);
    m.reply_to_id = j.value("reply_to_id", uint64_t{0});
    m.reply_author = j.value("reply_author", std::string{});
    m.reply_preview = j.value("reply_preview", std::string{});
    m.edited = j.value("edited", false);
    m.pinned = j.value("pinned", false);
    if (j.contains("attachments") && j["attachments"].is_array()) {
        m.attachments = j["attachments"].get<std::vector<ChatAttachment>>();
    } else {
        m.attachments.clear();
    }
    if (j.contains("reactions") && j["reactions"].is_array()) {
        m.reactions = j["reactions"].get<std::vector<MessageReaction>>();
    } else {
        m.reactions.clear();
    }
}

void to_json(nlohmann::json& j, const ChannelInfo& c) {
    j = nlohmann::json{
        {"id", c.id},
        {"guild_id", c.guild_id},
        {"name", c.name},
        {"type", static_cast<int>(c.type)},
        {"topic", c.topic}
    };
}

void from_json(const nlohmann::json& j, ChannelInfo& c) {
    c.id = j.value("id", uint64_t{0});
    c.guild_id = j.value("guild_id", uint64_t{0});
    c.name = j.value("name", std::string{});
    c.type = static_cast<ChannelType>(j.value("type", 0));
    c.topic = j.value("topic", std::string{});
}

void to_json(nlohmann::json& j, const GuildMemberRecord& m) {
    j = nlohmann::json{
        {"account_id", m.account_id},
        {"handle", m.handle},
        {"username", m.username},
        {"accent_color", m.accent_color},
        {"banner_color", m.banner_color},
        {"custom_status", m.custom_status},
        {"bio", m.bio},
        {"avatar_hash", m.avatar_hash},
        {"banner_hash", m.banner_hash},
        {"is_app_owner", m.is_app_owner},
        {"last_seen_ms", m.last_seen_ms}
    };
}

void from_json(const nlohmann::json& j, GuildMemberRecord& m) {
    m.account_id = j.value("account_id", uint64_t{0});
    m.handle = j.value("handle", std::string{});
    m.username = j.value("username", std::string{});
    m.accent_color = j.value("accent_color", 0x5865F2u) & 0xFFFFFFu;
    m.banner_color = j.value("banner_color", m.accent_color) & 0xFFFFFFu;
    m.custom_status = j.value("custom_status", std::string{});
    m.bio = j.value("bio", std::string{});
    m.avatar_hash = j.value("avatar_hash", std::string{});
    m.banner_hash = j.value("banner_hash", std::string{});
    m.is_app_owner = j.value("is_app_owner", false);
    m.last_seen_ms = j.value("last_seen_ms", int64_t{0});
}

void to_json(nlohmann::json& j, const GuildInfo& g) {
    j = nlohmann::json{
        {"id", g.id},
        {"name", g.name},
        {"invite_code", g.invite_code},
        {"accent_color", g.accent_color},
        {"owner_id", g.owner_id},
        {"owner_account_id", g.owner_account_id},
        {"channels", g.channels},
        {"roles", g.roles},
        {"member_roles", g.member_roles},
        {"bans", g.bans},
        {"members", g.members}
    };
}

void from_json(const nlohmann::json& j, GuildInfo& g) {
    g.id = j.value("id", uint64_t{0});
    g.name = j.value("name", std::string{});
    g.invite_code = j.value("invite_code", std::string{});
    g.accent_color = j.value("accent_color", 0x5865F2u);
    g.owner_id = j.value("owner_id", 0u);
    g.owner_account_id = j.value("owner_account_id", uint64_t{0});
    if (j.contains("channels") && j["channels"].is_array()) {
        g.channels = j["channels"].get<std::vector<ChannelInfo>>();
    } else {
        g.channels.clear();
    }
    if (j.contains("roles") && j["roles"].is_array()) {
        g.roles = j["roles"].get<std::vector<RoleInfo>>();
    } else {
        g.roles.clear();
    }
    if (j.contains("member_roles") && j["member_roles"].is_array()) {
        g.member_roles = j["member_roles"].get<std::vector<MemberRoleEntry>>();
    } else {
        g.member_roles.clear();
    }
    if (j.contains("bans") && j["bans"].is_array()) {
        g.bans = j["bans"].get<std::vector<BannedMemberInfo>>();
    } else {
        g.bans.clear();
    }
    if (j.contains("members") && j["members"].is_array()) {
        g.members = j["members"].get<std::vector<GuildMemberRecord>>();
    } else {
        g.members.clear();
    }
}

void to_json(nlohmann::json& j, const PeerInfo& p) {
    j = nlohmann::json{
        {"id", p.id},
        {"account_id", p.account_id},
        {"handle", p.handle},
        {"username", p.username},
        {"accent_color", p.accent_color},
        {"banner_color", p.banner_color},
        {"custom_status", p.custom_status},
        {"bio", p.bio},
        {"avatar_hash", p.avatar_hash},
        {"banner_hash", p.banner_hash},
        {"is_app_owner", p.is_app_owner},
        {"online", p.online},
        {"presence", static_cast<int>(p.presence)},
        {"voice_guild_id", p.voice_guild_id},
        {"voice_channel_id", p.voice_channel_id},
        {"muted", p.muted},
        {"deafened", p.deafened},
        {"server_muted", p.server_muted},
        {"server_deafened", p.server_deafened},
        {"speaking", p.speaking},
        {"streaming", p.streaming},
        {"camera_on", p.camera_on},
        {"stream_info", p.stream_info}
    };
    if (!p.activity.empty()) j["activity"] = p.activity;
    if (p.ping_ms != 0) j["ping_ms"] = p.ping_ms;
    // Só vai quando não é o PC (o padrão): o JSON do peer não cresce à toa
    if (!p.platform.empty() && p.platform != "windows") j["platform"] = p.platform;
    if (p.np_active) {
        j["np"] = nlohmann::json{{"title", p.np_title}, {"by", p.np_by}, {"paused", p.np_paused},
                                 {"volume", p.np_volume}, {"queue", p.np_queue}};
        if (p.np_dur_s > 0) { // servidor antigo não manda; app antigo ignora
            j["np"]["pos"] = p.np_pos_s;
            j["np"]["dur"] = p.np_dur_s;
        }
    }
}

void from_json(const nlohmann::json& j, PeerInfo& p) {
    p.id = j.value("id", 0u);
    p.account_id = j.value("account_id", uint64_t{0});
    p.handle = j.value("handle", std::string{});
    p.username = j.value("username", std::string{});
    p.accent_color = j.value("accent_color", 0x5865F2u) & 0xFFFFFFu;
    p.banner_color = j.value("banner_color", p.accent_color) & 0xFFFFFFu;
    p.custom_status = j.value("custom_status", std::string{});
    p.bio = j.value("bio", std::string{});
    p.avatar_hash = j.value("avatar_hash", std::string{});
    p.banner_hash = j.value("banner_hash", std::string{});
    p.is_app_owner = j.value("is_app_owner", false);
    p.online = j.value("online", true);
    int pr = std::clamp(j.value("presence", 0), 0, 3);
    p.presence = static_cast<PresenceStatus>(pr);
    p.voice_guild_id = j.value("voice_guild_id", uint64_t{0});
    p.voice_channel_id = j.value("voice_channel_id", uint64_t{0});
    p.muted = j.value("muted", false);
    p.deafened = j.value("deafened", false);
    p.server_muted = j.value("server_muted", false);
    p.server_deafened = j.value("server_deafened", false);
    p.speaking = j.value("speaking", false);
    p.streaming = j.value("streaming", false);
    p.camera_on = j.value("camera_on", false);
    if (j.contains("stream_info") && j["stream_info"].is_object()) {
        p.stream_info = j["stream_info"].get<StreamSettings>();
    }
    p.activity.clear();
    if (j.contains("activity") && j["activity"].is_string()) p.activity = TruncateUtf8(j["activity"].get<std::string>(), 96);
    p.ping_ms = static_cast<uint16_t>(std::clamp(j.contains("ping_ms") && j["ping_ms"].is_number() ? j["ping_ms"].get<int>() : 0, 0, 9999));
    p.platform.clear();
    if (j.contains("platform") && j["platform"].is_string()) {
        p.platform = TruncateUtf8(j["platform"].get<std::string>(), 16);
        if (p.platform == "windows") p.platform.clear();
    }
    p.np_active = false;
    p.np_title.clear();
    p.np_by.clear();
    p.np_pos_s = p.np_dur_s = 0;
    if (j.contains("np") && j["np"].is_object()) {
        const auto& n = j["np"];
        p.np_active = true;
        // Corta sem partir acento/emoji no meio (o pedaço solto vira lixo na tela)
        p.np_title = TruncateUtf8(n.value("title", std::string{}), 200);
        p.np_by = TruncateUtf8(n.value("by", std::string{}), 64);
        p.np_paused = n.value("paused", false);
        p.np_volume = std::clamp(n.value("volume", 100), 0, 200);
        p.np_queue = std::clamp(n.value("queue", 0), 0, 999);
        const auto num = [&](const char* k) {
            return n.contains(k) && n[k].is_number() ? static_cast<uint32_t>(std::clamp(n[k].get<double>(), 0.0, 6.0 * 3600.0)) : 0u;
        };
        p.np_dur_s = num("dur");
        p.np_pos_s = std::min(num("pos"), p.np_dur_s);
        p.np_rx_ms = NowSteadyMs();
    }
}

std::vector<const PeerInfo*> MergeAccountPeers(const std::vector<PeerInfo>& peers, uint32_t self_peer_id) {
    std::vector<const PeerInfo*> out;
    out.reserve(peers.size());
    std::unordered_map<uint64_t, size_t> slot; // account_id -> posição em out
    uint64_t self_aid = 0;
    for (const auto& p : peers) {
        if (self_peer_id != 0 && p.id == self_peer_id) { self_aid = p.account_id; break; }
    }
    auto score = [&](const PeerInfo& p) {
        if (self_aid != 0 && p.id == self_peer_id) return 100; // eu: sempre a sessão deste PC
        return (p.voice_channel_id != 0 ? 4 : 0) + (PeerOnMobile(p) ? 0 : 1);
    };
    for (const auto& p : peers) {
        if (p.account_id == 0) { out.push_back(&p); continue; }
        auto it = slot.find(p.account_id);
        if (it == slot.end()) {
            slot.emplace(p.account_id, out.size());
            out.push_back(&p);
        } else if (score(p) > score(*out[it->second])) {
            out[it->second] = &p;
        }
    }
    return out;
}

bool AccountHasMobileSession(const std::vector<PeerInfo>& peers, uint64_t account_id, uint32_t exclude_peer_id) {
    if (account_id == 0) return false;
    for (const auto& p : peers) {
        if (p.account_id == account_id && p.id != exclude_peer_id && PeerOnMobile(p)) return true;
    }
    return false;
}

void SerializeUdpControl(const UdpControlPacket& pkt, uint8_t out[kUdpControlPacketSize]) {
    std::memset(out, 0, kUdpControlPacketSize);
    out[0] = static_cast<uint8_t>(pkt.type);
    out[1] = pkt.flags;
    WriteLE<uint32_t>(out + 4, pkt.peer_id);
    WriteLE<uint32_t>(out + 8, pkt.udp_token);
    WriteLE<uint32_t>(out + 12, pkt.target_id);
    WriteLE<uint64_t>(out + 16, pkt.timestamp_us);
}

bool DeserializeUdpControl(const uint8_t* data, size_t len, UdpControlPacket& out) {
    if (!data || len < kUdpControlPacketSize) return false;
    out.type = static_cast<UdpPacketType>(data[0]);
    out.flags = data[1];
    out.peer_id = ReadLE<uint32_t>(data + 4);
    out.udp_token = ReadLE<uint32_t>(data + 8);
    out.target_id = ReadLE<uint32_t>(data + 12);
    out.timestamp_us = ReadLE<uint64_t>(data + 16);
    return true;
}

void SerializeUdpNatPunch(const UdpNatPunchPacket& pkt, uint8_t out[kUdpNatPunchPacketSize]) {
    std::memset(out, 0, kUdpNatPunchPacketSize);
    out[0] = static_cast<uint8_t>(pkt.type);
    out[1] = pkt.role;
    WriteLE<uint32_t>(out + 4, pkt.session_id);
    WriteLE<uint64_t>(out + 8, pkt.nonce_lo);
    WriteLE<uint64_t>(out + 16, pkt.nonce_hi);
}

bool DeserializeUdpNatPunch(const uint8_t* data, size_t len, UdpNatPunchPacket& out) {
    if (!data || len < kUdpNatPunchPacketSize) return false;
    UdpPacketType t = static_cast<UdpPacketType>(data[0]);
    if (t != UdpPacketType::NatPunch && t != UdpPacketType::NatPunchAck) return false;
    out.type = t;
    out.role = data[1];
    out.session_id = ReadLE<uint32_t>(data + 4);
    out.nonce_lo = ReadLE<uint64_t>(data + 8);
    out.nonce_hi = ReadLE<uint64_t>(data + 16);
    return out.session_id != 0;
}

bool ParseHexNonce128(const std::string& hex32, uint64_t& out_lo, uint64_t& out_hi, uint32_t& out_session_id) {
    out_lo = 0;
    out_hi = 0;
    out_session_id = 0;
    if (hex32.size() < 32) return false;
    auto hex_nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    uint64_t lo = 0, hi = 0;
    for (int i = 0; i < 16; ++i) {
        int v = hex_nibble(hex32[static_cast<size_t>(i)]);
        if (v < 0) return false;
        lo = (lo << 4) | static_cast<uint64_t>(v);
    }
    for (int i = 16; i < 32; ++i) {
        int v = hex_nibble(hex32[static_cast<size_t>(i)]);
        if (v < 0) return false;
        hi = (hi << 4) | static_cast<uint64_t>(v);
    }
    uint32_t sid = static_cast<uint32_t>((lo ^ (lo >> 32) ^ hi ^ (hi >> 32)) & 0xFFFFFFFFu);
    if (sid == 0) sid = 1;
    out_lo = lo;
    out_hi = hi;
    out_session_id = sid;
    return true;
}

size_t SerializeUdpAudioInto(const UdpAudioPacketHeader& hdr, const uint8_t* payload, size_t payload_len,
                             uint8_t* out, size_t out_cap) {
    const size_t total = kUdpAudioHeaderSize + payload_len;
    if (!out || payload_len == 0 || !payload || total > kMaxUdpDatagramBytes || total > out_cap) {
        return 0;
    }
    out[0] = static_cast<uint8_t>(hdr.type);
    out[1] = hdr.flags;
    WriteLE<uint16_t>(out + 2, static_cast<uint16_t>(payload_len));
    WriteLE<uint32_t>(out + 4, hdr.sender_id);
    WriteLE<uint32_t>(out + 8, hdr.udp_token);
    WriteLE<uint32_t>(out + 12, hdr.seq);
    WriteLE<uint32_t>(out + 16, hdr.timestamp_ms);
    std::memcpy(out + kUdpAudioHeaderSize, payload, payload_len);
    return total;
}

bool SerializeUdpAudio(const UdpAudioPacketHeader& hdr, const uint8_t* payload, size_t payload_len,
                       std::vector<uint8_t>& out) {
    if (payload_len == 0 || !payload || (kUdpAudioHeaderSize + payload_len > kMaxUdpDatagramBytes)) {
        return false;
    }
    out.resize(kUdpAudioHeaderSize + payload_len);
    return SerializeUdpAudioInto(hdr, payload, payload_len, out.data(), out.size()) == out.size();
}

bool DeserializeUdpAudioHeader(const uint8_t* data, size_t len, UdpAudioPacketHeader& out) {
    if (!data || len < kUdpAudioHeaderSize) return false;
    out.type = static_cast<UdpPacketType>(data[0]);
    out.flags = data[1];
    out.payload_len = ReadLE<uint16_t>(data + 2);
    out.sender_id = ReadLE<uint32_t>(data + 4);
    out.udp_token = ReadLE<uint32_t>(data + 8);
    out.seq = ReadLE<uint32_t>(data + 12);
    out.timestamp_ms = ReadLE<uint32_t>(data + 16);
    if (static_cast<size_t>(out.payload_len) + kUdpAudioHeaderSize > len) return false;
    return true;
}

bool SerializeUdpVideoFragment(const UdpVideoFragmentHeader& hdr, const uint8_t* payload, size_t payload_len,
                               std::vector<uint8_t>& out) {
    if (!payload || payload_len == 0 || payload_len > kMaxVideoFragmentPayload) return false;
    if (hdr.frag_count == 0 || hdr.frag_count > kMaxFragmentsPerFrame || hdr.frag_index >= hdr.frag_count) {
        return false;
    }
    out.resize(kUdpVideoFragmentHeaderSize + payload_len);
    out[0] = static_cast<uint8_t>(UdpPacketType::VideoFragment);
    out[1] = static_cast<uint8_t>(hdr.codec);
    out[2] = hdr.flags;
    out[3] = hdr.kind;
    WriteLE<uint32_t>(out.data() + 4, hdr.sender_id);
    WriteLE<uint32_t>(out.data() + 8, hdr.udp_token);
    WriteLE<uint32_t>(out.data() + 12, hdr.frame_id);
    WriteLE<uint16_t>(out.data() + 16, hdr.frag_index);
    WriteLE<uint16_t>(out.data() + 18, hdr.frag_count);
    WriteLE<uint16_t>(out.data() + 20, hdr.width);
    WriteLE<uint16_t>(out.data() + 22, hdr.height);
    WriteLE<uint32_t>(out.data() + 24, hdr.timestamp_ms);
    std::memcpy(out.data() + kUdpVideoFragmentHeaderSize, payload, payload_len);
    return true;
}

bool DeserializeUdpVideoFragmentHeader(const uint8_t* data, size_t len, UdpVideoFragmentHeader& out) {
    if (!data || len <= kUdpVideoFragmentHeaderSize) return false;
    out.type = static_cast<UdpPacketType>(data[0]);
    if (out.type != UdpPacketType::VideoFragment) return false;
    out.codec = (data[1] == static_cast<uint8_t>(VideoCodec::HEVC)) ? VideoCodec::HEVC : VideoCodec::H264;
    out.flags = data[2];
    out.kind = data[3];
    out.sender_id = ReadLE<uint32_t>(data + 4);
    out.udp_token = ReadLE<uint32_t>(data + 8);
    out.frame_id = ReadLE<uint32_t>(data + 12);
    out.frag_index = ReadLE<uint16_t>(data + 16);
    out.frag_count = ReadLE<uint16_t>(data + 18);
    out.width = ReadLE<uint16_t>(data + 20);
    out.height = ReadLE<uint16_t>(data + 22);
    out.timestamp_ms = ReadLE<uint32_t>(data + 24);
    if (out.frag_count == 0 || out.frag_count > kMaxFragmentsPerFrame || out.frag_index >= out.frag_count) {
        return false;
    }
    return true;
}

int64_t NowEpochMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

uint64_t NowSteadyUs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

uint32_t NowSteadyMs() {
    using namespace std::chrono;
    return static_cast<uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

} // namespace velox
