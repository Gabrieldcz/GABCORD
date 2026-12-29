package com.gabcord.app;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.view.View;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

import com.gabcord.core.GabcordClient;
import com.gabcord.core.Model;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;

/** Perfil, status, voz (sensibilidade do microfone), notificações e sair da conta. */
public final class SettingsScreen extends Screen {
    private LinearLayout list;
    private ImageView avatar;
    private TextView nameView, statusView, presView, levelBar;
    private final Runnable meter = this::meterTick;

    private void meterTick() {
        VoiceEngine v = hub.voice;
        if (levelBar != null) {
            float l = v != null ? v.selfLevel : 0f;
            levelBar.getLayoutParams().width = Math.max(Ui.dp(2), (int) (l * (list.getWidth() - Ui.dp(40))));
            levelBar.setBackgroundColor(v != null && v.selfSpeaking() ? Ui.GREEN : Ui.FAINT);
            levelBar.requestLayout();
        }
        hub.main.postDelayed(meter, v != null ? 80 : 1000); // sem call a barra fica parada: confere 1 vez por segundo
    }

    public SettingsScreen(MainActivity a) { super(a); }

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
        top.addView(Ui.bold(act, "Ajustes", 18, Ui.TEXT));
        c.addView(top, Ui.lp(Ui.MATCH, Ui.WRAP));
        ScrollView sv = new ScrollView(act);
        list = Ui.col(act);
        list.setPadding(Ui.dp(16), Ui.dp(8), Ui.dp(16), Ui.dp(32));
        sv.addView(list);
        c.addView(sv, new LinearLayout.LayoutParams(Ui.MATCH, 0, 1));

        // ---- perfil
        LinearLayout prof = Ui.row(act);
        prof.setPadding(Ui.dp(4), Ui.dp(16), Ui.dp(4), Ui.dp(8));
        avatar = new ImageView(act);
        avatar.setOnClickListener(v -> pickAvatar());
        prof.addView(avatar, Ui.lpm(Ui.dp(72), Ui.dp(72), 0, 0, 16, 0));
        LinearLayout pt = Ui.col(act);
        nameView = Ui.bold(act, "", 20, Ui.TEXT);
        statusView = Ui.text(act, "", 13, Ui.MUTED);
        pt.addView(nameView);
        pt.addView(statusView);
        TextView chg = Ui.text(act, "Toque na foto para trocar", 12, Ui.FAINT);
        pt.addView(chg);
        prof.addView(pt, Ui.weight(1));
        list.addView(prof);

        section("CONTA");
        item("Nome de exibição", () -> {
            Model.Peer me = me();
            Dialogs.input(act, "Nome de exibição", me != null ? me.username : "", "Seu nome", false, s -> {
                String n = s.trim();
                if (n.isEmpty() || n.length() > 32) {
                    act.toast("O nome precisa ter de 1 a 32 caracteres.");
                    return;
                }
                saveProfile(n, null, null);
            });
        });
        item("Status personalizado", () -> {
            Model.Peer me = me();
            Dialogs.input(act, "Status", me != null ? me.customStatus : "", "O que você está fazendo?", false, s -> saveProfile(null, s.trim(), null));
        });
        item("Sobre mim", () -> {
            Model.Peer me = me();
            Dialogs.input(act, "Sobre mim", me != null ? me.bio : "", "Fale um pouco de você", true, s -> saveProfile(null, null, s.trim()));
        });
        presView = item("Disponibilidade", () -> Dialogs.menu(act, "Disponibilidade",
                new String[]{"🟢 Online", "🌙 Ausente", "⛔ Não perturbe", "⚪ Invisível"}, i -> {
                    hub.prefs.edit().putInt("presence", i).apply();
                    GabcordClient cl = hub.client;
                    if (cl != null) cl.setPresence(i);
                    refresh();
                }));

