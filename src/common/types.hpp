#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace velox {

constexpr uint32_t kProtocolVersion = 1;
constexpr uint16_t kDefaultPort = 47890;

enum class ResolutionPreset : uint8_t {
    HD_720p   = 0,
    FHD_1080p = 1,
    QHD_1440p = 2,
    UHD_4K    = 3,
    Native    = 4
};

enum class VideoCodec : uint8_t {
    H264 = 1,
    HEVC = 2
};

enum class ChannelType : uint8_t {
    Text  = 0,
    Voice = 1
};

enum class PresenceStatus : uint8_t {
    Online    = 0,
    Idle      = 1,
    Dnd       = 2,
    Invisible = 3
};

// Máscara de bits de permissões de cargo por servidor, estilo Discord
enum RolePerm : uint32_t {
    Perm_None           = 0u,
    Perm_Administrator  = 1u << 0,
    Perm_ManageChannels = 1u << 1,
    Perm_ManageRoles    = 1u << 2,
    Perm_KickMembers    = 1u << 3,
    Perm_BanMembers     = 1u << 4,
    Perm_MuteMembers    = 1u << 5,
    Perm_DeafenMembers  = 1u << 6,
    Perm_MoveMembers    = 1u << 7,
    Perm_ManageMessages = 1u << 8,
    Perm_CreateInvite   = 1u << 9,
    Perm_SendMessages   = 1u << 10,
    Perm_ConnectVoice   = 1u << 11,
    Perm_StreamVideo    = 1u << 12
};

constexpr uint32_t kDefaultEveryonePerms =
    Perm_SendMessages | Perm_ConnectVoice | Perm_StreamVideo | Perm_CreateInvite;
constexpr uint32_t kDefaultModPerms =
    kDefaultEveryonePerms | Perm_MuteMembers | Perm_DeafenMembers | Perm_MoveMembers |
    Perm_KickMembers | Perm_ManageMessages;
constexpr uint32_t kAllRolePerms = 0x1FFFu;

struct RoleInfo {
    uint64_t id = 0;
    std::string name;
    uint32_t color = 0x99AAB5; // 0xRRGGBB
    int32_t position = 0;      // Posição maior tem precedência sobre posição menor
    uint32_t permissions = 0;
    bool hoist = false;        // Mostra separado na lista de membros
    bool is_default = false;   // cargo @everyone (não pode ser apagado)
    bool operator==(const RoleInfo&) const = default;
};

struct MemberRoleEntry {
    uint64_t account_id = 0;
    std::vector<uint64_t> role_ids;
    bool operator==(const MemberRoleEntry&) const = default;
};

struct BannedMemberInfo {
    uint64_t account_id = 0;
    std::string handle;
    std::string display_name;
    std::string reason;
    bool operator==(const BannedMemberInfo&) const = default;
};

struct AccountProfile {
    uint64_t account_id = 0;
    std::string cloud_uuid;
    std::string email;
    std::string handle;
    std::string display_name;
    bool email_verified = false;
    bool is_app_owner = false;
    bool has_google = false;
};

struct FriendEntry {
    uint64_t account_id = 0;
    std::string cloud_uuid;
    std::string handle;
    std::string display_name;
    uint32_t accent_color = 0x5865F2;
    uint32_t banner_color = 0x5865F2;
    std::string custom_status;
    std::string bio;
    std::string avatar_hash;
    std::string banner_hash;
    bool online = false;
    bool is_app_owner = false;
    bool operator==(const FriendEntry&) const = default;
};

struct FriendRequestEntry {
    uint64_t account_id = 0;
    std::string cloud_uuid;
    std::string handle;
    std::string display_name;
    uint32_t accent_color = 0x5865F2;
    std::string avatar_hash;
    bool incoming = true; // true = recebido pelo próprio usuário, false = enviado pelo próprio usuário
    bool operator==(const FriendRequestEntry&) const = default;
};

// Chegou pedido RECEBIDO que não estava na lista? (o que o próprio usuário mandou não conta)
inline bool HasNewIncomingRequest(const std::vector<FriendRequestEntry>& before,
                                  const std::vector<FriendRequestEntry>& now) {
    for (const auto& n : now) {
        if (!n.incoming) continue;
        bool known = false;
        for (const auto& b : before) known = known || (b.incoming && b.account_id == n.account_id);
        if (!known) return true;
    }
    return false;
}

