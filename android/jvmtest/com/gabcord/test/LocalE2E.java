package com.gabcord.test;

import com.gabcord.core.*;

import java.util.*;
import java.util.concurrent.*;

/** Ponta a ponta contra o servidor de teste local (gabcord_tests --servidor-teste): dois "celulares" conversam e falam. */
public class LocalE2E {
    static int fails = 0;

    static void check(boolean ok, String what) {
        System.out.println((ok ? "  ok   " : "  FALHA ") + what);
        if (!ok) fails++;
    }

    static final class L implements GabcordClient.Listener {
        final String name;
        final BlockingQueue<String> events = new LinkedBlockingQueue<>();
        final BlockingQueue<long[]> audio = new LinkedBlockingQueue<>();
        final BlockingQueue<byte[]> video = new LinkedBlockingQueue<>();
        volatile GabcordClient.Conn conn;
        L(String n) { name = n; }
        public void onConnection(GabcordClient.Conn s, String d) { conn = s; events.add("conn:" + s); }
        public void onStateChanged() { events.add("state"); }
        public void onMessagesChanged(long ch) { events.add("msgs:" + ch); }
        public void onEvent(String t, Map<String, Object> m) { events.add("ev:" + t); }
        public void onAudio(int type, long sender, long seq, int flags, byte[] p, int off, int len) {
            audio.add(new long[]{type, sender, seq, flags, len, p[off] & 0xff});
        }
        public void onVideoFragment(byte[] p, int len) { video.add(Arrays.copyOf(p, len)); }
    }

    static boolean waitFor(java.util.function.BooleanSupplier c, int ms) throws Exception {
        long end = System.currentTimeMillis() + ms;
        while (System.currentTimeMillis() < end) {
            if (c.getAsBoolean()) return true;
            Thread.sleep(20);
        }
        return c.getAsBoolean();
    }

    static GabcordClient client(int port, String pin, String user, String device, L l) {
        GabcordClient.Config cfg = new GabcordClient.Config();
        cfg.host = "127.0.0.1";
        cfg.port = port;
        cfg.pin = pin;
        cfg.deviceId = device;
        cfg.localAuth = Json.o("type", "hello", "username", user, "handle", user.toLowerCase());
        GabcordClient c = new GabcordClient(cfg, f -> "", l);
        c.start();
        return c;
    }

