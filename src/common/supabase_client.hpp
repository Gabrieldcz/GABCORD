#pragma once

#include "common/auth_crypto.hpp"
#include "common/types.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace velox {

constexpr uint16_t kSupabaseOAuthPreferredPort = 47891;

struct SupabaseAuthResult {
    bool ok = false;
    bool needs_verification = false;
    int http_status = 0;
    int expires_in = 3600;
    std::string error;
    std::string message;
    std::string access_token;
    std::string refresh_token;
    std::string user_uuid;
    std::string email;
    bool email_verified = false;
    std::string handle;
    std::string display_name;
    uint32_t accent_color = 0x5865F2;
    uint32_t banner_color = 0x5865F2;
    std::string custom_status;
    std::string bio;
    bool is_app_owner = false;
    bool has_google = false;
};

struct SupabaseFriendsResult {
    bool ok = false;
    std::string error;
    std::vector<FriendEntry> friends;
    std::vector<FriendRequestEntry> requests;
};

// Deterministic 64-bit non-zero numeric ID derived from a Supabase UUID string
uint64_t UuidToAccountId(const std::string& uuid);

// Pure URL parser helper (testable without network)
bool ParseHttpsHostAndBasePath(const std::string& url, std::string& out_host,
                               uint16_t& out_port, std::string& out_base_path);

// Auth operations against Supabase GoTrue v2 over native Windows WinHTTP HTTPS
SupabaseAuthResult SupabaseSignUp(const AuthServerConfig& cfg,
                                  const std::string& email,
                                  const std::string& handle,
                                  const std::string& display_name,
                                  const std::string& password);

SupabaseAuthResult SupabaseVerifyEmailOtp(const AuthServerConfig& cfg,
                                          const std::string& email,
                                          const std::string& six_digit_code);

SupabaseAuthResult SupabaseResendOtp(const AuthServerConfig& cfg,
                                     const std::string& email);

SupabaseAuthResult SupabaseSignInPassword(const AuthServerConfig& cfg,
                                          const std::string& email,
                                          const std::string& password);

SupabaseAuthResult SupabaseRefreshSession(const AuthServerConfig& cfg,
                                          const std::string& refresh_token);

// 1-click Google Sign-In via Supabase OAuth (opens user's default browser to Google account chooser)
SupabaseAuthResult SupabaseSignInWithGoogle(const AuthServerConfig& cfg,
                                            std::atomic<bool>& cancel_flag,
                                            int timeout_seconds = 180);

// Checks /auth/v1/settings to confirm whether Google OAuth is enabled on the Supabase project
bool SupabaseCheckGoogleProviderEnabled(const AuthServerConfig& cfg, bool& out_enabled);

// Background loopback listener on 127.0.0.1:47891/callback to auto-complete signup when user clicks
// Supabase's default confirmation email link on this machine (cancellable at any time)
SupabaseAuthResult SupabaseWaitEmailConfirmCallback(const AuthServerConfig& cfg,
                                                    std::atomic<bool>& cancel_flag,
                                                    int timeout_seconds = 600);

// Independent server-side / client-side verification of a Supabase JWT access token (GET /auth/v1/user)
SupabaseAuthResult SupabaseVerifyAccessToken(const AuthServerConfig& cfg,
                                             const std::string& access_token);

// Cloud profile & presence sync (public.profiles)
bool SupabaseFetchOwnProfile(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             SupabaseAuthResult& inout_auth);

bool SupabaseUpdateCloudProfile(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::string& user_uuid,
                                const std::string& display_name,
                                uint32_t accent_color,
                                uint32_t banner_color,
                                const std::string& custom_status,
                                const std::string& bio);

bool SupabaseSendPresenceHeartbeat(const AuthServerConfig& cfg,
                                   const std::string& access_token,
                                   const std::string& user_uuid);

// Cloud friends operations (public.friendships + public.profiles)
SupabaseFriendsResult SupabaseFetchFriends(const AuthServerConfig& cfg,
                                           const std::string& access_token,
                                           const std::string& self_uuid);

bool SupabaseSendFriendRequest(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::string& self_uuid,
                               const std::string& handle_or_email,
                               std::string& out_message);

bool SupabaseRespondFriendRequest(const AuthServerConfig& cfg,
                                  const std::string& access_token,
                                  const std::string& self_uuid,
                                  const std::string& other_uuid,
                                  bool accept,
                                  std::string& out_error);

bool SupabaseRemoveFriend(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          const std::string& self_uuid,
                          const std::string& other_uuid,
                          std::string& out_error);

// ============================================================================
// Cloud Server Directory & NAT UDP Hole Punching Rendezvous (server_hosts + nat_signals)
// Enables friends behind CGNAT / IPv6 SPI firewalls / rotating ISPs to connect from anywhere!
// ============================================================================
struct CloudServerHostRecord {
    std::string invite_code;
    std::string host_user_id;
    std::string server_name;
    uint32_t accent_color = 0x5865F2;
    uint16_t tcp_port = kDefaultPort;
    std::string lan_ipv4;
    std::string public_ipv6;
    std::string stun_ipv4;
    uint16_t stun_port = 0;
    bool upnp_ready = false;
    bool online = false; // true iff updated_at is within the last 75 seconds
};

