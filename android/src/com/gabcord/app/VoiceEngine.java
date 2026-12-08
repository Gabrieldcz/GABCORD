package com.gabcord.app;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.AudioTrack;
import android.media.MediaCodec;
import android.media.MediaFormat;
import android.media.MediaRecorder;
import android.media.audiofx.AcousticEchoCanceler;
import android.media.audiofx.AutomaticGainControl;
import android.media.audiofx.NoiseSuppressor;
import android.os.Build;
import android.os.Process;

import com.gabcord.core.GabcordClient;
import com.gabcord.core.Packets;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayDeque;
import java.util.Iterator;
import java.util.Map;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;

/**
 * Voz da call: microfone -> Opus (MediaCodec, Android 10+) -> UDP; UDP -> Opus -> jitter buffer por pessoa -> mixagem -> alto-falante.
 * Mono, 48 kHz, quadros de 20 ms (960 amostras), igual ao PC.
 */
public final class VoiceEngine {
    private static final int RATE = 48000, FRAME = 960;

    private final Hub hub;
    private volatile boolean running;
    private Thread capThread, playThread, decThread;
    private AudioTrack track;
    private final ArrayBlockingQueue<byte[]> incoming = new ArrayBlockingQueue<>(400);
    private final Map<Long, Stream> streams = new ConcurrentHashMap<>();

    /** Quando cada pessoa falou por último (para o anel verde da interface). */
    public final Map<Long, Long> lastSpoke = new ConcurrentHashMap<>();
    public volatile long selfSpokeMs;
    public volatile float selfLevel;
    public volatile String micError = "";
    private volatile boolean selfSpeaking;

    public VoiceEngine(Hub hub) { this.hub = hub; }

    // ------------------------------------------------------------------------------------- ciclo de vida
    public void start() {
        running = true;
        AudioManager am = (AudioManager) hub.ctx.getSystemService(Context.AUDIO_SERVICE);
        try {
            am.setMode(AudioManager.MODE_IN_COMMUNICATION);
        } catch (Exception ignored) {}
        applyRoute();
        playThread = new Thread(this::playLoop, "gabcord-som");
        decThread = new Thread(this::decodeLoop, "gabcord-decodifica");
        playThread.start();
        decThread.start();
        if (hub.canTalk()) {
            capThread = new Thread(this::captureLoop, "gabcord-microfone");
            capThread.start();
        } else {
            micError = "Este Android não tem o codificador de voz (precisa do Android 10). Você ouve, mas não fala.";
        }
    }

    public void stop() {
        running = false;
        incoming.offer(new byte[0]);
        join(capThread);
        join(playThread);
        join(decThread);
        for (Stream s : streams.values()) s.release();
        streams.clear();
        AudioManager am = (AudioManager) hub.ctx.getSystemService(Context.AUDIO_SERVICE);
        try {
            am.setSpeakerphoneOn(false);
            am.setMode(AudioManager.MODE_NORMAL);
        } catch (Exception ignored) {}
    }

    private static void join(Thread t) {
        if (t == null) return;
        try {
            t.join(1500);
        } catch (InterruptedException ignored) {}
    }

    /** Alto-falante ou fone/ouvido. Com fone de ouvido ou Bluetooth ligado, o Android já leva o som para ele. */
    @SuppressWarnings("deprecation")
    public void applyRoute() {
        AudioManager am = (AudioManager) hub.ctx.getSystemService(Context.AUDIO_SERVICE);
        try {
            boolean headset = am.isWiredHeadsetOn() || am.isBluetoothA2dpOn() || am.isBluetoothScoOn();
            am.setSpeakerphoneOn(hub.speaker && !headset);
        } catch (Exception ignored) {}
    }

    // ------------------------------------------------------------------------------------- recepção
    public void onPacket(int type, long sender, long seq, int flags, byte[] pkt, int off, int len) {
        if (!running || len <= 0 || len > 1400) return;
        if ((flags & Packets.VOICE_FLAG_SPEAKING) != 0 && type == Packets.VOICE) lastSpoke.put(sender, System.currentTimeMillis());
        if (hub.deafened) return;
        // [tipo][sender u32][seq u32][opus...]
        byte[] b = new byte[9 + len];
        b[0] = (byte) type;
        putInt(b, 1, sender);
        putInt(b, 5, seq);
        System.arraycopy(pkt, off, b, 9, len);
        incoming.offer(b);
    }

    private static void putInt(byte[] b, int o, long v) {
        b[o] = (byte) (v >>> 24);
        b[o + 1] = (byte) (v >>> 16);
        b[o + 2] = (byte) (v >>> 8);
        b[o + 3] = (byte) v;
    }

