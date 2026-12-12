package com.gabcord.app;

import android.content.Intent;
import android.graphics.BitmapFactory;
import android.text.InputType;
import android.view.Gravity;
import android.view.View;
import android.widget.EditText;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import com.gabcord.core.Supabase;

import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.URLDecoder;

/** Entrar, criar conta, confirmar código e "esqueci a senha". A conta é a mesma do PC. */
public final class LoginScreen extends Screen {
    private static final int LOGIN = 0, SIGNUP = 1, VERIFY = 2;
    private int mode = LOGIN;
    private LinearLayout form;
    private TextView title, sub, error;
    private EditText email, pass, name, handle, code;
    private TextView mainBtn, switchBtn, forgotBtn, googleBtn;
    private ProgressBar busy;
    private boolean working;

    public LoginScreen(MainActivity a) { super(a); }

    @Override
    protected View build() {
        ScrollView sv = new ScrollView(act);
        sv.setFillViewport(true);
        LinearLayout c = Ui.col(act);
        c.setGravity(Gravity.CENTER_HORIZONTAL);
        c.setPadding(Ui.dp(28), Ui.dp(48), Ui.dp(28), Ui.dp(28));
        ImageView logo = new ImageView(act);
        try (InputStream in = act.getResources().openRawResource(R.mipmap.ic_launcher)) {
            logo.setImageBitmap(BitmapFactory.decodeStream(in));
        } catch (Exception ignored) {}
        c.addView(logo, Ui.lp(Ui.dp(88), Ui.dp(88)));
        title = Ui.bold(act, "", 26, Ui.TEXT);
        title.setGravity(Gravity.CENTER);
        c.addView(title, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 18, 0, 4));
        sub = Ui.text(act, "", 14, Ui.MUTED);
        sub.setGravity(Gravity.CENTER);
        c.addView(sub, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 0, 0, 24));

        form = Ui.col(act);
        c.addView(form, Ui.lp(Ui.MATCH, Ui.WRAP));
        email = Ui.input(act, "E-mail", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS);
        email.setText(hub.savedEmail());
        pass = Ui.input(act, "Senha", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        name = Ui.input(act, "Seu nome (como aparece para os outros)", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_CAP_WORDS);
        handle = Ui.input(act, "Usuário (3 a 24 letras, sem espaço)", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD);
        code = Ui.input(act, "Código que chegou no e-mail", InputType.TYPE_CLASS_NUMBER);

        error = Ui.text(act, "", 14, 0xFFFF7B7F);
        error.setVisibility(View.GONE);
        c.addView(error, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 10, 0, 0));

        mainBtn = Ui.button(act, "", Ui.ACCENT);
        mainBtn.setOnClickListener(v -> submit());
        c.addView(mainBtn, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 18, 0, 0));
        busy = new ProgressBar(act);
        busy.setVisibility(View.GONE);
        c.addView(busy, Ui.lpm(Ui.dp(36), Ui.dp(36), 0, 12, 0, 0));

        googleBtn = Ui.button(act, "Entrar com o Google", Ui.CARD2);
        googleBtn.setOnClickListener(v -> google());
        c.addView(googleBtn, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 12, 0, 0));

        switchBtn = Ui.text(act, "", 14, Ui.BLUE);
        switchBtn.setPadding(Ui.dp(8), Ui.dp(14), Ui.dp(8), Ui.dp(6));
        switchBtn.setOnClickListener(v -> setMode(mode == LOGIN ? SIGNUP : LOGIN));
        c.addView(switchBtn);
        forgotBtn = Ui.text(act, "Esqueci a senha", 14, Ui.MUTED);
        forgotBtn.setPadding(Ui.dp(8), Ui.dp(8), Ui.dp(8), Ui.dp(8));
        forgotBtn.setOnClickListener(v -> forgot());
        c.addView(forgotBtn);
        TextView foot = Ui.text(act, "Use a mesma conta do GABCORD do PC.", 12, Ui.FAINT);
        foot.setPadding(0, Ui.dp(24), 0, 0);
        c.addView(foot);
        sv.addView(c);
        setMode(LOGIN);
        return sv;
    }

    private void setMode(int m) {
        mode = m;
        form.removeAllViews();
        error.setVisibility(View.GONE);
        if (m == LOGIN) {
            title.setText("Bem-vindo de volta!");
            sub.setText("Entre para conversar e entrar nas calls.");
            addField(email);
            addField(pass);
            mainBtn.setText("Entrar");
            switchBtn.setText("Não tem conta? Criar uma");
        } else if (m == SIGNUP) {
            title.setText("Criar conta");
            sub.setText("Depois chega um código no seu e-mail.");
            addField(name);
            addField(handle);
            addField(email);
            addField(pass);
            mainBtn.setText("Criar conta");
            switchBtn.setText("Já tenho conta");
        } else {
            title.setText("Confirme seu e-mail");
            sub.setText("Mandamos um código para " + email.getText().toString().trim() + ".");
            addField(code);
            mainBtn.setText("Confirmar");
            switchBtn.setText("Voltar para o login");
        }
        googleBtn.setVisibility(m == VERIFY ? View.GONE : View.VISIBLE);
        forgotBtn.setText(m == VERIFY ? "Reenviar o código" : "Esqueci a senha");
        forgotBtn.setVisibility(m == SIGNUP ? View.GONE : View.VISIBLE);
    }

    private void addField(EditText e) {
        if (e.getParent() != null) ((LinearLayout) e.getParent()).removeView(e);
        form.addView(e, Ui.lpm(Ui.MATCH, Ui.WRAP, 0, 0, 0, 10));
    }

    private void showError(String s) {
        error.setText(s);
        error.setVisibility(s == null || s.isEmpty() ? View.GONE : View.VISIBLE);
    }

    private void setBusy(boolean b) {
        working = b;
        busy.setVisibility(b ? View.VISIBLE : View.GONE);
        mainBtn.setEnabled(!b);
        mainBtn.setAlpha(b ? 0.5f : 1f);
    }

    private interface Job {
        Supabase.Session run() throws Exception;
    }

    private void run(Job j, Runnable onNullSession) {
        if (working) return;
        act.hideKeyboard();
        showError("");
        setBusy(true);
        hub.bg.execute(() -> {
            try {
                Supabase.Session s = j.run();
                hub.main.post(() -> {
                    setBusy(false);
                    if (s != null) loggedIn(s);
                    else if (onNullSession != null) onNullSession.run();
                });
            } catch (Exception e) {
                String msg = e instanceof java.net.UnknownHostException || e instanceof java.net.SocketTimeoutException
                        ? "Sem internet agora. Confira a conexão e tente de novo." : e.getMessage();
                hub.main.post(() -> {
                    setBusy(false);
                    showError(msg);
                });
            }
        });
    }

    private void loggedIn(Supabase.Session s) {
        hub.bg.execute(() -> hub.onLoggedIn(s));
        act.resetTo(new HomeScreen(act));
    }

    private void submit() {
        final String em = email.getText().toString().trim(), pw = pass.getText().toString();
        if (mode == LOGIN) {
            if (em.isEmpty() || pw.isEmpty()) {
                showError("Preencha o e-mail e a senha.");
                return;
            }
            run(() -> Supabase.login(em, pw), null);
        } else if (mode == SIGNUP) {
            final String nm = name.getText().toString().trim(), hd = handle.getText().toString().trim().toLowerCase();
            if (nm.isEmpty() || em.isEmpty()) {
                showError("Preencha o nome e o e-mail.");
                return;
            }
            if (!hd.matches("[a-z0-9_.-]{3,24}")) {
                showError("O usuário precisa ter de 3 a 24 letras/números, sem espaço.");
                return;
            }
            if (pw.length() < 6) {
                showError("A senha precisa ter pelo menos 6 caracteres.");
                return;
            }
            run(() -> Supabase.signup(em, pw, nm, hd), () -> setMode(VERIFY));
        } else {
            final String cd = code.getText().toString().trim();
            if (cd.length() < 4) {
                showError("Digite o código do e-mail.");
                return;
            }
            run(() -> Supabase.verify(em, cd), null);
        }
    }

    private void forgot() {
        final String em = email.getText().toString().trim();
        if (em.isEmpty()) {
            showError("Digite seu e-mail primeiro.");
            return;
        }
        if (mode == VERIFY) {
            run(() -> {
                Supabase.resend(em);
                return null;
            }, () -> act.toast("Código reenviado."));
        } else {
            run(() -> {
                Supabase.recover(em);
                return null;
            }, () -> Dialogs.info(act, "Pronto", "Se existir uma conta com " + em + ", chegou um e-mail para trocar a senha."));
        }
    }

    @Override
    public boolean onBack() {
        if (mode != LOGIN) {
            setMode(LOGIN);
            return true;
        }
        return false;
    }

    // ------------------------------------------------------------------ Google (mesmo retorno do PC: 127.0.0.1:47891)
    private static volatile ServerSocket googleServer;
    /** Link que o Chrome entende para abrir o app de volta (gabcord:// já está no manifesto). */
    private static final String VOLTAR = "intent://login#Intent;scheme=gabcord;package=com.gabcord.app;end";

    private void google() {
        if (working) return;
        final Supabase.Pkce pkce = new Supabase.Pkce();
        ServerSocket ss;
        try {
            ServerSocket old = googleServer;
            if (old != null) old.close();
            ss = new ServerSocket();
            ss.setReuseAddress(true);
            ss.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), 47891));
            ss.setSoTimeout(300_000);
            googleServer = ss;
        } catch (Exception e) {
            showError("Não consegui preparar o login com o Google. Use e-mail e senha.");
            return;
        }
        final ServerSocket server = ss;
        String url;
        try {
            url = Supabase.googleUrl(pkce, "http://127.0.0.1:47891/callback");
        } catch (Exception e) {
            return;
        }
        setBusy(true);
        hub.bg.execute(() -> {
            String codeStr = null, err = null;
            try {
                while (codeStr == null && err == null) {
                    try (Socket s = server.accept()) {
                        s.setSoTimeout(5000);
                        InputStream in = s.getInputStream();
                        StringBuilder req = new StringBuilder();
                        int ch;
                        while ((ch = in.read()) >= 0 && ch != '\n') req.append((char) ch);
                        String line = req.toString();
                        // Lê o resto do pedido (cabeçalhos, até a linha vazia) antes de responder: fechar com
                        // dados não lidos derruba a conexão (RST) e o navegador fica sem resposta
                        try {
                            int lineLen = 0;
                            while ((ch = in.read()) >= 0) {
                                if (ch == '\n') {
                                    if (lineLen == 0) break;
                                    lineLen = 0;
                                } else if (ch != '\r') {
                                    lineLen++;
                                }
                            }
                        } catch (java.net.SocketTimeoutException ignored) {}
                        String target = line.split(" ").length > 1 ? line.split(" ")[1] : "";
                        if (target.startsWith("/callback")) {
                            int q = target.indexOf('?');
                            if (q >= 0) for (String kv : target.substring(q + 1).split("&")) {
                                int e = kv.indexOf('=');
                                if (e < 0) continue;
                                String k = kv.substring(0, e), v = URLDecoder.decode(kv.substring(e + 1), "UTF-8");
                                if (k.equals("code")) codeStr = v;
                                if (k.equals("error_description") || (k.equals("error") && err == null)) err = v;
                            }
                        }
                        String html = "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'>"
                                + "<body style='background:#111214;color:#f2f3f5;font-family:sans-serif;text-align:center;padding-top:30vh'>"
                                + "<h2>" + (codeStr != null ? "Pronto! Pode voltar para o GABCORD." : "Algo deu errado. Volte ao app.") + "</h2>"
                                + "<a href='" + VOLTAR + "' style='display:inline-block;margin-top:24px;padding:14px 28px;"
                                + "background:#e0393e;color:#fff;border-radius:12px;text-decoration:none;font-size:18px'>"
                                + "Voltar para o GABCORD</a></body>";
                        byte[] body = html.getBytes("UTF-8");
                        OutputStream o = s.getOutputStream();
                        o.write(("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " + body.length
                                + "\r\nConnection: close\r\n\r\n").getBytes("UTF-8"));
                        o.write(body);
                        o.flush();
                        if (!target.startsWith("/callback")) continue;
                        if (codeStr == null && err == null) err = "O Google não devolveu a autorização.";
                    }
                }
                if (err != null) throw new Exception(err);
                Supabase.Session s = Supabase.exchangePkce(codeStr, pkce);
                hub.main.post(() -> {
                    setBusy(false);
                    Intent back = new Intent(act, MainActivity.class);
                    back.setFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT | Intent.FLAG_ACTIVITY_SINGLE_TOP);
                    act.startActivity(back);
                    loggedIn(s);
                });
            } catch (Exception e) {
                final String m = e instanceof java.net.SocketTimeoutException ? "O login com o Google demorou demais." : e.getMessage();
                hub.main.post(() -> {
                    setBusy(false);
                    showError(m);
                });
            } finally {
                try {
                    server.close();
                } catch (Exception ignored) {}
                LoginService.stop(act.getApplicationContext());
            }
        });
        LoginService.start(act.getApplicationContext());
        act.openUrl(url);
    }
}
