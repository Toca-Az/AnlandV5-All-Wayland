package com.wayshim.consumer;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.util.Log;

import java.util.concurrent.CompletableFuture;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Lightweight Binder rendezvous provider allowing the {@code su}-launched
 * {@link WayshimRootHost} process to deliver its {@code IWayshimHost}
 * {@link IBinder} directly to the app process without registering a global
 * system service.
 */
public final class WayshimHostProvider extends ContentProvider {
    private static final String TAG = "WayshimHostProvider";
    static final String METHOD_REGISTER_HOST = "register_host";
    static final String KEY_HOST_BINDER = "host";
    static final String KEY_CLIENT_BINDER = "client";

    private static final ConcurrentHashMap<String, CompletableFuture<IBinder>> pendingHosts =
            new ConcurrentHashMap<>();
    private static final ConcurrentHashMap<String, IBinder> pendingClients =
            new ConcurrentHashMap<>();

    static CompletableFuture<IBinder> expectHost(String token, IBinder clientBinder) {
        CompletableFuture<IBinder> future = new CompletableFuture<>();
        pendingClients.put(token, clientBinder);
        pendingHosts.put(token, future);
        return future;
    }

    static void cancelExpectation(String token) {
        pendingClients.remove(token);
        CompletableFuture<IBinder> f = pendingHosts.remove(token);
        if (f != null) {
            f.cancel(false);
        }
    }

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Bundle call(String method, String arg, Bundle extras) {
        if (Binder.getCallingUid() != 0) {
            Log.w(TAG, "Rejected non-root caller uid=" + Binder.getCallingUid());
            throw new SecurityException("Root UID required");
        }
        if (!METHOD_REGISTER_HOST.equals(method) || arg == null || extras == null) {
            return null;
        }
        IBinder hostBinder = extras.getBinder(KEY_HOST_BINDER);
        if (hostBinder == null) {
            return null;
        }
        IBinder clientBinder = pendingClients.remove(arg);
        CompletableFuture<IBinder> future = pendingHosts.remove(arg);
        if (future == null || clientBinder == null) {
            Log.w(TAG, "Unexpected or expired host token=" + arg);
            return null;
        }
        if (!future.complete(hostBinder)) {
            Log.w(TAG, "Host registration arrived after timeout/cancellation for token=" + arg);
            return null;
        }
        Bundle reply = new Bundle();
        reply.putBinder(KEY_CLIENT_BINDER, clientBinder);
        return reply;
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
        return null;
    }

    @Override
    public String getType(Uri uri) {
        return null;
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        return null;
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        return 0;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        return 0;
    }
}
