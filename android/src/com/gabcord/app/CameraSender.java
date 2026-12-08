package com.gabcord.app;

import android.content.Context;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLExt;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import com.gabcord.core.GabcordClient;
import com.gabcord.core.Packets;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.Arrays;

/**
 * Câmera do celular na call: Camera2 -> textura OpenGL (já em pé) -> codificador H.264 (480x640, 24 fps) -> UDP.
 * Também desenha a prévia espelhada na tela. Só manda pela rede quando alguém está vendo (camera_viewers > 0).
 */
public final class CameraSender {
    public static final int W = 480, H = 640, FPS = 24;

    private final Hub hub;
    private final boolean front;
    private HandlerThread thread;
    private Handler handler;
    private CameraDevice device;
    private CameraCaptureSession session;
    private MediaCodec enc;
    private Surface encSurface;
    private Thread drainThread;
    private volatile boolean running;

    // GL
    private EGLDisplay dpy = EGL14.EGL_NO_DISPLAY;
    private EGLContext ctx = EGL14.EGL_NO_CONTEXT;
    private EGLConfig cfg;
    private EGLSurface eglEnc = EGL14.EGL_NO_SURFACE, eglPrev = EGL14.EGL_NO_SURFACE;
    private volatile Surface previewSurface;
    private Surface eglPrevFor;
    private int prevW, prevH;
    private SurfaceTexture camTex;
    private Surface camSurface;
    private int texId, prog, aPos, aTex, uSt, uScale;
    private final float[] st = new float[16];
    private FloatBuffer quad;
    private long nextFrameNs;

    public CameraSender(Hub hub, boolean front) {
        this.hub = hub;
        this.front = front;
    }

    public boolean isFront() { return front; }

    public boolean start() {
        running = true;
        thread = new HandlerThread("gabcord-camera");
        thread.start();
        handler = new Handler(thread.getLooper());
        final boolean[] ok = {false, false}; // [resultado, terminou]
        final Object lock = new Object();
        handler.post(() -> {
            boolean r;
            try {
                r = setup();
            } catch (Exception e) {
                android.util.Log.e("GABCORD", "camera", e);
                r = false;
            }
            synchronized (lock) {
                ok[0] = r;
                ok[1] = true;
                lock.notifyAll();
            }
        });
        // espera com condição: se o setup acabar antes do wait, o notify não se perde (e a tela não trava 4 s à toa)
        synchronized (lock) {
            long end = System.currentTimeMillis() + 4000;
            long left;
            while (!ok[1] && (left = end - System.currentTimeMillis()) > 0) {
                try {
                    lock.wait(left);
                } catch (InterruptedException e) {
                    break;
                }
            }
        }
        if (!ok[0]) stop();
        return ok[0];
    }

