package com.gabcord.app;

import android.graphics.Typeface;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import com.gabcord.core.GabcordClient;
import com.gabcord.core.Model;

import java.util.List;

/** Início: canais de texto e de voz do servidor, quem está em cada call, e o seu perfil no rodapé. */
public final class HomeScreen extends Screen {
    private TextView guildName, status;
    private LinearLayout list;
    private CallBar callBar;
    private LinearLayout meBar;
    private ImageView meAvatar;
    private TextView meName, meSub;
    private boolean dirty;

    public HomeScreen(MainActivity a) { super(a); }

    @Override
    protected View build() {
        LinearLayout c = Ui.col(act);
        c.setBackgroundColor(Ui.BG);
        // topo
        LinearLayout top = Ui.row(act);
        top.setBackgroundColor(Ui.PANEL);
        top.setPadding(Ui.dp(18), Ui.dp(14), Ui.dp(8), Ui.dp(12));
        LinearLayout tt = Ui.col(act);
        guildName = Ui.bold(act, "GABCORD", 20, Ui.TEXT);
        status = Ui.text(act, "", 12, Ui.MUTED);
        tt.addView(guildName);
        tt.addView(status);
        top.addView(tt, Ui.weight(1));
        TextView people = Ui.roundButton(act, "👥", Ui.CARD, 42);
        people.setOnClickListener(v -> act.push(new MembersScreen(act), true));
        top.addView(people, Ui.lpm(Ui.dp(42), Ui.dp(42), 4, 0, 4, 0));
        TextView invite = Ui.roundButton(act, "📣", Ui.CARD, 42);
        invite.setOnClickListener(v -> callPing());
        top.addView(invite, Ui.lpm(Ui.dp(42), Ui.dp(42), 4, 0, 4, 0));
        c.addView(top, Ui.lp(Ui.MATCH, Ui.WRAP));

        ScrollView sv = new ScrollView(act);
        list = Ui.col(act);
        list.setPadding(Ui.dp(8), Ui.dp(8), Ui.dp(8), Ui.dp(16));
        sv.addView(list);
        c.addView(sv, new LinearLayout.LayoutParams(Ui.MATCH, 0, 1));

        callBar = new CallBar(act);
        c.addView(callBar.view, Ui.lp(Ui.MATCH, Ui.WRAP));

        meBar = Ui.row(act);
        meBar.setBackgroundColor(Ui.PANEL);
        meBar.setPadding(Ui.dp(14), Ui.dp(10), Ui.dp(14), Ui.dp(10));
        meAvatar = new ImageView(act);
        meBar.addView(meAvatar, Ui.lpm(Ui.dp(38), Ui.dp(38), 0, 0, 12, 0));
        LinearLayout mt = Ui.col(act);
        meName = Ui.bold(act, "", 15, Ui.TEXT);
        meSub = Ui.text(act, "", 12, Ui.MUTED);
        mt.addView(meName);
        mt.addView(meSub);
        meBar.addView(mt, Ui.weight(1));
        meBar.addView(Ui.text(act, "⚙", 22, Ui.MUTED));
        meBar.setOnClickListener(v -> act.push(new SettingsScreen(act), true));
        c.addView(meBar, Ui.lp(Ui.MATCH, Ui.WRAP));
        refresh();
        return c;
    }

    private void callPing() {
        if (hub.voice == null) {
            act.toast("Entre numa call primeiro para chamar a galera.");
            return;
        }
        Dialogs.confirm(act, "Chamar a galera", "Mandar um aviso para todo mundo online entrar na sua call?", "Chamar", () -> {
            GabcordClient c = hub.client;
            if (c != null) c.callPing();
        });
    }

    @Override
    public void onShow() {
        refresh();
        tick();
    }

    @Override
    public void onHide() { hub.main.removeCallbacks(ticker); }

    private final Runnable ticker = this::tick;

