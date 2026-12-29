package com.gabcord.core;

import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Sessão com o servidor do GABCORD: TLS + JSON (controle/chat) e UDP cifrado (voz/vídeo).
 * Não depende do Android: roda igual na JVM dos testes. Reconecta sozinha com espera crescente.
 */
public final class GabcordClient {
    public enum Conn { OFFLINE, CONNECTING, CONNECTED, AUTH_FAILED, UPDATE_REQUIRED }

    /** Eventos da sessão. Chamados na thread de rede: a interface deve repassar para a thread dela. */
    public interface Listener {
        void onConnection(Conn state, String detail);
        void onStateChanged();
        void onMessagesChanged(long channelId);
        void onEvent(String type, Map<String, Object> msg);
        /** Voz/áudio de tela que chegou (type 4 ou 5). Os bytes do Opus estão em pkt[off..off+len). */
        void onAudio(int type, long senderId, long seq, int flags, byte[] pkt, int off, int len);
        /** Fragmento de vídeo (pacote interno inteiro, com o cabeçalho de 28 bytes). */
        void onVideoFragment(byte[] pkt, int len);
    }

    /** De onde vem o access_token do Supabase (renovado pela camada do app quando preciso). */
    public interface TokenSource {
        String accessToken(boolean forceRefresh) throws IOException;
    }

    public static final class Config {
        public String host = "144.33.12.173";
        public int port = 47890;
        public String pin = "cedb7a8bb335abac4704ec46e43bb768e146c0d4930b20c0f380ec3c47afddad";
        public String appVersion = "1.7.0-android";
        public String platform = "android";
        public String deviceId = "";
        /** Perfil enviado no hello (nome, cores...). */
        public Map<String, Object> profile = new LinkedHashMap<>();
        public int presence = 0;
        /** Só para testes: login pelas contas locais do servidor em vez do Supabase. */
        public Map<String, Object> localAuth;
    }

    private final Config cfg;
    private final TokenSource tokens;
    private volatile Listener listener;

    private volatile boolean running;
    private Thread connThread;
    private volatile SecureLink link;
    private volatile Conn conn = Conn.OFFLINE;
    private volatile long lastRxMs;

    // ---- estado (protegido por "this")
    private long selfPeerId;
    private Map<String, Object> account = new HashMap<>();
    private final List<Model.Guild> guilds = new ArrayList<>();
    private final Map<Long, Model.Peer> peers = new LinkedHashMap<>();
    private final Map<Long, List<Model.Message>> messages = new HashMap<>();
    private final Map<Long, Boolean> hasMore = new HashMap<>();
    private final Map<Long, Boolean> historyLoading = new HashMap<>();
    private final List<Model.Friend> friends = new ArrayList<>();
    private long voiceGuildId, voiceChannelId;

    // ---- UDP
    private volatile DatagramSocket udp;
    private volatile UdpCrypto crypto;
    private volatile long udpToken;
    private volatile InetAddress udpAddr;
    private volatile int udpPort;
    private Thread udpThread;
    private final AtomicLong pingSeq = new AtomicLong();
    private final Map<Long, Long> pingSent = Collections.synchronizedMap(new HashMap<Long, Long>());
    private volatile int rttMs = -1, lossPct = 0, jitterMs = 0;
    private final long[] rttHist = new long[20];
    private int rttCount, pongsInWindow, pingsInWindow;

    private final AtomicLong voiceSeq = new AtomicLong();
    private final AtomicLong videoFrameId = new AtomicLong();
    private final AtomicLong reqIds = new AtomicLong(1);

    public GabcordClient(Config cfg, TokenSource tokens, Listener l) {
        this.cfg = cfg;
        this.tokens = tokens;
        this.listener = l;
    }

    public void setListener(Listener l) { listener = l; }

    // =====================================================================================
    // Ciclo de vida
    // =====================================================================================
    /**
     * Sessão viva de cada aparelho neste processo. O servidor derruba a sessão antiga do mesmo device_id quando
     * entra outra: duas instâncias vivas com o mesmo aparelho se derrubavam sem parar, cada uma voltando na espera da
     * outra (1, 2, 4 s...). Agora a nova encerra a velha antes de conectar.
     */
    private static final Map<String, GabcordClient> ACTIVE = new HashMap<>();
    private volatile int generation;

    private String deviceKey() {
        return cfg.host + ":" + cfg.port + "|" + (cfg.deviceId.isEmpty() ? "plataforma:" + cfg.platform : cfg.deviceId);
    }

    public void start() {
        GabcordClient prev;
        synchronized (ACTIVE) {
            prev = ACTIVE.put(deviceKey(), this);
        }
        if (prev != null && prev != this) {
            prev.listener = null; // os avisos dela não podem mais mexer na tela
            prev.stop();
        }
        synchronized (this) {
            if (running) return;
            running = true;
            final int gen = ++generation;
            connThread = new Thread(() -> connLoop(gen), "gabcord-conexao");
            connThread.setDaemon(true);
            connThread.start();
        }
    }

