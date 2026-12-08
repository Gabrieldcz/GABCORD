package com.gabcord.app;

import android.media.MediaCodec;
import android.media.MediaFormat;
import android.view.Surface;

import com.gabcord.core.Bytes;
import com.gabcord.core.GabcordClient;
import com.gabcord.core.Json;
import com.gabcord.core.Packets;

import java.nio.ByteBuffer;
import java.util.Map;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;

/**
 * Vídeo que chega (câmeras e tela de quem transmite): junta os fragmentos de 1200 bytes, confere a ordem,
 * pede keyframe (PLI) quando perde algo e decodifica com MediaCodec direto numa Surface da tela.
 */
public final class VideoHub {
    private final Hub hub;
    private final Map<Long, Feed> feeds = new ConcurrentHashMap<>();

    public VideoHub(Hub hub) { this.hub = hub; }

    private static long key(long sender, int kind) { return sender * 2 + kind; }

    /** Tamanho do vídeo de alguém (para a tela ajustar a proporção). */
    public int[] size(long sender, int kind) {
        Feed f = feeds.get(key(sender, kind));
        return f == null ? null : new int[]{f.w, f.h};
    }

    public boolean live(long sender, int kind) {
        Feed f = feeds.get(key(sender, kind));
        return f != null && System.currentTimeMillis() - f.lastFrameMs < 1500;
    }

    /** A tela liga/desliga a área onde o vídeo dessa pessoa aparece. */
    public void attach(long sender, int kind, Surface s) {
        Feed f = feeds.get(key(sender, kind));
        if (f == null) {
            f = new Feed(sender, kind);
            feeds.put(key(sender, kind), f);
        }
        f.setSurface(s);
    }

    public void detach(long sender, int kind, Surface s) {
        Feed f = feeds.get(key(sender, kind));
        if (f != null && f.surface == s) f.setSurface(null);
    }

    public void drop(long sender, int kind) {
        Feed f = feeds.remove(key(sender, kind));
        if (f != null) f.close();
    }

    public void clear() {
        for (Feed f : feeds.values()) f.close();
        feeds.clear();
    }

    public void onFragment(byte[] p, int len) {
        int kind = p[3] & 0xff;
        long sender = Bytes.u32(p, 4);
        Feed f = feeds.get(key(sender, kind));
        if (f == null) {
            f = new Feed(sender, kind);
            feeds.put(key(sender, kind), f);
        }
        f.onFragment(p, len);
    }

    // =====================================================================================
    private final class Feed {
        final long sender;
        final int kind;
        volatile Surface surface;
        volatile int w, h;
        volatile long lastFrameMs;

        // montagem
        long curId = -1;
        byte[] buf;
        boolean[] got;
        int gotCount, count, total, codec;
        boolean curKey;
        long curStartMs;
        long lastDone = -1;
        boolean needKey = true;
        long lastPliMs;

        // decodificação
        final ArrayBlockingQueue<Object[]> q = new ArrayBlockingQueue<>(6);
        Thread worker;
        volatile boolean alive = true;
        volatile boolean resetDecoder;

        Feed(long sender, int kind) {
            this.sender = sender;
            this.kind = kind;
        }

        synchronized void setSurface(Surface s) {
            surface = s;
            resetDecoder = true;
            if (s != null) {
                needKey = true;
                pli(true);
                if (worker == null) {
                    worker = new Thread(this::decodeLoop, "gabcord-video");
                    worker.start();
                }
            }
        }

        void close() {
            alive = false;
            q.offer(new Object[0]);
        }

        void pli(boolean force) {
            long now = System.currentTimeMillis();
            if (!force && now - lastPliMs < 450) return;
            lastPliMs = now;
            GabcordClient c = hub.client;
            if (c != null) c.requestKeyframe(sender, kind == Packets.KIND_CAMERA);
        }

        synchronized void onFragment(byte[] p, int len) {
            int flags = p[2] & 0xff;
            long fid = Bytes.u32(p, 12);
            int idx = Bytes.u16(p, 16), cnt = Bytes.u16(p, 18);
            int plen = len - 28;
            boolean last = (flags & Packets.VIDEO_FLAG_LAST) != 0;
            if (cnt == 0 || cnt > 4096 || idx >= cnt) return;
            if (!last && plen != Packets.VIDEO_FRAG) return;
            if (plen > Packets.VIDEO_FRAG) return; // não estoura o buffer (a exceção mataria a thread do UDP)
            if (last && idx != cnt - 1) return;
            if (lastDone >= 0 && ((fid - lastDone) & 0xFFFFFFFFL) > 0x7FFFFFFFL) {
                // velho. Mas keyframe bem para trás é quem religou a câmera/transmissão (frame_id volta a 1):
                // recomeça a montagem, senão o vídeo dessa pessoa nunca mais aparece.
                if ((flags & Packets.VIDEO_FLAG_KEY) == 0 || ((lastDone - fid) & 0xFFFFFFFFL) <= 30) return;
                lastDone = -1;
                curId = -1;
                buf = null;
                needKey = true;
            }
            if (fid == lastDone) return;
            long now = System.currentTimeMillis();
            if (fid != curId) {
                if (curId >= 0 && buf != null) {
                    // o quadro anterior ficou incompleto: perdeu pacote
                    needKey = true;
                    pli(false);
                }
                curId = fid;
                count = cnt;
                buf = new byte[cnt * Packets.VIDEO_FRAG];
                got = new boolean[cnt];
                gotCount = 0;
                total = -1;
                curKey = (flags & Packets.VIDEO_FLAG_KEY) != 0;
                codec = p[1] & 0xff;
                curStartMs = now;
                w = Bytes.u16(p, 20);
                h = Bytes.u16(p, 22);
            }
            if (cnt != count || got[idx]) return;
            System.arraycopy(p, 28, buf, idx * Packets.VIDEO_FRAG, plen);
            got[idx] = true;
            gotCount++;
            if (last) total = idx * Packets.VIDEO_FRAG + plen;
            if (gotCount < count || total < 0) return;
            // quadro completo
            byte[] frame = buf;
            int size = total;
            boolean key = curKey;
            long id = curId;
            buf = null;
            boolean gap = lastDone >= 0 && id != ((lastDone + 1) & 0xFFFFFFFFL);
            lastDone = id;
            curId = -1;
            lastFrameMs = now;
            if (gap && !key) needKey = true;
            if (needKey && !key) {
                pli(false);
                return;
            }
            if (key) needKey = false;
            if (surface == null) return;
            if (!q.offer(new Object[]{frame, size, key, codec, w, h})) {
                q.clear();
                needKey = true;
                pli(true);
            }
        }

