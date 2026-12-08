package com.gabcord.app;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.os.Build;

/** Notificações: call em andamento, convite para call e menções. */
public final class Notifier {
    private Notifier() {}

    public static final String CH_CALL = "call", CH_INVITE = "convite", CH_MSG = "mensagens";
    public static final int ID_CALL = 1, ID_INVITE = 2, ID_MSG = 3;

    static void channels(Context c) {
        if (Build.VERSION.SDK_INT < 26) return;
        NotificationManager nm = c.getSystemService(NotificationManager.class);
        if (nm.getNotificationChannel(CH_CALL) != null) return;
        NotificationChannel a = new NotificationChannel(CH_CALL, "Call em andamento", NotificationManager.IMPORTANCE_LOW);
        a.setShowBadge(false);
        nm.createNotificationChannel(a);
        NotificationChannel b = new NotificationChannel(CH_INVITE, "Chamados para call", NotificationManager.IMPORTANCE_HIGH);
        nm.createNotificationChannel(b);
        NotificationChannel m = new NotificationChannel(CH_MSG, "Menções", NotificationManager.IMPORTANCE_DEFAULT);
        nm.createNotificationChannel(m);
    }

    @SuppressWarnings("deprecation")
    static Notification.Builder builder(Context c, String ch) {
        channels(c);
        Notification.Builder b = Build.VERSION.SDK_INT >= 26 ? new Notification.Builder(c, ch) : new Notification.Builder(c);
        b.setSmallIcon(R.drawable.ic_stat);
        b.setColor(Ui.ACCENT);
        return b;
    }

    static PendingIntent open(Context c, String action, int req) {
        Intent i = new Intent(c, MainActivity.class);
        i.setAction(action);
        i.setFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        return PendingIntent.getActivity(c, req, i, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
    }

    public static void callInvite(Context c, String from, String channel, long guild, long ch) {
        Intent i = new Intent(c, MainActivity.class);
        i.setAction("gabcord.ENTRAR_CALL");
        i.putExtra("guild", guild);
        i.putExtra("channel", ch);
        i.setFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent join = PendingIntent.getActivity(c, 7, i, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        Notification n = builder(c, CH_INVITE)
                .setContentTitle(from + " está chamando para a call")
                .setContentText("Canal " + channel + " · toque para entrar")
                .setContentIntent(join)
                .setAutoCancel(true)
                .setCategory(Notification.CATEGORY_CALL)
                .setPriority(Notification.PRIORITY_HIGH)
                .setDefaults(Notification.DEFAULT_ALL)
                .build();
        NotificationManager nm = (NotificationManager) c.getSystemService(Context.NOTIFICATION_SERVICE);
        try {
            nm.notify(ID_INVITE, n);
        } catch (SecurityException ignored) {}
    }

    public static void cancelInvite(Context c) {
        ((NotificationManager) c.getSystemService(Context.NOTIFICATION_SERVICE)).cancel(ID_INVITE);
    }

    private static final StringBuilder pending = new StringBuilder();
    private static int pendingCount;

    public static void message(Context c, String channel, String author, String text, int attachments) {
        String body = text == null || text.isEmpty() ? (attachments > 0 ? "enviou um arquivo" : "") : text;
        body = body.replaceAll("\\|\\|[^|]*\\|\\|", "[spoiler]");
        synchronized (pending) {
            pendingCount++;
            if (pending.length() > 0) pending.append('\n');
            pending.append(author).append(": ").append(body.length() > 120 ? body.substring(0, 120) + "..." : body);
            if (pending.length() > 1500) pending.delete(0, pending.length() - 1500);
        }
        Notification n = builder(c, CH_MSG)
                .setContentTitle(pendingCount > 1 ? pendingCount + " menções no GABCORD" : author + " em #" + channel)
                .setContentText(body)
                .setStyle(new Notification.BigTextStyle().bigText(pending.toString()))
                .setContentIntent(open(c, "gabcord.ABRIR", 3))
                .setAutoCancel(true)
                .build();
        try {
            ((NotificationManager) c.getSystemService(Context.NOTIFICATION_SERVICE)).notify(ID_MSG, n);
        } catch (SecurityException ignored) {}
    }

    public static void clearMessages(Context c) {
        synchronized (pending) {
            pending.setLength(0);
            pendingCount = 0;
        }
        ((NotificationManager) c.getSystemService(Context.NOTIFICATION_SERVICE)).cancel(ID_MSG);
    }
}