    public void stop() {
        synchronized (this) {
            running = false;
            generation++; // a thread antiga, se ainda estiver saindo, não volta a conectar nem com start() de novo
        }
        synchronized (ACTIVE) {
            if (ACTIVE.get(deviceKey()) == this) ACTIVE.remove(deviceKey());
        }
        SecureLink l = link;
        if (l != null) l.close();
        closeUdp();
        Thread t = connThread;
        if (t != null) t.interrupt();
        setConn(Conn.OFFLINE, "");
    }

    private boolean alive(int gen) {
        return running && generation == gen;
    }

    /** Força reconectar agora (ex.: a rede do celular voltou). */
    public void kick() {
        SecureLink l = link;
        if (l != null) l.close();
        Thread t = connThread;
        if (t != null) t.interrupt();
    }

    public Conn connection() { return conn; }

    public boolean isRunning() { return running; }

    private void setConn(Conn c, String detail) {
        conn = c;
        Listener l = listener;
        if (l != null) {
            try {
                l.onConnection(c, detail);
            } catch (RuntimeException e) {
                // erro na tela não derruba a conexão
            }
        }
    }

    private void connLoop(int gen) {
        int attempt = 0;
        boolean forceRefresh = false;
        while (alive(gen)) {
            setConn(Conn.CONNECTING, attempt == 0 ? "Conectando..." : "Reconectando...");
            String failure;
            try {
                runSession(gen, forceRefresh);
                failure = "Conexão caiu.";
                forceRefresh = false;
            } catch (AuthException e) {
                if (!forceRefresh) {
                    forceRefresh = true; // tenta uma vez com token novo
                    continue;
                }
                if (alive(gen)) {
                    setConn(Conn.AUTH_FAILED, e.getMessage());
                    running = false;
                }
                break;
            } catch (UpdateRequired e) {
                if (alive(gen)) {
                    setConn(Conn.UPDATE_REQUIRED, e.getMessage());
                    running = false;
                }
                break;
            } catch (Exception | Error e) {
                // Error (ex.: falta de memória numa imagem enorme) também só encerra a sessão: sem isto o app fechava
                failure = e.getMessage() == null ? e.toString() : e.getMessage();
            } finally {
                if (generation == gen) closeUdp();
            }
            if (!alive(gen)) break;
            // Sessão que ficou de pé um tempo caiu por causa da rede: volta já, sem herdar a espera das quedas antigas
            if (connectedSinceMs != 0 && System.currentTimeMillis() - connectedSinceMs >= HEALTHY_SESSION_MS) attempt = 0;
            connectedSinceMs = 0;
            attempt++;
            long wait = Math.min(15000, 1000L << Math.min(attempt - 1, 4));
            setConn(Conn.CONNECTING, failure + " Tentando de novo em " + (wait / 1000) + " s...");
            try {
                Thread.sleep(wait);
            } catch (InterruptedException ignored) {
                // kick(): tenta já
            }
        }
        if (generation == gen) setConn(conn == Conn.AUTH_FAILED || conn == Conn.UPDATE_REQUIRED ? conn : Conn.OFFLINE, "");
    }

    /** Sessão que durou isto conectada conta como saudável: a próxima queda reconecta em 1 s. */
    static final long HEALTHY_SESSION_MS = 20000;
    private volatile long connectedSinceMs;

    private static final class AuthException extends IOException {
        AuthException(String m) { super(m); }
    }

    private static final class UpdateRequired extends IOException {
        UpdateRequired(String m) { super(m); }
    }

    private void runSession(int gen, boolean forceRefresh) throws Exception {
        SecureLink l = SecureLink.connect(cfg.host, cfg.port, cfg.pin, 8000);
        link = l;
        try {
            runSession(gen, forceRefresh, l);
        } finally {
            if (link == l) link = null;
            l.close();
        }
    }