struct StreamSettings {
    ResolutionPreset preset = ResolutionPreset::FHD_1080p;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_kbps = 8000;
    VideoCodec codec = VideoCodec::H264;
    bool capture_system_audio = true;
    int monitor_index = 0;
    bool local_preview = true;
};

struct ChatAttachment {
    std::string file_id;
    std::string filename;
    uint64_t size_bytes = 0;
    std::string mime_type;
    std::string sha256;
    bool is_image = false;
    bool is_gif = false;
    std::string thumb_hash; // hash opcional de media_blobs para prévia inline instantânea
};

struct FileTransferProgress {
    std::string transfer_id;
    std::string file_id;
    uint64_t guild_id = 0;
    uint64_t channel_id = 0;
    std::string filename;
    std::string local_path;
    bool is_upload = true;
    uint64_t bytes_done = 0;
    uint64_t total_bytes = 0;
    float speed_mbps = 0.0f;
    bool active = false;
    bool queued = false; // esperando a vez (também conta como active)
    bool completed = false;
    bool failed = false;
    bool cancelled = false;
    std::string error;
};

struct MessageReaction {
    std::string emoji; // "like", "fire", "heart", "star", "check", "gg"
    std::vector<uint64_t> actor_ids;
};

struct ChatMessage {
    uint64_t id = 0;
    uint64_t channel_id = 0;
    uint32_t author_id = 0;
    uint64_t author_account_id = 0;
    std::string author_name;
    uint32_t author_color = 0xFF7289DA; // 0xRRGGBB
    std::string content;
    int64_t timestamp_ms = 0;
    bool is_system = false;
    uint64_t reply_to_id = 0;
    std::string reply_author;
    std::string reply_preview;
    bool edited = false;
    bool pinned = false;
    std::vector<ChatAttachment> attachments;
    std::vector<MessageReaction> reactions;
};

struct ChannelInfo {
    uint64_t id = 0;
    uint64_t guild_id = 0;
    std::string name;
    ChannelType type = ChannelType::Text;
    std::string topic;
    bool operator==(const ChannelInfo&) const = default;
};

struct GuildMemberRecord {
    uint64_t account_id = 0;
    std::string handle;
    std::string username;
    uint32_t accent_color = 0x5865F2;
    uint32_t banner_color = 0x5865F2;
    std::string custom_status;
    std::string bio;
    std::string avatar_hash;
    std::string banner_hash;
    bool is_app_owner = false;
    int64_t last_seen_ms = 0;
    bool operator==(const GuildMemberRecord&) const = default;
};

struct GuildInfo {
    uint64_t id = 0;
    std::string name;
    std::string invite_code;
    uint32_t accent_color = 0x5865F2; // 0xRRGGBB
    uint32_t owner_id = 0;
    uint64_t owner_account_id = 0;
    std::vector<ChannelInfo> channels;
    std::vector<RoleInfo> roles;
    std::vector<MemberRoleEntry> member_roles;
    std::vector<BannedMemberInfo> bans;
    std::vector<GuildMemberRecord> members; // Lista persistente de todos os membros conhecidos (online + offline)
    bool operator==(const GuildInfo&) const = default;
};

struct PeerInfo {
    uint32_t id = 0;
    uint64_t account_id = 0;
    std::string handle;
    std::string username;
    uint32_t accent_color = 0x5865F2; // 0xRRGGBB
    uint32_t banner_color = 0x5865F2; // 0xRRGGBB
    std::string custom_status;
    std::string bio;
    std::string avatar_hash;
    std::string banner_hash;
    bool is_app_owner = false;
    bool online = true;
    PresenceStatus presence = PresenceStatus::Online;
    uint64_t voice_guild_id = 0;
    uint64_t voice_channel_id = 0;
    bool muted = false;
    bool deafened = false;
    bool server_muted = false;
    bool server_deafened = false;
    bool speaking = false;
    bool streaming = false;
    bool camera_on = false; // câmera ligada na call (o servidor só repassa o vídeo da câmera com isso ligado)
    StreamSettings stream_info{};
    // Recursos extras (só vão no JSON quando têm valor; versões antigas ignoram)
    std::string activity;   // "Jogando CS2 — Mirage 7x5", detectado no PC da pessoa
    uint16_t ping_ms = 0;   // ping da pessoa até o servidor na call (0 = não informado)
    // Aparelho desta sessão: vazio = PC com Windows (padrão, não vai no JSON); "android", "ios"...
    // A mesma conta pode ter uma sessão no PC e outra no celular ao mesmo tempo (dois peers, mesmo account_id)
    std::string platform;
    // GABBOT: card "Tocando agora"
    bool np_active = false;
    bool np_paused = false;
    int np_volume = 100;
    int np_queue = 0;
    std::string np_title;
    std::string np_by;
};

