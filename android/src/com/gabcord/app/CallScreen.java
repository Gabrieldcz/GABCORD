package com.gabcord.app;

import android.Manifest;
import android.content.pm.ActivityInfo;
import android.graphics.Matrix;
import android.graphics.SurfaceTexture;
import android.view.Gravity;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import com.gabcord.core.GabcordClient;
import com.gabcord.core.Json;
import com.gabcord.core.Model;
import com.gabcord.core.Packets;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;

/** Tela da call: quem está no canal (com câmera, quando ligada), assistir tela, GABBOT e os controles. */
public final class CallScreen extends Screen {
    private FrameLayout root;
    private TextView title, sub, micErr;
    private LinearLayout grid, botCard;
    private TextView bMic, bDeaf, bSpk, bCam, bFlip;
    private final Map<Long, Tile> tiles = new HashMap<>();
    private FrameLayout streamOverlay;
    private TextureView streamTex;
    private Surface streamSurface;
    private boolean landscape;
    private long botId;
    private String layoutKey = "";

    public CallScreen(MainActivity a) { super(a); }

    @Override
    protected View build() {
        root = new FrameLayout(act);
        root.setBackgroundColor(0xFF0B0C0E);
        LinearLayout c = Ui.col(act);
        root.addView(c, new FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH));
        LinearLayout top = Ui.row(act);
        top.setPadding(Ui.dp(4), Ui.dp(8), Ui.dp(8), Ui.dp(8));
        TextView back = Ui.text(act, "⌄", 28, Ui.TEXT);
        back.setPadding(Ui.dp(14), 0, Ui.dp(14), Ui.dp(4));
        back.setOnClickListener(v -> act.pop());
        top.addView(back);
        LinearLayout tt = Ui.col(act);
        title = Ui.bold(act, "", 18, Ui.TEXT);
        sub = Ui.text(act, "", 12, Ui.GREEN);
        tt.addView(title);
        tt.addView(sub);
        top.addView(tt, Ui.weight(1));
        TextView ping = Ui.roundButton(act, "📣", Ui.CARD, 40);
        ping.setOnClickListener(v -> Dialogs.confirm(act, "Chamar a galera", "Mandar um aviso para quem está online entrar na call?", "Chamar", () -> {
            GabcordClient cl = hub.client;
            if (cl != null) cl.callPing();
        }));
        top.addView(ping, Ui.lp(Ui.dp(40), Ui.dp(40)));
        c.addView(top, Ui.lp(Ui.MATCH, Ui.WRAP));

        micErr = Ui.text(act, "", 13, 0xFFFFD27A);
        micErr.setBackgroundColor(0x33F0B232);
        micErr.setPadding(Ui.dp(16), Ui.dp(8), Ui.dp(16), Ui.dp(8));
        micErr.setVisibility(View.GONE);
        c.addView(micErr, Ui.lp(Ui.MATCH, Ui.WRAP));

        ScrollView sv = new ScrollView(act);
        LinearLayout inner = Ui.col(act);
        botCard = Ui.col(act);
        botCard.setVisibility(View.GONE);
        inner.addView(botCard, Ui.lpm(Ui.MATCH, Ui.WRAP, 10, 6, 10, 4));
        grid = Ui.col(act);
        grid.setPadding(Ui.dp(6), Ui.dp(4), Ui.dp(6), Ui.dp(12));
        inner.addView(grid);
        sv.addView(inner);
        c.addView(sv, new LinearLayout.LayoutParams(Ui.MATCH, 0, 1));

