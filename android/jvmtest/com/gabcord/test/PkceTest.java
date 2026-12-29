package com.gabcord.test;

import com.gabcord.core.Supabase;

import java.net.URLDecoder;
import java.security.MessageDigest;
import java.util.Base64;

/** Login com o Google (PKCE com volta em gabcord://), sem rede nem conta: java -cp out/jvm com.gabcord.test.PkceTest */
public class PkceTest {
    static int fails = 0;

    static void check(boolean ok, String what) {
        System.out.println((ok ? "  ok   " : "  FALHA ") + what);
        if (!ok) fails++;
    }

    static String param(String url, String key) throws Exception {
        String q = url.substring(url.indexOf('?') + 1);
        for (String kv : q.split("&")) {
            int e = kv.indexOf('=');
            if (e > 0 && kv.substring(0, e).equals(key)) return URLDecoder.decode(kv.substring(e + 1), "UTF-8");
        }
        return null;
    }

    public static void main(String[] a) throws Exception {
        // RFC 7636, apêndice B
        check(Supabase.challengeOf("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk").equals("E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM"),
                "code_challenge igual ao exemplo da RFC 7636");

        Supabase.Pkce p = new Supabase.Pkce(), q = new Supabase.Pkce();
        check(p.verifier.length() >= 43 && p.verifier.length() <= 128 && p.verifier.matches("[A-Za-z0-9._~-]+"),
                "verificador tem 43 a 128 caracteres permitidos (" + p.verifier.length() + ")");
        check(!p.verifier.equals(q.verifier), "cada login sorteia um verificador novo");
        String expect = Base64.getUrlEncoder().withoutPadding()
                .encodeToString(MessageDigest.getInstance("SHA-256").digest(p.verifier.getBytes("US-ASCII")));
        check(p.challenge.equals(expect) && !p.challenge.contains("="), "challenge = base64url(SHA-256(verificador)) sem '='");
        check(new Supabase.Pkce(p.verifier).challenge.equals(p.challenge), "par refeito do verificador guardado dá o mesmo challenge");

        String url = Supabase.googleUrl(p, Supabase.MOBILE_REDIRECT);
        check(url.startsWith(Supabase.URL_BASE + "/auth/v1/authorize?"), "URL vai para o authorize do Supabase");
        check("google".equals(param(url, "provider")), "provider=google");
        check("gabcord://login-callback".equals(param(url, "redirect_to")), "redirect_to=gabcord://login-callback (codificado)");
        check(url.contains("redirect_to=gabcord%3A%2F%2Flogin-callback"), "redirect_to vai codificado na URL");
        check(p.challenge.equals(param(url, "code_challenge")) && "s256".equals(param(url, "code_challenge_method")),
                "leva code_challenge e o método s256");
        check(!url.contains(p.verifier), "o verificador nunca vai na URL");
        check(!url.contains("127.0.0.1"), "sem servidor local no celular");

        Supabase.Callback ok = Supabase.parseCallback("gabcord://login-callback?code=4e2b1c9a-7f1d-4c0e-9a51-0d6f2a8b3c11");
        check(ok != null && ok.code.equals("4e2b1c9a-7f1d-4c0e-9a51-0d6f2a8b3c11") && ok.error.isEmpty(), "volta com ?code= é lida");
        Supabase.Callback cancel = Supabase.parseCallback(
                "gabcord://login-callback?error=access_denied&error_code=403&error_description=Usu%C3%A1rio+cancelou");
        check(cancel != null && cancel.code.isEmpty() && cancel.error.equals("Usuário cancelou"), "cancelar no Google mostra o motivo");
        Supabase.Callback frag = Supabase.parseCallback("gabcord://login-callback#error=server_error&error_description=Falhou");
        check(frag != null && frag.code.isEmpty() && frag.error.equals("Falhou"), "erro que vem depois do # também é lido");
        Supabase.Callback empty = Supabase.parseCallback("gabcord://login-callback");
        check(empty != null && empty.code.isEmpty() && !empty.error.isEmpty(), "volta sem código vira erro claro");
        check(Supabase.parseCallback("gabcord://login") == null, "link velho (gabcord://login, do 1.0.1) não é volta de login");
        check(Supabase.parseCallback("gabcord://login-callbackX?code=abcdefgh") == null, "outro caminho parecido não é aceito");
        check(Supabase.parseCallback("https://evil.example/login-callback?code=abcdefgh") == null, "só o scheme do app é aceito");
        Supabase.Callback weird = Supabase.parseCallback("gabcord://login-callback?code=%22%3E%3Cscript%3E");
        check(weird != null && weird.code.isEmpty() && !weird.error.isEmpty(), "código fora do formato não vai para a nuvem");
        Supabase.Callback token = Supabase.parseCallback("gabcord://login-callback#access_token=abc.def.ghi&refresh_token=x");
        check(token != null && token.code.isEmpty(), "sessão pronta no # (fluxo implícito) não é aceita: só PKCE");

        long now = 1_000_000_000L;
        check(Supabase.pkceStillValid(now - 60_000, now), "login começado há 1 min vale");
        check(!Supabase.pkceStillValid(now - 11 * 60_000, now), "login começado há 11 min venceu");
        check(!Supabase.pkceStillValid(0, now), "sem login começado, volta é ignorada");

        System.out.println(fails == 0 ? "\nTUDO CERTO" : "\n" + fails + " FALHA(S)");
        System.exit(fails == 0 ? 0 : 1);
    }
}