// A sessão está num celular (Android ou iOS)
inline bool PeerOnMobile(const PeerInfo& p) { return p.platform == "android" || p.platform == "ios"; }
// Junta numa linha só os peers da mesma conta (PC + celular). Fica o que está em voz, senão o do PC;
// a conta do próprio usuário fica sempre com o peer desta sessão (self_peer_id). Mantém a ordem original.
std::vector<const PeerInfo*> MergeAccountPeers(const std::vector<PeerInfo>& peers, uint32_t self_peer_id);
// A conta tem alguma sessão no celular, fora o peer exclude_peer_id
bool AccountHasMobileSession(const std::vector<PeerInfo>& peers, uint64_t account_id, uint32_t exclude_peer_id = 0);

void ResolvePresetDimensions(ResolutionPreset preset, uint32_t native_w, uint32_t native_h,
                             uint32_t& out_w, uint32_t& out_h);
uint32_t RecommendedBitrateKbps(ResolutionPreset preset, uint32_t fps, VideoCodec codec);
const char* ResolutionPresetLabel(ResolutionPreset preset);
const char* VideoCodecLabel(VideoCodec codec);
std::string FormatStreamBadge(const StreamSettings& s);

// Helpers de cargos e permissões (compartilhados entre a aplicação no servidor e a interface do cliente)
uint32_t ComputeGuildPermissions(const GuildInfo& guild, uint64_t account_id, bool is_app_owner);
bool GuildMemberHasPermission(const GuildInfo& guild, uint64_t account_id, bool is_app_owner, uint32_t perm);
int32_t GetHighestRolePosition(const GuildInfo& guild, uint64_t account_id, bool is_app_owner);
bool CanModerateTarget(const GuildInfo& guild, uint64_t actor_account_id, bool actor_is_owner,
                       uint64_t target_account_id, bool target_is_owner, uint32_t required_perm);
uint32_t ResolveMemberDisplayColor(const GuildInfo& guild, const PeerInfo& peer);
uint32_t ResolveMemberDisplayColor(const GuildInfo& guild, uint64_t account_id, bool is_app_owner, uint32_t accent_color);
std::vector<const RoleInfo*> GetMemberRolesSorted(const GuildInfo& guild, uint64_t account_id);

// Serialização JSON
void to_json(nlohmann::json& j, const RoleInfo& r);
void from_json(const nlohmann::json& j, RoleInfo& r);

void to_json(nlohmann::json& j, const MemberRoleEntry& m);
void from_json(const nlohmann::json& j, MemberRoleEntry& m);

void to_json(nlohmann::json& j, const BannedMemberInfo& b);
void from_json(const nlohmann::json& j, BannedMemberInfo& b);

void to_json(nlohmann::json& j, const AccountProfile& a);
void from_json(const nlohmann::json& j, AccountProfile& a);

void to_json(nlohmann::json& j, const FriendEntry& f);
void from_json(const nlohmann::json& j, FriendEntry& f);

void to_json(nlohmann::json& j, const FriendRequestEntry& fr);
void from_json(const nlohmann::json& j, FriendRequestEntry& fr);
void to_json(nlohmann::json& j, const StreamSettings& s);
void from_json(const nlohmann::json& j, StreamSettings& s);

void to_json(nlohmann::json& j, const ChatAttachment& a);
void from_json(const nlohmann::json& j, ChatAttachment& a);

void to_json(nlohmann::json& j, const MessageReaction& r);
void from_json(const nlohmann::json& j, MessageReaction& r);

void to_json(nlohmann::json& j, const ChatMessage& m);
void from_json(const nlohmann::json& j, ChatMessage& m);

void to_json(nlohmann::json& j, const ChannelInfo& c);
void from_json(const nlohmann::json& j, ChannelInfo& c);

void to_json(nlohmann::json& j, const GuildMemberRecord& m);
void from_json(const nlohmann::json& j, GuildMemberRecord& m);

void to_json(nlohmann::json& j, const GuildInfo& g);
void from_json(const nlohmann::json& j, GuildInfo& g);

void to_json(nlohmann::json& j, const PeerInfo& p);
void from_json(const nlohmann::json& j, PeerInfo& p);

} // namespace velox
