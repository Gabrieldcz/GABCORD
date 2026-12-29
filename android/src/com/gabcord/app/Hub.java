package com.gabcord.app;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.LruCache;

import com.gabcord.core.Base64;
import com.gabcord.core.Bytes;
import com.gabcord.core.GabcordClient;
import com.gabcord.core.Json;
import com.gabcord.core.Model;
import com.gabcord.core.Supabase;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Estado do app inteiro: sessão da nuvem, conexão com o servidor, cache de imagens, call e vídeo. */
public final class Hub implements GabcordClient.Listener, GabcordClient.TokenSource {
    public static final String VERSION = "1.0.2";

    private static Hub inst;

    public static synchronized Hub get(Context c) {
        if (inst == null) {
            installCrashRecorder(c);
            inst = new Hub(c.getApplicationContext());
        }
        return inst;
    }

    public static Hub peek() { return inst; }

    /** O que a interface escuta (sempre chamado na thread principal). */
    public interface View {
        void onHubChanged(String what, Object arg);
    }

    public final Context ctx;
    public final Handler main = new Handler(Looper.getMainLooper());
    public final SharedPreferences prefs;
    public final ExecutorService bg = Executors.newFixedThreadPool(3);
    private final CopyOnWriteArrayList<View> views = new CopyOnWriteArrayList<>();

    public volatile GabcordClient client;
    private volatile Supabase.Session session;
    private volatile long accessExpiresAtMs;
    private Map<String, Object> cloudProfile;

    public volatile String connDetail = "";
    public volatile GabcordClient.Conn conn = GabcordClient.Conn.OFFLINE;

    // estado da interface
    public long currentGuildId, currentChannelId;
    public boolean appVisible;
    public final Map<Long, Integer> unread = new HashMap<>();
    public final Map<Long, Boolean> mentioned = new HashMap<>();
    /** canal -> (peer -> nome, expira) */
    public final Map<Long, Map<Long, Object[]>> typing = new HashMap<>();

    // call
    public volatile VoiceEngine voice;
    public final VideoHub video;
    public volatile CameraSender camera;
    public volatile boolean muted, deafened;
    public volatile boolean speaker = true;
    public volatile int cameraViewers;
    public volatile long watchingStreamer;
    public volatile boolean callScreenVisible;

    private Hub(Context c) {
        ctx = c;
        prefs = c.getSharedPreferences("gabcord", Context.MODE_PRIVATE);
        Ui.density = c.getResources().getDisplayMetrics().density;
        video = new VideoHub(this);
        muted = prefs.getBoolean("muted", false);
        deafened = prefs.getBoolean("deafened", false);
        speaker = prefs.getBoolean("speaker", true);
        mediaDir = new File(c.getCacheDir(), "midia");
        mediaDir.mkdirs();
        watchNetwork();
    }

    // =====================================================================================
    // Rede do celular: trocou de Wi-Fi para 4G (ou a rede voltou) -> reconecta na hora
    // =====================================================================================
    private android.net.Network currentNet;
    private boolean netLost;

