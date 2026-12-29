package com.gabcord.core;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLEncoder;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.List;
import java.util.Map;

/** Login pela nuvem (Supabase GoTrue), igual ao app do PC: a mesma conta funciona nos dois. */
public final class Supabase {
    public static final String URL_BASE = "https://fhfmgifmhmheullmouhw.supabase.co";
    public static final String KEY = "sb_publishable_5hMZk1o6fL9uRom7G5LDvQ_VoAIAZb1";

    /** Resultado de login/renovação. */
    public static final class Session {
        public String accessToken = "", refreshToken = "", uuid = "", email = "";
        public long expiresInSec = 3600;
        public long accountId;
    }

    public static final class Error extends IOException {
        public final int status;
        public Error(int status, String msg) {
            super(msg);
            this.status = status;
        }
    }

    private static final class Resp {
        int status;
        String body;
    }

    private static Resp call(String method, String path, Map<String, Object> body, String bearer) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(URL_BASE + path).openConnection();
        c.setConnectTimeout(12000);
        c.setReadTimeout(15000);
        c.setRequestMethod(method);
        c.setRequestProperty("apikey", KEY);
        c.setRequestProperty("Content-Type", "application/json");
        c.setRequestProperty("Accept", "application/json");
        if (bearer != null && !bearer.isEmpty()) c.setRequestProperty("Authorization", "Bearer " + bearer);
        if (body != null) {
            c.setDoOutput(true);
            byte[] b = Bytes.utf8(Json.write(body));
            c.setFixedLengthStreamingMode(b.length);
            try (OutputStream o = c.getOutputStream()) {
                o.write(b);
            }
        }
        Resp r = new Resp();
        r.status = c.getResponseCode();
        InputStream is = r.status >= 400 ? c.getErrorStream() : c.getInputStream();
        ByteArrayOutputStream bo = new ByteArrayOutputStream();
        if (is != null) {
            byte[] buf = new byte[8192];
            int n;
            while ((n = is.read(buf)) > 0) bo.write(buf, 0, n);
            is.close();
        }
        r.body = new String(bo.toByteArray(), "UTF-8");
        c.disconnect();
        return r;
    }

    private static String friendly(Resp r) {
        String msg = "";
        try {
            Map<String, Object> j = Json.obj(r.body);
            msg = Json.str(j, "msg", Json.str(j, "error_description", Json.str(j, "message", Json.str(j, "error"))));
        } catch (Exception ignored) {}
        String low = msg.toLowerCase();
        if (low.contains("invalid login")) return "E-mail ou senha incorretos.";
        if (low.contains("email not confirmed")) return "Confirme seu e-mail primeiro (veja o código que chegou).";
        if (low.contains("already registered") || low.contains("already been registered")) return "Já existe uma conta com este e-mail.";
        if (low.contains("password") && low.contains("6")) return "A senha precisa ter pelo menos 6 caracteres.";
        if (low.contains("expired") || low.contains("invalid") && low.contains("token")) return "Código inválido ou vencido.";
        if (low.contains("rate limit") || r.status == 429) return "Muitas tentativas. Espere um pouco e tente de novo.";
        if (r.status >= 500) return "A nuvem do GABCORD está fora do ar agora. Tente daqui a pouco.";
        return msg.isEmpty() ? ("Erro " + r.status + " na nuvem.") : msg;
    }

    private static Session parseSession(Resp r) throws IOException {
        if (r.status < 200 || r.status >= 300) throw new Error(r.status, friendly(r));
        Map<String, Object> j = Json.obj(r.body);
        Session s = new Session();
        s.accessToken = Json.str(j, "access_token");
        s.refreshToken = Json.str(j, "refresh_token");
        s.expiresInSec = Json.lng(j, "expires_in", 3600);
        Map<String, Object> u = Json.map(j, "user");
        s.uuid = Json.str(u, "id");
        s.email = Json.str(u, "email");
        s.accountId = Bytes.accountIdFromUuid(s.uuid);
        if (s.accessToken.isEmpty() || s.uuid.isEmpty()) throw new Error(r.status, "Resposta inesperada da nuvem.");
        return s;
    }

    public static Session login(String email, String password) throws IOException {
        return parseSession(call("POST", "/auth/v1/token?grant_type=password",
                Json.o("email", email.trim(), "password", password), null));
    }

    public static Session refresh(String refreshToken) throws IOException {
        return parseSession(call("POST", "/auth/v1/token?grant_type=refresh_token",
                Json.o("refresh_token", refreshToken), null));
    }

    /** Cadastro: o Supabase manda um código por e-mail. Devolve true se já entrou direto (sem confirmação). */
    public static Session signup(String email, String password, String displayName, String handle) throws IOException {
        Resp r = call("POST", "/auth/v1/signup",
                Json.o("email", email.trim(), "password", password,
                        "data", Json.o("display_name", displayName, "handle", handle)), null);
        if (r.status < 200 || r.status >= 300) throw new Error(r.status, friendly(r));
        Map<String, Object> j = Json.obj(r.body);
        if (!Json.str(j, "access_token").isEmpty()) return parseSession(r);
        return null; // precisa confirmar o código
    }

    public static Session verify(String email, String code) throws IOException {
        Resp r = call("POST", "/auth/v1/verify", Json.o("email", email.trim(), "token", code.trim(), "type", "signup"), null);
        if (r.status >= 200 && r.status < 300) return parseSession(r);
        Resp r2 = call("POST", "/auth/v1/verify", Json.o("email", email.trim(), "token", code.trim(), "type", "email"), null);
        if (r2.status >= 200 && r2.status < 300) return parseSession(r2);
        throw new Error(r.status, friendly(r));
    }

    public static void resend(String email) throws IOException {
        Resp r = call("POST", "/auth/v1/resend", Json.o("type", "signup", "email", email.trim()), null);
        if (r.status < 200 || r.status >= 300) throw new Error(r.status, friendly(r));
    }

    public static void recover(String email) throws IOException {
        Resp r = call("POST", "/auth/v1/recover", Json.o("email", email.trim()), null);
        if (r.status < 200 || r.status >= 300) throw new Error(r.status, friendly(r));
    }

    /** Perfil salvo na nuvem (handle, nome, cores, status, bio). Pode voltar null. */
    public static Map<String, Object> profile(Session s) {
        try {
            Resp r = call("GET", "/rest/v1/profiles?id=eq." + URLEncoder.encode(s.uuid, "UTF-8") + "&select=*", null, s.accessToken);
            if (r.status != 200) return null;
            Object o = Json.parse(r.body);
            if (o instanceof List && !((List<?>) o).isEmpty() && ((List<?>) o).get(0) instanceof Map) {
                @SuppressWarnings("unchecked") Map<String, Object> m = (Map<String, Object>) ((List<?>) o).get(0);
                return m;
            }
        } catch (Exception ignored) {}
        return null;
    }

    // ---- Google (PKCE). A volta é direto para o app (gabcord://login-callback): sem servidor HTTP no celular e sem
    // depender de o Android manter o app vivo enquanto o navegador está aberto. Precisa estar na lista de Redirect
    // URLs do Supabase (Authentication > URL Configuration)
    public static final String MOBILE_REDIRECT = "gabcord://login-callback";
    /** Quanto tempo um login começado vale (o código do Supabase também vence em poucos minutos). */
    public static final long PKCE_MAX_AGE_MS = 10 * 60 * 1000L;

    public static final class Pkce {
        public final String verifier, challenge;

        /** Verificador novo: 48 bytes aleatórios em base64url (64 caracteres, dentro dos 43 a 128 da RFC 7636). */
        public Pkce() {
            this(randomVerifier());
        }

        /** Refaz o par a partir do verificador guardado (o app pode ter sido fechado enquanto o navegador estava aberto). */
        public Pkce(String verifier) {
            this.verifier = verifier;
            this.challenge = challengeOf(verifier);
        }

        private static String randomVerifier() {
            byte[] r = new byte[48];
            new SecureRandom().nextBytes(r);
            return b64url(r);
        }
    }

    /** code_challenge = base64url(SHA-256(verificador)), sem '=' (método S256 da RFC 7636). */
    public static String challengeOf(String verifier) {
        try {
            return b64url(MessageDigest.getInstance("SHA-256").digest(Bytes.utf8(verifier)));
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
    }

    public static String googleUrl(Pkce p, String redirect) throws IOException {
        return URL_BASE + "/auth/v1/authorize?provider=google&redirect_to=" + URLEncoder.encode(redirect, "UTF-8")
                + "&code_challenge=" + p.challenge + "&code_challenge_method=s256&prompt=select_account";
    }

    /** O que voltou do navegador em gabcord://login-callback. */
    public static final class Callback {
        public String code = "", error = "";
    }

    /**
     * Lê a volta do login. Devolve null se o endereço não é a volta do login (outro link do app). O Supabase manda
     * ?code=... no sucesso e ?error=...&error_description=... (às vezes no #) quando a pessoa cancela ou dá erro.
     */
    public static Callback parseCallback(String uri) {
        if (uri == null || !uri.startsWith(MOBILE_REDIRECT)) return null;
        String rest = uri.substring(MOBILE_REDIRECT.length());
        if (!rest.isEmpty() && rest.charAt(0) != '?' && rest.charAt(0) != '#' && rest.charAt(0) != '/') return null;
        Callback cb = new Callback();
        for (String part : rest.split("[?#&]")) {
            int e = part.indexOf('=');
            if (e <= 0) continue;
            String k = part.substring(0, e), v;
            try {
                v = java.net.URLDecoder.decode(part.substring(e + 1), "UTF-8");
            } catch (Exception ex) {
                continue;
            }
            if (k.equals("code") && cb.code.isEmpty()) cb.code = v;
            else if (k.equals("error_description")) cb.error = v;
            else if (k.equals("error") && cb.error.isEmpty()) cb.error = v;
        }
        if (cb.code.isEmpty() && cb.error.isEmpty()) cb.error = "O Google não devolveu a autorização.";
        if (!cb.code.isEmpty()) cb.error = "";
        // código fora do formato (só letras, números e - _ .): não manda para a nuvem
        if (!cb.code.isEmpty() && !cb.code.matches("[A-Za-z0-9._~-]{8,512}")) {
            cb.code = "";
            cb.error = "Resposta do login fora do formato.";
        }
        return cb;
    }

    /** Login começado há pouco o bastante para aceitar a volta. */
    public static boolean pkceStillValid(long startedAtMs, long nowMs) {
        return startedAtMs > 0 && nowMs >= startedAtMs && nowMs - startedAtMs <= PKCE_MAX_AGE_MS;
    }

    public static Session exchangePkce(String authCode, Pkce p) throws IOException {
        return parseSession(call("POST", "/auth/v1/token?grant_type=pkce",
                Json.o("auth_code", authCode, "code_verifier", p.verifier), null));
    }

    static String b64url(byte[] b) {
        String s = Base64.encode(b);
        return s.replace('+', '-').replace('/', '_').replace("=", "");
    }
}
