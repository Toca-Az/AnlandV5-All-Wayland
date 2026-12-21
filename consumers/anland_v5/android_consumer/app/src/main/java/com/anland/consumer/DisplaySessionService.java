package com.anland.consumer;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Binder;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * ForegroundService holding the long-lived wayland_core instances, audio bridges,
 * camera bindings, and clipboard bridges across Activity lifecycle transitions.
 */
public final class DisplaySessionService extends Service {
    private static final String TAG = "AnlandSessionService";

    public static final String ACTION_HOT_RELOAD = "com.anland.consumer.action.HOT_RELOAD";
    public static final String ACTION_STOP_SESSION = "com.anland.consumer.action.STOP_SESSION";
    public static final String EXTRA_SOCKET_PATH = "socket_path";

    private static final String FG_CHANNEL_ID = "anland_session_channel";
    private static final int FG_NOTIFICATION_ID = 1001;

    static {
        System.loadLibrary("anland_consumer");
    }

    @Override
    protected void attachBaseContext(android.content.Context newBase) {
        super.attachBaseContext(LocaleHelper.wrap(newBase));
    }

    public static final class SessionEntry {
        public final String socketPath;
        public final Native nativeHandle;
        public final Clipboard clipboard;

        SessionEntry(String socketPath, Native nativeHandle, Clipboard clipboard) {
            this.socketPath = socketPath;
            this.nativeHandle = nativeHandle;
            this.clipboard = clipboard;
        }
    }

    public final class LocalBinder extends Binder {
        public DisplaySessionService getService() {
            return DisplaySessionService.this;
        }
    }

    private final IBinder binder = new LocalBinder();
    private final Map<String, SessionEntry> sessions = new LinkedHashMap<>();
    private boolean foregroundStarted = false;

    @Override
    public IBinder onBind(Intent intent) {
        promoteToForeground();
        return binder;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        promoteToForeground();
        if (intent != null) {
            String action = intent.getAction();
            if (ACTION_HOT_RELOAD.equals(action)) {
                hotReloadDesktop(intent.getStringExtra(EXTRA_SOCKET_PATH));
            } else if (ACTION_STOP_SESSION.equals(action)) {
                stopAllSessionsAndSelf();
                return START_NOT_STICKY;
            }
        }
        return START_STICKY;
    }

    @Override
    public void onTaskRemoved(Intent rootIntent) {
        // Intentionally keep the ForegroundService and wayland_core alive when the user
        // swipes MainActivity away from Recents.
        Log.i(TAG, "onTaskRemoved: preserving active Wayland session");
    }

    @Override
    public void onDestroy() {
        List<SessionEntry> snapshot;
        synchronized (sessions) {
            snapshot = new ArrayList<>(sessions.values());
            sessions.clear();
        }
        for (SessionEntry entry : snapshot) {
            entry.nativeHandle.stop();
            entry.nativeHandle.destroy();
        }
        foregroundStarted = false;
        super.onDestroy();
    }

    public SessionEntry acquireSession(String socketPath) {
        if (socketPath == null || socketPath.trim().isEmpty()) {
            socketPath = new java.io.File(getCacheDir(), "wayland-0").getAbsolutePath();
        }
        synchronized (sessions) {
            SessionEntry existing = sessions.get(socketPath);
            if (existing != null) {
                return existing;
            }
            Native n = new Native();
            Clipboard cb = new Clipboard(getApplicationContext(), n);
            SessionEntry created = new SessionEntry(socketPath, n, cb);
            sessions.put(socketPath, created);
            return created;
        }
    }

    public void detachSurface(String socketPath) {
        SessionEntry entry = getSession(socketPath);
        if (entry != null) {
            entry.nativeHandle.detachSurface();
        }
    }

    public void unbindActivity(String socketPath) {
        SessionEntry entry = getSession(socketPath);
        if (entry != null) {
            entry.nativeHandle.setActivityTarget(null);
        }
    }

    public void hotReloadDesktop(String socketPath) {
        List<SessionEntry> targets = new ArrayList<>();
        synchronized (sessions) {
            if (socketPath != null && !socketPath.trim().isEmpty()) {
                SessionEntry entry = sessions.get(socketPath.trim());
                if (entry != null) {
                    targets.add(entry);
                }
            } else {
                targets.addAll(sessions.values());
            }
        }
        for (SessionEntry entry : targets) {
            Log.i(TAG, "hotReloadDesktop: disconnecting client on " + entry.socketPath);
            entry.nativeHandle.disconnectClient();
        }
    }

    public void stopSession(String socketPath) {
        SessionEntry removed;
        synchronized (sessions) {
            removed = sessions.remove(socketPath);
        }
        if (removed != null) {
            removed.nativeHandle.stop();
            removed.nativeHandle.destroy();
        }
        boolean empty;
        synchronized (sessions) {
            empty = sessions.isEmpty();
        }
        if (empty) {
            stopForeground(STOP_FOREGROUND_REMOVE);
            foregroundStarted = false;
            stopSelf();
        }
    }

    public void stopAllSessionsAndSelf() {
        List<SessionEntry> snapshot;
        synchronized (sessions) {
            snapshot = new ArrayList<>(sessions.values());
            sessions.clear();
        }
        for (SessionEntry entry : snapshot) {
            entry.nativeHandle.stop();
            entry.nativeHandle.destroy();
        }
        stopForeground(STOP_FOREGROUND_REMOVE);
        foregroundStarted = false;
        stopSelf();
    }

    private SessionEntry getSession(String socketPath) {
        if (socketPath == null) {
            return null;
        }
        synchronized (sessions) {
            return sessions.get(socketPath);
        }
    }

    private void promoteToForeground() {
        if (foregroundStarted) {
            return;
        }
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (nm != null) {
            NotificationChannel channel = new NotificationChannel(
                    FG_CHANNEL_ID,
                    getString(R.string.session_notification_channel_name),
                    NotificationManager.IMPORTANCE_LOW);
            channel.setDescription(getString(R.string.session_notification_channel_desc));
            channel.setLockscreenVisibility(Notification.VISIBILITY_PUBLIC);
            nm.createNotificationChannel(channel);
        }

        Intent openIntent = new Intent(this, MainActivity.class);
        openIntent.setFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent openPi = PendingIntent.getActivity(
                this, 0, openIntent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        Intent reloadIntent = new Intent(this, DisplaySessionService.class);
        reloadIntent.setAction(ACTION_HOT_RELOAD);
        PendingIntent reloadPi = PendingIntent.getService(
                this, 1, reloadIntent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        Intent stopIntent = new Intent(this, DisplaySessionService.class);
        stopIntent.setAction(ACTION_STOP_SESSION);
        PendingIntent stopPi = PendingIntent.getService(
                this, 2, stopIntent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        Notification notification = new Notification.Builder(this, FG_CHANNEL_ID)
                .setContentTitle(getString(R.string.session_notification_title))
                .setContentText(getString(R.string.session_notification_text))
                .setSmallIcon(R.mipmap.ic_launcher)
                .setContentIntent(openPi)
                .addAction(new Notification.Action.Builder(
                        null, getString(R.string.session_action_hot_reload), reloadPi).build())
                .addAction(new Notification.Action.Builder(
                        null, getString(R.string.session_action_stop), stopPi).build())
                .setOngoing(true)
                .setShowWhen(false)
                .build();

        if (Build.VERSION.SDK_INT >= 34) {
            startForeground(FG_NOTIFICATION_ID, notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
        } else {
            startForeground(FG_NOTIFICATION_ID, notification);
        }
        foregroundStarted = true;
    }
}
