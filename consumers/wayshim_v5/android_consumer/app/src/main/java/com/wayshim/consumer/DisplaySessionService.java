package com.wayshim.consumer;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ServiceInfo;
import android.os.Binder;
import android.os.Build;
import android.os.FileObserver;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

import java.io.File;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * ForegroundService holding the long-lived wayland_core instances, audio bridges,
 * camera bindings, and clipboard bridges across Activity lifecycle transitions.
 */
public final class DisplaySessionService extends Service {
    private static final String TAG = "WayshimSessionService";

    public static final String ACTION_HOT_RELOAD = "com.wayshim.consumer.action.HOT_RELOAD";
    public static final String ACTION_STOP_SESSION = "com.wayshim.consumer.action.STOP_SESSION";
    public static final String EXTRA_SOCKET_PATH = "socket_path";

    private static final String FG_CHANNEL_ID = "wayshim_session_channel";
    private static final int FG_NOTIFICATION_ID = 1001;

    static {
        System.loadLibrary("wayshim_consumer");
    }

    @Override
    protected void attachBaseContext(android.content.Context newBase) {
        super.attachBaseContext(LocaleHelper.wrap(newBase));
    }

    public static final class SessionEntry {
        public final String socketPath;
        public final Native nativeHandle;
        public final Clipboard clipboard;
        public volatile boolean started = false;
        public volatile boolean hasWindow = false;
        public volatile long connectedOrder = 0;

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
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private FileObserver containersObserver;
    private volatile Runnable sessionStateListener;
    private final Set<Runnable> sessionStateListeners = new LinkedHashSet<>();
    private final java.util.concurrent.atomic.AtomicLong nextConnectSeq =
            new java.util.concurrent.atomic.AtomicLong(0);
    private boolean foregroundStarted = false;
    private AppSettingsStore settingsStore;
    private final HostRecoveryPolicy hostRecoveryPolicy = new HostRecoveryPolicy();
    private volatile boolean hostRecoveryPending = false;
    private Runnable pendingHostRecovery;
    private final WayshimHostClient.HostDeathListener hostDeathListener =
            () -> mainHandler.post(this::recoverFromHostDeath);
    private final SharedPreferences.OnSharedPreferenceChangeListener prefListener =
            (sharedPreferences, key) -> {
                if (!AppSettingsStore.KEY_USE_ROOT.equals(key) || settingsStore == null) {
                    return;
                }
                boolean useRoot = settingsStore.isUseRoot();
                if (useRoot) {
                    hostRecoveryPolicy.reset();
                    WayshimHostClient.resetRetryCooldown();
                }
                Native.initHostContext(getApplicationContext(), useRoot);
                Log.i(TAG, "Refreshed host context after use_root=" + useRoot);
            };

    @Override
    public void onCreate() {
        super.onCreate();
        settingsStore = new AppSettingsStore(this);
        settingsStore.registerListener(prefListener);
        WayshimHostClient.setHostDeathListener(hostDeathListener);
        Native.initHostContext(getApplicationContext(), settingsStore.isUseRoot());
        startContainersObserver();
    }

    public boolean isHostRecoveryPending() {
        return hostRecoveryPending;
    }

    private void cancelPendingHostRecovery() {
        if (pendingHostRecovery != null) {
            mainHandler.removeCallbacks(pendingHostRecovery);
            pendingHostRecovery = null;
        }
        hostRecoveryPending = false;
    }

    private void recoverFromHostDeath() {
        List<SessionEntry> snapshot;
        synchronized (sessions) {
            if (sessions.isEmpty()) {
                return;
            }
            snapshot = new ArrayList<>(sessions.values());
            sessions.clear();
        }
        long delayMs = hostRecoveryPolicy.recordHostDeath(SystemClock.elapsedRealtime());
        boolean fallbackLocal = hostRecoveryPolicy.shouldFallbackToLocal();
        int deaths = hostRecoveryPolicy.consecutiveDeaths();
        Log.w(TAG, "Root host died (" + deaths + "x); tearing down " + snapshot.size()
                + " stale session(s), scheduling recovery in " + delayMs
                + "ms (fallbackToLocal=" + fallbackLocal + ")");
        for (SessionEntry entry : snapshot) {
            entry.clipboard.nativeClipListening(false);
            try {
                entry.nativeHandle.destroy();
            } catch (Throwable ignored) {
            }
        }
        cancelPendingHostRecovery();
        hostRecoveryPending = true;
        pendingHostRecovery = () -> {
            pendingHostRecovery = null;
            hostRecoveryPending = false;
            boolean useRoot = !hostRecoveryPolicy.shouldFallbackToLocal()
                    && settingsStore != null && settingsStore.isUseRoot();
            Native.initHostContext(getApplicationContext(), useRoot);
            if (useRoot) {
                WayshimHostClient.resetRetryCooldown();
            }
            Log.i(TAG, "Executing host death recovery (useRoot=" + useRoot + ")");
            syncConfiguredSessions();
        };
        mainHandler.postDelayed(pendingHostRecovery, delayMs);
        notifySessionStateChanged();
    }