    private void runSession(int gen, boolean forceRefresh, SecureLink l) throws Exception {
        // stop() no meio da conexão: esta tentativa não pode entrar (ela derrubaria a sessão nova do mesmo aparelho)
        if (!alive(gen)) throw new IOException("Parado.");
        Map<String, Object> hello;
        if (cfg.localAuth != null) {
            hello = new LinkedHashMap<>(cfg.localAuth);
        } else {
            String tok = tokens.accessToken(forceRefresh);
            hello = new LinkedHashMap<>();
            hello.put("type", "hello");
            hello.put("session_token", "");
            hello.put("supabase_access_token", tok);
        }
        hello.put("app_version", cfg.appVersion);
        hello.put("platform", cfg.platform);
        hello.put("device_id", cfg.deviceId);
        hello.put("protocol_version", 1);
        hello.put("presence", cfg.presence);
        for (Map.Entry<String, Object> e : cfg.profile.entrySet()) if (!hello.containsKey(e.getKey())) hello.put(e.getKey(), e.getValue());
        if (!alive(gen)) throw new IOException("Parado.");
        l.send(hello);

        // Espera o welcome (até 20 s)
        l.setReadTimeout(20000);
        boolean welcomed = false;
        while (!welcomed) {
            Map<String, Object> m = l.read();
            String type = Json.str(m, "type");
            if ("auth_result".equals(type)) {
                if (!Json.bool(m, "ok")) {
                    throw new AuthException(Json.str(m, "message", "Não foi possível entrar."));
                }
                synchronized (this) {
                    Map<String, Object> acc = Json.map(m, "account");
                    if (acc != null) account = acc;
                }
                emit(type, m);
            } else if ("update_required".equals(type)) {
                throw new UpdateRequired("Esta versão do app ficou desatualizada. Baixe a nova versão do GABCORD para celular.");
            } else if ("welcome".equals(type)) {
                if (!alive(gen)) throw new IOException("Parado.");
                onWelcome(m);
                welcomed = true;
            } else if ("error".equals(type)) {
                emit(type, m);
            }
        }
        l.setReadTimeout(0);
        if (!alive(gen)) throw new IOException("Parado.");
        lastRxMs = System.currentTimeMillis();
        connectedSinceMs = lastRxMs;
        setConn(Conn.CONNECTED, "Conectado");
        fetchInitialHistory();

        Thread keeper = new Thread(() -> keepaliveLoop(l), "gabcord-keepalive");
        keeper.setDaemon(true);
        keeper.start();
        try {
            while (alive(gen) && link == l) {
                Map<String, Object> m = l.read();
                lastRxMs = System.currentTimeMillis();
                try {
                    handle(m);
                } catch (RuntimeException e) {
                    // mensagem estranha não derruba a sessão
                }
            }
        } finally {
            keeper.interrupt();
        }
    }

    /** Keepalive do TCP: 8 s na call (queda percebida em ~26 s); fora dela, 20 s, para o rádio do celular descansar. */
    static final long KEEPALIVE_CALL_MS = 8000, KEEPALIVE_IDLE_MS = 20000;

    private void keepaliveLoop(SecureLink l) {
        long lastKeep = 0, lastPing = 0;
        try {
            while (running && link == l) {
                long now = System.currentTimeMillis();
                boolean inCall = voiceChannelId() != 0;
                long every = inCall ? KEEPALIVE_CALL_MS : KEEPALIVE_IDLE_MS;
                if (now - lastKeep >= every) {
                    lastKeep = now;
                    l.send(Json.o("type", "keepalive"));
                }
                if (now - lastRxMs > every * 3 + 2000) {
                    l.close(); // link morto: o laço de leitura cai e reconecta
                    return;
                }
                // Ping UDP a cada segundo só na call (ping e perda na tela da call). Fora dela, junto com o keepalive:
                // antes saía um por segundo o tempo todo e o rádio do 4G nunca dormia
                if (inCall || now - lastPing >= every) {
                    lastPing = now;
                    sendPing();
                }
                Thread.sleep(inCall ? 1000 : 2000);
            }
        } catch (InterruptedException e) {
            // a sessão acabou
        } catch (Exception e) {
            l.close();
        }
    }

    // =====================================================================================
    // Mensagens do servidor
    // =====================================================================================
    private void onWelcome(Map<String, Object> m) {
        synchronized (this) {
            selfPeerId = Json.lng(m, "peer_id");
            Map<String, Object> acc = Json.map(m, "account");
            if (acc != null) account = acc;
            applyGuildsLocked(Json.maps(m, "guilds"));
            applyPeersLocked(Json.maps(m, "peers"));
            udpToken = Json.lng(m, "udp_token");
            udpPort = Json.num(m, "udp_port", cfg.port);
            voiceGuildId = 0;
            voiceChannelId = 0;
        }
        try {
            openUdp(Bytes.unhex(Json.str(m, "udp_key")));
        } catch (Exception e) {
            emit("error", Json.o("message", "Voz indisponível: " + e.getMessage()));
        }
        emit("welcome", m);
        Listener l = listener;
        try {
            if (l != null) l.onStateChanged();
        } catch (RuntimeException e) {
            // erro na tela não derruba a conexão
        }
    }

    /**
     * Depois do welcome: recarrega só os canais que a pessoa já abriu nesta sessão do app (para pegar o que chegou
     * enquanto estava sem rede). Antes vinham 80 mensagens de TODOS os canais a cada reconexão, mesmo sem abrir nenhum.
     */
    private void fetchInitialHistory() {
        List<long[]> chans = new ArrayList<>();
        synchronized (this) {
            historyLoading.clear();
            historyLoaded.clear();
            for (Model.Guild g : guilds) for (Model.Channel c : g.channels) if (!c.isVoice() && historyWanted.contains(c.id)) chans.add(new long[]{g.id, c.id});
        }
        for (long[] gc : chans) fetchHistory(gc[0], gc[1], 0);
    }

