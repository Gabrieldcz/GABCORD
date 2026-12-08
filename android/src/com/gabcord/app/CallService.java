package com.gabcord.app;

import android.app.Notification;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.IBinder;
import android.os.PowerManager;

/**
 * Mantém a call viva com a tela desligada ou o app no fundo (serviço em primeiro plano com notificação),
 * segurando o Wi-Fi e a CPU acordados só enquanto a call durar.
 */
public final class CallService extends Service {
    private PowerManager.WakeLock cpu;
    private WifiManager.WifiLock wifi;

    public static void start(Context c) {
        Intent i = new Intent(c, CallService.class);
        if (Build.VERSION.SDK_INT >= 26) c.startForegroundService(i); else c.startService(i);
    }

    public static void refresh(Context c) {
        if (Hub.peek() != null && Hub.peek().voice != null) {
            Intent i = new Intent(c, CallService.class);
            i.setAction("refresh");
            c.startService(i);
        }
    }

    /** Para pelo próprio serviço (ele chama startForeground antes de sair): parar direto logo depois de
     *  startForegroundService fecha o app em alguns Androids. */
    public static void stop(Context c) {
        try {
            Intent i = new Intent(c, CallService.class);
            i.setAction("parar");
            c.startService(i);
        } catch (Exception e) {
            c.stopService(new Intent(c, CallService.class));
        }
    }

    @Override
    public IBinder onBind(Intent i) { return null; }

    @SuppressWarnings("deprecation")
    @Override
    public void onCreate() {
        super.onCreate();
        PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
        cpu = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "gabcord:call");
        cpu.setReferenceCounted(false);
        cpu.acquire(6 * 3600 * 1000L);
        WifiManager wm = (WifiManager) getApplicationContext().getSystemService(WIFI_SERVICE);
        if (wm != null) {
            wifi = wm.createWifiLock(Build.VERSION.SDK_INT >= 29 ? 4 /* WIFI_MODE_FULL_LOW_LATENCY */ : WifiManager.WIFI_MODE_FULL_HIGH_PERF, "gabcord:call");
            wifi.setReferenceCounted(false);
            wifi.acquire();
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        Hub h = Hub.get(this);
        if (h.voice == null) {
            // a call já acabou (ou o sistema recriou o serviço): não fica pendurado
            startFg(build(h));
            stopSelf();
            return START_NOT_STICKY;
        }
        startFg(build(h));
        return START_NOT_STICKY;
    }

    private void startFg(Notification n) {
        startForeground(Notifier.ID_CALL, n);
    }

    private Notification build(Hub h) {
        String ch = h.channelName(h.voiceChannel());
        String state = h.deafened ? "Áudio desligado" : (h.muted ? "Microfone mudo" : "Microfone ligado");
        Intent hang = new Intent(this, MainActivity.class);
        hang.setAction("gabcord.SAIR_CALL");
        hang.setFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        Intent mute = new Intent(this, MainActivity.class);
        mute.setAction("gabcord.MUDO");
        mute.setFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        int fl = PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE;
        @SuppressWarnings("deprecation")
        Notification.Builder b = Notifier.builder(this, Notifier.CH_CALL)
                .setContentTitle("Na call: " + (ch.isEmpty() ? "GABCORD" : ch))
                .setContentText(state)
                .setOngoing(true)
                .setShowWhen(true)
                .setUsesChronometer(true)
                .setCategory(Notification.CATEGORY_CALL)
                .setContentIntent(Notifier.open(this, "gabcord.ABRIR_CALL", 4))
                .addAction(new Notification.Action.Builder(null, h.muted ? "Ligar microfone" : "Mudo",
                        PendingIntent.getActivity(this, 5, mute, fl)).build())
                .addAction(new Notification.Action.Builder(null, "Sair da call",
                        PendingIntent.getActivity(this, 6, hang, fl)).build());
        return b.build();
    }

    @Override
    public void onDestroy() {
        if (cpu != null && cpu.isHeld()) cpu.release();
        if (wifi != null && wifi.isHeld()) wifi.release();
        super.onDestroy();
    }
}
