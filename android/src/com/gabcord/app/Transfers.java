package com.gabcord.app;

import android.content.ContentResolver;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.net.Uri;
import android.provider.OpenableColumns;

import com.gabcord.core.Base64;
import com.gabcord.core.Bytes;
import com.gabcord.core.GabcordClient;
import com.gabcord.core.Json;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.HashMap;
import java.util.Map;

/** Envio e download de anexos (canal VLF1 separado). */
public final class Transfers {
    private Transfers() {}

    public static final long MAX_UPLOAD = 50L * 1024 * 1024;

    public interface Done {
        void done(File f, String error);
    }

    private static final Map<Long, byte[]> uploads = new HashMap<>();
    private static final Map<Long, Object[]> downloads = new HashMap<>();

    /** Lê o arquivo escolhido e pede ao servidor para receber. */
    public static void upload(final Hub hub, final long guildId, final long channelId, final Uri uri, final String caption) {
        hub.bg.execute(() -> {
            try {
                ContentResolver cr = hub.ctx.getContentResolver();
                String name = "arquivo";
                long size = -1;
                try (Cursor c = cr.query(uri, null, null, null, null)) {
                    if (c != null && c.moveToFirst()) {
                        int ni = c.getColumnIndex(OpenableColumns.DISPLAY_NAME), si = c.getColumnIndex(OpenableColumns.SIZE);
                        if (ni >= 0 && c.getString(ni) != null) name = c.getString(ni);
                        if (si >= 0 && !c.isNull(si)) size = c.getLong(si);
                    }
                }
                if (size > MAX_UPLOAD) {
                    hub.post("toast", "Arquivo grande demais para mandar pelo celular (máximo de 50 MB).");
                    return;
                }
                byte[] data;
                try (InputStream in = cr.openInputStream(uri)) {
                    if (in == null) throw new IOException("não abriu");
                    ByteArrayOutputStream bo = new ByteArrayOutputStream(size > 0 ? (int) size : 65536);
                    byte[] buf = new byte[65536];
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        bo.write(buf, 0, n);
                        if (bo.size() > MAX_UPLOAD) throw new IOException("grande demais");
                    }
                    data = bo.toByteArray();
                }
                String mime = cr.getType(uri);
                if (mime == null) mime = "application/octet-stream";
                boolean isImage = mime.startsWith("image/");
                boolean isGif = mime.equals("image/gif");
                String thumbHash = "", thumbB64 = "";
                if (isImage) {
                    byte[] th = thumbnail(data, 480);
                    if (th != null) {
                        thumbHash = Bytes.mediaHash(th);
                        thumbB64 = Base64.encode(th);
                    } else {
                        isImage = false;
                    }
                }
                GabcordClient c = hub.client;
                if (c == null) throw new IOException("sem conexão");
                long req = c.nextReqId();
                synchronized (uploads) { uploads.put(req, data); }
                boolean sent = c.send(Json.o("type", "file_upload_init", "client_req_id", req, "guild_id", GabcordClient.id(guildId),
                        "channel_id", GabcordClient.id(channelId), "size_bytes", (long) data.length, "filename", name,
                        "mime_type", mime, "caption", caption == null ? "" : caption, "is_image", isImage, "is_gif", isGif,
                        "thumb_hash", thumbHash, "thumb_b64", thumbB64));
                if (!sent) {
                    synchronized (uploads) { uploads.remove(req); }
                    throw new IOException("sem conexão");
                }
                hub.post("upload", new Object[]{name, 0});
            } catch (Exception e) {
                hub.post("toast", "Não consegui mandar o arquivo: " + e.getMessage());
            }
        });
    }

    static byte[] thumbnail(byte[] data, int max) {
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(data, 0, data.length, o);
        if (o.outWidth <= 0) return null;
        int s = 1;
        while (o.outWidth / (s * 2) >= max || o.outHeight / (s * 2) >= max) s *= 2;
        o = new BitmapFactory.Options();
        o.inSampleSize = s;
        Bitmap b = BitmapFactory.decodeByteArray(data, 0, data.length, o);
        if (b == null) return null;
        float k = Math.min(1f, max / (float) Math.max(b.getWidth(), b.getHeight()));
        if (k < 1f) {
            Bitmap r = Bitmap.createScaledBitmap(b, Math.max(1, Math.round(b.getWidth() * k)), Math.max(1, Math.round(b.getHeight() * k)), true);
            if (r != b) b.recycle();
            b = r;
        }
        ByteArrayOutputStream bo = new ByteArrayOutputStream();
        b.compress(Bitmap.CompressFormat.JPEG, 82, bo);
        b.recycle();
        return bo.toByteArray();
    }

    /** Baixa um anexo para o cache do app (reaproveita se já baixou). */
    public static void download(final Hub hub, String fileId, String filename, Done cb) {
        File dir = new File(hub.ctx.getCacheDir(), "arquivos/" + fileId);
        String safe = filename.replaceAll("[\\\\/:*?\"<>|]", "_");
        if (safe.isEmpty()) safe = "arquivo";
        File f = new File(dir, safe);
        if (f.exists() && f.length() > 0) {
            cb.done(f, null);
            return;
        }
        GabcordClient c = hub.client;
        if (c == null) {
            cb.done(null, "Sem conexão.");
            return;
        }
        long req = c.nextReqId();
        synchronized (downloads) { downloads.put(req, new Object[]{f, cb}); }
        if (!c.send(Json.o("type", "file_download_init", "client_req_id", req, "file_id", fileId))) {
            synchronized (downloads) { downloads.remove(req); }
            cb.done(null, "Sem conexão.");
        }
    }

    /** Resposta do servidor (thread de rede). */
    static void onReady(final Hub hub, String type, final Map<String, Object> m) {
        final long req = Json.lng(m, "client_req_id");
        final boolean ok = Json.bool(m, "ok");
        final String token = Json.str(m, "transfer_token");
        if ("file_upload_ready".equals(type)) {
            final byte[] data;
            synchronized (uploads) { data = uploads.remove(req); }
            if (data == null) return;
            if (!ok) {
                hub.post("toast", Json.str(m, "error", "O servidor não aceitou o arquivo."));
                return;
            }
            hub.bg.execute(() -> {
                GabcordClient c = hub.client;
                try {
                    if (c == null) throw new IOException("sem conexão");
                    final long[] lastPost = {0};
                    c.uploadFile(token, data, (done, total) -> {
                        long now = System.currentTimeMillis();
                        if (now - lastPost[0] > 300 || done == total) {
                            lastPost[0] = now;
                            hub.post("upload", new Object[]{"", (int) (done * 100 / Math.max(1, total))});
                        }
                    });
                    hub.post("upload", null);
                } catch (Exception e) {
                    hub.post("upload", null);
                    hub.post("toast", "O envio do arquivo falhou: " + e.getMessage());
                }
            });
        } else {
            final Object[] d;
            synchronized (downloads) { d = downloads.remove(req); }
            if (d == null) return;
            final File f = (File) d[0];
            final Done cb = (Done) d[1];
            if (!ok) {
                hub.main.post(() -> cb.done(null, Json.str(m, "error", "Arquivo indisponível.")));
                return;
            }
            hub.bg.execute(() -> {
                try {
                    GabcordClient c = hub.client;
                    if (c == null) throw new IOException("sem conexão");
                    byte[] data = c.downloadFile(token, 200L * 1024 * 1024, null);
                    String sha = Json.str(m, "sha256");
                    if (!sha.isEmpty()) {
                        String got = Bytes.hex(java.security.MessageDigest.getInstance("SHA-256").digest(data));
                        if (!got.equalsIgnoreCase(sha)) throw new IOException("o arquivo veio corrompido");
                    }
                    f.getParentFile().mkdirs();
                    try (FileOutputStream o = new FileOutputStream(f)) {
                        o.write(data);
                    }
                    hub.main.post(() -> cb.done(f, null));
                } catch (Exception e) {
                    hub.main.post(() -> cb.done(null, "O download falhou: " + e.getMessage()));
                }
            });
        }
    }
}