        section("VOZ");
        TextView sensLabel = Ui.text(act, "", 14, Ui.TEXT);
        list.addView(sensLabel, Ui.lpm(Ui.MATCH, Ui.WRAP, 4, 6, 4, 4));
        LinearLayout meterBox = Ui.row(act);
        meterBox.setBackground(Ui.round(Ui.CARD, 4));
        levelBar = new TextView(act);
        meterBox.addView(levelBar, Ui.lp(Ui.dp(2), Ui.dp(6)));
        list.addView(meterBox, Ui.lpm(Ui.MATCH, Ui.dp(6), 4, 2, 4, 2));
        SeekBar sens = new SeekBar(act);
        sens.setMax(50);
        int db = hub.prefs.getInt("vad_db", -50);
        sens.setProgress(db + 75);
        sensLabel.setText("Sensibilidade do microfone: " + db + " dB" + (hub.voice == null ? "  (entre numa call para testar)" : ""));
        sens.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            public void onProgressChanged(SeekBar s, int p, boolean u) {
                int v = p - 75;
                hub.prefs.edit().putInt("vad_db", v).apply();
                sensLabel.setText("Sensibilidade do microfone: " + v + " dB");
            }

            public void onStartTrackingTouch(SeekBar s) {}

            public void onStopTrackingTouch(SeekBar s) {}
        });
        list.addView(sens, Ui.lp(Ui.MATCH, Ui.WRAP));
        list.addView(hint("Mais para a esquerda capta voz mais baixa. A barra fica verde quando o microfone está mandando."));
        toggle("Microfone sempre aberto", "always_on", false, "Manda o áudio o tempo todo, sem esperar você falar.");
        TextView volLabel = Ui.text(act, "Volume da call: " + hub.prefs.getInt("out_volume", 100) + "%", 14, Ui.TEXT);
        list.addView(volLabel, Ui.lpm(Ui.MATCH, Ui.WRAP, 4, 14, 4, 0));
        SeekBar vol = new SeekBar(act);
        vol.setMax(200);
        vol.setProgress(hub.prefs.getInt("out_volume", 100));
        vol.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            public void onProgressChanged(SeekBar s, int p, boolean u) {
                hub.prefs.edit().putInt("out_volume", Math.max(10, p)).apply();
                volLabel.setText("Volume da call: " + Math.max(10, p) + "%");
            }

            public void onStartTrackingTouch(SeekBar s) {}

            public void onStopTrackingTouch(SeekBar s) {}
        });
        list.addView(vol, Ui.lp(Ui.MATCH, Ui.WRAP));
        item("Qualidade da voz", () -> Dialogs.menu(act, "Qualidade da voz (vale na próxima call)",
                new String[]{"Econômica · 32 kbps (4G fraco)", "Normal · 64 kbps", "Alta · 96 kbps (igual ao PC)"}, i -> {
                    hub.prefs.edit().putInt("voice_kbps", i == 0 ? 32 : i == 1 ? 64 : 96).apply();
                    refresh();
                }));
        item("Qualidade da câmera", () -> Dialogs.menu(act, "Qualidade da câmera (vale ao ligar a câmera)",
                new String[]{"Econômica · 400 kbps", "Normal · 700 kbps", "Alta · 1200 kbps"}, i -> {
                    hub.prefs.edit().putInt("cam_kbps", i == 0 ? 400 : i == 1 ? 700 : 1200).apply();
                    refresh();
                }));

        section("NOTIFICAÇÕES");
        toggle("Avisar toda mensagem nova", "notify_all", false, "Desligado: só avisa quando mencionam você (@nome, @everyone). Funciona enquanto o app está conectado.");

        section("SOBRE");
        list.addView(hint("GABCORD para celular " + Hub.VERSION + ". Mesma conta, mesmos canais e as mesmas calls do PC."));
        item("Copiar diagnóstico da conexão", () -> {
            android.content.ClipboardManager cb = (android.content.ClipboardManager) act.getSystemService(android.content.Context.CLIPBOARD_SERVICE);
            if (cb != null) cb.setPrimaryClip(android.content.ClipData.newPlainText("GABCORD", hub.diagnostics()));
            act.toast("Copiado. Cole no WhatsApp para mandar a quem cuida do GABCORD.");
        });
        TextView out = Ui.button(act, "Sair da conta", Ui.CARD2);
        out.setTextColor(0xFFFF7B7F);
        out.setOnClickListener(v -> Dialogs.confirm(act, "Sair da conta", "Você vai precisar entrar de novo neste celular.", "Sair", hub::logout));
        list.addView(out, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 20, 0, 0));
        refresh();
        return c;
    }

    @Override
    public void onShow() {
        refresh();
        hub.main.removeCallbacks(meter);
        hub.main.post(meter);
    }

    @Override
    public void onHide() { hub.main.removeCallbacks(meter); }

    @Override
    public void onHubChanged(String what, Object arg) {
        if (what.equals("state") || what.equals("media")) refresh();
    }

    private Model.Peer me() {
        GabcordClient c = hub.client;
        return c == null ? null : c.self();
    }

    private void refresh() {
        Model.Peer me = me();
        if (avatar == null) return;
        avatar.setImageBitmap(me != null ? hub.avatarFor(me, Ui.dp(72)) : Ui.avatar(null, "?", Ui.ACCENT, Ui.dp(72)));
        nameView.setText(me != null ? me.name() : hub.savedEmail());
        statusView.setText(me != null ? "@" + me.handle + (me.customStatus.isEmpty() ? "" : "  ·  " + me.customStatus) : "Desconectado");
        String[] pres = {"Online", "Ausente", "Não perturbe", "Invisível"};
        presView.setText("Disponibilidade: " + pres[Math.max(0, Math.min(3, hub.prefs.getInt("presence", 0)))]);
    }

    private void saveProfile(String name, String status, String bio) {
        GabcordClient c = hub.client;
        Model.Peer me = me();
        if (c == null || me == null || !hub.connected()) {
            act.toast("Sem conexão agora.");
            return;
        }
        c.updateProfile(name != null ? name : me.username, me.accentColor, me.bannerColor,
                status != null ? status : me.customStatus, bio != null ? bio : me.bio);
        act.toast("Perfil salvo.");
    }

    private void pickAvatar() {
        if (!hub.connected()) {
            act.toast("Sem conexão agora.");
            return;
        }
        act.pickFile("image/*", uri -> hub.bg.execute(() -> {
            try (InputStream in = act.getContentResolver().openInputStream(uri)) {
                Bitmap src = BitmapFactory.decodeStream(in);
                if (src == null) throw new Exception();
                int s = Math.min(src.getWidth(), src.getHeight());
                Bitmap sq = Bitmap.createBitmap(src, (src.getWidth() - s) / 2, (src.getHeight() - s) / 2, s, s);
                Bitmap small = Bitmap.createScaledBitmap(sq, 256, 256, true);
                ByteArrayOutputStream bo = new ByteArrayOutputStream();
                small.compress(Bitmap.CompressFormat.PNG, 100, bo);
                byte[] png = bo.toByteArray();
                GabcordClient c = hub.client;
                if (c != null) c.setProfileMedia("avatar", png);
                hub.prefs.edit().putString("my_avatar", com.gabcord.core.Bytes.mediaHash(png)).apply();
                hub.post("toast", "Foto atualizada.");
            } catch (Exception e) {
                hub.post("toast", "Não consegui usar essa imagem.");
            }
        }));
    }

    private void section(String s) {
        TextView t = Ui.bold(act, s, 12, Ui.FAINT);
        t.setPadding(Ui.dp(4), Ui.dp(22), Ui.dp(4), Ui.dp(8));
        list.addView(t);
    }

    private TextView hint(String s) {
        TextView t = Ui.text(act, s, 12, Ui.FAINT);
        t.setPadding(Ui.dp(4), Ui.dp(2), Ui.dp(4), Ui.dp(8));
        return t;
    }

    private TextView item(String label, Runnable r) {
        TextView t = Ui.text(act, label, 15, Ui.TEXT);
        t.setPadding(Ui.dp(14), Ui.dp(14), Ui.dp(14), Ui.dp(14));
        Ui.clickable(t, Ui.CARD, 10);
        t.setOnClickListener(v -> r.run());
        list.addView(t, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 0, 0, 6));
        return t;
    }

    private void toggle(String label, String key, boolean def, String help) {
        Switch s = new Switch(act);
        s.setText(label);
        s.setTextColor(Ui.TEXT);
        s.setTextSize(15);
        s.setChecked(hub.prefs.getBoolean(key, def));
        s.setPadding(Ui.dp(14), Ui.dp(12), Ui.dp(14), Ui.dp(12));
        s.setBackground(Ui.round(Ui.CARD, 10));
        s.setOnCheckedChangeListener((b, on) -> hub.prefs.edit().putBoolean(key, on).apply());
        list.addView(s, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 8, 0, 2));
        if (help != null) list.addView(hint(help));
    }
}