    @Override
    public IBinder onBind(Intent intent) {
        promoteToForeground();
        syncConfiguredSessions();
        return binder;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        promoteToForeground();
        if (intent != null) {
            String action = intent.getAction();
            if (ACTION_HOT_RELOAD.equals(action)) {
                hotReloadDesktop(intent.getStringExtra(EXTRA_SOCKET_PATH));
                return START_STICKY;
            } else if (ACTION_STOP_SESSION.equals(action)) {
                stopAllSessionsAndSelf();
                return START_NOT_STICKY;
            }
        }
        syncConfiguredSessions();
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
        cancelPendingHostRecovery();
        if (settingsStore != null) {
            settingsStore.unregisterListener(prefListener);
        }
        WayshimHostClient.clearHostDeathListener(hostDeathListener);
        stopContainersObserver();
        List<SessionEntry> snapshot;
        synchronized (sessions) {
            snapshot = new ArrayList<>(sessions.values());
            sessions.clear();
        }
        for (SessionEntry entry : snapshot) {
            entry.clipboard.nativeClipListening(false);
            entry.nativeHandle.stop();
            entry.nativeHandle.destroy();
        }
        foregroundStarted = false;
        super.onDestroy();
    }

    private void startContainersObserver() {
        ContainerSessionStore.ensureContainersRoot(this);
        File root = ContainerSessionStore.getContainersRoot(this);
        containersObserver = new FileObserver(root, FileObserver.CREATE | FileObserver.MOVED_TO) {
            @Override
            public void onEvent(int event, String path) {
                if (path == null || path.isEmpty()) {
                    return;
                }
                mainHandler.post(() -> {
                    ContainerSessionStore.discoverContainers(DisplaySessionService.this);
                    syncConfiguredSessions();
                });
            }
        };
        containersObserver.startWatching();
    }

    private void stopContainersObserver() {
        if (containersObserver != null) {
            containersObserver.stopWatching();
            containersObserver = null;
        }
    }

    public void syncConfiguredSessions() {
        List<String> enabledPaths = ContainerSessionStore.getEnabledSocketPaths(this);
        Set<String> enabledSet = new LinkedHashSet<>(enabledPaths);
        for (String path : enabledPaths) {
            SessionEntry entry = acquireSession(path);
            if (!entry.started) {
                configureForHeadlessStart(entry);
                entry.nativeHandle.start(null, null, entry.clipboard, null);
                entry.started = true;
                Log.i(TAG, "Started background headless session on " + path);
            }
        }

        String activeMainPath = ContainerSessionStore.resolveSocketPath(
                this, ContainerSessionStore.getActiveContainerId(this));
        List<String> toStop = new ArrayList<>();
        synchronized (sessions) {
            for (Map.Entry<String, SessionEntry> mapEntry : sessions.entrySet()) {
                String existingPath = mapEntry.getKey();
                SessionEntry entry = mapEntry.getValue();
                if (!enabledSet.contains(existingPath)
                        && !existingPath.equals(activeMainPath)
                        && !entry.hasWindow) {
                    // Only stop background-managed container sessions under containers/ that were disabled.
                    if (existingPath.contains("/containers/")) {
                        toStop.add(existingPath);
                    }
                }
            }
        }
        for (String path : toStop) {
            SessionEntry removed;
            synchronized (sessions) {
                removed = sessions.remove(path);
            }
            if (removed != null) {
                removed.nativeHandle.stop();
                removed.nativeHandle.destroy();
                Log.i(TAG, "Stopped disabled container session on " + path);
            }
        }
        notifySessionStateChanged();
    }

    public void setSessionStateListener(Runnable listener) {
        this.sessionStateListener = listener;
    }

    public void addSessionStateListener(Runnable listener) {
        if (listener == null) {
            return;
        }
        synchronized (sessionStateListeners) {
            sessionStateListeners.add(listener);
        }
    }

    public void removeSessionStateListener(Runnable listener) {
        if (listener == null) {
            return;
        }
        synchronized (sessionStateListeners) {
            sessionStateListeners.remove(listener);
        }
    }

    public void promoteSession(String socketPath) {
        SessionEntry entry = getSession(socketPath);
        if (entry != null && entry.started && entry.nativeHandle.getClientPid() > 0) {
            entry.connectedOrder = nextConnectSeq.incrementAndGet();
            notifySessionStateChanged();
        }
    }

    public String getLatestConnectedSocketPath() {
        List<SessionEntry> snapshot;
        synchronized (sessions) {
            snapshot = new ArrayList<>(sessions.values());
        }
        SessionEntry best = null;
        for (SessionEntry e : snapshot) {
            if (e.started && e.nativeHandle.getClientPid() > 0) {
                if (e.connectedOrder == 0) {
                    e.connectedOrder = nextConnectSeq.incrementAndGet();
                }
                if (best == null || e.connectedOrder > best.connectedOrder) {
                    best = e;
                }
            }
        }
        return best != null ? best.socketPath : null;
    }