    /** Canais que a pessoa abriu (o histórico deles é mantido em dia) e os já carregados nesta conexão. */
    private final java.util.Set<Long> historyWanted = new java.util.HashSet<>(), historyLoaded = new java.util.HashSet<>();

    /** A tela do chat abriu este canal: busca o histórico se ainda não veio nesta conexão. */
    public void openChannel(long guildId, long channelId) {
        synchronized (this) {
            historyWanted.add(channelId);
            if (historyLoaded.contains(channelId)) return;
        }
        fetchHistory(guildId, channelId, 0);
    }

    private void applyGuildsLocked(List<Map<String, Object>> gl) {
        guilds.clear();
        for (Map<String, Object> g : gl) guilds.add(Model.Guild.from(g));
    }

    private void applyPeersLocked(List<Map<String, Object>> pl) {
        peers.clear();
        for (Map<String, Object> p : pl) {
            Model.Peer x = Model.Peer.from(p);
            peers.put(x.id, x);
        }
        Model.Peer me = peers.get(selfPeerId);
        if (me != null) {
            voiceGuildId = me.voiceGuildId;
            voiceChannelId = me.voiceChannelId;
        }
    }

    private void handle(Map<String, Object> m) {
        String type = Json.str(m, "type");
        Listener l = listener;
        switch (type) {
            case "keepalive_ack":
                return;
            case "state_sync":
                synchronized (this) {
                    if (m.containsKey("guilds")) applyGuildsLocked(Json.maps(m, "guilds"));
                    if (m.containsKey("peers")) applyPeersLocked(Json.maps(m, "peers"));
                }
                if (l != null) l.onStateChanged();
                return;
            case "peer_update": {
                Map<String, Object> pm = Json.map(m, "peer");
                if (pm == null) return;
                Model.Peer p = Model.Peer.from(pm);
                synchronized (this) {
                    peers.put(p.id, p);
                    if (p.id == selfPeerId) {
                        voiceGuildId = p.voiceGuildId;
                        voiceChannelId = p.voiceChannelId;
                    }
                }
                if (l != null) l.onStateChanged();
                return;
            }
            case "chat_message": {
                Map<String, Object> mm = Json.map(m, "message");
                if (mm == null) return;
                Model.Message msg = Model.Message.from(mm);
                synchronized (this) {
                    List<Model.Message> list = channelListLocked(msg.channelId);
                    upsertLocked(list, msg);
                }
                if (l != null) l.onMessagesChanged(msg.channelId);
                emit(type, m);
                return;
            }
            case "message_updated": {
                Map<String, Object> mm = Json.map(m, "message");
                if (mm == null) return;
                Model.Message msg = Model.Message.from(mm);
                long cid = msg.channelId != 0 ? msg.channelId : Json.lng(m, "channel_id");
                msg.channelId = cid;
                synchronized (this) {
                    upsertLocked(channelListLocked(cid), msg);
                }
                if (l != null) l.onMessagesChanged(cid);
                return;
            }
            case "message_deleted": {
                long cid = Json.lng(m, "channel_id"), mid = Json.lng(m, "message_id");
                synchronized (this) {
                    List<Model.Message> list = channelListLocked(cid);
                    for (int i = 0; i < list.size(); i++) if (list.get(i).id == mid) { list.remove(i); break; }
                }
                if (l != null) l.onMessagesChanged(cid);
                return;
            }
            case "chat_history": {
                long cid = Json.lng(m, "channel_id");
                synchronized (this) {
                    List<Model.Message> list = channelListLocked(cid);
                    boolean append = Json.bool(m, "append");
                    boolean merge = Json.bool(m, "merge");
                    if (!append && !merge && Json.num(m, "chunk_index", 0) == 0) list.clear();
                    for (Map<String, Object> mm : Json.maps(m, "messages")) upsertLocked(list, Model.Message.from(mm));
                    if (m.containsKey("has_more")) hasMore.put(cid, Json.bool(m, "has_more"));
                    if (Json.bool(m, "done", true)) historyLoading.put(cid, false);
                    // Mensagens que ficaram só na memória: mantém as 600 mais novas
                    while (list.size() > 600) {
                        list.remove(0);
                        hasMore.put(cid, true);
                    }
                }
                if (l != null) l.onMessagesChanged(cid);
                return;
            }
            case "friends_sync": {
                synchronized (this) {
                    friends.clear();
                    for (Map<String, Object> f : Json.maps(m, "friends")) {
                        Model.Friend fr = new Model.Friend();
                        fr.accountId = Json.lng(f, "account_id");
                        fr.handle = Json.str(f, "handle");
                        fr.displayName = Json.str(f, "display_name");
                        fr.avatarHash = Json.str(f, "avatar_hash");
                        fr.customStatus = Json.str(f, "custom_status");
                        fr.online = Json.bool(f, "online");
                        fr.accentColor = (int) Json.lng(f, "accent_color");
                        friends.add(fr);
                    }
                    for (Map<String, Object> f : Json.maps(m, "requests")) {
                        Model.Friend fr = new Model.Friend();
                        fr.accountId = Json.lng(f, "account_id");
                        fr.handle = Json.str(f, "handle");
                        fr.displayName = Json.str(f, "display_name");
                        fr.avatarHash = Json.str(f, "avatar_hash");
                        fr.accentColor = (int) Json.lng(f, "accent_color");
                        fr.incoming = Json.bool(f, "incoming");
                        fr.pending = true;
                        friends.add(fr);
                    }
                }
                if (l != null) l.onStateChanged();
                return;
            }
            case "force_voice_disconnect":
                synchronized (this) {
                    voiceGuildId = 0;
                    voiceChannelId = 0;
                }
                emit(type, m);
                if (l != null) l.onStateChanged();
                return;
            case "update_required":
                emit(type, m);
                return;
            default:
                emit(type, m);
        }
    }