        LinearLayout ctl = Ui.row(act);
        ctl.setGravity(Gravity.CENTER);
        ctl.setBackground(Ui.round(Ui.PANEL, 0));
        ctl.setPadding(Ui.dp(8), Ui.dp(12), Ui.dp(8), Ui.dp(16));
        bMic = ctlButton(ctl, "🎙", v -> hub.setMuted(!hub.muted));
        bDeaf = ctlButton(ctl, "🎧", v -> hub.setDeafened(!hub.deafened));
        bSpk = ctlButton(ctl, "🔊", v -> hub.setSpeaker(!hub.speaker));
        bCam = ctlButton(ctl, "📷", v -> toggleCamera());
        bFlip = ctlButton(ctl, "🔄", v -> {
            CameraSender cs = hub.camera;
            if (cs != null) hub.startCamera(!cs.isFront());
        });
        TextView hang = Ui.roundButton(act, "✆", Ui.RED, 54);
        hang.setOnClickListener(v -> {
            hub.stopCall(false);
            act.pop();
        });
        ctl.addView(hang, Ui.lpm(Ui.dp(54), Ui.dp(54), 6, 0, 6, 0));
        c.addView(ctl, Ui.lp(Ui.MATCH, Ui.WRAP));
        return root;
    }

    private TextView ctlButton(LinearLayout parent, String g, View.OnClickListener l) {
        TextView b = Ui.roundButton(act, g, Ui.CARD2, 54);
        b.setOnClickListener(l);
        parent.addView(b, Ui.lpm(Ui.dp(54), Ui.dp(54), 6, 0, 6, 0));
        return b;
    }

    private void toggleCamera() {
        if (hub.camera != null) {
            hub.stopCamera();
            return;
        }
        act.withPermission(Manifest.permission.CAMERA, "O GABCORD precisa da câmera para mostrar você na call.", () -> hub.startCamera(true));
    }

    @Override
    public void onShow() {
        hub.callScreenVisible = true;
        GabcordClient c = hub.client;
        if (c != null) c.cameraView(true);
        refresh();
        hub.main.removeCallbacks(ticker);
        hub.main.post(ticker);
    }

    @Override
    public void onHide() {
        hub.callScreenVisible = false;
        hub.main.removeCallbacks(ticker);
        GabcordClient c = hub.client;
        if (c != null) c.cameraView(false);
        closeStream();
        for (Tile t : tiles.values()) t.release();
        tiles.clear();
        grid.removeAllViews();
        layoutKey = "";
        CameraSender cs = hub.camera;
        if (cs != null) cs.setPreview(null, 0, 0);
    }

    @Override
    public boolean onBack() {
        if (streamOverlay != null) {
            closeStream();
            return true;
        }
        return false;
    }

    private final Runnable ticker = this::tick;

    private void tick() {
        updateSpeaking();
        updateHeader();
        hub.main.postDelayed(ticker, 150);
    }

    @Override
    public void onHubChanged(String what, Object arg) {
        switch (what) {
            case "state":
            case "call":
            case "media":
                if (hub.voice == null) {
                    act.pop();
                    return;
                }
                refresh();
                break;
            case "video_size":
                for (Tile t : tiles.values()) if (arg instanceof Long && t.peerId == (Long) arg) t.fitVideo();
                if (streamTex != null && arg instanceof Long && (Long) arg == hub.watchingStreamer) fitStream();
                break;
            default:
                break;
        }
    }

    private void updateHeader() {
        int ping = hub.client != null ? hub.client.rttMs() : -1;
        int loss = hub.client != null ? hub.client.lossPct() : 0;
        if (!hub.connected()) {
            sub.setText("Reconectando...");
            sub.setTextColor(Ui.YELLOW);
        } else {
            sub.setText("Voz conectada" + (ping > 0 ? " · " + ping + " ms" : "") + (loss > 2 ? " · perda " + loss + "%" : ""));
            sub.setTextColor(ping > 250 || loss > 8 ? Ui.YELLOW : Ui.GREEN);
        }
    }

    private void refresh() {
        if (grid == null) return;
        title.setText("🔊 " + hub.channelName(hub.voiceChannel()));
        VoiceEngine v = hub.voice;
        String err = v != null ? v.micError : "";
        micErr.setText(err);
        micErr.setVisibility(err.isEmpty() ? View.GONE : View.VISIBLE);
        Ui.setRoundBg(bMic, hub.muted || !hub.canTalk() ? Ui.RED : Ui.CARD2);
        bMic.setText(hub.muted || !hub.canTalk() ? "🔇" : "🎙");
        Ui.setRoundBg(bDeaf, hub.deafened ? Ui.RED : Ui.CARD2);
        Ui.setRoundBg(bSpk, hub.speaker ? 0xFF3B4D7A : Ui.CARD2);
        bSpk.setText(hub.speaker ? "🔊" : "🔈");
        Ui.setRoundBg(bCam, hub.camera != null ? Ui.GREEN : Ui.CARD2);
        bFlip.setVisibility(hub.camera != null ? View.VISIBLE : View.GONE);
        updateHeader();

        GabcordClient c = hub.client;
        List<Model.Peer> members = c == null ? new ArrayList<Model.Peer>() : c.voiceMembers(hub.voiceChannel());
        // GABBOT fora da grade, num cartão próprio
        Model.Peer bot = null;
        List<Model.Peer> people = new ArrayList<>();
        for (Model.Peer p : members) {
            if (p.isBot()) bot = p;
            else people.add(p);
        }
        updateBot(bot);
        // tira quem saiu
        for (Iterator<Map.Entry<Long, Tile>> it = tiles.entrySet().iterator(); it.hasNext(); ) {
            Map.Entry<Long, Tile> e = it.next();
            boolean still = false;
            for (Model.Peer p : people) if (p.id == e.getKey()) still = true;
            if (!still) {
                e.getValue().release();
                it.remove();
            }
        }
        // se quem eu assistia parou de transmitir
        if (hub.watchingStreamer != 0) {
            Model.Peer s = c != null ? c.peer(hub.watchingStreamer) : null;
            if (s == null || !s.streaming) closeStream();
        }
        int n = people.size();
        int cols = n <= 2 ? 1 : 2;
        int w = act.getResources().getDisplayMetrics().widthPixels - Ui.dp(12);
        int tileW = w / cols - Ui.dp(8);
        int tileH = n <= 1 ? (int) (tileW * 1.0) : n == 2 ? (int) (tileW * 0.62) : (int) (tileW * 1.15);
        StringBuilder key = new StringBuilder().append(tileW).append('x').append(tileH);
        for (Model.Peer p : people) key.append(',').append(p.id);
        for (Model.Peer p : people) {
            Tile t = tiles.get(p.id);
            if (t == null) {
                t = new Tile(p.id);
                tiles.put(p.id, t);
            }
            t.update(p);
        }
        // só remonta a grade quando muda quem está nela (remontar recria as áreas de vídeo)
        if (key.toString().equals(layoutKey)) return;
        layoutKey = key.toString();
        grid.removeAllViews();
        LinearLayout row = null;
        for (int i = 0; i < n; i++) {
            Model.Peer p = people.get(i);
            Tile t = tiles.get(p.id);
            if (i % cols == 0) {
                row = Ui.row(act);
                grid.addView(row, Ui.lp(Ui.MATCH, Ui.WRAP));
            }
            if (t.root.getParent() != null) ((LinearLayout) t.root.getParent()).removeView(t.root);
            row.addView(t.root, Ui.lpm(tileW, tileH, 4, 4, 4, 4));
        }
        if (n == 0) {
            TextView empty = Ui.text(act, "Entrando na call...", 15, Ui.MUTED);
            empty.setGravity(Gravity.CENTER);
            grid.addView(empty, Ui.lpm(Ui.MATCH, Ui.dp(200), 0, 0, 0, 0));
        }
    }

    private void updateSpeaking() {
        VoiceEngine v = hub.voice;
        GabcordClient c = hub.client;
        if (v == null || c == null) return;
        long self = c.selfPeerId();
        for (Tile t : tiles.values()) {
            boolean s = t.peerId == self ? v.selfSpeaking() : v.isSpeaking(t.peerId);
            t.setSpeaking(s);
        }
    }

    // ------------------------------------------------------------------ GABBOT
    private void updateBot(Model.Peer bot) {
        if (bot == null || bot.np == null || Json.str(bot.np, "title").isEmpty()) {
            botCard.setVisibility(View.GONE);
            return;
        }
        botId = bot.id;
        botCard.setVisibility(View.VISIBLE);
        botCard.removeAllViews();
        botCard.setBackground(Ui.round(Ui.CARD, 12));
        botCard.setPadding(Ui.dp(14), Ui.dp(12), Ui.dp(14), Ui.dp(12));
        boolean paused = Json.bool(bot.np, "paused");
        botCard.addView(Ui.text(act, (paused ? "⏸ Pausado" : "🎵 Tocando agora") + " · " + bot.name(), 12, Ui.MUTED));
        TextView t = Ui.bold(act, Json.str(bot.np, "title"), 15, Ui.TEXT);
        t.setMaxLines(2);
        botCard.addView(t);
        String by = Json.str(bot.np, "by");
        int queue = Json.list(bot.np, "queue").size();
        botCard.addView(Ui.text(act, (by.isEmpty() ? "" : "pedido por " + by) + (queue > 0 ? "  ·  " + queue + " na fila" : ""), 12, Ui.FAINT));
        LinearLayout r = Ui.row(act);
        r.setPadding(0, Ui.dp(8), 0, 0);
        long gid = hub.voiceGuild();
        botBtn(r, paused ? "▶ Continuar" : "⏸ Pausar", () -> bot(gid, paused ? "resume" : "pause"));
        botBtn(r, "⏭ Pular", () -> bot(gid, "skip"));
        botBtn(r, "⏹ Parar", () -> bot(gid, "stop"));
        botCard.addView(r);
    }

    private void botBtn(LinearLayout r, String s, Runnable run) {
        TextView b = Ui.text(act, s, 13, Ui.TEXT);
        b.setPadding(Ui.dp(12), Ui.dp(7), Ui.dp(12), Ui.dp(7));
        Ui.clickable(b, Ui.CARD2, 8);
        b.setOnClickListener(v -> run.run());
        r.addView(b, Ui.lpm(Ui.WRAP, Ui.WRAP, 0, 0, 8, 0));
    }

    private void bot(long gid, String action) {
        GabcordClient c = hub.client;
        if (c != null) c.botControl(gid, action, -1);
    }

    // ------------------------------------------------------------------ assistir tela
    private void openStream(long streamer) {
        closeStream();
        hub.watch(streamer);
        streamOverlay = new FrameLayout(act);
        streamOverlay.setBackgroundColor(0xFF000000);
        streamTex = new TextureView(act);
        final long sid = streamer;
        streamTex.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
            @Override
            public void onSurfaceTextureAvailable(SurfaceTexture st, int w, int h) {
                streamSurface = new Surface(st);
                hub.video.attach(sid, Packets.KIND_SCREEN, streamSurface);
                fitStream();
            }

            @Override
            public void onSurfaceTextureSizeChanged(SurfaceTexture st, int w, int h) { fitStream(); }

            @Override
            public boolean onSurfaceTextureDestroyed(SurfaceTexture st) {
                if (streamSurface != null) {
                    hub.video.detach(sid, Packets.KIND_SCREEN, streamSurface);
                    streamSurface.release();
                    streamSurface = null;
                }
                return true;
            }

            @Override
            public void onSurfaceTextureUpdated(SurfaceTexture st) {}
        });
        streamOverlay.addView(streamTex, new FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH));
        LinearLayout bar = Ui.row(act);
        bar.setBackgroundColor(0x88000000);
        bar.setPadding(Ui.dp(8), Ui.dp(6), Ui.dp(8), Ui.dp(6));
        GabcordClient c = hub.client;
        Model.Peer p = c != null ? c.peer(streamer) : null;
        TextView name = Ui.bold(act, "🔴 " + (p != null ? p.name() : "Transmissão"), 14, Ui.TEXT);
        bar.addView(name, Ui.weight(1));
        TextView rot = Ui.text(act, "⟳ Girar", 14, Ui.TEXT);
        rot.setPadding(Ui.dp(12), Ui.dp(8), Ui.dp(12), Ui.dp(8));
        rot.setOnClickListener(v -> {
            landscape = !landscape;
            act.setRequestedOrientation(landscape ? ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE : ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        });
        bar.addView(rot);
        TextView x = Ui.text(act, "✕ Sair", 14, Ui.TEXT);
        x.setPadding(Ui.dp(12), Ui.dp(8), Ui.dp(12), Ui.dp(8));
        x.setOnClickListener(v -> closeStream());
        bar.addView(x);
        streamOverlay.addView(bar, new FrameLayout.LayoutParams(Ui.MATCH, Ui.WRAP, Gravity.TOP));
        root.addView(streamOverlay, new FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH));
    }

    private void fitStream() {
        if (streamTex == null) return;
        int[] sz = hub.video.size(hub.watchingStreamer, Packets.KIND_SCREEN);
        fit(streamTex, sz, false);
    }

    private void closeStream() {
        if (streamOverlay == null) return;
        long s = hub.watchingStreamer;
        root.removeView(streamOverlay);
        streamOverlay = null;
        streamTex = null;
        if (s != 0) {
            hub.watch(0);
            hub.video.drop(s, Packets.KIND_SCREEN);
        }
        if (landscape) {
            landscape = false;
            act.setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
        }
    }

    /** Ajusta o vídeo dentro da área: cover (preenche, corta) ou fit (inteiro, com faixas). */
    static void fit(TextureView tv, int[] sz, boolean cover) {
        if (sz == null || sz[0] <= 0 || sz[1] <= 0 || tv.getWidth() == 0) return;
        float vw = tv.getWidth(), vh = tv.getHeight();
        float sx = vw / sz[0], sy = vh / sz[1];
        float s = cover ? Math.max(sx, sy) : Math.min(sx, sy);
        Matrix m = new Matrix();
        m.setScale(sz[0] * s / vw, sz[1] * s / vh, vw / 2f, vh / 2f);
        tv.setTransform(m);
    }

    // ------------------------------------------------------------------ cartão de cada pessoa
    private final class Tile {
        final long peerId;
        final FrameLayout root;
        final ImageView avatar;
        final TextView label, badge;
        final View ring;
        TextView watchBtn;
        TextureView video;
        Surface surface;
        boolean selfPreview;
        CameraSender previewFor;
        int lastAvatarPx;
        String lastAvatarKey = "";

        Tile(long id) {
            peerId = id;
            root = new FrameLayout(act);
            root.setBackground(Ui.round(0xFF1E1F22, 14));
            root.setClipToOutline(true);
            avatar = new ImageView(act);
            root.addView(avatar, new FrameLayout.LayoutParams(Ui.dp(76), Ui.dp(76), Gravity.CENTER));
            label = Ui.bold(act, "", 13, Ui.TEXT);
            label.setShadowLayer(4, 0, 1, 0xFF000000);
            label.setBackground(Ui.round(0x99000000, 8));
            label.setPadding(Ui.dp(8), Ui.dp(3), Ui.dp(8), Ui.dp(3));
            label.setSingleLine(true);
            FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(Ui.WRAP, Ui.WRAP, Gravity.BOTTOM | Gravity.START);
            lp.setMargins(Ui.dp(8), 0, Ui.dp(8), Ui.dp(8));
            root.addView(label, lp);
            badge = Ui.text(act, "", 12, Ui.TEXT);
            badge.setBackground(Ui.round(0x99000000, 8));
            badge.setPadding(Ui.dp(6), Ui.dp(3), Ui.dp(6), Ui.dp(3));
            FrameLayout.LayoutParams bp = new FrameLayout.LayoutParams(Ui.WRAP, Ui.WRAP, Gravity.TOP | Gravity.END);
            bp.setMargins(0, Ui.dp(8), Ui.dp(8), 0);
            root.addView(badge, bp);
            ring = new View(act);
            ring.setBackground(Ui.roundStroke(0x00000000, 14, Ui.GREEN, 3));
            ring.setVisibility(View.GONE);
            root.addView(ring, new FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH));
        }

        void update(Model.Peer p) {
            GabcordClient c = hub.client;
            boolean self = c != null && p.id == c.selfPeerId();
            String key = p.avatarHash + "|" + p.name();
            if (!key.equals(lastAvatarKey)) {
                lastAvatarKey = key;
                avatar.setImageBitmap(hub.avatarFor(p, Ui.dp(76)));
            }
            label.setText((self ? p.name() + " (você)" : p.name()) + ((p.muted || p.serverMuted) ? "  🔇" : "") + ((p.deafened || p.serverDeafened) ? " 🎧" : ""));
            StringBuilder b = new StringBuilder();
            if (p.isMobile()) b.append("📱");
            if (p.pingMs > 0 && !self) b.append(b.length() > 0 ? " " : "").append(p.pingMs).append(" ms");
            badge.setText(b.toString());
            badge.setVisibility(b.length() == 0 ? View.GONE : View.VISIBLE);
            boolean wantVideo = self ? hub.camera != null : p.cameraOn;
            if (wantVideo && video == null) addVideo(self);
            else if (!wantVideo && video != null) removeVideo();
            // trocou de câmera (frontal/traseira): a área de vídeo continua a mesma, mas o CameraSender é novo
            // e ainda não sabe onde desenhar a prévia
            CameraSender cs = hub.camera;
            if (self && selfPreview && video != null && surface != null && cs != null && cs != previewFor) {
                previewFor = cs;
                cs.setPreview(surface, video.getWidth(), video.getHeight());
            }
            // botão de assistir quem compartilha a tela
            if (p.streaming && !self) {
                if (watchBtn == null) {
                    watchBtn = Ui.bold(act, "🔴 AO VIVO · Assistir", 13, 0xFFFFFFFF);
                    watchBtn.setPadding(Ui.dp(12), Ui.dp(7), Ui.dp(12), Ui.dp(7));
                    Ui.clickable(watchBtn, Ui.RED, 16);
                    watchBtn.setOnClickListener(v -> openStream(peerId));
                    FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(Ui.WRAP, Ui.WRAP, Gravity.TOP | Gravity.START);
                    lp.setMargins(Ui.dp(8), Ui.dp(8), 0, 0);
                    root.addView(watchBtn, lp);
                }
            } else if (watchBtn != null) {
                root.removeView(watchBtn);
                watchBtn = null;
            }
        }

        void addVideo(boolean self) {
            selfPreview = self;
            video = new TextureView(act);
            video.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
                @Override
                public void onSurfaceTextureAvailable(SurfaceTexture st, int w, int h) {
                    surface = new Surface(st);
                    if (selfPreview) {
                        CameraSender cs = hub.camera;
                        previewFor = cs;
                        if (cs != null) cs.setPreview(surface, w, h);
                    } else {
                        hub.video.attach(peerId, Packets.KIND_CAMERA, surface);
                        fitVideo();
                    }
                }

                @Override
                public void onSurfaceTextureSizeChanged(SurfaceTexture st, int w, int h) {
                    if (selfPreview) {
                        CameraSender cs = hub.camera;
                        if (cs != null) cs.setPreview(surface, w, h);
                    } else fitVideo();
                }

                @Override
                public boolean onSurfaceTextureDestroyed(SurfaceTexture st) {
                    detachSurface();
                    return true;
                }

                @Override
                public void onSurfaceTextureUpdated(SurfaceTexture st) {}
            });
            root.addView(video, 0, new FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH));
            avatar.setVisibility(View.GONE);
        }

        void fitVideo() {
            if (video != null && !selfPreview) fit(video, hub.video.size(peerId, Packets.KIND_CAMERA), true);
        }

        private void detachSurface() {
            if (surface == null) return;
            if (selfPreview) {
                CameraSender cs = hub.camera;
                if (cs != null) cs.setPreview(null, 0, 0);
            } else {
                hub.video.detach(peerId, Packets.KIND_CAMERA, surface);
            }
            surface.release();
            surface = null;
        }

        void removeVideo() {
            detachSurface();
            if (video != null) root.removeView(video);
            video = null;
            avatar.setVisibility(View.VISIBLE);
            if (!selfPreview) hub.video.drop(peerId, Packets.KIND_CAMERA);
        }

        void setSpeaking(boolean s) { ring.setVisibility(s ? View.VISIBLE : View.GONE); }

        void release() {
            if (video != null) removeVideo();
        }
    }
}
