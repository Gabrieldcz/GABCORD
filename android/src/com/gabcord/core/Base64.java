package com.gabcord.core;

/** Base64 padrão (com '=') sem depender de java.util.Base64 (API 26) nem de android.util. */
public final class Base64 {
    private Base64() {}

    private static final char[] A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/".toCharArray();
    private static final int[] R = new int[128];

    static {
        java.util.Arrays.fill(R, -1);
        for (int i = 0; i < A.length; i++) R[A[i]] = i;
        R['-'] = 62;
        R['_'] = 63;
    }

    public static String encode(byte[] b) {
        StringBuilder s = new StringBuilder((b.length + 2) / 3 * 4);
        int i = 0;
        for (; i + 2 < b.length; i += 3) {
            int v = ((b[i] & 0xff) << 16) | ((b[i + 1] & 0xff) << 8) | (b[i + 2] & 0xff);
            s.append(A[v >>> 18]).append(A[(v >>> 12) & 63]).append(A[(v >>> 6) & 63]).append(A[v & 63]);
        }
        int rest = b.length - i;
        if (rest == 1) {
            int v = (b[i] & 0xff) << 16;
            s.append(A[v >>> 18]).append(A[(v >>> 12) & 63]).append("==");
        } else if (rest == 2) {
            int v = ((b[i] & 0xff) << 16) | ((b[i + 1] & 0xff) << 8);
            s.append(A[v >>> 18]).append(A[(v >>> 12) & 63]).append(A[(v >>> 6) & 63]).append('=');
        }
        return s.toString();
    }

    public static byte[] decode(String s) {
        int n = 0;
        int[] q = new int[s.length()];
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < 128 && R[c] >= 0) q[n++] = R[c];
        }
        int outLen = n * 3 / 4;
        byte[] out = new byte[outLen];
        int o = 0;
        for (int i = 0; i + 3 < n + 3 && i < n; i += 4) {
            int a = q[i], b = i + 1 < n ? q[i + 1] : 0, c = i + 2 < n ? q[i + 2] : 0, d = i + 3 < n ? q[i + 3] : 0;
            int v = (a << 18) | (b << 12) | (c << 6) | d;
            if (o < outLen) out[o++] = (byte) (v >>> 16);
            if (o < outLen && i + 2 < n) out[o++] = (byte) (v >>> 8);
            if (o < outLen && i + 3 < n) out[o++] = (byte) v;
        }
        return out;
    }
}
