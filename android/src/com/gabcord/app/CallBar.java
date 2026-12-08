package com.gabcord.app;

import android.view.View;
import android.widget.LinearLayout;
import android.widget.TextView;

/** Barra "Na call" que aparece no rodapé das telas enquanto a call está ligada. */
public final class CallBar {
    private final MainActivity act;
    private final Hub hub;
    public final LinearLayout view;
    private final TextView title, sub, mic, deaf;

    public CallBar(MainActivity a) {
        act = a;
        hub = a.hub;
        view = Ui.row(a);
        view.setBackgroundColor(0xFF15301F);
        view.setPadding(Ui.dp(14), Ui.dp(8), Ui.dp(8), Ui.dp(8));
        LinearLayout txt = Ui.col(a);
        title = Ui.bold(a, "", 14, Ui.GREEN);
        sub = Ui.text(a, "", 12, Ui.MUTED);
        txt.addView(title);
        txt.addView(sub);
        view.addView(txt, Ui.weight(1));
        mic = Ui.roundButton(a, "🎙", Ui.CARD2, 40);
        mic.setOnClickListener(v -> hub.setMuted(!hub.muted));
        deaf = Ui.roundButton(a, "🎧", Ui.CARD2, 40);
        deaf.setOnClickListener(v -> hub.setDeafened(!hub.deafened));
        TextView hang = Ui.roundButton(a, "✆", Ui.RED, 40);
        hang.setOnClickListener(v -> hub.stopCall(false));
        view.addView(mic, Ui.lpm(Ui.dp(40), Ui.dp(40), 4, 0, 4, 0));
        view.addView(deaf, Ui.lpm(Ui.dp(40), Ui.dp(40), 4, 0, 4, 0));
        view.addView(hang, Ui.lpm(Ui.dp(40), Ui.dp(40), 4, 0, 4, 0));
        view.setOnClickListener(v -> act.push(new CallScreen(act), true));
        update();
    }

    public void update() {
        boolean in = hub.voice != null;
        view.setVisibility(in ? View.VISIBLE : View.GONE);
        if (!in) return;
        title.setText(hub.connected() ? "Na call" : "Reconectando a call...");
        title.setTextColor(hub.connected() ? Ui.GREEN : Ui.YELLOW);
        String ch = hub.channelName(hub.voiceChannel());
        int ping = hub.client != null ? hub.client.rttMs() : -1;
        sub.setText("🔊 " + ch + (ping > 0 ? "  ·  " + ping + " ms" : ""));
        Ui.setRoundBg(mic, hub.muted ? Ui.RED : Ui.CARD2);
        mic.setText(hub.muted ? "🔇" : "🎙");
        Ui.setRoundBg(deaf, hub.deafened ? Ui.RED : Ui.CARD2);
    }
}
