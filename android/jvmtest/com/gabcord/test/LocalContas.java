package com.gabcord.test;

import com.gabcord.core.*;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.*;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Com conta de verdade (regra de "um aparelho por vez" ligada) contra o servidor de teste:
 * gabcord_tests --servidor-teste <porta> <segundos> <caixa.json>, depois
 * java -cp out/jvm com.gabcord.test.LocalContas <porta> <pin> <caixa.json>
 */
public class LocalContas {
    static int fails = 0;

    static void check(boolean ok, String what) {
        System.out.println((ok ? "  ok   " : "  FALHA ") + what);
        if (!ok) fails++;
    }

    static boolean waitFor(java.util.function.BooleanSupplier c, int ms) throws Exception {
        long end = System.currentTimeMillis() + ms;
        while (System.currentTimeMillis() < end) {
            if (c.getAsBoolean()) return true;
            Thread.sleep(20);
        }
        return c.getAsBoolean();
    }

    /** Conta quantas vezes a sessão chegou a CONNECTED e quantas vezes caiu depois disso. */
    static final class L implements GabcordClient.Listener {
        final AtomicInteger ups = new AtomicInteger(), downs = new AtomicInteger();
        final List<String> events = Collections.synchronizedList(new ArrayList<String>());
        volatile GabcordClient.Conn conn;
        volatile String detail = "";
        public void onConnection(GabcordClient.Conn s, String d) {
            if (s == GabcordClient.Conn.CONNECTED) ups.incrementAndGet();
            else if (conn == GabcordClient.Conn.CONNECTED) downs.incrementAndGet();
            conn = s;
            detail = d == null ? "" : d;
        }
        public void onStateChanged() {}
        public void onMessagesChanged(long ch) {}
        public void onEvent(String t, Map<String, Object> m) { events.add(t); }
        public void onAudio(int type, long sender, long seq, int flags, byte[] p, int off, int len) {}
        public void onVideoFragment(byte[] p, int len) {}
    }

    static Map<String, Object> waitType(SecureLink l, String type) throws Exception {
        for (int i = 0; i < 50; i++) {
            Map<String, Object> m = l.read();
            if (type.equals(Json.str(m, "type"))) return m;
        }
        throw new Exception("não chegou " + type);
    }

    /** Cria a conta pelo cadastro do servidor (código lido da caixa) e devolve o session_token. */
    static String register(int port, String pin, String outbox, String email, String handle, String name) throws Exception {
        SecureLink l = SecureLink.connect("127.0.0.1", port, pin, 5000);
        try {
            l.setReadTimeout(8000);
            l.send(Json.o("type", "auth_register", "email", email, "handle", handle, "display_name", name,
                    "password", "SenhaBoa123!", "app_version", "1.0.2-android", "platform", "android"));
            Map<String, Object> r1 = waitType(l, "auth_result");
            if (!Json.bool(r1, "ok")) throw new Exception("cadastro recusado: " + Json.str(r1, "message"));
            String box = new String(Files.readAllBytes(Paths.get(outbox)), StandardCharsets.UTF_8);
            String code = Json.str(Json.obj(box), "code");
            l.send(Json.o("type", "auth_verify_code", "email", email, "code", code));
            Map<String, Object> r2 = waitType(l, "auth_result");
            if (!Json.bool(r2, "ok")) throw new Exception("código recusado: " + Json.str(r2, "message"));
            return Json.str(r2, "session_token");
        } finally {
            l.close();
        }
    }

    static GabcordClient client(int port, String pin, String token, String device, L l) {
        GabcordClient.Config cfg = new GabcordClient.Config();
        cfg.host = "127.0.0.1";
        cfg.port = port;
        cfg.pin = pin;
        cfg.deviceId = device;
        cfg.appVersion = "1.0.2-android";
        cfg.localAuth = Json.o("type", "hello", "session_token", token);
        GabcordClient c = new GabcordClient(cfg, f -> "", l);
        c.start();
        return c;
    }

    /** "PC" da mesma conta: hello sem platform nem device_id, como o app do Windows manda. */
    static SecureLink pc(int port, String pin, String token) throws Exception {
        SecureLink l = SecureLink.connect("127.0.0.1", port, pin, 5000);
        l.setReadTimeout(8000);
        l.send(Json.o("type", "hello", "session_token", token, "app_version", "1.9.1", "username", "PC"));
        waitType(l, "welcome");
        l.setReadTimeout(0);
        Thread t = new Thread(() -> {
            try {
                long last = 0;
                while (true) {
                    long now = System.currentTimeMillis();
                    if (now - last > 5000) { l.send(Json.o("type", "keepalive")); last = now; }
                    l.setReadTimeout(1000);
                    try { l.read(); } catch (java.net.SocketTimeoutException ignored) {}
                }
            } catch (Exception ignored) {}
        }, "pc");
        t.setDaemon(true);
        t.start();
        return l;
    }

    static long GabcordClientHealthyMs() { return 20000; }

