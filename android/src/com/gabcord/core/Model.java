package com.gabcord.core;

import java.util.ArrayList;
import java.util.List;
import java.util.Map;

/** Estruturas que o servidor manda (state_sync, mensagens etc.), já convertidas dos mapas JSON. */
public final class Model {
    private Model() {}

    public static final int PRESENCE_ONLINE = 0, PRESENCE_AWAY = 1, PRESENCE_DND = 2, PRESENCE_INVISIBLE = 3;

    public static final class Peer {
        public long id, accountId;
        public String handle = "", username = "", customStatus = "", bio = "", avatarHash = "", bannerHash = "";
        public String activity = "", platform = "";
        public int accentColor, bannerColor, presence, pingMs;
        public boolean online, isAppOwner, muted, deafened, serverMuted, serverDeafened, speaking, streaming, cameraOn;
        public long voiceGuildId, voiceChannelId;
        public Map<String, Object> streamInfo, np;

        public static Peer from(Map<String, Object> m) {
            Peer p = new Peer();
            p.id = Json.lng(m, "id");
            p.accountId = Json.lng(m, "account_id");
            p.handle = Json.str(m, "handle");
            p.username = Json.str(m, "username");
            p.customStatus = Json.str(m, "custom_status");
            p.bio = Json.str(m, "bio");
            p.avatarHash = Json.str(m, "avatar_hash");
            p.bannerHash = Json.str(m, "banner_hash");
            p.activity = Json.str(m, "activity");
            p.platform = Json.str(m, "platform");
            p.accentColor = (int) Json.lng(m, "accent_color");
            p.bannerColor = (int) Json.lng(m, "banner_color");
            p.presence = Json.num(m, "presence", 0);
            p.pingMs = Json.num(m, "ping_ms", 0);
            p.online = Json.bool(m, "online", true);
            p.isAppOwner = Json.bool(m, "is_app_owner");
            p.muted = Json.bool(m, "muted");
            p.deafened = Json.bool(m, "deafened");
            p.serverMuted = Json.bool(m, "server_muted");
            p.serverDeafened = Json.bool(m, "server_deafened");
            p.speaking = Json.bool(m, "speaking");
            p.streaming = Json.bool(m, "streaming");
            p.cameraOn = Json.bool(m, "camera_on");
            p.voiceGuildId = Json.lng(m, "voice_guild_id");
            p.voiceChannelId = Json.lng(m, "voice_channel_id");
            p.streamInfo = Json.map(m, "stream_info");
            p.np = Json.map(m, "np");
            return p;
        }

        public String name() { return !username.isEmpty() ? username : (!handle.isEmpty() ? handle : "Alguém"); }

        public boolean isBot() { return (id & 0xF0000000L) == 0xB0000000L; }

        public boolean isMobile() { return "android".equals(platform) || "ios".equals(platform); }
    }

    public static final class Channel {
        public long id, guildId;
        public String name = "", topic = "";
        public int type; // 0 texto, 1 voz

        public boolean isVoice() { return type == 1; }
    }

    public static final class Role {
        public long id, permissions;
        public String name = "";
        public int color, position;
        public boolean hoist, isDefault;
    }

    public static final class Member {
        public long accountId, lastSeenMs;
        public String handle = "", username = "", avatarHash = "", customStatus = "";
        public int accentColor;

        public String name() { return !username.isEmpty() ? username : handle; }
    }

    public static final class Guild {
        public long id, ownerAccountId;
        public String name = "", inviteCode = "";
        public int accentColor;
        public final List<Channel> channels = new ArrayList<>();
        public final List<Role> roles = new ArrayList<>();
        public final List<Member> members = new ArrayList<>();
        public Map<String, Object> raw;

