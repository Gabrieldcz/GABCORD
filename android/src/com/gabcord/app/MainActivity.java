package com.gabcord.app;

import android.Manifest;
import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.FrameLayout;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.List;

/** Única Activity: empilha as telas (Login, Início, Chat, Call, Ajustes...). */
public final class MainActivity extends Activity implements Hub.View {
    public Hub hub;
    private FrameLayout root, stackHost;
    private final List<Screen> stack = new ArrayList<>();
    private TextView toastView;
    private Runnable pendingPermission;
    private FileCallback pendingFile;

    public interface FileCallback {
        void onFile(Uri uri);
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        hub = Hub.get(this);
        Window w = getWindow();
        w.setStatusBarColor(Ui.PANEL);
        w.setNavigationBarColor(Ui.BG);
        w.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
        root = new FrameLayout(this);
        root.setBackgroundColor(Ui.BG);
        stackHost = new FrameLayout(this);
        root.addView(stackHost, new FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH));
        toastView = Ui.text(this, "", 14, Color.WHITE);
        toastView.setBackground(Ui.round(0xF0303238, 12));
        toastView.setPadding(Ui.dp(16), Ui.dp(12), Ui.dp(16), Ui.dp(12));
        toastView.setVisibility(View.GONE);
        toastView.setElevation(Ui.dp(8));
        FrameLayout.LayoutParams tp = new FrameLayout.LayoutParams(Ui.WRAP, Ui.WRAP, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        tp.setMargins(Ui.dp(16), 0, Ui.dp(16), Ui.dp(90));
        root.addView(toastView, tp);
        setContentView(root);
        hub.addView(this);
        Notifier.channels(this); // no Android 13+ é aqui que ele pede a permissão de notificação
        if (hub.hasSavedLogin()) {
            push(new HomeScreen(this), false);
            hub.connect();
        } else {
            push(new LoginScreen(this), false);
        }
        handleIntent(getIntent());
        long crashAt = hub.crashFile().lastModified();
        if (crashAt > hub.prefs.getLong("crash_visto", 0)) {
            hub.prefs.edit().putLong("crash_visto", crashAt).apply();
            hub.main.postDelayed(() -> toast("O GABCORD fechou por um erro da última vez. Em Ajustes, \"Copiar diagnóstico\" leva o relatório."), 800);
        }
    }

    @Override
    protected void onNewIntent(Intent i) {
        super.onNewIntent(i);
        handleIntent(i);
    }

    private void handleIntent(Intent i) {
        if (i == null || i.getAction() == null) return;
        switch (i.getAction()) {
            case Intent.ACTION_VIEW: {
                Uri d = i.getData();
                com.gabcord.core.Supabase.Callback cb = d == null ? null : com.gabcord.core.Supabase.parseCallback(d.toString());
                if (cb == null) break; // outro link do app (ex.: gabcord://login, do 1.0.1): só abre
                Screen t = top();
                if (t instanceof LoginScreen) ((LoginScreen) t).finishGoogle(cb);
                // já logado: volta atrasada de um login antigo, nada a fazer
                break;
            }
            case "gabcord.ENTRAR_CALL": {
                long g = i.getLongExtra("guild", 0), ch = i.getLongExtra("channel", 0);
                if (ch != 0) hub.main.postDelayed(() -> joinCall(g, ch), hub.connected() ? 0 : 2500);
                break;
            }
            case "gabcord.SAIR_CALL":
                hub.stopCall(false);
                break;
            case "gabcord.MUDO":
                hub.setMuted(!hub.muted);
                moveTaskToBack(true);
                break;
            case "gabcord.ABRIR_CALL":
                if (hub.voice != null && !(top() instanceof CallScreen)) push(new CallScreen(this), true);
                break;
            default:
                break;
        }
        i.setAction(null);
    }

    /** A tela do topo foi pausada no onStop (some do ar: sem relógios de interface rodando no fundo). */
    private boolean topPaused, stopped;

    @Override
    protected void onStart() {
        super.onStart();
        stopped = false;
        hub.onForeground();
        Screen t = top();
        if (topPaused && t != null) {
            topPaused = false;
            t.onShow();
        }
    }

    @Override
    protected void onStop() {
        super.onStop();
        if (isChangingConfigurations()) return;
        stopped = true;
        // Sem isto, a tela da call redesenhava a cada 150 ms e o início a cada 2 s com o app no fundo (a call segura a
        // CPU acordada): bateria gasta à toa com a tela apagada
        Screen t = top();
        if (t != null && !topPaused) {
            topPaused = true;
            t.onHide();
        }
        hub.onBackground();
    }

    @Override
    protected void onDestroy() {
        hub.removeView(this);
        for (Screen s : stack) hub.removeView(s);
        super.onDestroy();
    }

    // ------------------------------------------------------------------ pilha de telas
    public Screen top() { return stack.isEmpty() ? null : stack.get(stack.size() - 1); }