    /** Entra com o mesmo aparelho e sai na hora: o servidor derruba a sessão que estava lá (como numa troca de rede). */
    static void evictAs(int port, String pin, String token, String device) throws Exception {
        SecureLink l = SecureLink.connect("127.0.0.1", port, pin, 5000);
        l.setReadTimeout(8000);
        l.send(Json.o("type", "hello", "session_token", token, "app_version", "1.0.2-android", "platform", "android",
                "device_id", device));
        waitType(l, "welcome");
        l.close();
    }

    public static void main(String[] a) throws Exception {
        int port = Integer.parseInt(a[0]);
        String pin = a[1], outbox = a[2];
        String tag = Long.toString(System.currentTimeMillis() % 1000000, 36);
        String tok = register(port, pin, outbox, "gabriel" + tag + "@cel.test", "gab_" + tag, "Gabriel");
        check(!tok.isEmpty(), "cadastro com código do e-mail devolve o token da sessão");

        // 1. Celular sozinho fica conectado
        L la = new L();
        GabcordClient A = client(port, pin, tok, "cel-1", la);
        check(waitFor(() -> la.conn == GabcordClient.Conn.CONNECTED, 8000), "celular conecta com a conta");
        Thread.sleep(6000);
        check(la.downs.get() == 0 && la.conn == GabcordClient.Conn.CONNECTED, "celular fica conectado 6 s sem cair (" + la.downs.get() + " quedas)");

        // 2. PC da mesma conta entra: os dois continuam
        SecureLink pcLink = pc(port, pin, tok);
        Thread.sleep(3000);
        check(la.downs.get() == 0, "PC da mesma conta entra e o celular não cai");

        // 3. Rede trocou (Wi-Fi -> 4G): a sessão nova substitui a velha sem laço
        A.kick();
        check(waitFor(() -> la.ups.get() >= 2, 8000), "celular reconecta depois da troca de rede");
        int downsAfterKick = la.downs.get();
        Thread.sleep(6000);
        check(la.downs.get() == downsAfterKick && la.conn == GabcordClient.Conn.CONNECTED,
                "depois de reconectar, não fica caindo (" + (la.downs.get() - downsAfterKick) + " quedas a mais)");

        // 4. Duas sessões do MESMO aparelho ao mesmo tempo (o que o app 1.0.0 fazia): não pode virar pingue-pongue
        L lb = new L();
        int upsA = la.ups.get();
        GabcordClient B = client(port, pin, tok, "cel-1", lb);
        check(waitFor(() -> lb.conn == GabcordClient.Conn.CONNECTED, 8000), "a sessão nova do mesmo aparelho conecta");
        Thread.sleep(15000);
        int total = la.downs.get() - downsAfterKick + lb.downs.get();
        System.out.println("     em 15 s: " + total + " quedas, A entrou de novo " + (la.ups.get() - upsA)
                + " vezes, B entrou " + lb.ups.get() + " vez(es)");
        check(!A.isRunning() && la.ups.get() == upsA, "a sessão velha do mesmo aparelho para de vez (não tenta voltar)");
        check(lb.downs.get() == 0 && lb.conn == GabcordClient.Conn.CONNECTED,
                "duas sessões do mesmo aparelho não ficam se derrubando (" + total + " quedas)");

        // 5. Parar no meio da conexão não deixa sessão fantasma derrubando a nova
        L lg = new L();
        GabcordClient G = client(port, pin, tok, "cel-2", lg);
        G.stop();
        L lh = new L();
        GabcordClient H = client(port, pin, tok, "cel-2", lh);
        check(waitFor(() -> lh.conn == GabcordClient.Conn.CONNECTED, 8000), "parar e conectar de novo na hora: conecta");
        Thread.sleep(4000);
        check(lh.downs.get() == 0 && lg.ups.get() == 0, "a tentativa parada não entra depois e não derruba a nova ("
                + lh.downs.get() + " quedas, " + lg.ups.get() + " entradas da parada)");
        H.stop();

        // 6. Quedas seguidas fazem a espera crescer; depois de 20 s de sessão boa, a próxima queda volta em ~1 s
        for (int i = 0; i < 3; i++) {
            final int ups = lb.ups.get();
            evictAs(port, pin, tok, "cel-1");
            check(waitFor(() -> lb.ups.get() > ups, 12000), "volta depois de ser derrubado pelo servidor (" + (i + 1) + "ª)");
        }
        Thread.sleep(GabcordClientHealthyMs() + 1500);
        final int upsBefore = lb.ups.get();
        long t0 = System.currentTimeMillis();
        evictAs(port, pin, tok, "cel-1");
        boolean back = waitFor(() -> lb.ups.get() > upsBefore, 12000);
        long took = System.currentTimeMillis() - t0;
        check(back && took < 3000, "depois de uma sessão boa, reconecta logo (" + took + " ms, antes esperava 8 s)");
        B.stop();
        A.stop();
        pcLink.close();
        System.out.println(fails == 0 ? "\nTUDO CERTO" : "\n" + fails + " FALHA(S)");
        System.exit(fails == 0 ? 0 : 1);
    }
}
