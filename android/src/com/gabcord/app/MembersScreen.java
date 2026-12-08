package com.gabcord.app;

import android.view.View;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import com.gabcord.core.GabcordClient;
import com.gabcord.core.Model;

import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/** Membros do servidor: online (PC e celular da mesma pessoa numa linha só) e offline. */
public final class MembersScreen extends Screen {
    private LinearLayout list;

    public MembersScreen(MainActivity a) { super(a); }

    @Override
    protected View build() {
        LinearLayout c = Ui.col(act);
        c.setBackgroundColor(Ui.BG);
        LinearLayout top = Ui.row(act);
        top.setBackgroundColor(Ui.PANEL);
        top.setPadding(Ui.dp(4), Ui.dp(8), Ui.dp(8), Ui.dp(8));
        TextView back = Ui.text(act, "‹", 34, Ui.TEXT);
        back.setPadding(Ui.dp(14), 0, Ui.dp(14), Ui.dp(4));
        back.setOnClickListener(v -> act.pop());
        top.addView(back);
        top.addView(Ui.bold(act, "Membros", 18, Ui.TEXT));
        c.addView(top, Ui.lp(Ui.MATCH, Ui.WRAP));
        ScrollView sv = new ScrollView(act);
        list = Ui.col(act);
        list.setPadding(Ui.dp(8), Ui.dp(4), Ui.dp(8), Ui.dp(16));
        sv.addView(list);
        c.addView(sv, new LinearLayout.LayoutParams(Ui.MATCH, 0, 1));
        refresh();
        return c;
    }

    @Override
    public void onHubChanged(String what, Object arg) {
        if (what.equals("state") || what.equals("media")) refresh();
    }

    private void refresh() {
        if (list == null) return;
        list.removeAllViews();
        List<Model.Peer> on = hub.onlinePeople();
        Collections.sort(on, (a, b) -> a.name().compareToIgnoreCase(b.name()));
        header("ONLINE — " + on.size());
        Set<Long> onAcc = new HashSet<>();
        for (Model.Peer p : on) {
            onAcc.add(p.accountId);
            list.addView(row(hub.avatarFor(p, Ui.dp(36)), p.name(), sub(p), p.presence, true,
                    p.isMobile() || hub.accountAlsoOnMobile(p.accountId, p.id) && p.isMobile()));
        }
        Model.Guild g = hub.guild();
        if (g == null) return;
        List<Model.Member> off = new ArrayList<>();
        for (Model.Member m : g.members) if (!onAcc.contains(m.accountId)) off.add(m);
        Collections.sort(off, (a, b) -> a.name().compareToIgnoreCase(b.name()));
        if (!off.isEmpty()) header("OFFLINE — " + off.size());
        for (Model.Member m : off) {
            android.graphics.Bitmap photo = hub.bitmap(m.avatarHash, Ui.dp(36));
            list.addView(row(hub.avatarCached(photo, m.name(), Ui.personColor(m.accentColor, m.accountId), Ui.dp(36), m.avatarHash),
                    m.name(), m.lastSeenMs > 0 ? "Visto " + Ui.time(m.lastSeenMs).toLowerCase() : "", -1, false, false));
        }
    }

    private String sub(Model.Peer p) {
        if (p.isBot()) return p.np != null ? "Tocando música" : "Bot";
        if (!p.activity.isEmpty()) return "Jogando " + p.activity;
        if (!p.customStatus.isEmpty()) return p.customStatus;
        if (p.voiceChannelId != 0) return "Na call: " + hub.channelName(p.voiceChannelId);
        return p.isMobile() ? "No celular" : "";
    }

    private void header(String s) {
        TextView t = Ui.bold(act, s, 12, Ui.FAINT);
        t.setPadding(Ui.dp(10), Ui.dp(18), Ui.dp(10), Ui.dp(6));
        list.addView(t);
    }

    private View row(android.graphics.Bitmap av, String name, String sub, int presence, boolean online, boolean mobile) {
        LinearLayout r = Ui.row(act);
        r.setPadding(Ui.dp(10), Ui.dp(7), Ui.dp(10), Ui.dp(7));
        r.setAlpha(online ? 1f : 0.45f);
        FrameLayout f = new FrameLayout(act);
        ImageView iv = new ImageView(act);
        iv.setImageBitmap(av);
        f.addView(iv, new FrameLayout.LayoutParams(Ui.dp(36), Ui.dp(36)));
        if (online) {
            int col = presence == 1 ? Ui.YELLOW : presence == 2 ? Ui.RED : presence == 3 ? Ui.FAINT : Ui.GREEN;
            TextView dot = new TextView(act);
            if (mobile) {
                dot.setText("📱");
                dot.setTextSize(9);
            } else {
                dot.setBackground(Ui.roundStroke(col, 6, Ui.BG, 2.5f));
            }
            f.addView(dot, new FrameLayout.LayoutParams(Ui.dp(13), Ui.dp(13), android.view.Gravity.BOTTOM | android.view.Gravity.END));
        }
        r.addView(f, Ui.lpm(Ui.dp(36), Ui.dp(36), 0, 0, 12, 0));
        LinearLayout t = Ui.col(act);
        TextView n = Ui.bold(act, name, 15, Ui.TEXT);
        n.setSingleLine(true);
        t.addView(n);
        if (sub != null && !sub.isEmpty()) {
            TextView s = Ui.text(act, sub, 12, Ui.MUTED);
            s.setSingleLine(true);
            t.addView(s);
        }
        r.addView(t, Ui.weight(1));
        return r;
    }

    @SuppressWarnings("unused")
    private GabcordClient c() { return hub.client; }
}