    public void push(Screen s, boolean animate) {
        hideKeyboard();
        Screen old = top();
        if (old != null) {
            old.onHide();
            hub.removeView(old);
        }
        stack.add(s);
        View v = s.view();
        if (v.getParent() != null) ((FrameLayout) v.getParent()).removeView(v);
        stackHost.addView(v, new FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH));
        if (old != null) {
            final View ov = old.view();
            if (animate) {
                v.setTranslationX(getResources().getDisplayMetrics().widthPixels * 0.25f);
                v.setAlpha(0f);
                v.animate().translationX(0).alpha(1f).setDuration(170).withEndAction(() -> ov.setVisibility(View.GONE)).start();
            } else {
                ov.setVisibility(View.GONE);
            }
        }
        hub.addView(s);
        if (stopped) topPaused = true; // abriu com o app no fundo (ex.: pela notificação): mostra ao voltar
        else s.onShow();
    }

    public void pop() {
        if (stack.size() <= 1) {
            moveTaskToBack(true);
            return;
        }
        hideKeyboard();
        Screen s = stack.remove(stack.size() - 1);
        s.onHide();
        hub.removeView(s);
        final View v = s.view();
        Screen under = top();
        under.view().setVisibility(View.VISIBLE);
        v.animate().translationX(getResources().getDisplayMetrics().widthPixels * 0.25f).alpha(0f).setDuration(150)
                .withEndAction(() -> stackHost.removeView(v)).start();
        hub.addView(under);
        if (stopped) topPaused = true;
        else under.onShow();
    }

    public void resetTo(Screen s) {
        for (Screen x : stack) {
            x.onHide();
            hub.removeView(x);
        }
        stack.clear();
        stackHost.removeAllViews();
        push(s, false);
    }

    @Override
    public void onBackPressed() {
        Screen t = top();
        if (t != null && t.onBack()) return;
        pop();
    }

    public void hideKeyboard() {
        View f = getCurrentFocus();
        if (f != null) ((InputMethodManager) getSystemService(INPUT_METHOD_SERVICE)).hideSoftInputFromWindow(f.getWindowToken(), 0);
    }

    // ------------------------------------------------------------------ avisos
    private final Runnable hideToast = () -> toastView.animate().alpha(0f).setDuration(200).withEndAction(() -> toastView.setVisibility(View.GONE)).start();

    public void toast(String s) {
        if (s == null || s.isEmpty()) return;
        toastView.setText(s);
        toastView.setAlpha(0f);
        toastView.setVisibility(View.VISIBLE);
        toastView.animate().alpha(1f).setDuration(150).start();
        hub.main.removeCallbacks(hideToast);
        hub.main.postDelayed(hideToast, Math.min(6000, 2200 + s.length() * 40));
    }

    @Override
    public void onHubChanged(String what, Object arg) {
        switch (what) {
            case "toast":
                toast(String.valueOf(arg));
                break;
            case "logout":
                resetTo(new LoginScreen(this));
                break;
            case "call_invite": {
                Object[] a = (Object[]) arg;
                Dialogs.confirm(this, a[0] + " está chamando", "Entrar na call em " + a[1] + "?", "Entrar", () -> joinCall((Long) a[2], (Long) a[3]));
                break;
            }
            default:
                break;
        }
    }

    // ------------------------------------------------------------------ call e permissões
    public void joinCall(long guildId, long channelId) {
        withPermission(Manifest.permission.RECORD_AUDIO, "O GABCORD precisa do microfone para a call.", () -> {
            hub.joinCall(guildId, channelId);
            if (hub.voice != null && !(top() instanceof CallScreen)) push(new CallScreen(this), true);
            if (!hub.canTalk()) toast("Seu Android é antigo para mandar voz (precisa do 10). Você vai ouvir a call normalmente.");
        });
    }

    public void withPermission(String perm, String why, Runnable then) {
        if (checkSelfPermission(perm) == PackageManager.PERMISSION_GRANTED) {
            then.run();
            return;
        }
        pendingPermission = then;
        pendingWhy = why;
        requestPermissions(new String[]{perm}, 11);
    }

    private String pendingWhy = "";

    @Override
    public void onRequestPermissionsResult(int code, String[] perms, int[] res) {
        Runnable r = pendingPermission;
        pendingPermission = null;
        if (res.length > 0 && res[0] == PackageManager.PERMISSION_GRANTED) {
            if (r != null) r.run();
        } else {
            toast(pendingWhy + " Libere nas configurações do Android.");
        }
    }

    public void pickFile(String mime, FileCallback cb) {
        pendingFile = cb;
        Intent i = new Intent(Intent.ACTION_GET_CONTENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType(mime);
        try {
            startActivityForResult(Intent.createChooser(i, "Escolher arquivo"), 21);
        } catch (Exception e) {
            toast("Nenhum app para escolher arquivos.");
        }
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == 21 && res == RESULT_OK && data != null && data.getData() != null && pendingFile != null) {
            pendingFile.onFile(data.getData());
        }
        pendingFile = null;
    }

    /**
     * Abre o login numa aba do Chrome por cima do app (Custom Tab, sem biblioteca: só o extra que o Chrome reconhece).
     * Sem Chrome, abre no navegador padrão; a volta por gabcord:// funciona nos dois.
     */
    public void openLoginPage(String url) {
        Intent i = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
        Bundle extras = new Bundle();
        extras.putBinder("android.support.customtabs.extra.SESSION", null);
        i.putExtras(extras);
        i.putExtra("android.support.customtabs.extra.TOOLBAR_COLOR", Ui.PANEL);
        try {
            startActivity(i);
        } catch (Exception e) {
            toast("Não achei um navegador para abrir o login.");
        }
    }

    public void openUrl(String url) {
        try {
            startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url)));
        } catch (Exception e) {
            toast("Não consegui abrir o link.");
        }
    }

    public static boolean isOld() { return Build.VERSION.SDK_INT < 29; }
}