    /**
     * Sem isto, ao trocar de rede o app ficava preso no socket velho até o keepalive desistir (26 s a 1 min) e ainda
     * esperava a vez da próxima tentativa. Avisos do sistema, sem consulta periódica (não gasta bateria).
     */
    private void watchNetwork() {
        try {
            android.net.ConnectivityManager cm = ctx.getSystemService(android.net.ConnectivityManager.class);
            if (cm == null) return;
            cm.registerDefaultNetworkCallback(new android.net.ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(android.net.Network n) {
                    main.post(() -> {
                        android.net.Network prev = currentNet;
                        boolean lost = netLost;
                        currentNet = n;
                        netLost = false;
                        GabcordClient c = client;
                        if (c == null || !c.isRunning()) return;
                        // Rede diferente ou rede que caiu e voltou: o socket velho morreu junto (mesmo que ainda pareça
                        // conectado). Sem queda (aviso repetido do sistema): só se não está conectado
                        if ((prev != null && !prev.equals(n)) || lost || c.connection() != GabcordClient.Conn.CONNECTED) {
                            diag("rede mudou: reconectando");
                            c.kick();
                        }
                    });
                }

                @Override
                public void onLost(android.net.Network n) {
                    main.post(() -> {
                        if (n.equals(currentNet)) netLost = true; // a anterior fica guardada para comparar
                    });
                }
            });
        } catch (RuntimeException e) {
            // aparelho sem o serviço: continua com o keepalive
        }
    }

    // =====================================================================================
    // Diagnóstico: últimos eventos da conexão e o último erro que fechou o app (para mandar ao dono)
    // =====================================================================================
    private final java.util.ArrayDeque<String> diagLog = new java.util.ArrayDeque<>();

    public void diag(String s) {
        String line = new java.text.SimpleDateFormat("dd/MM HH:mm:ss", java.util.Locale.US).format(new java.util.Date()) + " " + s;
        synchronized (diagLog) {
            diagLog.addLast(line);
            while (diagLog.size() > 40) diagLog.removeFirst();
        }
    }

    public File crashFile() { return new File(ctx.getFilesDir(), "ultimo-erro.txt"); }

    /** Texto para copiar: versão, aparelho, eventos da conexão e o último erro (sem token nem e-mail). */
    public String diagnostics() {
        StringBuilder b = new StringBuilder();
        b.append("GABCORD Android ").append(VERSION).append(" · Android ").append(Build.VERSION.RELEASE)
                .append(" (API ").append(Build.VERSION.SDK_INT).append(") · ").append(Build.MANUFACTURER).append(' ')
                .append(Build.MODEL).append('\n');
        GabcordClient c = client;
        b.append("Conexão: ").append(conn).append(' ').append(connDetail);
        if (c != null && c.rttMs() > 0) b.append(" · ping ").append(c.rttMs()).append(" ms");
        b.append("\n\n");
        synchronized (diagLog) {
            for (String s : diagLog) b.append(s).append('\n');
        }
        byte[] crash = readSmall(crashFile());
        if (crash != null) {
            try {
                b.append("\nÚltimo erro que fechou o app:\n").append(new String(crash, "UTF-8"));
            } catch (java.io.UnsupportedEncodingException ignored) {}
        }
        return b.toString();
    }

    private static byte[] readSmall(File f) {
        if (!f.exists() || f.length() > 64 * 1024) return null;
        try (RandomAccessFile r = new RandomAccessFile(f, "r")) {
            byte[] b = new byte[(int) r.length()];
            r.readFully(b);
            return b;
        } catch (IOException e) {
            return null;
        }
    }

    /** Guarda o erro que fecharia o app (o Android continua fechando: só fica o relatório). */
    static void installCrashRecorder(Context c) {
        final Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
        if (prev instanceof CrashRecorder) return;
        Thread.setDefaultUncaughtExceptionHandler(new CrashRecorder(c.getApplicationContext(), prev));
    }

    private static final class CrashRecorder implements Thread.UncaughtExceptionHandler {
        final Context ctx;
        final Thread.UncaughtExceptionHandler prev;

        CrashRecorder(Context c, Thread.UncaughtExceptionHandler p) {
            ctx = c;
            prev = p;
        }

        @Override
        public void uncaughtException(Thread t, Throwable e) {
            try (FileOutputStream o = new FileOutputStream(new File(ctx.getFilesDir(), "ultimo-erro.txt"))) {
                java.io.StringWriter sw = new java.io.StringWriter();
                e.printStackTrace(new java.io.PrintWriter(sw));
                String head = new java.text.SimpleDateFormat("dd/MM/yyyy HH:mm:ss", java.util.Locale.US).format(new java.util.Date())
                        + " · versão " + VERSION + " · thread " + t.getName() + "\n";
                String body = sw.toString();
                if (body.length() > 16000) body = body.substring(0, 16000);
                o.write((head + body).getBytes("UTF-8"));
            } catch (Throwable ignored) {}
            if (prev != null) prev.uncaughtException(t, e);
        }
    }

    public void addView(View v) { if (!views.contains(v)) views.add(v); }

    public void removeView(View v) { views.remove(v); }

    public void post(final String what, final Object arg) {
        main.post(() -> {
            for (View v : views) {
                try {
                    v.onHubChanged(what, arg);
                } catch (RuntimeException e) {
                    android.util.Log.e("GABCORD", "erro na tela", e);
                }
            }
        });
    }

    // =====================================================================================
    // Conta
    // =====================================================================================
    public String deviceId() {
        String id = prefs.getString("device_id", "");
        if (id.isEmpty()) {
            id = UUID.randomUUID().toString();
            prefs.edit().putString("device_id", id).apply();
        }
        return id;
    }

    public boolean hasSavedLogin() { return !prefs.getString("refresh", "").isEmpty(); }

    public String savedEmail() { return prefs.getString("email", ""); }

    /** Depois de um login ou cadastro: guarda o refresh_token e conecta. */
    public void onLoggedIn(Supabase.Session s) {
        session = s;
        accessExpiresAtMs = System.currentTimeMillis() + s.expiresInSec * 1000L;
        prefs.edit().putString("refresh", s.refreshToken).putString("email", s.email).putString("uuid", s.uuid).apply();
        Map<String, Object> p = Supabase.profile(s);
        if (p != null) {
            cloudProfile = p;
            prefs.edit().putString("cloud_profile", Json.write(p)).apply();
        }
        main.post(this::connect);
    }

    public void logout() {
        disconnect();
        final String rt = prefs.getString("refresh", "");
        session = null;
        prefs.edit().remove("refresh").remove("uuid").remove("cloud_profile").apply();
        unread.clear();
        currentChannelId = 0;
        post("logout", null);
        if (!rt.isEmpty()) bg.execute(() -> {
            // sair na nuvem não é obrigatório: o token só deixa de ser usado
        });
    }

    @Override
    public String accessToken(boolean forceRefresh) throws IOException {
        Supabase.Session s = session;
        if (!forceRefresh && s != null && System.currentTimeMillis() < accessExpiresAtMs - 90_000L) return s.accessToken;
        String rt = s != null && !s.refreshToken.isEmpty() ? s.refreshToken : prefs.getString("refresh", "");
        if (rt.isEmpty()) throw new IOException("Entre na sua conta de novo.");
        try {
            Supabase.Session ns = Supabase.refresh(rt);
            session = ns;
            accessExpiresAtMs = System.currentTimeMillis() + ns.expiresInSec * 1000L;
            prefs.edit().putString("refresh", ns.refreshToken).putString("uuid", ns.uuid).apply();
            if (cloudProfile == null) {
                Map<String, Object> p = Supabase.profile(ns);
                if (p != null) {
                    cloudProfile = p;
                    prefs.edit().putString("cloud_profile", Json.write(p)).apply();
                }
            }
            return ns.accessToken;
        } catch (Supabase.Error e) {
            if (e.status == 400 || e.status == 401 || e.status == 403) {
                main.post(() -> {
                    logout();
                    post("toast", "Sua sessão expirou. Entre de novo.");
                });
            }
            throw e;
        }
    }

    private Map<String, Object> helloProfile() {
        Map<String, Object> p = cloudProfile;
        if (p == null) {
            try {
                String s = prefs.getString("cloud_profile", "");
                if (!s.isEmpty()) p = Json.obj(s);
            } catch (Exception ignored) {}
        }
        Map<String, Object> h = new LinkedHashMap<>();
        if (p != null) {
            h.put("handle", Json.str(p, "handle"));
            h.put("username", Json.str(p, "display_name", Json.str(p, "handle")));
            if (p.get("accent_color") instanceof Number) h.put("accent_color", Json.lng(p, "accent_color") & 0xFFFFFFFFL);
            if (p.get("banner_color") instanceof Number) h.put("banner_color", Json.lng(p, "banner_color") & 0xFFFFFFFFL);
            h.put("custom_status", Json.str(p, "custom_status"));
            h.put("bio", Json.str(p, "bio"));
        }
        // o servidor só aceita se ainda tiver a imagem; assim o celular aparece com a mesma foto do PC
        h.put("avatar_hash", prefs.getString("my_avatar", ""));
        h.put("banner_hash", prefs.getString("my_banner", ""));
        return h;
    }

    /** Guarda o hash da foto e do banner da conta (vindos do PC ou do registro do servidor) para o próximo hello. */
    private void rememberMyMedia(GabcordClient c) {
        long acc = c.selfAccountId();
        if (acc == 0) return;
        String av = "", bn = "";
        for (Model.Peer p : c.peers()) {
            if (p.accountId != acc) continue;
            if (!p.avatarHash.isEmpty()) av = p.avatarHash;
            if (!p.bannerHash.isEmpty()) bn = p.bannerHash;
        }
        if (av.isEmpty()) {
            for (Model.Guild g : c.guilds()) for (Model.Member m : g.members) if (m.accountId == acc && !m.avatarHash.isEmpty()) av = m.avatarHash;
        }
        SharedPreferences.Editor e = prefs.edit();
        if (!av.isEmpty() && !av.equals(prefs.getString("my_avatar", ""))) e.putString("my_avatar", av);
        if (!bn.isEmpty() && !bn.equals(prefs.getString("my_banner", ""))) e.putString("my_banner", bn);
        e.apply();
        Model.Peer me = c.self();
        // o servidor não tinha a foto quando entrei, mas o PC já mandou depois: copia para esta sessão também
        if (me != null && me.avatarHash.isEmpty() && !av.isEmpty() && !avatarSynced) {
            avatarSynced = true;
            c.send(Json.o("type", "set_profile_media", "kind", "avatar", "hash", av, "hash_only", true));
        }
    }

    private volatile boolean avatarSynced;

    // =====================================================================================
    // Conexão
    // =====================================================================================
    public void connect() {
        if (client != null && client.isRunning()) return;
        if (!hasSavedLogin() && session == null) return;
        GabcordClient.Config cfg = new GabcordClient.Config();
        cfg.appVersion = VERSION + "-android";
        cfg.deviceId = deviceId();
        cfg.platform = "android";
        cfg.profile = helloProfile();
        cfg.presence = prefs.getInt("presence", 0);
        GabcordClient c = new GabcordClient(cfg, this, this);
        client = c;
        c.start();
    }

    public void disconnect() {
        stopCall(false);
        GabcordClient c = client;
        client = null;
        if (c != null) {
            c.setListener(null);
            c.stop();
        }
        conn = GabcordClient.Conn.OFFLINE;
        post("conn", null);
    }

    public boolean connected() {
        GabcordClient c = client;
        return c != null && c.connection() == GabcordClient.Conn.CONNECTED;
    }

    private final Runnable idleDisconnect = () -> {
        if (!appVisible && voice == null) disconnect();
    };

    /** O app foi para o fundo: sem call, desliga em 3 minutos (bateria e dados). */
    public void onBackground() {
        appVisible = false;
        main.removeCallbacks(idleDisconnect);
        main.postDelayed(idleDisconnect, 180_000L);
        GabcordClient c = client;
        if (c != null && !callScreenVisible) c.cameraView(false);
    }

    public void onForeground() {
        appVisible = true;
        main.removeCallbacks(idleDisconnect);
        if (hasSavedLogin()) {
            GabcordClient c = client;
            if (c == null || !c.isRunning()) connect();
            else if (c.connection() != GabcordClient.Conn.CONNECTED) c.kick();
        }
        Notifier.clearMessages(ctx);
    }

    // =====================================================================================
    // Eventos da sessão (thread de rede)
    // =====================================================================================
    @Override
    public void onConnection(GabcordClient.Conn state, String detail) {
        if (!(state == GabcordClient.Conn.CONNECTING && ("Conectando...".equals(detail) || "Reconectando...".equals(detail)))) {
            diag(state + (detail == null || detail.isEmpty() ? "" : ": " + detail));
        }
        conn = state;
        connDetail = detail == null ? "" : detail;
        if (state == GabcordClient.Conn.CONNECTED) {
            // Depois de cair e voltar: volta para a call em que estava
            final long g = rejoinGuild, ch = rejoinChannel;
            if (voice != null && ch != 0) {
                GabcordClient c = client;
                if (c != null) {
                    joiningUntil = System.currentTimeMillis() + 5000;
                                        c.joinVoice(g, ch);
                    c.voiceState(muted || !canTalk(), deafened, false); // igual ao joinCall: Android 9 ou menos não fala
                    if (camera != null) c.cameraState(true);
                    if (callScreenVisible) c.cameraView(true);
                    if (watchingStreamer != 0) c.watchStream(watchingStreamer);
                }
            }
            // pede o avatar de quem já estiver online
            GabcordClient c = client;
            if (c != null) for (Model.Peer p : c.peers()) wantMedia(p.avatarHash);
        }
        if (state == GabcordClient.Conn.AUTH_FAILED) {
            main.post(() -> {
                stopCall(false);
                post("toast", detail);
            });
        }
        post("conn", null);
    }

    @Override
    public void onStateChanged() {
        GabcordClient c = client;
        if (c != null) {
            for (Model.Peer p : c.peers()) wantMedia(p.avatarHash);
            rememberMyMedia(c);
            // a call caiu pelo servidor (expulso, entrou por outro aparelho...)
            if (voice != null && c.voiceChannelId() == 0 && conn == GabcordClient.Conn.CONNECTED && System.currentTimeMillis() > joiningUntil) {
                main.post(() -> stopCall(false));
            }
        }
        post("state", null);
    }

    @Override
    public void onMessagesChanged(long channelId) { post("messages", channelId); }

    @Override
    public void onEvent(String type, Map<String, Object> m) {
        GabcordClient c = client;
        switch (type) {
            case "welcome":
                joiningUntil = 0;
                break;
            case "chat_message": {
                Map<String, Object> mm = Json.map(m, "message");
                if (mm == null || c == null) break;
                Model.Message msg = Model.Message.from(mm);
                synchronized (typing) {
                    Map<Long, Object[]> t = typing.get(msg.channelId);
                    if (t != null) t.remove(msg.authorId);
                }
                boolean mine = msg.authorAccountId != 0 && msg.authorAccountId == c.selfAccountId();
                if (mine) break;
                final boolean ment = mentionsMe(msg.content);
                main.post(() -> {
                    boolean looking = appVisible && currentChannelId == msg.channelId;
                    if (!looking) {
                        Integer n = unread.get(msg.channelId);
                        unread.put(msg.channelId, n == null ? 1 : n + 1);
                        if (ment) mentioned.put(msg.channelId, true);
                        post("unread", null);
                    }
                    if (!appVisible && (ment || prefs.getBoolean("notify_all", false))) {
                        Notifier.message(ctx, channelName(msg.channelId), msg.authorName, msg.content, msg.attachments.size());
                    }
                });
                break;
            }
            case "typing_indicator": {
                long ch = Json.lng(m, "channel_id"), pid = Json.lng(m, "peer_id");
                if (c != null && pid == c.selfPeerId()) break;
                synchronized (typing) {
                    Map<Long, Object[]> t = typing.get(ch);
                    if (t == null) typing.put(ch, t = new HashMap<>());
                    t.put(pid, new Object[]{Json.str(m, "username"), System.currentTimeMillis() + 7000L});
                }
                post("typing", ch);
                main.postDelayed(() -> post("typing", ch), 7100);
                break;
            }
            case "peer_media": {
                String hash = Json.str(m, "hash"), b64 = Json.str(m, "data_b64");
                synchronized (mediaWanted) { mediaWanted.remove(hash); }
                if (!hash.isEmpty() && !b64.isEmpty()) {
                    byte[] data = Base64.decode(b64);
                    if (Bytes.mediaHash(data).equals(hash)) {
                        storeMedia(hash, data);
                        post("media", hash);
                    }
                } else if (!hash.isEmpty()) {
                    synchronized (mediaMissing) { mediaMissing.add(hash); }
                }
                break;
            }
            case "force_voice_disconnect": {
                final String msg = Json.str(m, "message", "Você saiu da call.");
                main.post(() -> {
                    stopCall(false);
                    post("toast", msg);
                });
                break;
            }
            case "camera_viewers":
                cameraViewers = Json.num(m, "count", 0);
                CameraSender cs = camera;
                if (cs != null && cameraViewers > 0) cs.requestKeyframe();
                break;
            case "camera_denied":
                main.post(() -> {
                    stopCamera();
                    post("toast", Json.str(m, "message", "Você não pode ligar a câmera aqui."));
                });
                break;
            case "udp_pli": {
                CameraSender cs2 = camera;
                if (cs2 != null && Json.bool(m, "camera")) cs2.onPli();
                break;
            }
            case "call_invite": {
                final String from = Json.str(m, "from_name"), chn = Json.str(m, "channel_name");
                final long g = Json.lng(m, "guild_id"), ch = Json.lng(m, "channel_id");
                main.post(() -> {
                    if (voice != null && rejoinChannel == ch) return;
                    Notifier.callInvite(ctx, from, chn, g, ch);
                    post("call_invite", new Object[]{from, chn, g, ch});
                });
                break;
            }
            case "call_ping_result":
                post("toast", Json.str(m, "message", Json.bool(m, "ok") ? "Chamado enviado." : "Não deu para chamar agora."));
                break;
            case "error":
                post("toast", Json.str(m, "message", "Erro do servidor."));
                break;
            case "update_required":
                post("toast", "Saiu uma versão nova do GABCORD para celular. Atualize o app.");
                break;
            case "file_upload_ready":
            case "file_download_ready":
                Transfers.onReady(this, type, m);
                break;
            case "stream_codec_fallback":
            case "keyframe_requested":
            case "stream_viewers":
                break;
            default:
                post("event:" + type, m);
        }
    }

    @Override
    public void onAudio(int type, long senderId, long seq, int flags, byte[] pkt, int off, int len) {
        VoiceEngine v = voice;
        if (v != null) v.onPacket(type, senderId, seq, flags, pkt, off, len);
    }

    @Override
    public void onVideoFragment(byte[] pkt, int len) { video.onFragment(pkt, len); }

    // =====================================================================================
    // Ajudantes de leitura
    // =====================================================================================
    public Model.Guild guild() {
        GabcordClient c = client;
        if (c == null) return null;
        List<Model.Guild> gs = c.guilds();
        for (Model.Guild g : gs) if (g.id == currentGuildId) return g;
        if (gs.isEmpty()) return null;
        currentGuildId = gs.get(0).id;
        return gs.get(0);
    }

    public String channelName(long id) {
        GabcordClient c = client;
        if (c == null) return "";
        for (Model.Guild g : c.guilds()) {
            Model.Channel ch = g.channel(id);
            if (ch != null) return ch.name;
        }
        return "";
    }

    public Model.Channel channel(long id) {
        GabcordClient c = client;
        if (c == null) return null;
        for (Model.Guild g : c.guilds()) {
            Model.Channel ch = g.channel(id);
            if (ch != null) return ch;
        }
        return null;
    }

    public boolean mentionsMe(String content) {
        GabcordClient c = client;
        if (c == null || content == null || content.indexOf('@') < 0) return false;
        String low = content.toLowerCase();
        if (low.contains("@everyone") || low.contains("@here")) return true;
        Model.Peer me = c.self();
        String handle = me != null ? me.handle : Json.str(c.account(), "handle");
        String name = me != null ? me.username : "";
        return mentionWord(low, handle) || mentionWord(low, name);
    }

    private static boolean mentionWord(String low, String name) {
        if (name == null || name.isEmpty()) return false;
        String needle = "@" + name.toLowerCase();
        int i = low.indexOf(needle);
        while (i >= 0) {
            int e = i + needle.length();
            if (e >= low.length() || !(Character.isLetterOrDigit(low.charAt(e)) || low.charAt(e) == '_' || low.charAt(e) == '-')) return true;
            i = low.indexOf(needle, i + 1);
        }
        return false;
    }

    /** Pessoas online, juntando o PC e o celular da mesma conta numa linha só. */
    public List<Model.Peer> onlinePeople() {
        GabcordClient c = client;
        List<Model.Peer> out = new ArrayList<>();
        if (c == null) return out;
        Map<Long, Model.Peer> byAcc = new LinkedHashMap<>();
        for (Model.Peer p : c.peers()) {
            if (!p.online) continue;
            if (p.accountId == 0) {
                out.add(p);
                continue;
            }
            Model.Peer prev = byAcc.get(p.accountId);
            if (prev == null || (prev.voiceChannelId == 0 && p.voiceChannelId != 0)
                    || (prev.voiceChannelId == 0 && p.voiceChannelId == 0 && prev.isMobile() && !p.isMobile())) {
                byAcc.put(p.accountId, p);
            }
        }
        out.addAll(byAcc.values());
        return out;
    }

    public boolean accountAlsoOnMobile(long accountId, long exceptPeer) {
        GabcordClient c = client;
        if (c == null || accountId == 0) return false;
        for (Model.Peer p : c.peers()) if (p.accountId == accountId && p.id != exceptPeer && p.online && p.isMobile()) return true;
        return false;
    }

    public List<String> typingNames(long channelId) {
        List<String> r = new ArrayList<>();
        long now = System.currentTimeMillis();
        synchronized (typing) {
            Map<Long, Object[]> t = typing.get(channelId);
            if (t == null) return r;
            for (Object[] v : t.values()) if ((Long) v[1] > now) r.add((String) v[0]);
        }
        return r;
    }

    // =====================================================================================
    // Imagens (avatar, banner, miniaturas): memória + disco, pedidas ao servidor por hash
    // =====================================================================================
    private final File mediaDir;
    private static final class BitmapCache extends LruCache<String, Bitmap> {
        BitmapCache() { super(12 * 1024 * 1024); }

        @Override
        protected int sizeOf(String k, Bitmap b) { return b.getByteCount(); }
    }

    private final BitmapCache bitmaps = new BitmapCache();
    private final Set<String> mediaWanted = new HashSet<>();
    private final Set<String> mediaMissing = new HashSet<>();

    private void storeMedia(String hash, byte[] data) {
        try (FileOutputStream o = new FileOutputStream(new File(mediaDir, hash))) {
            o.write(data);
        } catch (IOException ignored) {}
        trimMediaDir();
    }

    private long lastTrim;

    private void trimMediaDir() {
        long now = System.currentTimeMillis();
        if (now - lastTrim < 60_000L) return;
        lastTrim = now;
        File[] fs = mediaDir.listFiles();
        if (fs == null) return;
        long total = 0;
        for (File f : fs) total += f.length();
        if (total < 60L * 1024 * 1024) return;
        java.util.Arrays.sort(fs, (a, b) -> Long.compare(a.lastModified(), b.lastModified()));
        for (File f : fs) {
            if (total < 40L * 1024 * 1024) break;
            total -= f.length();
            f.delete();
        }
    }

    public byte[] mediaBytes(String hash) {
        File f = new File(mediaDir, hash);
        if (!f.exists()) return null;
        try (RandomAccessFile r = new RandomAccessFile(f, "r")) {
            byte[] b = new byte[(int) r.length()];
            r.readFully(b);
            return b;
        } catch (IOException e) {
            return null;
        }
    }

    /** Pede ao servidor a imagem com esse hash, se ainda não tem. */
    public void wantMedia(String hash) {
        if (hash == null || hash.length() != 16) return;
        if (bitmaps.get(hash) != null || new File(mediaDir, hash).exists()) return;
        synchronized (mediaWanted) {
            if (mediaWanted.contains(hash)) return;
            synchronized (mediaMissing) { if (mediaMissing.contains(hash)) return; }
            mediaWanted.add(hash);
        }
        GabcordClient c = client;
        if (c != null) c.getPeerMedia(hash);
        main.postDelayed(() -> { synchronized (mediaWanted) { mediaWanted.remove(hash); } }, 20000);
    }

    /** Bitmap já decodificado (reduzido para maxPx) ou null; se não tiver, pede e avisa com "media" quando chegar. */
    public Bitmap bitmap(String hash, int maxPx) {
        if (hash == null || hash.isEmpty()) return null;
        String key = hash + "@" + maxPx;
        Bitmap b = bitmaps.get(key);
        if (b != null) return b;
        File f = new File(mediaDir, hash);
        if (!f.exists()) {
            wantMedia(hash);
            return null;
        }
        b = decodeScaled(f.getPath(), maxPx);
        if (b != null) bitmaps.put(key, b);
        return b;
    }

    public static Bitmap decodeScaled(String path, int maxPx) {
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inJustDecodeBounds = true;
        BitmapFactory.decodeFile(path, o);
        int s = 1;
        while (o.outWidth / (s * 2) >= maxPx && o.outHeight / (s * 2) >= maxPx) s *= 2;
        o = new BitmapFactory.Options();
        o.inSampleSize = s;
        return BitmapFactory.decodeFile(path, o);
    }

    public Bitmap avatarFor(Model.Peer p, int px) {
        Bitmap photo = p == null ? null : bitmap(p.avatarHash, px);
        String name = p == null ? "?" : p.name();
        return avatarCached(photo, name, Ui.personColor(p == null ? 0 : p.accentColor, p == null ? 0 : p.accountId), px,
                p == null ? "" : p.avatarHash);
    }

    public Bitmap avatarCached(Bitmap photo, String name, int color, int px, String hash) {
        String key = "av:" + (photo != null ? hash : name + ":" + color) + "@" + px;
        Bitmap b = bitmaps.get(key);
        if (b == null) {
            b = Ui.avatar(photo, name, color, px);
            bitmaps.put(key, b);
        }
        return b;
    }

    // =====================================================================================
    // Call
    // =====================================================================================
    private volatile long rejoinGuild, rejoinChannel;
    private volatile long joiningUntil;

    public long voiceChannel() { return voice != null ? rejoinChannel : 0; }

    public long voiceGuild() { return voice != null ? rejoinGuild : 0; }

    public boolean canTalk() { return Build.VERSION.SDK_INT >= 29; }

    /** Entra na call (precisa da permissão do microfone já dada). */
    public void joinCall(long guildId, long channelId) {
        GabcordClient c = client;
        if (c == null || !connected()) {
            post("toast", "Sem conexão com o servidor agora.");
            return;
        }
        if (voice != null && rejoinChannel == channelId) return;
        if (voice != null) stopCall(true);
        rejoinGuild = guildId;
        rejoinChannel = channelId;
        joiningUntil = System.currentTimeMillis() + 5000;
        VoiceEngine v = new VoiceEngine(this);
        voice = v;
        v.start();
        c.joinVoice(guildId, channelId);
        c.voiceState(muted || !canTalk(), deafened, false);
        CallService.start(ctx);
                Notifier.cancelInvite(ctx);
        post("call", null);
    }

    public void stopCall(boolean switching) {
        VoiceEngine v = voice;
        voice = null;
        stopCamera();
        if (watchingStreamer != 0) {
            GabcordClient c = client;
            if (c != null) c.watchStream(0);
            watchingStreamer = 0;
        }
        video.clear();
        if (v != null) {
            v.stop();
            GabcordClient c = client;
            if (c != null && !switching) c.leaveVoice();
        }
        if (!switching) {
            rejoinChannel = 0;
            rejoinGuild = 0;
            CallService.stop(ctx);
        }
        post("call", null);
    }

    public void setMuted(boolean m) {
        muted = m;
        prefs.edit().putBoolean("muted", m).apply();
        GabcordClient c = client;
        if (c != null && voice != null) c.voiceState(m || !canTalk(), deafened, false);
        post("call", null);
        CallService.refresh(ctx);
    }

    public void setDeafened(boolean d) {
        deafened = d;
        prefs.edit().putBoolean("deafened", d).apply();
        GabcordClient c = client;
        if (c != null && voice != null) c.voiceState(muted || d || !canTalk(), d, false);
        post("call", null);
        CallService.refresh(ctx);
    }

    public void setSpeaker(boolean s) {
        speaker = s;
        prefs.edit().putBoolean("speaker", s).apply();
        VoiceEngine v = voice;
        if (v != null) v.applyRoute();
        post("call", null);
    }

    public void startCamera(boolean front) {
        if (voice == null) return;
        stopCamera();
        CameraSender cs = new CameraSender(this, front);
        camera = cs;
        if (!cs.start()) {
            camera = null;
            post("toast", "Não consegui abrir a câmera.");
            return;
        }
        GabcordClient c = client;
        if (c != null) c.cameraState(true);
        post("call", null);
    }

    public void stopCamera() {
        CameraSender cs = camera;
        camera = null;
        if (cs != null) {
            cs.stop();
            GabcordClient c = client;
            if (c != null) c.cameraState(false);
            post("call", null);
        }
    }

    public void watch(long streamerId) {
        GabcordClient c = client;
        if (c == null) return;
        if (watchingStreamer != 0 && watchingStreamer != streamerId) video.drop(watchingStreamer, 0);
        watchingStreamer = streamerId;
        c.watchStream(streamerId);
        post("call", null);
    }
}