        public static Guild from(Map<String, Object> m) {
            Guild g = new Guild();
            g.raw = m;
            g.id = Json.lng(m, "id");
            g.ownerAccountId = Json.lng(m, "owner_account_id");
            g.name = Json.str(m, "name");
            g.inviteCode = Json.str(m, "invite_code");
            g.accentColor = (int) Json.lng(m, "accent_color");
            for (Map<String, Object> c : Json.maps(m, "channels")) {
                Channel ch = new Channel();
                ch.id = Json.lng(c, "id");
                ch.guildId = Json.lng(c, "guild_id", g.id);
                ch.name = Json.str(c, "name");
                ch.topic = Json.str(c, "topic");
                ch.type = Json.num(c, "type", 0);
                g.channels.add(ch);
            }
            for (Map<String, Object> r : Json.maps(m, "roles")) {
                Role ro = new Role();
                ro.id = Json.lng(r, "id");
                ro.name = Json.str(r, "name");
                ro.color = (int) Json.lng(r, "color");
                ro.position = Json.num(r, "position", 0);
                ro.permissions = Json.lng(r, "permissions");
                ro.hoist = Json.bool(r, "hoist");
                ro.isDefault = Json.bool(r, "is_default");
                g.roles.add(ro);
            }
            for (Map<String, Object> r : Json.maps(m, "members")) {
                Member me = new Member();
                me.accountId = Json.lng(r, "account_id");
                me.handle = Json.str(r, "handle");
                me.username = Json.str(r, "username");
                me.avatarHash = Json.str(r, "avatar_hash");
                me.customStatus = Json.str(r, "custom_status");
                me.accentColor = (int) Json.lng(r, "accent_color");
                me.lastSeenMs = Json.lng(r, "last_seen_ms");
                g.members.add(me);
            }
            return g;
        }

        public Channel channel(long id) {
            for (Channel c : channels) if (c.id == id) return c;
            return null;
        }
    }

    public static final class Attachment {
        public String fileId = "", filename = "", mime = "", sha256 = "", thumbHash = "";
        public long size;
        public boolean isImage, isGif;
    }

    public static final class Reaction {
        public String emoji = "";
        public final List<Long> actors = new ArrayList<>();
    }

    public static final class Message {
        public long id, channelId, authorId, authorAccountId, replyToId, timestampMs;
        public String authorName = "", content = "", replyAuthor = "", replyPreview = "";
        public int authorColor;
        public boolean isSystem, edited, pinned;
        public final List<Attachment> attachments = new ArrayList<>();
        public final List<Reaction> reactions = new ArrayList<>();
        /** Só do celular: mensagem que não conseguiu sair. */
        public boolean failed;

        public static Message from(Map<String, Object> m) {
            Message x = new Message();
            x.id = Json.lng(m, "id");
            x.channelId = Json.lng(m, "channel_id");
            x.authorId = Json.lng(m, "author_id");
            x.authorAccountId = Json.lng(m, "author_account_id");
            x.authorName = Json.str(m, "author_name");
            x.authorColor = (int) Json.lng(m, "author_color");
            x.content = Json.str(m, "content");
            x.timestampMs = Json.lng(m, "timestamp_ms");
            x.isSystem = Json.bool(m, "is_system");
            x.replyToId = Json.lng(m, "reply_to_id");
            x.replyAuthor = Json.str(m, "reply_author");
            x.replyPreview = Json.str(m, "reply_preview");
            x.edited = Json.bool(m, "edited");
            x.pinned = Json.bool(m, "pinned");
            for (Map<String, Object> a : Json.maps(m, "attachments")) {
                Attachment at = new Attachment();
                at.fileId = Json.str(a, "file_id");
                at.filename = Json.str(a, "filename");
                at.size = Json.lng(a, "size_bytes");
                at.mime = Json.str(a, "mime_type");
                at.sha256 = Json.str(a, "sha256");
                at.isImage = Json.bool(a, "is_image");
                at.isGif = Json.bool(a, "is_gif");
                at.thumbHash = Json.str(a, "thumb_hash");
                x.attachments.add(at);
            }
            for (Map<String, Object> r : Json.maps(m, "reactions")) {
                Reaction re = new Reaction();
                re.emoji = Json.str(r, "emoji");
                for (Object o : Json.list(r, "actor_ids")) if (o instanceof Number) re.actors.add(((Number) o).longValue());
                x.reactions.add(re);
            }
            return x;
        }
    }

    public static final class Friend {
        public long accountId;
        public String handle = "", displayName = "", avatarHash = "", customStatus = "";
        public boolean online, incoming, pending;
        public int accentColor;
    }
}
