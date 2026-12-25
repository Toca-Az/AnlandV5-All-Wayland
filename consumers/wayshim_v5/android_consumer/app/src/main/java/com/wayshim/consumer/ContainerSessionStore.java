package com.wayshim.consumer;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * Discovers isolated container/compositor session directories under
 * {@code <cacheDir>/containers/<id>/wayland-0} without persisting stale offline
 * container preferences across restarts.
 */
public final class ContainerSessionStore {
    public static final String PREFS_NAME = "wayshim_settings";
    public static final String DEFAULT_CONTAINER_ID = "default";

    private static final String KEY_SOCKET_PATH = "socket_path";

    private static volatile String sActiveContainerId = null;
    private static final Set<String> sDisabledContainers =
            Collections.synchronizedSet(new LinkedHashSet<>());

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
        return "localhost".equals(out) ? "" : out;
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

    public static String extractContainerId(Context ctx, String socketPath) {
        if (socketPath == null || socketPath.trim().isEmpty()) {
            return DEFAULT_CONTAINER_ID;
        }
        String prefix = getContainersRoot(ctx).getAbsolutePath() + File.separator;
        if (socketPath.startsWith(prefix)) {
            String rest = socketPath.substring(prefix.length());
            int slash = rest.indexOf(File.separatorChar);
            if (slash > 0) {
                String clean = sanitizeContainerId(rest.substring(0, slash));
                if (!clean.isEmpty()) {
                    return clean;
                }
            }
        }
        return DEFAULT_CONTAINER_ID;
    }

    public static String getActiveContainerId(Context ctx) {
        String id = sActiveContainerId;
        if (id != null && !id.trim().isEmpty()) {
            return id.trim();
        }
        List<String> discovered = discoverContainers(ctx);
        for (String cid : discovered) {
            if (!DEFAULT_CONTAINER_ID.equals(cid)) {
                return cid;
            }
        }
        return DEFAULT_CONTAINER_ID;
    }

    public static String getExplicitActiveContainerId() {
        return sActiveContainerId;
    }

    public static void setActiveContainerId(Context ctx, String containerId) {
        if (containerId == null || containerId.trim().isEmpty()) {
            sActiveContainerId = null;
            return;
        }
        String id = containerId.trim();
        if (!DEFAULT_CONTAINER_ID.equals(id)) {
            String clean = sanitizeContainerId(id);
            id = clean.isEmpty() ? DEFAULT_CONTAINER_ID : clean;
        }
        sActiveContainerId = id;
        sDisabledContainers.remove(id);
    }

    public static List<String> discoverContainers(Context ctx) {
        ensureContainersRoot(ctx);
        List<String> sortedNamed = new ArrayList<>();
        File root = getContainersRoot(ctx);
        File[] children = root.listFiles();
        if (children != null) {
            for (File child : children) {
                if (!child.isDirectory()) {
                    continue;
                }
                String clean = sanitizeContainerId(child.getName());
                if (!clean.isEmpty() && !DEFAULT_CONTAINER_ID.equals(clean)) {
                    sortedNamed.add(clean);
                }
            }
        }
        Collections.sort(sortedNamed, String.CASE_INSENSITIVE_ORDER);
        List<String> result = new ArrayList<>(sortedNamed.size() + 1);
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String manual = prefs.getString(KEY_SOCKET_PATH, "");
        if (sortedNamed.isEmpty() || (manual != null && !manual.trim().isEmpty())) {
            result.add(DEFAULT_CONTAINER_ID);
        }
        result.addAll(sortedNamed);
        return result;
    }

    public static boolean isContainerEnabled(Context ctx, String containerId) {
        String id = (containerId == null || containerId.trim().isEmpty())
                ? DEFAULT_CONTAINER_ID : containerId.trim();
        if (id.equals(sActiveContainerId)) {
            return true;
        }
        return !sDisabledContainers.contains(id);
    }

    public static void setContainerEnabled(Context ctx, String containerId, boolean on) {
        String id = (containerId == null || containerId.trim().isEmpty())
                ? DEFAULT_CONTAINER_ID : containerId.trim();
        if (on) {
            sDisabledContainers.remove(id);
        } else if (!id.equals(sActiveContainerId)) {
            sDisabledContainers.add(id);
        }
    }

    public static void removeContainer(Context ctx, String containerId) {
        if (containerId == null || DEFAULT_CONTAINER_ID.equals(containerId)) {
            return;
        }
        sDisabledContainers.add(containerId);
        if (containerId.equals(sActiveContainerId)) {
            sActiveContainerId = null;
        }
    }

    public static List<String> getEnabledSocketPaths(Context ctx) {
        List<String> all = discoverContainers(ctx);
        List<String> paths = new ArrayList<>();
        Set<String> seen = new LinkedHashSet<>();

        String explicit = sActiveContainerId;
        if (explicit != null) {
            String activePath = resolveSocketPath(ctx, explicit);
            if (seen.add(activePath)) {
                paths.add(activePath);
            }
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