    private void emit(String type, Map<String, Object> m) {
        Listener l = listener;
        if (l == null) return;
        try {
            l.onEvent(type, m);
        } catch (RuntimeException e) {
            // erro na tela não derruba a conexão
        }
    }

    private List<Model.Message> channelListLocked(long cid) {
        List<Model.Message> list = messages.get(cid);
        if (list == null) {
            list = new ArrayList<>();
            messages.put(cid, list);
        }
        return list;
    }

    private static void upsertLocked(List<Model.Message> list, Model.Message msg) {
        // A lista fica em ordem de id (o id cresce com o tempo no servidor)
        int lo = 0, hi = list.size() - 1;
        while (lo <= hi) {
            int mid = (lo + hi) >>> 1;
            long v = list.get(mid).id;
            if (v == msg.id) {
                list.set(mid, msg);
                return;
            }
            if (Long.compareUnsigned(v, msg.id) < 0) lo = mid + 1; else hi = mid - 1;
        }
        list.add(lo, msg);
    }

    // =====================================================================================
    // Leitura do estado (cópias para a interface)
    // =====================================================================================
    public synchronized long selfPeerId() { return selfPeerId; }

    public synchronized long selfAccountId() { return Json.lng(account, "account_id"); }

    public synchronized Map<String, Object> account() { return new HashMap<>(account); }

    public synchronized List<Model.Guild> guilds() { return new ArrayList<>(guilds); }

    public synchronized List<Model.Peer> peers() { return new ArrayList<>(peers.values()); }

    public synchronized Model.Peer peer(long id) { return peers.get(id); }

    public synchronized Model.Peer self() { return peers.get(selfPeerId); }

    public synchronized List<Model.Message> messages(long channelId) {
        List<Model.Message> l = messages.get(channelId);
        return l == null ? new ArrayList<Model.Message>() : new ArrayList<>(l);
    }

    public synchronized boolean hasMoreHistory(long channelId) {
        Boolean b = hasMore.get(channelId);
        return b != null && b;
    }

    public synchronized List<Model.Friend> friends() { return new ArrayList<>(friends); }

    public synchronized long voiceChannelId() { return voiceChannelId; }

    public synchronized long voiceGuildId() { return voiceGuildId; }

    /** Quem está num canal de voz (sem duplicar a mesma conta). */
    public synchronized List<Model.Peer> voiceMembers(long channelId) {
        List<Model.Peer> r = new ArrayList<>();
        for (Model.Peer p : peers.values()) if (p.voiceChannelId == channelId && channelId != 0) r.add(p);
        return r;
    }

    public int rttMs() { return rttMs; }

    /** Pings UDP mandados desde o início (para conferir o gasto de bateria nos testes). */
    public long udpPingsSent() { return pingSeq.get(); }

    public int lossPct() { return lossPct; }

    public int jitterMs() { return jitterMs; }

    // =====================================================================================
    // Pedidos (controle)
    // =====================================================================================
    public static Json.U64 id(long v) { return new Json.U64(v); }

    /** Manda um pedido. Devolve false se não está conectado (a mensagem não saiu). */
    public boolean send(Map<String, Object> m) {
        SecureLink l = link;
        if (l == null || conn != Conn.CONNECTED) return false;
        try {
            l.send(m);
            return true;
        } catch (IOException e) {
            l.close();
            return false;
        }
    }

    public boolean sendMessage(long guildId, long channelId, String content, long replyTo) {
        return send(Json.o("type", "send_message", "guild_id", id(guildId), "channel_id", id(channelId),
                "content", content, "reply_to_id", id(replyTo)));
    }

    public boolean editMessage(long guildId, long channelId, long messageId, String content) {
        return send(Json.o("type", "edit_message", "guild_id", id(guildId), "channel_id", id(channelId),
                "message_id", id(messageId), "content", content));
    }

    public boolean deleteMessage(long guildId, long channelId, long messageId) {
        return send(Json.o("type", "delete_message", "guild_id", id(guildId), "channel_id", id(channelId),
                "message_id", id(messageId)));
    }