    private void tick() {
        callBar.update();
        updateStatus();
        if (hub.voice != null) refresh(); // anel de quem está falando
        hub.main.removeCallbacks(ticker);
        hub.main.postDelayed(ticker, hub.voice != null ? 700 : 2000);
    }

    @Override
    public void onHubChanged(String what, Object arg) {
        switch (what) {
            case "state":
            case "unread":
            case "conn":
            case "call":
            case "media":
            case "speaking":
                if (!dirty) {
                    dirty = true;
                    hub.main.postDelayed(() -> {
                        dirty = false;
                        refresh();
                    }, 120);
                }
                break;
            default:
                break;
        }
    }

    private void updateStatus() {
        GabcordClient.Conn c = hub.conn;
        if (c == GabcordClient.Conn.CONNECTED) {
            int online = hub.onlinePeople().size();
            status.setText("● " + online + " online");
            status.setTextColor(Ui.GREEN);
        } else if (c == GabcordClient.Conn.CONNECTING) {
            status.setText(hub.connDetail.isEmpty() ? "Conectando..." : hub.connDetail);
            status.setTextColor(Ui.YELLOW);
        } else if (c == GabcordClient.Conn.UPDATE_REQUIRED) {
            status.setText("Atualize o app para conectar");
            status.setTextColor(Ui.RED);
        } else {
            status.setText("Desconectado · toque para tentar");
            status.setTextColor(Ui.RED);
            status.setOnClickListener(v -> hub.connect());
        }
    }

    private void refresh() {
        if (list == null) return;
        updateStatus();
        callBar.update();
        GabcordClient c = hub.client;
        Model.Guild g = hub.guild();
        if (g != null) guildName.setText(g.name);
        list.removeAllViews();
        // meu perfil
        Model.Peer me = c != null ? c.self() : null;
        if (me != null) {
            meAvatar.setImageBitmap(hub.avatarFor(me, Ui.dp(38)));
            meName.setText(me.name());
            String[] pres = {"Online", "Ausente", "Não perturbe", "Invisível"};
            meSub.setText(!me.customStatus.isEmpty() ? me.customStatus : pres[Math.max(0, Math.min(3, me.presence))]);
        } else {
            meName.setText("GABCORD");
            meSub.setText(hub.savedEmail());
        }
        if (g == null) {
            TextView t = Ui.text(act, hub.conn == GabcordClient.Conn.CONNECTED ? "Você ainda não está em nenhum servidor." : "Carregando...", 15, Ui.MUTED);
            t.setPadding(Ui.dp(12), Ui.dp(24), Ui.dp(12), 0);
            list.addView(t);
            return;
        }
        header("CANAIS DE TEXTO");
        for (Model.Channel ch : g.channels) if (!ch.isVoice()) list.addView(textRow(g, ch));
        header("CANAIS DE VOZ");
        for (Model.Channel ch : g.channels) {
            if (!ch.isVoice()) continue;
            list.addView(voiceRow(g, ch));
            if (c != null) {
                for (Model.Peer p : c.voiceMembers(ch.id)) list.addView(memberRow(p));
            }
        }
    }

    private void header(String s) {
        TextView t = Ui.bold(act, s, 12, Ui.FAINT);
        t.setPadding(Ui.dp(12), Ui.dp(18), Ui.dp(12), Ui.dp(6));
        t.setLetterSpacing(0.06f);
        list.addView(t);
    }