    private static long getInt(byte[] b, int o) {
        return ((long) (b[o] & 0xff) << 24) | ((b[o + 1] & 0xff) << 16) | ((b[o + 2] & 0xff) << 8) | (b[o + 3] & 0xff);
    }

    /** Um fluxo de áudio (voz ou som da tela) de uma pessoa: decodificador próprio e fila de PCM. */
    private static final class Stream {
        MediaCodec dec;
        final ArrayDeque<short[]> pcm = new ArrayDeque<>();
        boolean primed;
        long lastSeq = -1;
        long lastRxMs;
        long pts;
        short[] partial;
        int partialPos;

        synchronized int queued() { return pcm.size(); }

        void release() {
            if (dec != null) {
                try {
                    dec.stop();
                } catch (Exception ignored) {}
                try {
                    dec.release();
                } catch (Exception ignored) {}
                dec = null;
            }
        }
    }

    private static MediaCodec newDecoder() throws Exception {
        MediaFormat f = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_OPUS, RATE, 1);
        byte[] head = new byte[19];
        System.arraycopy("OpusHead".getBytes("US-ASCII"), 0, head, 0, 8);
        head[8] = 1; // versão
        head[9] = 1; // canais
        head[10] = 0; head[11] = 0; // pre-skip
        head[12] = (byte) 0x80; head[13] = (byte) 0xBB; head[14] = 0; head[15] = 0; // 48000
        f.setByteBuffer("csd-0", ByteBuffer.wrap(head));
        f.setByteBuffer("csd-1", ByteBuffer.allocate(8).order(ByteOrder.nativeOrder()).putLong(0, 0));
        f.setByteBuffer("csd-2", ByteBuffer.allocate(8).order(ByteOrder.nativeOrder()).putLong(0, 80_000_000L));
        MediaCodec c = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_AUDIO_OPUS);
        c.configure(f, null, null, 0);
        c.start();
        return c;
    }

    private void decodeLoop() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        long lastSweep = 0;
        while (running) {
            byte[] b;
            try {
                b = incoming.poll(100, TimeUnit.MILLISECONDS);
            } catch (InterruptedException e) {
                break;
            }
            long now = System.currentTimeMillis();
            if (now - lastSweep > 2000) {
                lastSweep = now;
                // quem parou de mandar há 10 s: solta o decodificador
                for (Iterator<Map.Entry<Long, Stream>> it = streams.entrySet().iterator(); it.hasNext(); ) {
                    Map.Entry<Long, Stream> e = it.next();
                    if (now - e.getValue().lastRxMs > 10_000L) {
                        e.getValue().release();
                        it.remove();
                    }
                }
            }
            if (b == null || b.length < 9) continue;
            int type = b[0];
            long sender = getInt(b, 1), seq = getInt(b, 5);
            long key = sender * 8 + type;
            Stream s = streams.get(key);
            if (s == null) {
                s = new Stream();
                try {
                    s.dec = newDecoder();
                } catch (Exception e) {
                    continue;
                }
                streams.put(key, s);
            }
            s.lastRxMs = now;
            // pacote atrasado (já passou): descarta. Muito para trás (mais de 10 quadros) é quem reiniciou o envio
            // (o PC recomeça o seq em 1 ao reabrir o microfone ou a transmissão): aceita, igual ao PC faz.
            if (s.lastSeq >= 0) {
                long d = (seq - s.lastSeq) & 0xFFFFFFFFL;
                if (d == 0) continue;
                if (d > 0x7FFFFFFFL && ((s.lastSeq - seq) & 0xFFFFFFFFL) <= 10) continue;
            }
            s.lastSeq = seq;
            try {
                int ii = s.dec.dequeueInputBuffer(4000);
                if (ii >= 0) {
                    ByteBuffer in = s.dec.getInputBuffer(ii);
                    in.clear();
                    in.put(b, 9, b.length - 9);
                    s.pts += 20000;
                    s.dec.queueInputBuffer(ii, 0, b.length - 9, s.pts, 0);
                }
                drain(s, info);
            } catch (Exception e) {
                s.release();
                streams.remove(key);
            }
        }
    }

    private void drain(Stream s, MediaCodec.BufferInfo info) {
        while (true) {
            int oi = s.dec.dequeueOutputBuffer(info, 2000);
            if (oi < 0) return;
            if (info.size > 0) {
                ByteBuffer ob = s.dec.getOutputBuffer(oi);
                ob.position(info.offset);
                ob.limit(info.offset + info.size);
                short[] pcm = new short[info.size / 2];
                ob.order(ByteOrder.LITTLE_ENDIAN).asShortBuffer().get(pcm);
                synchronized (s) {
                    s.pcm.add(pcm);
                    // atraso demais acumulado (rede engasgou e voltou de uma vez): joga fora o mais velho
                    int total = 0;
                    for (short[] x : s.pcm) total += x.length;
                    while (total > FRAME * 7 && s.pcm.size() > 1) total -= s.pcm.poll().length;
                }
            }
            s.dec.releaseOutputBuffer(oi, false);
        }
    }

    // ------------------------------------------------------------------------------------- saída (mixagem)
    private void playLoop() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
        int min = AudioTrack.getMinBufferSize(RATE, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT);
        AudioTrack t;
        try {
            t = new AudioTrack(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH).build(),
                    new AudioFormat.Builder().setSampleRate(RATE).setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                            .setChannelMask(AudioFormat.CHANNEL_OUT_MONO).build(),
                    Math.max(min, FRAME * 2 * 3), AudioTrack.MODE_STREAM, AudioManager.AUDIO_SESSION_ID_GENERATE);
            t.play();
        } catch (Exception e) {
            return;
        }
        track = t;
        int[] mix = new int[FRAME];
        short[] out = new short[FRAME];
        while (running) {
            java.util.Arrays.fill(mix, 0);
            for (Stream s : streams.values()) {
                synchronized (s) {
                    int q = 0;
                    for (short[] x : s.pcm) q += x.length;
                    if (!s.primed) {
                        if (q < FRAME * 3) continue; // junta 60 ms antes de começar a tocar
                        s.primed = true;
                    }
                    int need = FRAME, pos = 0;
                    while (need > 0) {
                        if (s.partial == null || s.partialPos >= s.partial.length) {
                            s.partial = s.pcm.poll();
                            s.partialPos = 0;
                            if (s.partial == null) {
                                s.primed = false; // acabou: espera encher de novo
                                break;
                            }
                        }
                        int n = Math.min(need, s.partial.length - s.partialPos);
                        for (int i = 0; i < n; i++) mix[pos + i] += s.partial[s.partialPos + i];
                        s.partialPos += n;
                        pos += n;
                        need -= n;
                    }
                }
            }
            float vol = hub.prefs.getInt("out_volume", 100) / 100f;
            for (int i = 0; i < FRAME; i++) {
                int v = (int) (mix[i] * vol);
                out[i] = (short) (v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
            }
            if (t.write(out, 0, FRAME) < 0) break; // bloqueia: é o relógio do laço
        }
        try {
            t.stop();
        } catch (Exception ignored) {}
        t.release();
        track = null;
    }

    // ------------------------------------------------------------------------------------- microfone
    private void captureLoop() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
        AudioRecord rec = null;
        MediaCodec enc = null;
        AcousticEchoCanceler aec = null;
        NoiseSuppressor ns = null;
        AutomaticGainControl agc = null;
        try {
            int min = AudioRecord.getMinBufferSize(RATE, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
            rec = new AudioRecord(MediaRecorder.AudioSource.VOICE_COMMUNICATION, RATE, AudioFormat.CHANNEL_IN_MONO,
                    AudioFormat.ENCODING_PCM_16BIT, Math.max(min, FRAME * 2 * 4));
            if (rec.getState() != AudioRecord.STATE_INITIALIZED) throw new IllegalStateException("microfone ocupado");
            int sid = rec.getAudioSessionId();
            if (AcousticEchoCanceler.isAvailable()) { aec = AcousticEchoCanceler.create(sid); if (aec != null) aec.setEnabled(true); }
            if (NoiseSuppressor.isAvailable()) { ns = NoiseSuppressor.create(sid); if (ns != null) ns.setEnabled(true); }
            if (AutomaticGainControl.isAvailable()) { agc = AutomaticGainControl.create(sid); if (agc != null) agc.setEnabled(true); }

            MediaFormat f = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_OPUS, RATE, 1);
            f.setInteger(MediaFormat.KEY_BIT_RATE, hub.prefs.getInt("voice_kbps", 64) * 1000);
            f.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, FRAME * 2);
            if (Build.VERSION.SDK_INT >= 28) f.setInteger(MediaFormat.KEY_COMPLEXITY, 5);
            enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_OPUS);
            enc.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            enc.start();
            rec.startRecording();
        } catch (Exception e) {
            micError = "Não consegui usar o microfone: " + e.getMessage();
            hub.post("call", null);
            if (rec != null) rec.release();
            if (enc != null) enc.release();
            return;
        }
        short[] pcm = new short[FRAME];
        byte[] raw = new byte[FRAME * 2];
        byte[] pkt = new byte[1500];
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        long pts = 0, lastLoud = 0;
        boolean sentSpeaking = false;
        long lastStateMs = 0;
        while (running) {
            int got = 0;
            while (got < FRAME && running) {
                int n = rec.read(pcm, got, FRAME - got);
                if (n < 0) {
                    // erro do microfone: não gira a CPU a 100% tentando de novo
                    try { Thread.sleep(20); } catch (InterruptedException ignored) {}
                }
                if (n <= 0) break;
                got += n;
            }
            if (got < FRAME) continue;
            // nível (dBFS) para o detector de voz
            long sum = 0;
            for (short s : pcm) sum += s * s;
            double rms = Math.sqrt(sum / (double) FRAME);
            double db = rms < 1 ? -96 : 20 * Math.log10(rms / 32768.0);
            selfLevel = (float) Math.max(0, Math.min(1, (db + 70) / 60));
            long now = System.currentTimeMillis();
            boolean open = hub.prefs.getBoolean("always_on", false) || db > hub.prefs.getInt("vad_db", -50);
            if (open) lastLoud = now;
            boolean talking = !hub.muted && !hub.deafened && (now - lastLoud < 400);
            if (talking != selfSpeaking) {
                selfSpeaking = talking;
                hub.post("speaking", null);
            }
            if (talking) selfSpokeMs = now;
            GabcordClient c = hub.client;
            if (c != null && talking != sentSpeaking && now - lastStateMs > 250) {
                sentSpeaking = talking;
                lastStateMs = now;
                c.voiceState(hub.muted, hub.deafened, talking);
            }
            if (!talking) {
                // em silêncio não manda nada (economiza dados), mas esvazia o que sobrou no codificador
                drainEncoder(enc, info, pkt, c, false);
                continue;
            }
            for (int i = 0; i < FRAME; i++) {
                raw[2 * i] = (byte) pcm[i];
                raw[2 * i + 1] = (byte) (pcm[i] >> 8);
            }
            try {
                int ii = enc.dequeueInputBuffer(10000);
                if (ii >= 0) {
                    ByteBuffer in = enc.getInputBuffer(ii);
                    in.clear();
                    in.put(raw);
                    pts += 20000;
                    enc.queueInputBuffer(ii, 0, raw.length, pts, 0);
                }
                drainEncoder(enc, info, pkt, c, true);
            } catch (Exception e) {
                micError = "O codificador de voz falhou.";
                break;
            }
        }
        try { rec.stop(); } catch (Exception ignored) {}
        rec.release();
        try { enc.stop(); } catch (Exception ignored) {}
        enc.release();
        if (aec != null) aec.release();
        if (ns != null) ns.release();
        if (agc != null) agc.release();
        GabcordClient c = hub.client;
        if (c != null && sentSpeaking) c.voiceState(hub.muted, hub.deafened, false);
    }

    private void drainEncoder(MediaCodec enc, MediaCodec.BufferInfo info, byte[] pkt, GabcordClient c, boolean send) {
        while (true) {
            int oi;
            try {
                oi = enc.dequeueOutputBuffer(info, 0);
            } catch (Exception e) {
                return;
            }
            if (oi < 0) return;
            boolean config = (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
            if (!config && info.size > 0 && info.size <= 1275) {
                ByteBuffer ob = enc.getOutputBuffer(oi);
                ob.position(info.offset);
                ob.get(pkt, 0, info.size);
                boolean header = info.size >= 8 && pkt[0] == 'O' && pkt[1] == 'p' && pkt[2] == 'u' && pkt[3] == 's'
                        || info.size >= 8 && pkt[0] == 'A' && pkt[1] == 'O' && pkt[2] == 'P' && pkt[3] == 'U';
                if (!header && send && c != null) c.sendVoice(pkt, 0, info.size, true);
            }
            enc.releaseOutputBuffer(oi, false);
        }
    }

    public boolean selfSpeaking() { return selfSpeaking; }

    public boolean isSpeaking(long peerId) {
        Long t = lastSpoke.get(peerId);
        return t != null && System.currentTimeMillis() - t < 350;
    }

    /** Debug: quantas pessoas tocando agora. */
    public int activeStreams() {
        int n = 0;
        for (Stream s : streams.values()) if (s.queued() > 0) n++;
        return n;
    }
}
