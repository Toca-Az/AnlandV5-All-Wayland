package com.wayshim.consumer;

import android.os.SystemClock;
import android.view.MotionEvent;
import android.view.View;

import java.util.HashSet;

/**
 * Splits a grabbed evdev touch stream per pointer between on-screen overlays
 * (HUD / floating keyboard) and the desktop surface.
 */
final class GrabbedTouchRouter {
    interface Host {
        boolean isImmersiveHudTouch();
        boolean isOverlayControlAt(float x, float y);
        View getRootView();
        void dispatchTabletMotion(MotionEvent ev);
        void dispatchDesktopTouch(MotionEvent ev);
    }

    private final Host host;
    // Pointer ids of the grabbed evdev stream that belong to the HUD or the
    // floating keyboard rather than to the desktop.
    private final HashSet<Integer> overlayPointers = new HashSet<>();

    GrabbedTouchRouter(Host host) {
        this.host = host;
    }

    void routeGrabbedTouch(MotionEvent ev) {
        host.dispatchTabletMotion(ev);
        if (!host.isImmersiveHudTouch()) {
            // Setting off: the grabbed stream belongs to the desktop alone,
            // exactly like it did before the HUD could be reached here.
            overlayPointers.clear();
            host.dispatchDesktopTouch(ev);
            return;
        }
        final int action = ev.getActionMasked();
        final int index = ev.getActionIndex();
        final int pointerId = ev.getPointerId(index);
        final boolean isDown = action == MotionEvent.ACTION_DOWN
                || action == MotionEvent.ACTION_POINTER_DOWN;

        if (isDown) {
            if (!TabletBridge.isTabletTool(ev.getToolType(index))
                    && host.isOverlayControlAt(ev.getX(index), ev.getY(index)))
                overlayPointers.add(pointerId);
            else
                overlayPointers.remove(pointerId);
        }

        if (anyOverlayPointer(ev)) {
            MotionEvent overlay = anyDesktopPointer(ev) ? splitGrabbedEvent(ev, true) : ev;
            boolean handled = false;
            View root = host.getRootView();
            if (overlay != null) {
                try {
                    handled = root != null && root.dispatchTouchEvent(overlay);
                } finally {
                    if (overlay != ev) overlay.recycle();
                }
            }
            if (!handled && isDown) {
                // The control went away between the hit test and the dispatch
                // (layout rebuilt, keyboard dismissed, ...). Give the pointer
                // back to the desktop instead of swallowing it.
                overlayPointers.remove(pointerId);
            }
        }

        if (anyDesktopPointer(ev)) {
            MotionEvent desktop = anyOverlayPointer(ev) ? splitGrabbedEvent(ev, false) : ev;
            if (desktop != null) {
                try {
                    host.dispatchDesktopTouch(desktop);
                } finally {
                    if (desktop != ev) desktop.recycle();
                }
            }
        }

        if (action == MotionEvent.ACTION_CANCEL)
            overlayPointers.clear();   // every pointer of the stream died
        else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP)
            overlayPointers.remove(pointerId);
    }

    void cancelOverlayTouches() {
        overlayPointers.clear();
        View root = host.getRootView();
        if (root == null)
            return;
        long now = SystemClock.uptimeMillis();
        MotionEvent cancel = MotionEvent.obtain(now, now, MotionEvent.ACTION_CANCEL,
                0f, 0f, 0);
        try {
            root.dispatchTouchEvent(cancel);
        } finally {
            cancel.recycle();
        }
    }

    private boolean anyOverlayPointer(MotionEvent ev) {
        for (int i = 0; i < ev.getPointerCount(); i++)
            if (overlayPointers.contains(ev.getPointerId(i))) return true;
        return false;
    }

    private boolean anyDesktopPointer(MotionEvent ev) {
        for (int i = 0; i < ev.getPointerCount(); i++)
            if (!overlayPointers.contains(ev.getPointerId(i))) return true;
        return false;
    }

    private MotionEvent splitGrabbedEvent(MotionEvent src, boolean overlay) {
        return MotionEventFilter.filterPointers(
                src,
                (ev, idx) -> overlayPointers.contains(ev.getPointerId(idx)) == overlay,
                false,
                ~0);
    }
}
