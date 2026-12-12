package com.gabcord.app;

import android.app.Notification;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.Build;
import android.os.IBinder;

/**
 * Segura o app acordado enquanto o login com o Google acontece no navegador. Sem isso o Android congela o
 * app em segundo plano e o navegador fica "carregando" para sempre ao voltar para 127.0.0.1:47891.
 */
public final class LoginService extends Service {
    static final int ID = 7;

    public static void start(Context c) {
        try {
            Intent i = new Intent(c, LoginService.class);
            if (Build.VERSION.SDK_INT >= 26) c.startForegroundService(i); else c.startService(i);
        } catch (Exception ignored) {}
    }

    /** Para pelo próprio serviço (ele chama startForeground antes de sair), igual à CallService. */
    public static void stop(Context c) {
        try {
            Intent i = new Intent(c, LoginService.class);
            i.setAction("parar");
            c.startService(i);
        } catch (Exception e) {
            c.stopService(new Intent(c, LoginService.class));
        }
    }

    @Override
    public IBinder onBind(Intent i) { return null; }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        Notifier.channels(this);
        @SuppressWarnings("deprecation")
        Notification n = Notifier.builder(this, Notifier.CH_CALL)
                .setContentTitle("Entrando com o Google")
                .setContentText("Termine no navegador. Toque aqui para voltar ao GABCORD.")
                .setOngoing(true)
                .setContentIntent(Notifier.open(this, null, 8))
                .build();
        startForeground(ID, n);
        if (intent != null && "parar".equals(intent.getAction())) {
            stopForeground(true);
            stopSelf();
        }
        return START_NOT_STICKY;
    }
}
