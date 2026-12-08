package com.gabcord.core;

/** Pacotes UDP internos (antes do envelope). Todos little-endian. */
public final class Packets {
    private Packets() {}

    public static final int HELLO = 1, PING = 2, PONG = 3, VOICE = 4, STREAM_AUDIO = 5, VIDEO = 6, PLI = 7;
    public static final int VOICE_FLAG_SPEAKING = 0x01, VOICE_FLAG_STEREO = 0x02;
    public static final int VIDEO_FLAG_KEY = 0x01, VIDEO_FLAG_LAST = 0x02;
    public static final int PLI_FLAG_CAMERA = 0x01;
    public static final int VIDEO_FRAG = 1200;
    public static final int CODEC_H264 = 1, CODEC_HEVC = 2;
    public static final int KIND_SCREEN = 0, KIND_CAMERA = 1;

    /** Hello/Ping/Pong/PLI: 24 bytes. */
    public static byte[] control(int type, int flags, long peerId, long token, long target, long timestampUs) {
        byte[] b = new byte[24];
        b[0] = (byte) type;
        b[1] = (byte) flags;
        Bytes.putU32(b, 4, peerId);
        Bytes.putU32(b, 8, token);
        Bytes.putU32(b, 12, target);
        Bytes.putU64(b, 16, timestampUs);
        return b;
    }

    /** Voz: cabeçalho de 20 bytes + Opus. */
    public static byte[] voice(int type, int flags, long peerId, long token, long seq, long tsMs, byte[] opus, int off, int len) {
        byte[] b = new byte[20 + len];
        b[0] = (byte) type;
        b[1] = (byte) flags;
        Bytes.putU16(b, 2, len);
        Bytes.putU32(b, 4, peerId);
        Bytes.putU32(b, 8, token);
        Bytes.putU32(b, 12, seq);
        Bytes.putU32(b, 16, tsMs);
        System.arraycopy(opus, off, b, 20, len);
        return b;
    }

    /** Fragmento de vídeo: cabeçalho de 28 bytes + até 1200 bytes. */
    public static byte[] videoFrag(int codec, int flags, int kind, long peerId, long token, long frameId, int idx, int count,
                                   int w, int h, long tsMs, byte[] data, int off, int len) {
        byte[] b = new byte[28 + len];
        b[0] = VIDEO;
        b[1] = (byte) codec;
        b[2] = (byte) flags;
        b[3] = (byte) kind;
        Bytes.putU32(b, 4, peerId);
        Bytes.putU32(b, 8, token);
        Bytes.putU32(b, 12, frameId);
        Bytes.putU16(b, 16, idx);
        Bytes.putU16(b, 18, count);
        Bytes.putU16(b, 20, w);
        Bytes.putU16(b, 22, h);
        Bytes.putU32(b, 24, tsMs);
        System.arraycopy(data, off, b, 28, len);
        return b;
    }
}