    private View textRow(Model.Guild g, Model.Channel ch) {
        LinearLayout r = Ui.row(act);
        r.setPadding(Ui.dp(12), Ui.dp(11), Ui.dp(12), Ui.dp(11));
        Integer un = hub.unread.get(ch.id);
        boolean hasUnread = un != null && un > 0;
        TextView hash = Ui.text(act, "#", 20, hasUnread ? Ui.TEXT : Ui.FAINT);
        r.addView(hash, Ui.lpm(Ui.WRAP, Ui.WRAP, 0, 0, 12, 0));
        TextView n = hasUnread ? Ui.bold(act, ch.name, 16, Ui.TEXT) : Ui.text(act, ch.name, 16, Ui.MUTED);
        n.setSingleLine(true);
        r.addView(n, Ui.weight(1));
        if (hasUnread) {
            Boolean ment = hub.mentioned.get(ch.id);
            TextView b = Ui.bold(act, un > 99 ? "99+" : String.valueOf(un), 12, 0xFFFFFFFF);
            b.setGravity(Gravity.CENTER);
            b.setBackground(Ui.round(ment != null && ment ? Ui.ACCENT : 0xFF4E5058, 10));
            b.setPadding(Ui.dp(7), Ui.dp(2), Ui.dp(7), Ui.dp(2));
            b.setMinWidth(Ui.dp(22));
            r.addView(b);
        }
        Ui.clickable(r, Ui.BG, 8);
        r.setOnClickListener(v -> act.push(new ChatScreen(act, g.id, ch.id), true));
        return r;
    }

    private View voiceRow(Model.Guild g, Model.Channel ch) {
        LinearLayout r = Ui.row(act);
        r.setPadding(Ui.dp(12), Ui.dp(11), Ui.dp(12), Ui.dp(11));
        boolean here = hub.voiceChannel() == ch.id;
        r.addView(Ui.text(act, "🔊", 16, here ? Ui.GREEN : Ui.FAINT), Ui.lpm(Ui.WRAP, Ui.WRAP, 0, 0, 12, 0));
        TextView n = here ? Ui.bold(act, ch.name, 16, Ui.GREEN) : Ui.text(act, ch.name, 16, Ui.MUTED);
        r.addView(n, Ui.weight(1));
        GabcordClient c = hub.client;
        int count = c == null ? 0 : c.voiceMembers(ch.id).size();
        if (count > 0) r.addView(Ui.text(act, String.valueOf(count), 13, Ui.FAINT));
        Ui.clickable(r, here ? 0xFF16251C : Ui.BG, 8);
        r.setOnClickListener(v -> {
            if (here) act.push(new CallScreen(act), true);
            else act.joinCall(g.id, ch.id);
        });
        return r;
    }

    private View memberRow(Model.Peer p) {
        LinearLayout r = Ui.row(act);
        r.setPadding(Ui.dp(44), Ui.dp(4), Ui.dp(12), Ui.dp(4));
        FrameLayout av = new FrameLayout(act);
        ImageView img = new ImageView(act);
        img.setImageBitmap(hub.avatarFor(p, Ui.dp(26)));
        av.addView(img, new FrameLayout.LayoutParams(Ui.dp(26), Ui.dp(26)));
        boolean speaking = hub.voice != null && (hub.voice.isSpeaking(p.id) || (hub.client != null && p.id == hub.client.selfPeerId() && hub.voice.selfSpeaking()));
        if (speaking) av.setForeground(Ui.roundStroke(0x00000000, 13, Ui.GREEN, 2));
        r.addView(av, Ui.lpm(Ui.dp(26), Ui.dp(26), 0, 0, 10, 0));
        TextView n = Ui.text(act, p.name(), 14, speaking ? Ui.TEXT : Ui.MUTED);
        n.setSingleLine(true);
        if (p.isBot()) n.setTypeface(Typeface.DEFAULT_BOLD);
        r.addView(n, Ui.weight(1));
        StringBuilder icons = new StringBuilder();
        if (p.streaming) icons.append(" 🔴");
        if (p.cameraOn) icons.append(" 📷");
        if (p.isMobile()) icons.append(" 📱");
        if (p.serverMuted || p.muted) icons.append(" 🔇");
        if (p.serverDeafened || p.deafened) icons.append(" 🎧");
        if (icons.length() > 0) r.addView(Ui.text(act, icons.toString().trim(), 12, Ui.MUTED));
        return r;
    }
}