    private boolean setup() throws Exception {
        // 1. codificador
        MediaFormat f = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, W, H);
        f.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        f.setInteger(MediaFormat.KEY_BIT_RATE, hub.prefs.getInt("cam_kbps", 700) * 1000);
        f.setInteger(MediaFormat.KEY_FRAME_RATE, FPS);
        f.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2);
        f.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR);
        if (android.os.Build.VERSION.SDK_INT >= 29) f.setInteger("prepend-sps-pps-to-idr-frames", 1);
        if (android.os.Build.VERSION.SDK_INT >= 30) f.setInteger("low-latency", 1);
        enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
        try {
            enc.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        } catch (Exception e) {
            f.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR);
            enc.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        }
        encSurface = enc.createInputSurface();
        enc.start();
        drainThread = new Thread(this::drainLoop, "gabcord-camera-envio");
        drainThread.start();

        // 2. OpenGL
        dpy = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        int[] ver = new int[2];
        EGL14.eglInitialize(dpy, ver, 0, ver, 1);
        int[] attr = {EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8, EGL14.EGL_ALPHA_SIZE, 8,
                EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, 0x3142 /* EGL_RECORDABLE_ANDROID */, 1, EGL14.EGL_NONE};
        EGLConfig[] cs = new EGLConfig[1];
        int[] n = new int[1];
        EGL14.eglChooseConfig(dpy, attr, 0, cs, 0, 1, n, 0);
        if (n[0] < 1) return false;
        cfg = cs[0];
        ctx = EGL14.eglCreateContext(dpy, cfg, EGL14.EGL_NO_CONTEXT, new int[]{EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
        eglEnc = EGL14.eglCreateWindowSurface(dpy, cfg, encSurface, new int[]{EGL14.EGL_NONE}, 0);
        EGL14.eglMakeCurrent(dpy, eglEnc, eglEnc, ctx);
        buildProgram();
        int[] t = new int[1];
        GLES20.glGenTextures(1, t, 0);
        texId = t[0];
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, texId);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);
        camTex = new SurfaceTexture(texId);

        // 3. câmera
        CameraManager cm = (CameraManager) hub.ctx.getSystemService(Context.CAMERA_SERVICE);
        String id = null;
        for (String c : cm.getCameraIdList()) {
            Integer face = cm.getCameraCharacteristics(c).get(CameraCharacteristics.LENS_FACING);
            if (face != null && face == (front ? CameraCharacteristics.LENS_FACING_FRONT : CameraCharacteristics.LENS_FACING_BACK)) {
                id = c;
                break;
            }
        }
        if (id == null && cm.getCameraIdList().length > 0) id = cm.getCameraIdList()[0];
        if (id == null) return false;
        CameraCharacteristics ch = cm.getCameraCharacteristics(id);
        StreamConfigurationMap map = ch.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size best = new Size(640, 480);
        if (map != null) {
            Size[] sizes = map.getOutputSizes(SurfaceTexture.class);
            int bestScore = Integer.MAX_VALUE;
            for (Size s : sizes) {
                // procura algo perto de 640x480 em 4:3 (a saída é 480x640 em pé)
                int score = Math.abs(s.getWidth() - 640) + Math.abs(s.getHeight() - 480) + (s.getWidth() * 3 == s.getHeight() * 4 ? 0 : 400);
                if (score < bestScore) {
                    bestScore = score;
                    best = s;
                }
            }
        }
        camTex.setDefaultBufferSize(best.getWidth(), best.getHeight());
        camSurface = new Surface(camTex);
        camTex.setOnFrameAvailableListener(st -> drawFrame(), handler);
        Range<Integer> fpsRange = null;
        Range<Integer>[] ranges = ch.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        if (ranges != null) {
            for (Range<Integer> r : ranges) {
                if (r.getUpper() >= FPS && r.getLower() <= FPS && (fpsRange == null || r.getUpper() < fpsRange.getUpper()
                        || (r.getUpper().equals(fpsRange.getUpper()) && r.getLower() > fpsRange.getLower()))) fpsRange = r;
            }
        }
        final Range<Integer> fr = fpsRange;
        final Object lock = new Object();
        final boolean[] opened = {false, false};
        cm.openCamera(id, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice d) {
                if (!running) {
                    // desligaram (ou trocaram de câmera) antes de ela terminar de abrir: fecha, senão fica presa
                    d.close();
                    return;
                }
                device = d;
                try {
                    d.createCaptureSession(Arrays.asList(camSurface), new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession s) {
                            if (!running) {
                                s.close();
                                return;
                            }
                            session = s;
                            try {
                                CaptureRequest.Builder b = d.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                                b.addTarget(camSurface);
                                if (fr != null) b.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fr);
                                b.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO);
                                s.setRepeatingRequest(b.build(), null, handler);
                            } catch (Exception e) {
                                android.util.Log.e("GABCORD", "camera req", e);
                            }
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession s) {
                            hub.post("toast", "A câmera recusou a configuração.");
                        }
                    }, handler);
                } catch (Exception e) {
                    android.util.Log.e("GABCORD", "camera sessão", e);
                }
            }

            @Override
            public void onDisconnected(CameraDevice d) {
                d.close();
                device = null;
            }

            @Override
            public void onError(CameraDevice d, int error) {
                d.close();
                device = null;
                hub.post("toast", "A câmera está em uso por outro app.");
            }
        }, handler);
        return true;
    }

    private static final String VS = "attribute vec4 aPos; attribute vec4 aTex; uniform mat4 uSt; uniform vec2 uScale; varying vec2 v;"
            + "void main(){ gl_Position = vec4(aPos.x*uScale.x, aPos.y*uScale.y, 0.0, 1.0); v = (uSt*aTex).xy; }";
    private static final String FS = "#extension GL_OES_EGL_image_external : require\nprecision mediump float; varying vec2 v;"
            + "uniform samplerExternalOES s; void main(){ gl_FragColor = texture2D(s, v); }";

    private void buildProgram() {
        int vs = shader(GLES20.GL_VERTEX_SHADER, VS), fs = shader(GLES20.GL_FRAGMENT_SHADER, FS);
        prog = GLES20.glCreateProgram();
        GLES20.glAttachShader(prog, vs);
        GLES20.glAttachShader(prog, fs);
        GLES20.glLinkProgram(prog);
        aPos = GLES20.glGetAttribLocation(prog, "aPos");
        aTex = GLES20.glGetAttribLocation(prog, "aTex");
        uSt = GLES20.glGetUniformLocation(prog, "uSt");
        uScale = GLES20.glGetUniformLocation(prog, "uScale");
        float[] q = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
        quad = ByteBuffer.allocateDirect(q.length * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
        quad.put(q).position(0);
    }

    private static int shader(int type, String src) {
        int s = GLES20.glCreateShader(type);
        GLES20.glShaderSource(s, src);
        GLES20.glCompileShader(s);
        return s;
    }

    private void draw(int w, int h, float sx, float sy) {
        GLES20.glViewport(0, 0, w, h);
        GLES20.glClearColor(0, 0, 0, 1);
        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
        GLES20.glUseProgram(prog);
        GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, texId);
        GLES20.glUniformMatrix4fv(uSt, 1, false, st, 0);
        GLES20.glUniform2f(uScale, sx, sy);
        quad.position(0);
        GLES20.glVertexAttribPointer(aPos, 2, GLES20.GL_FLOAT, false, 16, quad);
        GLES20.glEnableVertexAttribArray(aPos);
        quad.position(2);
        GLES20.glVertexAttribPointer(aTex, 2, GLES20.GL_FLOAT, false, 16, quad);
        GLES20.glEnableVertexAttribArray(aTex);
        GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
    }

    /** Chamado a cada quadro da câmera (thread da câmera). */
    private void drawFrame() {
        if (!running || camTex == null) return;
        try {
            EGL14.eglMakeCurrent(dpy, eglEnc, eglEnc, ctx);
            camTex.updateTexImage();
            camTex.getTransformMatrix(st);
            long ts = camTex.getTimestamp();
            // segura em ~24 fps. Com a câmera a 30 fps, comparar só com o quadro anterior (33 ms < 36 ms)
            // descartava um sim, um não e caía para 15 fps; com a "agenda" descarta só 1 em cada 5.
            final long period = 1_000_000_000L / FPS;
            if (ts < nextFrameNs) return;
            nextFrameNs = Math.max(nextFrameNs + period, ts - period / 2);
            // a textura já vem em pé e espelhada (frontal): para quem recebe, desfaz o espelho
            draw(W, H, front ? -1f : 1f, 1f);
            EGLExt.eglPresentationTimeANDROID(dpy, eglEnc, ts);
            EGL14.eglSwapBuffers(dpy, eglEnc);
            // prévia na própria tela
            Surface ps = previewSurface;
            if (ps != eglPrevFor) {
                if (eglPrev != EGL14.EGL_NO_SURFACE) {
                    EGL14.eglDestroySurface(dpy, eglPrev);
                    eglPrev = EGL14.EGL_NO_SURFACE;
                }
                eglPrevFor = ps;
                if (ps != null && ps.isValid()) eglPrev = EGL14.eglCreateWindowSurface(dpy, cfg, ps, new int[]{EGL14.EGL_NONE}, 0);
            }
            if (eglPrev != EGL14.EGL_NO_SURFACE) {
                EGL14.eglMakeCurrent(dpy, eglPrev, eglPrev, ctx);
                // ocupa a área toda sem distorcer (corta as bordas)
                float va = prevW / (float) Math.max(1, prevH), ca = W / (float) H;
                float sx = 1, sy = 1;
                if (va > ca) sy = va / ca; else sx = ca / va;
                draw(prevW, prevH, sx, sy);
                EGL14.eglSwapBuffers(dpy, eglPrev);
            }
        } catch (Exception e) {
            android.util.Log.e("GABCORD", "camera quadro", e);
        }
    }

    /** A tela passa a Surface onde mostrar a própria câmera (ou null). */
    public void setPreview(Surface s, int w, int h) {
        prevW = w;
        prevH = h;
        previewSurface = s;
    }

    private volatile byte[] config; // SPS/PPS

    private void drainLoop() {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        byte[] frame = new byte[256 * 1024];
        while (running) {
            int oi;
            try {
                oi = enc.dequeueOutputBuffer(info, 50_000);
            } catch (Exception e) {
                break;
            }
            if (oi < 0) continue;
            try {
                ByteBuffer ob = enc.getOutputBuffer(oi);
                if (info.size > 0 && ob != null) {
                    ob.position(info.offset);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                        byte[] c = new byte[info.size];
                        ob.get(c);
                        config = c;
                    } else {
                        boolean key = (info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                        byte[] cfgb = config;
                        int pre = 0;
                        if (key && cfgb != null && !startsWithSps(ob, info.offset, info.size)) pre = cfgb.length;
                        if (pre + info.size > frame.length) frame = new byte[pre + info.size + 65536];
                        if (pre > 0) System.arraycopy(cfgb, 0, frame, 0, pre);
                        ob.get(frame, pre, info.size);
                        GabcordClient c = hub.client;
                        if (c != null && hub.cameraViewers > 0) c.sendVideoFrame(frame, pre + info.size, key, Packets.KIND_CAMERA, W, H);
                    }
                }
                enc.releaseOutputBuffer(oi, false);
            } catch (Exception e) {
                break;
            }
        }
    }

    private static boolean startsWithSps(ByteBuffer b, int off, int size) {
        // procura o primeiro NAL depois do start code: 7 = SPS
        for (int i = off; i < off + Math.min(size, 64) - 4; i++) {
            if (b.get(i) == 0 && b.get(i + 1) == 0 && (b.get(i + 2) == 1 || (b.get(i + 2) == 0 && b.get(i + 3) == 1))) {
                int nal = b.get(i + (b.get(i + 2) == 1 ? 3 : 4)) & 0x1f;
                return nal == 7;
            }
        }
        return false;
    }

    private long lastKeyReq;

    public void requestKeyframe() {
        MediaCodec e = enc;
        if (e == null) return;
        long now = System.currentTimeMillis();
        if (now - lastKeyReq < 300) return;
        lastKeyReq = now;
        try {
            Bundle b = new Bundle();
            b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
            e.setParameters(b);
        } catch (Exception ignored) {}
    }

    public void onPli() { requestKeyframe(); }

    public void stop() {
        running = false;
        Handler h = handler;
        if (h != null) {
            final Object lock = new Object();
            final boolean[] done = {false};
            h.post(() -> {
                try {
                    if (session != null) session.close();
                } catch (Exception ignored) {}
                try {
                    if (device != null) device.close();
                } catch (Exception ignored) {}
                session = null;
                device = null;
                if (dpy != EGL14.EGL_NO_DISPLAY) {
                    EGL14.eglMakeCurrent(dpy, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                    if (eglPrev != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(dpy, eglPrev);
                    if (eglEnc != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(dpy, eglEnc);
                    if (ctx != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(dpy, ctx);
                    EGL14.eglTerminate(dpy);
                }
                dpy = EGL14.EGL_NO_DISPLAY;
                if (camTex != null) camTex.release();
                if (camSurface != null) camSurface.release();
                camTex = null;
                synchronized (lock) {
                    done[0] = true;
                    lock.notifyAll();
                }
            });
            synchronized (lock) {
                long end = System.currentTimeMillis() + 2000;
                long left;
                while (!done[0] && (left = end - System.currentTimeMillis()) > 0) {
                    try {
                        lock.wait(left);
                    } catch (InterruptedException e) {
                        break;
                    }
                }
            }
        }
        if (drainThread != null) {
            try {
                drainThread.join(1000);
            } catch (InterruptedException ignored) {}
        }
        if (enc != null) {
            try { enc.stop(); } catch (Exception ignored) {}
            try { enc.release(); } catch (Exception ignored) {}
            enc = null;
        }
        if (encSurface != null) encSurface.release();
        if (thread != null) thread.quitSafely();
    }
}