    public boolean pinMessage(long guildId, long channelId, long messageId, boolean pinned) {
        return send(Json.o("type", "pin_message", "guild_id", id(guildId), "channel_id", id(channelId),
                "message_id", id(messageId), "pinned", pinned));
    }

    public boolean toggleReaction(long guildId, long channelId, long messageId, String emoji) {
        return send(Json.o("type", "toggle_reaction", "guild_id", id(guildId), "channel_id", id(channelId),
                "message_id", id(messageId), "emoji", emoji));
    }

    public boolean votePoll(long guildId, long channelId, long messageId, int option) {
        return send(Json.o("type", "poll_vote", "guild_id", id(guildId), "channel_id", id(channelId),
                "message_id", id(messageId), "option", option));
    }

    private long lastTypingMs;

    public void typing(long guildId, long channelId) {
        long now = System.currentTimeMillis();
        if (now - lastTypingMs < 4000) return;
        lastTypingMs = now;
        send(Json.o("type", "typing_start", "guild_id", id(guildId), "channel_id", id(channelId)));
    }

    /** beforeId = 0: as mais novas; senão, as anteriores a beforeId (rolar para cima). */
    public void fetchHistory(long guildId, long channelId, long beforeId) {
        synchronized (this) {
            Boolean busy = historyLoading.get(channelId);
            if (beforeId != 0 && busy != null && busy) return;
            if (conn != Conn.CONNECTED) return; // sem conexão o pedido não sai; o welcome recarrega os canais abertos
            historyLoading.put(channelId, true);
            if (beforeId == 0) historyLoaded.add(channelId);
        }
        send(Json.o("type", "fetch_history", "guild_id", id(guildId), "channel_id", id(channelId),
                "limit", beforeId == 0 ? 80 : 100, "before_id", id(beforeId), "merge", false));
    }

    public void fetchOlder(long guildId, long channelId) {
        long oldest = 0;
        synchronized (this) {
            List<Model.Message> l = messages.get(channelId);
            if (l != null && !l.isEmpty()) oldest = l.get(0).id;
        }
        if (oldest != 0) fetchHistory(guildId, channelId, oldest);
    }

    public boolean joinVoice(long guildId, long channelId) {
        synchronized (this) {
            voiceGuildId = guildId;
            voiceChannelId = channelId;
        }
        // a perda mostrada na call conta só os pings da call (fora dela sai um a cada 20 s)
        synchronized (rttHist) {
            pingsInWindow = 0;
            pongsInWindow = 0;
            lossPct = 0;
        }
        boolean ok = send(Json.o("type", "join_voice", "guild_id", id(guildId), "channel_id", id(channelId)));
        sendUdpHello();
        sendPing();
        return ok;
    }

    public void leaveVoice() {
        synchronized (this) {
            voiceGuildId = 0;
            voiceChannelId = 0;
        }
        send(Json.o("type", "leave_voice"));
    }

    public void voiceState(boolean muted, boolean deafened, boolean speaking) {
        send(Json.o("type", "voice_state", "muted", muted, "deafened", deafened, "speaking", speaking));
    }

    private long lastVoicePingSent;

    public void reportVoicePing() {
        long now = System.currentTimeMillis();
        int r = rttMs;
        if (r <= 0 || now - lastVoicePingSent < 10000 || voiceChannelId == 0) return;
        lastVoicePingSent = now;
        send(Json.o("type", "voice_ping", "ms", Math.min(9999, r)));
    }

    public void setPresence(int presence) {
        cfg.presence = presence;
        send(Json.o("type", "set_presence", "presence", presence));
    }

    public void updateProfile(String username, int accent, int banner, String status, String bio) {
        send(Json.o("type", "update_profile", "username", username, "accent_color", accent & 0xFFFFFFFFL,
                "banner_color", banner & 0xFFFFFFFFL, "custom_status", status, "bio", bio));
    }

    public void setProfileMedia(String kind, byte[] png) {
        if (png == null) {
            send(Json.o("type", "set_profile_media", "kind", kind, "hash", ""));
            return;
        }
        send(Json.o("type", "set_profile_media", "kind", kind, "hash", Bytes.mediaHash(png), "data_b64", Base64.encode(png)));
    }

    public void getPeerMedia(String hash) {
        if (hash == null || hash.isEmpty()) return;
        send(Json.o("type", "get_peer_media", "hash", hash));
    }

    public void watchStream(long streamerId) {
        send(Json.o("type", "watch_stream", "streamer_id", id(streamerId)));
        if (streamerId != 0) {
            sendUdpHello();
            requestKeyframe(streamerId, false);
            send(Json.o("type", "request_keyframe", "streamer_id", id(streamerId)));
        }
    }

    public void cameraView(boolean enabled) { send(Json.o("type", "camera_view", "enabled", enabled)); }

    public void cameraState(boolean on) { send(Json.o("type", "camera_state", "on", on)); }

    public void botControl(long guildId, String action, int volume) {
        Map<String, Object> m = Json.o("type", "bot_control", "guild_id", id(guildId), "action", action);
        if (volume >= 0) m.put("volume", volume);
        send(m);
    }