    public List<String> getConnectedContainerIdsByPriority(android.content.Context ctx) {
        List<SessionEntry> snapshot;
        synchronized (sessions) {
            snapshot = new ArrayList<>(sessions.values());
        }
        List<SessionEntry> live = new ArrayList<>();
        for (SessionEntry e : snapshot) {
            if (e.started && e.nativeHandle.getClientPid() > 0) {
                if (e.connectedOrder == 0) {
                    e.connectedOrder = nextConnectSeq.incrementAndGet();
                }
                live.add(e);
            }
        }
        live.sort((a, b) -> Long.compare(b.connectedOrder, a.connectedOrder));
        List<String> ids = new ArrayList<>();
        Set<String> seen = new LinkedHashSet<>();
        for (SessionEntry e : live) {
            String cid = ContainerSessionStore.extractContainerId(ctx, e.socketPath);
            if (!ContainerSessionStore.DEFAULT_CONTAINER_ID.equals(cid) && seen.add(cid)) {
                ids.add(cid);
            }
        }
        return ids;
    }

    private void notifySessionStateChanged() {
        List<SessionEntry> snapshot;
        synchronized (sessions) {
            snapshot = new ArrayList<>(sessions.values());
        }
        for (SessionEntry e : snapshot) {
            if (e.started && e.nativeHandle.getClientPid() > 0) {
                if (e.connectedOrder == 0) {
                    e.connectedOrder = nextConnectSeq.incrementAndGet();
                }
            } else {
                e.connectedOrder = 0;
            }
        }
        Runnable listener = sessionStateListener;
        if (listener != null) {
            mainHandler.post(listener);
        }
        List<Runnable> extra;
        synchronized (sessionStateListeners) {
            if (sessionStateListeners.isEmpty()) {
                return;
            }
            extra = new ArrayList<>(sessionStateListeners);
        }
        for (Runnable r : extra) {
            mainHandler.post(r);
        }
    }

    static void applySessionConfig(Context ctx, AppSettingsStore store, Native handle, String socketPath) {
        if (ctx == null || store == null || handle == null) {
            return;
        }
        boolean useRoot = store.isUseRoot();
        String helperPath = ctx.getApplicationInfo().nativeLibraryDir + "/libfdhelper.so";
        String bridgePath = ctx.getCacheDir().getAbsolutePath() + "/wayshim_fdbridge.sock";
        boolean topApp = store.isTopAppScheduling();
        String topAppStops = store.getTopAppStops();
        String topAppPath = ctx.getApplicationInfo().nativeLibraryDir + "/libsettopapp.so";
        boolean hdrEnabled = store.isHdrEnabled();
        handle.configure(socketPath, useRoot, helperPath, bridgePath,
                topApp, topAppPath, topAppStops, hdrEnabled, false);
        handle.setCustomResolution(store.getCustomWidth(), store.getCustomHeight());
        handle.setDisplayScale(store.getDisplayScale120());
    }

    private void configureForHeadlessStart(SessionEntry entry) {
        AppSettingsStore store = settingsStore != null ? settingsStore : new AppSettingsStore(this);
        applySessionConfig(this, store, entry.nativeHandle, entry.socketPath);
        entry.nativeHandle.setMicEnabled(store.isMicEnabled());
        entry.nativeHandle.setAudioLatency(store.getSpeakerLatencyMs(), store.getMicLatencyMs());
        entry.nativeHandle.setAudioKeepalive(store.isAudioKeepalive());
    }

    /** Returns 0 if not started, 1 if listening with no client, or client PID (&gt;1) if connected. */
    public int getSessionClientStatus(String socketPath) {
        SessionEntry entry = getSession(socketPath);
        if (entry == null || !entry.started) {
            return 0;
        }
        int pid = entry.nativeHandle.getClientPid();
        return pid > 0 ? pid : 1;
    }

    public void markSessionStarted(String socketPath) {
        SessionEntry entry = getSession(socketPath);
        if (entry != null) {
            entry.started = true;
            entry.hasWindow = true;
        }
    }

    public boolean isSessionCurrent(String socketPath, Native handle) {
        SessionEntry existing = getSession(socketPath);
        return existing != null && existing.nativeHandle == handle;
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
            n.setStateTarget(() -> mainHandler.post(this::notifySessionStateChanged));
            Clipboard cb = new Clipboard(getApplicationContext(), n);
            SessionEntry created = new SessionEntry(socketPath, n, cb);
            sessions.put(socketPath, created);
            return created;
        }
    }

    public void detachSurface(String socketPath) {
        SessionEntry entry = getSession(socketPath);
        if (entry != null) {
            entry.hasWindow = false;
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
            removed.clipboard.nativeClipListening(false);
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
        cancelPendingHostRecovery();
        List<SessionEntry> snapshot;
        synchronized (sessions) {
            snapshot = new ArrayList<>(sessions.values());
            sessions.clear();
        }
        for (SessionEntry entry : snapshot) {
            entry.clipboard.nativeClipListening(false);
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
