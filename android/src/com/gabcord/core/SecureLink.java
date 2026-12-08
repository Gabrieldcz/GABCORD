package com.gabcord.core;

import java.io.BufferedInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.security.cert.X509Certificate;
import java.util.Collections;
import java.util.Map;

import javax.net.ssl.SNIHostName;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLParameters;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.TrustManager;
import javax.net.ssl.X509TrustManager;

/**
 * Conexão TCP + TLS 1.2 com o servidor do GABCORD, conferindo o pin (SHA-256 do SubjectPublicKeyInfo).
 * Também lê e escreve os quadros JSON "VLX1" (cabeçalho de 8 bytes little-endian + JSON).
 */
public final class SecureLink {
    public static final int MAGIC_JSON = 0x31584C56; // 'VLX1'
    public static final int MAGIC_FILE = 0x31464C56; // 'VLF1'
    private static final int MAX_FRAME = 6 * 1024 * 1024;

    private final SSLSocket sock;
    private final DataInputStream in;
    private final OutputStream out;
    private final Object writeLock = new Object();

    private SecureLink(SSLSocket s) throws IOException {
        sock = s;
        in = new DataInputStream(new BufferedInputStream(s.getInputStream(), 65536));
        out = s.getOutputStream();
    }

    public static SecureLink connect(String host, int port, String pinHex, int timeoutMs) throws IOException {
        SSLSocket s = null;
        try {
            SSLContext ctx = SSLContext.getInstance("TLSv1.2");
            ctx.init(null, new TrustManager[]{new X509TrustManager() {
                public void checkClientTrusted(X509Certificate[] c, String a) {}
                public void checkServerTrusted(X509Certificate[] c, String a) {} // a confiança vem do pin, conferido abaixo
                public X509Certificate[] getAcceptedIssuers() { return new X509Certificate[0]; }
            }}, new SecureRandom());
            Socket raw = new Socket();
            raw.setTcpNoDelay(true);
            raw.setKeepAlive(true);
            raw.connect(new InetSocketAddress(host, port), timeoutMs);
            s = (SSLSocket) ctx.getSocketFactory().createSocket(raw, "gabcord", port, true);
            s.setEnabledProtocols(new String[]{"TLSv1.2"});
            try {
                SSLParameters p = s.getSSLParameters();
                p.setServerNames(Collections.singletonList(new SNIHostName("gabcord")));
                s.setSSLParameters(p);
            } catch (Throwable ignored) {
                // Android antigo sem SNIHostName: o servidor não exige SNI
            }
            s.setSoTimeout(timeoutMs);
            s.startHandshake();
            byte[] spki = s.getSession().getPeerCertificates()[0].getPublicKey().getEncoded();
            String pin = Bytes.hex(MessageDigest.getInstance("SHA-256").digest(spki));
            if (!MessageDigest.isEqual(Bytes.utf8(pin), Bytes.utf8(pinHex.toLowerCase()))) {
                throw new IOException("A chave do servidor não confere (conexão insegura recusada).");
            }
            s.setSoTimeout(0);
            return new SecureLink(s);
        } catch (IOException e) {
            closeQuiet(s);
            throw e;
        } catch (Exception e) {
            closeQuiet(s);
            throw new IOException("Falha na conexão segura: " + e.getMessage(), e);
        }
    }

    private static void closeQuiet(Socket s) {
        if (s == null) return;
        try { s.close(); } catch (IOException ignored) {}
    }

    public void setReadTimeout(int ms) throws IOException { sock.setSoTimeout(ms); }

    /** Manda um objeto JSON num quadro VLX1. Seguro entre threads. */
    public void send(Map<String, Object> msg) throws IOException {
        byte[] body = Bytes.utf8(Json.write(msg));
        byte[] f = new byte[8 + body.length];
        Bytes.putU32(f, 0, MAGIC_JSON);
        Bytes.putU32(f, 4, body.length);
        System.arraycopy(body, 0, f, 8, body.length);
        synchronized (writeLock) {
            out.write(f);
            out.flush();
        }
    }

    /** Lê o próximo quadro JSON (bloqueia). */
    public Map<String, Object> read() throws IOException {
        byte[] h = new byte[8];
        in.readFully(h);
        if ((int) Bytes.u32(h, 0) != MAGIC_JSON) throw new IOException("Quadro inválido do servidor.");
        long len = Bytes.u32(h, 4);
        if (len == 0 || len > MAX_FRAME) throw new IOException("Quadro grande demais do servidor.");
        byte[] body = new byte[(int) len];
        in.readFully(body);
        return Json.obj(Bytes.utf8(body, 0, body.length));
    }

    // ---- canal de arquivos (VLF1)
    public void writeRaw(byte[] b, int o, int n) throws IOException {
        synchronized (writeLock) {
            out.write(b, o, n);
        }
    }

    public void flush() throws IOException { out.flush(); }

    public InputStream input() { return in; }

    public void readFully(byte[] b) throws IOException { in.readFully(b); }

    public void close() { closeQuiet(sock); }
}
