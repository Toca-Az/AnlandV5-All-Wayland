package com.anland.consumer;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * Manages isolated container/compositor session profiles and their socket paths
 * under {@code <cacheDir>/containers/<id>/wayland-0} (alongside legacy {@code <cacheDir>/wayland-0}).
 */
public final class ContainerSessionStore {
    public static final String PREFS_NAME = "anland_settings";
    public static final String DEFAULT_CONTAINER_ID = "default";

    private static final String KEY_ACTIVE_CONTAINER = "active_container_id";
    private static final String KEY_KNOWN_CONTAINERS = "known_containers";
    private static final String KEY_ENABLED_CONTAINERS = "enabled_containers";
    private static final String KEY_SOCKET_PATH = "socket_path";

    private ContainerSessionStore() {}

    public static String sanitizeContainerId(String raw) {
        if (raw == null) {
            return "";
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < raw.length() && sb.length() < 32; i++) {
            char c = raw.charAt(i);
            if ((c >= 'A' && c <= 'Z')
                    || (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9')
                    || c == '.' || c == '_' || c == '-') {
                sb.append(c);
            }
        }
        String out = sb.toString();
        if ("localhost".equals(out)) {
            return "";
        }
        return out;
    }

    public static File getContainersRoot(Context ctx) {
        return new File(ctx.getCacheDir(), "containers");
    }

    public static void ensureContainersRoot(Context ctx) {
        File root = getContainersRoot(ctx);
        if (!root.exists()) {
            //noinspection ResultOfMethodCallIgnored
            root.mkdirs();
        }
        //noinspection ResultOfMethodCallIgnored
        root.setReadable(true, false);
        //noinspection ResultOfMethodCallIgnored
        root.setWritable(true, false);
        //noinspection ResultOfMethodCallIgnored
        root.setExecutable(true, false);
    }

    public static String resolveSocketPath(Context ctx, String containerId) {
        String id = (containerId == null || containerId.trim().isEmpty())
                ? DEFAULT_CONTAINER_ID : containerId.trim();
        if (DEFAULT_CONTAINER_ID.equals(id)) {
            SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            String manual = prefs.getString(KEY_SOCKET_PATH, "");
            if (manual != null && !manual.trim().isEmpty()) {
                return manual.trim();
            }
            return new File(ctx.getCacheDir(), "wayland-0").getAbsolutePath();
        }
        String clean = sanitizeContainerId(id);
        if (clean.isEmpty()) {
            return new File(ctx.getCacheDir(), "wayland-0").getAbsolutePath();
        }
        return new File(new File(getContainersRoot(ctx), clean), "wayland-0").getAbsolutePath();
    }

    public static String getActiveContainerId(Context ctx) {
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String id = prefs.getString(KEY_ACTIVE_CONTAINER, DEFAULT_CONTAINER_ID);
        if (id == null || id.trim().isEmpty()) {
            return DEFAULT_CONTAINER_ID;
        }
        return id.trim();
    }

    public static void setActiveContainerId(Context ctx, String containerId) {
        String id = (containerId == null || containerId.trim().isEmpty())
                ? DEFAULT_CONTAINER_ID : containerId.trim();
        if (!DEFAULT_CONTAINER_ID.equals(id)) {
            String clean = sanitizeContainerId(id);
            id = clean.isEmpty() ? DEFAULT_CONTAINER_ID : clean;
        }
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        Set<String> known = new LinkedHashSet<>(prefs.getStringSet(KEY_KNOWN_CONTAINERS, Collections.emptySet()));
        Set<String> enabled = new LinkedHashSet<>(prefs.getStringSet(KEY_ENABLED_CONTAINERS, Collections.emptySet()));
        if (!DEFAULT_CONTAINER_ID.equals(id)) {
            known.add(id);
            enabled.add(id);
        } else {
            enabled.add(DEFAULT_CONTAINER_ID);
        }
        prefs.edit()
                .putString(KEY_ACTIVE_CONTAINER, id)
                .putStringSet(KEY_KNOWN_CONTAINERS, known)
                .putStringSet(KEY_ENABLED_CONTAINERS, enabled)
                .apply();
    }

    public static List<String> discoverContainers(Context ctx) {
        ensureContainersRoot(ctx);
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        Set<String> known = new LinkedHashSet<>(prefs.getStringSet(KEY_KNOWN_CONTAINERS, Collections.emptySet()));
        Set<String> enabled = new LinkedHashSet<>(prefs.getStringSet(KEY_ENABLED_CONTAINERS, Collections.emptySet()));
        boolean changed = false;

        File root = getContainersRoot(ctx);
        File[] children = root.listFiles();
        if (children != null) {
            for (File child : children) {
                if (!child.isDirectory()) {
                    continue;
                }
                String clean = sanitizeContainerId(child.getName());
                if (clean.isEmpty() || DEFAULT_CONTAINER_ID.equals(clean)) {
                    continue;
                }
                if (known.add(clean)) {
                    enabled.add(clean);
                    changed = true;
                }
            }
        }
        if (changed) {
            prefs.edit()
                    .putStringSet(KEY_KNOWN_CONTAINERS, known)
                    .putStringSet(KEY_ENABLED_CONTAINERS, enabled)
                    .apply();
        }

        List<String> sortedNamed = new ArrayList<>(known);
        Collections.sort(sortedNamed, String.CASE_INSENSITIVE_ORDER);
        List<String> result = new ArrayList<>(sortedNamed.size() + 1);
        result.add(DEFAULT_CONTAINER_ID);
        for (String name : sortedNamed) {
            if (!DEFAULT_CONTAINER_ID.equals(name)) {
                result.add(name);
            }
        }
        return result;
    }

    public static boolean isContainerEnabled(Context ctx, String containerId) {
        String id = (containerId == null || containerId.trim().isEmpty())
                ? DEFAULT_CONTAINER_ID : containerId.trim();
        if (id.equals(getActiveContainerId(ctx))) {
            return true;
        }
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        Set<String> enabled = prefs.getStringSet(KEY_ENABLED_CONTAINERS, Collections.emptySet());
        return enabled.contains(id);
    }

    public static void setContainerEnabled(Context ctx, String containerId, boolean on) {
        String id = (containerId == null || containerId.trim().isEmpty())
                ? DEFAULT_CONTAINER_ID : containerId.trim();
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        Set<String> enabled = new LinkedHashSet<>(prefs.getStringSet(KEY_ENABLED_CONTAINERS, Collections.emptySet()));
        if (on) {
            enabled.add(id);
        } else if (!id.equals(getActiveContainerId(ctx))) {
            enabled.remove(id);
        }
        prefs.edit().putStringSet(KEY_ENABLED_CONTAINERS, enabled).apply();
    }

    public static String addContainer(Context ctx, String rawId) {
        String clean = sanitizeContainerId(rawId);
        if (clean.isEmpty() || DEFAULT_CONTAINER_ID.equals(clean)) {
            return "";
        }
        ensureContainersRoot(ctx);
        File dir = new File(getContainersRoot(ctx), clean);
        if (!dir.exists()) {
            //noinspection ResultOfMethodCallIgnored
            dir.mkdirs();
        }
        //noinspection ResultOfMethodCallIgnored
        dir.setReadable(true, false);
        //noinspection ResultOfMethodCallIgnored
        dir.setWritable(true, false);
        //noinspection ResultOfMethodCallIgnored
        dir.setExecutable(true, false);

        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        Set<String> known = new LinkedHashSet<>(prefs.getStringSet(KEY_KNOWN_CONTAINERS, Collections.emptySet()));
        Set<String> enabled = new LinkedHashSet<>(prefs.getStringSet(KEY_ENABLED_CONTAINERS, Collections.emptySet()));
        known.add(clean);
        enabled.add(clean);
        prefs.edit()
                .putStringSet(KEY_KNOWN_CONTAINERS, known)
                .putStringSet(KEY_ENABLED_CONTAINERS, enabled)
                .apply();
        return clean;
    }

    public static void removeContainer(Context ctx, String containerId) {
        if (containerId == null || DEFAULT_CONTAINER_ID.equals(containerId)) {
            return;
        }
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        Set<String> known = new LinkedHashSet<>(prefs.getStringSet(KEY_KNOWN_CONTAINERS, Collections.emptySet()));
        Set<String> enabled = new LinkedHashSet<>(prefs.getStringSet(KEY_ENABLED_CONTAINERS, Collections.emptySet()));
        known.remove(containerId);
        enabled.remove(containerId);
        SharedPreferences.Editor ed = prefs.edit()
                .putStringSet(KEY_KNOWN_CONTAINERS, known)
                .putStringSet(KEY_ENABLED_CONTAINERS, enabled);
        if (containerId.equals(getActiveContainerId(ctx))) {
            ed.putString(KEY_ACTIVE_CONTAINER, DEFAULT_CONTAINER_ID);
        }
        ed.apply();
    }

    public static List<String> getEnabledSocketPaths(Context ctx) {
        List<String> all = discoverContainers(ctx);
        String activeId = getActiveContainerId(ctx);
        List<String> paths = new ArrayList<>();
        Set<String> seen = new LinkedHashSet<>();

        String activePath = resolveSocketPath(ctx, activeId);
        if (seen.add(activePath)) {
            paths.add(activePath);
        }
        for (String id : all) {
            if (isContainerEnabled(ctx, id)) {
                String path = resolveSocketPath(ctx, id);
                if (seen.add(path)) {
                    paths.add(path);
                }
            }
        }
        return paths;
    }
}
