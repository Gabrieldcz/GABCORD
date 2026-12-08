package com.gabcord.core;

import java.nio.charset.StandardCharsets;

/** Ajudantes de bytes: little-endian, hex e o hash FNV-1a 64 (igual ao do PC e do servidor). */
public final class Bytes {
    private Bytes() {}

    public static void putU16(byte[] b, int o, int v) {
        b[o] = (byte) v;
        b[o + 1] = (byte) (v >>> 8);
    }

    public static void putU32(byte[] b, int o, long v) {
        b[o] = (byte) v;
        b[o + 1] = (byte) (v >>> 8);
        b[o + 2] = (byte) (v >>> 16);
        b[o + 3] = (byte) (v >>> 24);
    }

    public static void putU64(byte[] b, int o, long v) {
        for (int i = 0; i < 8; i++) b[o + i] = (byte) (v >>> (8 * i));
    }

    public static int u16(byte[] b, int o) {
        return (b[o] & 0xff) | ((b[o + 1] & 0xff) << 8);
    }

    public static long u32(byte[] b, int o) {
        return ((long) (b[o] & 0xff)) | ((long) (b[o + 1] & 0xff) << 8) | ((long) (b[o + 2] & 0xff) << 16)
                | ((long) (b[o + 3] & 0xff) << 24);
    }

    public static long u64(byte[] b, int o) {
        long v = 0;
        for (int i = 7; i >= 0; i--) v = (v << 8) | (b[o + i] & 0xff);
        return v;
    }

    private static final char[] HEX = "0123456789abcdef".toCharArray();

    public static String hex(byte[] b) {
        char[] c = new char[b.length * 2];
        for (int i = 0; i < b.length; i++) {
            c[2 * i] = HEX[(b[i] >> 4) & 0xf];
            c[2 * i + 1] = HEX[b[i] & 0xf];
        }
        return new String(c);
    }

    public static byte[] unhex(String s) {
        int n = s.length() / 2;
        byte[] b = new byte[n];
        for (int i = 0; i < n; i++) b[i] = (byte) Integer.parseInt(s.substring(2 * i, 2 * i + 2), 16);
        return b;
    }

    /** FNV-1a de 64 bits em 16 dígitos hex minúsculos (hash de avatar/banner/miniatura). */
    public static String mediaHash(byte[] data) {
        long h = 0xcbf29ce484222325L;
        for (byte x : data) {
            h ^= (x & 0xff);
            h *= 0x100000001b3L;
        }
        return String.format("%016x", h);
    }

    /** account_id = FNV-1a 64 do uuid do Supabase em minúsculas. */
    public static long accountIdFromUuid(String uuid) {
        long h = 0xcbf29ce484222325L;
        for (byte x : uuid.toLowerCase().getBytes(StandardCharsets.UTF_8)) {
            h ^= (x & 0xff);
            h *= 0x100000001b3L;
        }
        return h;
    }

    public static String utf8(byte[] b, int o, int n) { return new String(b, o, n, StandardCharsets.UTF_8); }

    public static byte[] utf8(String s) { return s.getBytes(StandardCharsets.UTF_8); }
}