struct CloudNatSignalRecord {
    int64_t id = 0;
    std::string invite_code;
    std::string from_user_id;
    std::string session_nonce; // 32 hex chars (128-bit)
    std::string client_lan_ipv4;
    std::string client_ipv6;
    uint16_t client_ipv6_port = 0;
    std::string client_stun_ipv4;
    uint16_t client_stun_port = 0;
    std::string host_stun_ipv4;
    uint16_t host_stun_port = 0;
    std::string host_ipv6;
    uint16_t host_port = 0;
    bool host_acked = false;
};

// Host: publish/refresh live STUN + IPv6 + LAN endpoints for its hosted invite codes
bool SupabaseUpsertServerHosts(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::vector<CloudServerHostRecord>& hosts);

// Host: delete its server_hosts rows cleanly on shutdown
bool SupabaseDeleteServerHosts(const AuthServerConfig& cfg,
                               const std::string& access_token,
                               const std::vector<std::string>& invite_codes);

// Client: lookup the host's latest live endpoints by invite_code (survives ISP IP rotation!)
bool SupabaseLookupServerHost(const AuthServerConfig& cfg,
                              const std::string& access_token,
                              const std::string& invite_code,
                              CloudServerHostRecord& out_host);

// Client: lightweight batch check of which saved invite_codes currently have an online host
bool SupabaseCheckServersOnline(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::vector<std::string>& invite_codes,
                                std::unordered_set<std::string>& out_online_codes);

// Client: publish a NAT punch signal containing client's STUN IPv4:port + IPv6:port + LAN
bool SupabasePostNatSignal(const AuthServerConfig& cfg,
                           const std::string& access_token,
                           const CloudNatSignalRecord& sig,
                           int64_t& out_signal_id);

// Client: check if host acked the punch signal (and read host's freshest STUN IP:port!)
bool SupabaseGetNatSignal(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          int64_t signal_id,
                          CloudNatSignalRecord& out_sig);

// Host: fetch pending unacked NAT punch requests for its invite codes
bool SupabasePollNatSignalsForHost(const AuthServerConfig& cfg,
                                   const std::string& access_token,
                                   const std::vector<std::string>& invite_codes,
                                   std::vector<CloudNatSignalRecord>& out_signals);

// Host: acknowledge a punch signal with host's freshest STUN IPv4:port + IPv6:port
bool SupabaseAckNatSignal(const AuthServerConfig& cfg,
                          const std::string& access_token,
                          int64_t signal_id,
                          const std::string& host_stun_ipv4,
                          uint16_t host_stun_port,
                          const std::string& host_ipv6,
                          uint16_t host_port);

// Cleanup signal row after punch finishes or times out
bool SupabaseDeleteNatSignal(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             int64_t signal_id);

// ============================================================================
// 24/7 Always-On Cloud Guilds, Full Message History & Atomic Host Lease Failover
// Keeps every server and its entire message history alive 24/7 even when the
// original creator's PC is completely turned off!
// ============================================================================
struct CloudGuildRecord {
    std::string invite_code;
    std::string owner_user_id;
    std::string server_name;
    uint32_t accent_color = 0x5865F2;
    std::string state_json; // Serialized JSON object (GuildInfo + counters + ACLs)
    int64_t state_rev = 1;
};

struct CloudMessageRow {
    std::string invite_code;
    uint64_t channel_id = 0;
    uint64_t message_id = 0;
    ChatMessage message{};
    bool deleted = false;
};

struct CloudHostLeaseResult {
    bool ok = false;
    bool claimed = false;
    CloudServerHostRecord host{};
};

// Atomically claim or renew hosting for invite_code (PostgreSQL RPC claim_server_host_lease).
// Succeeds with claimed=true if no host exists, caller already owns the lease, or previous host
// went stale (>= stale_seconds). Otherwise returns claimed=false + the live winning host endpoints.
CloudHostLeaseResult SupabaseClaimServerHostLease(const AuthServerConfig& cfg,
                                                  const std::string& access_token,
                                                  const CloudServerHostRecord& desired_host,
                                                  int stale_seconds = 35);

// Persist/update 24/7 guild state in public.cloud_guilds (works for both Owner and active Failover Host).
bool SupabaseUpsertCloudGuild(const AuthServerConfig& cfg,
                              const std::string& access_token,
                              const CloudGuildRecord& guild);

// Fetch 24/7 guild state snapshot by invite_code.
bool SupabaseFetchCloudGuild(const AuthServerConfig& cfg,
                             const std::string& access_token,
                             const std::string& invite_code,
                             CloudGuildRecord& out_guild);

// Lightweight batch check of which saved invite_codes have 24/7 cloud guild snapshots ready to wake.
bool SupabaseCheckCloudGuildsExist(const AuthServerConfig& cfg,
                                   const std::string& access_token,
                                   const std::vector<std::string>& invite_codes,
                                   std::unordered_set<std::string>& out_cloud_codes);

// Batched upsert of chat messages (new, edited, pinned, reacted, or soft-deleted) to public.cloud_messages.
bool SupabaseUpsertCloudMessages(const AuthServerConfig& cfg,
                                 const std::string& access_token,
                                 const std::vector<CloudMessageRow>& rows);

// Fetch ALL messages for invite_code since server creation (auto-paginates 1000 rows/page).
bool SupabaseFetchCloudMessages(const AuthServerConfig& cfg,
                                const std::string& access_token,
                                const std::string& invite_code,
                                std::vector<CloudMessageRow>& out_rows);

} // namespace velox