    public void callPing() { send(Json.o("type", "call_ping")); }

    public void friendRequest(String target) { send(Json.o("type", "friend_request", "target", target)); }

    public void friendRespond(long accountId, boolean accept) {
        send(Json.o("type", "friend_respond", "account_id", id(accountId), "accept", accept));
    }

    public void friendRemove(long accountId) { send(Json.o("type", "friend_remove", "account_id", id(accountId))); }

    public void soundboardList(long guildId) { send(Json.o("type", "soundboard_list", "guild_id", id(guildId))); }

    public void soundboardGet(long guildId, String soundId) {
        send(Json.o("type", "soundboard_get", "guild_id", id(guildId), "sound_id", soundId));
    }

    public long nextReqId() { return reqIds.getAndIncrement(); }

    // =====================================================================================
    // UDP
    // =====================================================================================
    private void openUdp(byte[] key) throws Exception {
        closeUdp();
        crypto = new UdpCrypto(key, selfPeerId);
        udpAddr = InetAddress.getByName(cfg.host);
        DatagramSocket s = new DatagramSocket();
        s.setReceiveBufferSize(1 << 20);
        s.setSendBufferSize(1 << 19);
        s.connect(udpAddr, udpPort);
        udp = s;
        udpThread = new Thread(() -> udpLoop(s), "gabcord-udp");
        udpThread.setDaemon(true);
        udpThread.setPriority(Thread.MAX_PRIORITY);
        udpThread.start();
        for (int i = 0; i < 3; i++) sendUdpHello();
    }

    private void closeUdp() {
        DatagramSocket s = udp;
        udp = null;
        if (s != null) s.close();
    }

    private void sendRaw(byte[] plain) {
        DatagramSocket s = udp;
        UdpCrypto c = crypto;
        if (s == null || c == null) return;
        try {
            byte[] d = c.seal(plain, 0, plain.length);
            s.send(new DatagramPacket(d, d.length));
        } catch (Exception ignored) {
            // rede trocando (Wi-Fi/4G): o próximo pacote resolve
        }
    }

    public void sendUdpHello() {
        sendRaw(Packets.control(Packets.HELLO, 0, selfPeerId, udpToken, 0, System.nanoTime() / 1000));
    }

    private void sendPing() {
        long seq = pingSeq.incrementAndGet();
        long now = System.nanoTime() / 1000;
        pingSent.put(seq, now);
        synchronized (rttHist) {
            pingsInWindow++;
            // pings sem resposta em 1,2 s contam como perdidos
            if (pingsInWindow >= 20) {
                lossPct = Math.max(0, Math.min(100, (pingsInWindow - pongsInWindow) * 100 / pingsInWindow));
                pingsInWindow = 0;
                pongsInWindow = 0;
            }
        }
        pingSent.keySet().removeIf(k -> k < seq - 30);
        sendRaw(Packets.control(Packets.PING, 0, selfPeerId, udpToken, seq & 0xFFFFFFFFL, now));
        reportVoicePing();
    }

    public void requestKeyframe(long streamerId, boolean camera) {
        sendRaw(Packets.control(Packets.PLI, camera ? Packets.PLI_FLAG_CAMERA : 0, selfPeerId, udpToken, streamerId,
                System.nanoTime() / 1000));
    }

    /** Manda um quadro Opus (20 ms) da voz. */
    public void sendVoice(byte[] opus, int off, int len, boolean speaking) {
        long seq = voiceSeq.incrementAndGet();
        sendRaw(Packets.voice(Packets.VOICE, speaking ? Packets.VOICE_FLAG_SPEAKING : 0, selfPeerId, udpToken,
                seq & 0xFFFFFFFFL, System.nanoTime() / 1000000L, opus, off, len));
    }

    /** Manda um quadro de vídeo (Annex-B) cortado em fragmentos de 1200 bytes. */
    public void sendVideoFrame(byte[] frame, int len, boolean key, int kind, int w, int h) {
        long fid = videoFrameId.incrementAndGet();
        int count = Math.max(1, (len + Packets.VIDEO_FRAG - 1) / Packets.VIDEO_FRAG);
        if (count > 4096) return;
        long ts = System.nanoTime() / 1000000L;
        for (int i = 0; i < count; i++) {
            int off = i * Packets.VIDEO_FRAG;
            int n = Math.min(Packets.VIDEO_FRAG, len - off);
            int flags = (key ? Packets.VIDEO_FLAG_KEY : 0) | (i == count - 1 ? Packets.VIDEO_FLAG_LAST : 0);
            sendRaw(Packets.videoFrag(Packets.CODEC_H264, flags, kind, selfPeerId, udpToken, fid & 0xFFFFFFFFL, i, count, w, h,
                    ts, frame, off, n));
            if (key && (i & 7) == 7) {
                try { Thread.sleep(1); } catch (InterruptedException ignored) {}
            }
        }
    }

