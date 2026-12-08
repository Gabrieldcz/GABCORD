package com.gabcord.core;

import javax.crypto.Cipher;
import javax.crypto.spec.GCMParameterSpec;
import javax.crypto.spec.SecretKeySpec;

/**
 * Envelope UDP cifrado (AES-256-GCM) do GABCORD:
 * [0x20][peer_id u32][contador u64][cifrado][tag 16]; nonce = [dir,'G','C','D',contador]; AAD = 13 bytes do cabeçalho.
 */
public final class UdpCrypto {
    public static final int OVERHEAD = 13 + 16;
    private static final byte MARK = 0x20;
    private static final byte DIR_C2S = 1, DIR_S2C = 2;

    private final SecretKeySpec key;
    private final long peerId;
    private long sendCounter = 0;
    // janela anti-replay (64) do que chega
    private long recvTop = 0;
    private long recvMask = 0;
    private final Cipher enc, dec;

    public UdpCrypto(byte[] key32, long peerId) throws Exception {
        this.key = new SecretKeySpec(key32, "AES");
        this.peerId = peerId;
        enc = Cipher.getInstance("AES/GCM/NoPadding");
        dec = Cipher.getInstance("AES/GCM/NoPadding");
    }

    private static byte[] nonce(byte dir, long ctr) {
        byte[] n = new byte[12];
        n[0] = dir;
        n[1] = 'G';
        n[2] = 'C';
        n[3] = 'D';
        Bytes.putU64(n, 4, ctr);
        return n;
    }

    /** Cifra o pacote interno e devolve o datagrama pronto. */
    public synchronized byte[] seal(byte[] plain, int off, int len) throws Exception {
        long ctr = ++sendCounter;
        byte[] out = new byte[13 + len + 16];
        out[0] = MARK;
        Bytes.putU32(out, 1, peerId);
        Bytes.putU64(out, 5, ctr);
        enc.init(Cipher.ENCRYPT_MODE, key, new GCMParameterSpec(128, nonce(DIR_C2S, ctr)));
        enc.updateAAD(out, 0, 13);
        enc.doFinal(plain, off, len, out, 13);
        return out;
    }

    /** Abre um datagrama do servidor. Devolve null se não for válido (forjado, repetido ou de outra sessão). */
    public synchronized byte[] open(byte[] d, int len) {
        if (len < OVERHEAD + 1 || d[0] != MARK) return null;
        long ctr = Bytes.u64(d, 5);
        if (ctr == 0) return null;
        if (ctr <= recvTop) {
            long back = recvTop - ctr;
            if (back >= 64 || (recvMask & (1L << back)) != 0) return null;
        }
        try {
            dec.init(Cipher.DECRYPT_MODE, key, new GCMParameterSpec(128, nonce(DIR_S2C, ctr)));
            dec.updateAAD(d, 0, 13);
            byte[] plain = dec.doFinal(d, 13, len - 13);
            if (ctr > recvTop) {
                long shift = ctr - recvTop;
                recvMask = shift >= 64 ? 1L : ((recvMask << shift) | 1L);
                recvTop = ctr;
            } else {
                recvMask |= 1L << (recvTop - ctr);
            }
            return plain;
        } catch (Exception e) {
            return null;
        }
    }
}