        void decodeLoop() {
            MediaCodec dec = null;
            int decCodec = 0, decW = 0, decH = 0;
            Surface decSurface = null;
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            long pts = 0;
            boolean triedFallback = false;
            while (alive) {
                Object[] fr;
                try {
                    fr = q.poll(30, TimeUnit.MILLISECONDS);
                } catch (InterruptedException e) {
                    break;
                }
                Surface s = surface;
                if (resetDecoder || s == null || s != decSurface) {
                    resetDecoder = false;
                    if (dec != null) {
                        releaseQuiet(dec);
                        dec = null;
                    }
                }
                if (fr != null && fr.length == 6 && s != null) {
                    byte[] data = (byte[]) fr[0];
                    int size = (Integer) fr[1];
                    boolean key = (Boolean) fr[2];
                    int codec = (Integer) fr[3], fw = (Integer) fr[4], fh = (Integer) fr[5];
                    if (dec != null && (codec != decCodec || (key && (fw != decW || fh != decH)))) {
                        releaseQuiet(dec);
                        dec = null;
                    }
                    if (dec == null) {
                        if (!key) {
                            pli(false);
                            continue;
                        }
                        String mime = codec == Packets.CODEC_HEVC ? MediaFormat.MIMETYPE_VIDEO_HEVC : MediaFormat.MIMETYPE_VIDEO_AVC;
                        try {
                            MediaFormat f = MediaFormat.createVideoFormat(mime, Math.max(16, fw), Math.max(16, fh));
                            f.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, Math.max(size + 1024, 1 << 20));
                            if (android.os.Build.VERSION.SDK_INT >= 30) f.setInteger("low-latency", 1);
                            dec = MediaCodec.createDecoderByType(mime);
                            dec.configure(f, s, null, 0);
                            dec.start();
                            decCodec = codec;
                            decW = fw;
                            decH = fh;
                            decSurface = s;
                            hub.post("video_size", sender);
                        } catch (Exception e) {
                            if (dec != null) releaseQuiet(dec);
                            dec = null;
                            // celular sem HEVC: pede H.264 para quem transmite
                            if (codec == Packets.CODEC_HEVC && !triedFallback && kind == Packets.KIND_SCREEN) {
                                triedFallback = true;
                                GabcordClient c = hub.client;
                                if (c != null) c.send(Json.o("type", "stream_codec_fallback", "streamer_id", GabcordClient.id(sender),
                                        "codec", Packets.CODEC_H264));
                            }
                            continue;
                        }
                    }
                    try {
                        int ii = dec.dequeueInputBuffer(20000);
                        if (ii >= 0) {
                            ByteBuffer in = dec.getInputBuffer(ii);
                            in.clear();
                            if (in.capacity() < size) {
                                dec.queueInputBuffer(ii, 0, 0, pts, 0);
                                needKey = true;
                                pli(true);
                            } else {
                                in.put(data, 0, size);
                                pts += 16666;
                                dec.queueInputBuffer(ii, 0, size, pts, key ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0);
                            }
                        } else {
                            needKey = true;
                            pli(false);
                        }
                    } catch (Exception e) {
                        releaseQuiet(dec);
                        dec = null;
                        needKey = true;
                        pli(true);
                        continue;
                    }
                }
                if (dec != null) {
                    try {
                        int oi;
                        while ((oi = dec.dequeueOutputBuffer(info, 0)) != MediaCodec.INFO_TRY_AGAIN_LATER) {
                            if (oi >= 0) dec.releaseOutputBuffer(oi, true);
                            else if (oi == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                                MediaFormat of = dec.getOutputFormat();
                                try {
                                    int ow = of.getInteger(MediaFormat.KEY_WIDTH), oh = of.getInteger(MediaFormat.KEY_HEIGHT);
                                    if (of.containsKey("crop-right")) ow = of.getInteger("crop-right") - of.getInteger("crop-left") + 1;
                                    if (of.containsKey("crop-bottom")) oh = of.getInteger("crop-bottom") - of.getInteger("crop-top") + 1;
                                    if (ow > 0 && oh > 0) {
                                        w = ow;
                                        h = oh;
                                        hub.post("video_size", sender);
                                    }
                                } catch (Exception ignored) {}
                            }
                        }
                    } catch (Exception e) {
                        releaseQuiet(dec);
                        dec = null;
                    }
                }
                // parou de chegar vídeo com a tela aberta: insiste no keyframe
                if (s != null && System.currentTimeMillis() - lastFrameMs > 1200) {
                    synchronized (this) { pli(false); }
                }
            }
            if (dec != null) releaseQuiet(dec);
            synchronized (this) { worker = null; }
        }
    }

    private static void releaseQuiet(MediaCodec c) {
        try {
            c.stop();
        } catch (Exception ignored) {}
        try {
            c.release();
        } catch (Exception ignored) {}
    }
}