    private void udpLoop(DatagramSocket s) {
        byte[] buf = new byte[2048];
        DatagramPacket p = new DatagramPacket(buf, buf.length);
        while (udp == s) {
            try {
                p.setLength(buf.length);
                s.receive(p);
            } catch (IOException e) {
                if (udp != s) return;
                continue;
            }
            try {
                handleUdp(buf, p.getLength());
            } catch (RuntimeException e) {
                // pacote estranho: ignora (uma exceção aqui matava a thread e fechava o app)
            }
        }
    }

    private void handleUdp(byte[] buf, int n) {
        {
            UdpCrypto c = crypto;
            if (c == null) return;
            byte[] in = c.open(buf, n);
            if (in == null || in.length < 4) return;
            int type = in[0] & 0xff;
            Listener l = listener;
            switch (type) {
                case Packets.PONG: {
                    if (in.length < 24) break;
                    long seq = Bytes.u32(in, 12);
                    Long sent = pingSent.remove(seq);
                    if (sent != null) {
                        int rtt = (int) ((System.nanoTime() / 1000 - sent) / 1000);
                        synchronized (rttHist) {
                            pongsInWindow++;
                            int prev = rttMs;
                            rttHist[rttCount++ % rttHist.length] = rtt;
                            rttMs = rtt;
                            if (prev > 0) jitterMs = (jitterMs * 7 + Math.abs(rtt - prev)) / 8;
                        }
                    }
                    break;
                }
                case Packets.VOICE:
                case Packets.STREAM_AUDIO: {
                    if (in.length < 20) break;
                    int len = Bytes.u16(in, 2);
                    if (20 + len > in.length) break;
                    if (l != null) l.onAudio(type, Bytes.u32(in, 4), Bytes.u32(in, 12), in[1] & 0xff, in, 20, len);
                    break;
                }
                case Packets.VIDEO:
                    if (in.length >= 28 && l != null) l.onVideoFragment(in, in.length);
                    break;
                case Packets.PLI:
                    if (l != null && in.length >= 8) {
                        Map<String, Object> m = Json.o("type", "udp_pli", "camera", (in[1] & Packets.PLI_FLAG_CAMERA) != 0,
                                "from", Bytes.u32(in, 4));
                        l.onEvent("udp_pli", m);
                    }
                    break;
                default:
                    break;
            }
        }
    }

    // =====================================================================================
    // Arquivos (VLF1): conexão TLS separada
    // =====================================================================================
    public interface Progress {
        void onProgress(long done, long total);
    }

    /** Envia os bytes de um anexo depois do file_upload_ready. Devolve o sha256 do servidor. */
    public String uploadFile(String transferToken, byte[] data, Progress pr) throws IOException {
        SecureLink f = SecureLink.connect(cfg.host, cfg.port, cfg.pin, 8000);
        try {
            f.setReadTimeout(30000);
            f.writeRaw(fileHeader(1, transferToken), 0, 72);
            int chunk = 64 * 1024;
            for (int off = 0; off < data.length; off += chunk) {
                int n = Math.min(chunk, data.length - off);
                f.writeRaw(data, off, n);
                if (pr != null) pr.onProgress(off + n, data.length);
            }
            f.flush();
            byte[] st = new byte[1];
            f.readFully(st);
            if (st[0] != 1) throw new IOException("O servidor recusou o arquivo.");
            byte[] sha = new byte[64];
            f.readFully(sha);
            return Bytes.utf8(sha, 0, 64);
        } finally {
            f.close();
        }
    }

    /** Baixa um anexo depois do file_download_ready. */
    public byte[] downloadFile(String transferToken, long maxBytes, Progress pr) throws IOException {
        SecureLink f = SecureLink.connect(cfg.host, cfg.port, cfg.pin, 8000);
        try {
            f.setReadTimeout(30000);
            f.writeRaw(fileHeader(2, transferToken), 0, 72);
            f.flush();
            byte[] st = new byte[1];
            f.readFully(st);
            if (st[0] != 1) throw new IOException("Arquivo indisponível no servidor.");
            byte[] tb = new byte[8];
            f.readFully(tb);
            long total = Bytes.u64(tb, 0);
            if (total < 0 || total > maxBytes) throw new IOException("Arquivo grande demais para abrir no celular.");
            byte[] out = new byte[(int) total];
            int off = 0;
            java.io.InputStream in = f.input();
            while (off < total) {
                int n = in.read(out, off, (int) Math.min(65536, total - off));
                if (n < 0) throw new IOException("Download interrompido.");
                off += n;
                if (pr != null) pr.onProgress(off, total);
            }
            return out;
        } finally {
            f.close();
        }
    }

    private static byte[] fileHeader(int dir, String token) {
        byte[] h = new byte[72];
        Bytes.putU32(h, 0, SecureLink.MAGIC_FILE);
        h[4] = (byte) dir;
        byte[] t = Bytes.utf8(token);
        System.arraycopy(t, 0, h, 8, Math.min(64, t.length));
        return h;
    }
}