    public static void main(String[] a) throws Exception {
        int port = Integer.parseInt(a[0]);
        String pin = a[1];
        L la = new L("A"), lb = new L("B");
        GabcordClient A = client(port, pin, "Alice", "dev-a", la);
        GabcordClient B = client(port, pin, "Bruno", "dev-b", lb);
        check(waitFor(() -> la.conn == GabcordClient.Conn.CONNECTED && lb.conn == GabcordClient.Conn.CONNECTED, 8000), "os dois conectam (TLS + pin + hello)");
        check(waitFor(() -> A.peers().size() >= 2 && B.peers().size() >= 2, 5000), "cada um vê o outro na lista");
        Model.Peer bInA = null;
        for (Model.Peer p : A.peers()) if (p.id == B.selfPeerId()) bInA = p;
        check(bInA != null && "android".equals(bInA.platform), "o outro aparece com platform=android");
        check(!A.guilds().isEmpty(), "recebe o servidor (guild)");
        Model.Guild g = A.guilds().get(0);
        Model.Channel text = null, voice = null;
        for (Model.Channel c : g.channels) {
            if (!c.isVoice() && text == null) text = c;
            if (c.isVoice() && voice == null) voice = c;
        }
        check(text != null && voice != null, "tem canal de texto e de voz");
        final long tid = text.id;
        final long vid = voice.id;

        // chat
        check(A.sendMessage(g.id, tid, "oi do celular 📱 **teste**", 0), "manda mensagem");
        check(waitFor(() -> { for (Model.Message m : B.messages(tid)) if (m.content.startsWith("oi do celular")) return true; return false; }, 4000),
                "o outro recebe a mensagem");
        Model.Message got = null;
        for (Model.Message m : B.messages(tid)) if (m.content.startsWith("oi do celular")) got = m;
        check(got != null && got.content.equals("oi do celular 📱 **teste**"), "emoji e texto chegam iguais (UTF-8)");
        check(got != null && got.authorName.equals("Alice"), "autor certo");
        final long mid = got == null ? 0 : got.id;
        A.toggleReaction(g.id, tid, mid, "fire");
        check(waitFor(() -> { for (Model.Message m : B.messages(tid)) if (m.id == mid && !m.reactions.isEmpty()) return true; return false; }, 3000), "reação chega");
        A.editMessage(g.id, tid, mid, "editada");
        check(waitFor(() -> { for (Model.Message m : B.messages(tid)) if (m.id == mid && m.edited && m.content.equals("editada")) return true; return false; }, 3000), "edição chega");
        for (int i = 0; i < 30; i++) A.sendMessage(g.id, tid, "msg " + i, 0);
        check(waitFor(() -> B.messages(tid).size() >= 31, 5000), "30 mensagens seguidas chegam");
        // histórico por um terceiro que entra depois
        L lc = new L("C");
        GabcordClient C = client(port, pin, "Carla", "dev-c", lc);
        check(waitFor(() -> lc.conn == GabcordClient.Conn.CONNECTED, 6000), "o terceiro conecta");
        Thread.sleep(500);
        check(C.messages(tid).isEmpty(), "ao conectar não baixa o histórico de canal que ninguém abriu");
        C.openChannel(g.id, tid);
        check(waitFor(() -> C.messages(tid).size() >= 31, 6000), "quem entra depois e abre o canal recebe o histórico (" + C.messages(tid).size() + ")");
        C.kick();
        check(waitFor(() -> lc.events.contains("conn:CONNECTING"), 3000), "o terceiro cai");
        lc.events.clear();
        B.sendMessage(g.id, tid, "enquanto estava fora", 0);
        check(waitFor(() -> { for (Model.Message m : C.messages(tid)) if (m.content.equals("enquanto estava fora")) return true; return false; }, 10000),
                "ao voltar, o canal aberto se atualiza sozinho");
        C.stop();

        // UDP: ping
        check(waitFor(() -> A.rttMs() >= 0, 4000), "UDP cifrado: ping volta (rtt " + A.rttMs() + " ms)");

        // bateria: fora da call, nada de ping UDP por segundo
        long p0 = A.udpPingsSent();
        Thread.sleep(6000);
        long idlePings = A.udpPingsSent() - p0;
        check(idlePings <= 1, "fora da call quase não sai ping UDP (" + idlePings + " em 6 s; antes eram 6)");

        // voz
        A.joinVoice(g.id, voice.id);
        B.joinVoice(g.id, voice.id);
        check(waitFor(() -> A.voiceMembers(vid).size() == 2, 4000), "os dois entram na call");
        long p1 = A.udpPingsSent();
        Thread.sleep(3200);
        check(A.udpPingsSent() - p1 >= 2, "na call o ping UDP volta a sair a cada segundo (" + (A.udpPingsSent() - p1) + " em 3 s)");
        Thread.sleep(400);
        byte[] opus = new byte[80];
        opus[0] = (byte) 0x78;
        for (int i = 0; i < 25; i++) {
            A.sendVoice(opus, 0, opus.length, true);
            Thread.sleep(20);
        }
        check(waitFor(() -> lb.audio.size() >= 20, 3000), "voz chega ao outro: " + lb.audio.size() + " de 25 quadros");
        long[] first = lb.audio.peek();
        check(first != null && first[0] == 4 && first[1] == A.selfPeerId() && first[4] == 80 && first[5] == 0x78,
                "quadro de voz com remetente, tamanho e conteúdo certos");
        check(la.audio.isEmpty(), "quem fala não ouve o próprio eco");

        // câmera: A liga, B quer ver
        A.cameraState(true);
        B.cameraView(true);
        Thread.sleep(500);
        byte[] frame = new byte[3000];
        frame[3] = 1;
        frame[4] = 0x67;
        A.sendVideoFrame(frame, frame.length, true, Packets.KIND_CAMERA, 480, 640);
        check(waitFor(() -> lb.video.size() >= 3, 3000), "vídeo da câmera chega em 3 fragmentos (" + lb.video.size() + ")");
        byte[] f0 = lb.video.peek();
        check(f0 != null && (f0[3] & 0xff) == 1 && Bytes.u16(f0, 20) == 480 && Bytes.u16(f0, 22) == 640, "cabeçalho de vídeo certo (câmera 480x640)");

        // sair da call
        A.leaveVoice();
        check(waitFor(() -> B.voiceMembers(vid).size() == 1, 3000), "sair da call atualiza o outro");

        // reconexão: derruba e volta sozinho
        A.kick();
        check(waitFor(() -> la.events.contains("conn:CONNECTING"), 3000), "percebe a queda");
        check(waitFor(() -> la.conn == GabcordClient.Conn.CONNECTED, 10000), "reconecta sozinho");
        check(waitFor(() -> A.rttMs() >= 0, 4000), "UDP volta depois de reconectar");

        A.stop();
        B.stop();
        System.out.println(fails == 0 ? "\nTUDO CERTO" : "\n" + fails + " FALHA(S)");
        System.exit(fails == 0 ? 0 : 1);
    }
}
