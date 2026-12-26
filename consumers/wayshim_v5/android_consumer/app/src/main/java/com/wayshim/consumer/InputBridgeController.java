package com.wayshim.consumer;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;

import java.util.Arrays;

/**
 * Owns touch, mouse, touchpad, stylus, and button-state translation between
 * Android MotionEvents/KeyEvents and the native Wayland consumer.
 */
final class InputBridgeController {

    interface Host {
        Native getNative();
        View getRootView();
        CapturedPointerController getPointerController();
        DisplaySessionController getSessionController();
        int getViewWidth();
        int getViewHeight();
        float getSurfaceOffsetX();
        float getSurfaceOffsetY();
        float getSurfaceScale();
        int getPointerViewWidth();
        int getPointerViewHeight();
        void relayout();
    }

    private static final int CLASSIFICATION_TWO_FINGER_SWIPE = 3;
    private static final int CLASSIFICATION_MULTI_FINGER_SWIPE = 4;
    private static final int CLASSIFICATION_PINCH = 5;

    private static final int[][] BUTTON_MAP = {
            {MotionEvent.BUTTON_PRIMARY, 0x110},   // BTN_LEFT
            {MotionEvent.BUTTON_SECONDARY, 0x111}, // BTN_RIGHT
            {MotionEvent.BUTTON_TERTIARY, 0x112},  // BTN_MIDDLE
            {MotionEvent.BUTTON_BACK, 0x113},      // BTN_SIDE
            {MotionEvent.BUTTON_FORWARD, 0x114},   // BTN_EXTRA
    };

    private final Host host;
    private Touchpad screenTouchpad;
    private boolean isTouchpadMode = false;
    private boolean disableMultiFingerGestures = false;
    private boolean pointerAccelEnabled = false;
    private float touchpadScrollSpeed = Touchpad.DEFAULT_SCROLL_SPEED;
    private boolean touchpadScrollReversed = false;
    private int lastTouchpadBtnPressed = 0;
    private int savedBS = 0;

    final TabletBridge tabletBridge = new TabletBridge(new TabletBridge.Host() {
        @Override public Native getNative() { return host.getNative(); }
        @Override public float[] convertToNativeCoords(float x, float y) {
            return InputBridgeController.this.convertToNativeCoords(x, y);
        }
        @Override public void dispatchScreenTouchpad(MotionEvent event) {
            if (screenTouchpad != null) {
                screenTouchpad.onTouch(event);
            }
        }
    });

    private final TouchLedger forwardedTouches = new TouchLedger(new TouchLedger.Sender() {
        @Override public void touch(int action, int id, float x, float y) {
            Native n = host.getNative();
            if (n != null) n.sendTouch(action, x, y, id);
        }
        @Override public void frame() {
            Native n = host.getNative();
            if (n != null) n.sendTouchFrame();
        }
        @Override public void touchBatch(int[] actions, float[] xs, float[] ys, int[] ids,
                                         int count, boolean withFrame) {
            Native n = host.getNative();
            if (n != null) n.sendTouchBatch(actions, xs, ys, ids, count, withFrame);
        }
    });

    InputBridgeController(Host host) {
        this.host = host;
    }

    void initTouchpads(Context ctx, SharedPreferences prefs) {
        isTouchpadMode = prefs.getBoolean(AppSettingsStore.KEY_TOUCHPAD_MODE, false);
        screenTouchpad = new Touchpad(ctx, new TouchpadOutput(true), true);
        host.getPointerController().initTouchpad(new Touchpad(ctx, new TouchpadOutput(false), false));
        applyTouchpadPrefs(prefs);
    }

    void setTouchpadMode(boolean enabled) {
        isTouchpadMode = enabled;
    }

    Touchpad newGrabbedPad(Context ctx, SharedPreferences prefs) {
        Touchpad pad = new Touchpad(ctx, new TouchpadOutput(true), true);
        applyTouchpadPrefs(prefs, pad);
        return pad;
    }

    void applyTouchpadPrefs(SharedPreferences prefs) {
        float capturedTouchpadAccel = Math.max(0.5f,
                Math.min(10.0f, prefs.getFloat(AppSettingsStore.KEY_MOUSE_SPEED, 1.0f)));
        float evdevMouseSpeed = Math.max(0.5f,
                Math.min(10.0f, prefs.getFloat(AppSettingsStore.KEY_EVDEV_MOUSE_SPEED, AppSettingsStore.DEFAULT_EVDEV_MOUSE_SPEED)));
        pointerAccelEnabled = prefs.getBoolean(AppSettingsStore.KEY_POINTER_ACCEL, false);
        touchpadScrollSpeed = Math.max(0.05f,
                Math.min(5.0f, prefs.getFloat(AppSettingsStore.KEY_SCROLL_SPEED, Touchpad.DEFAULT_SCROLL_SPEED)));
        touchpadScrollReversed = prefs.getBoolean(AppSettingsStore.KEY_SCROLL_REVERSE, false);
        disableMultiFingerGestures = prefs.getBoolean(AppSettingsStore.KEY_DISABLE_MULTI_FINGER_GESTURES, false);
        CapturedPointerController pointer = host.getPointerController();
        pointer.applyPrefs(prefs, capturedTouchpadAccel, evdevMouseSpeed, pointerAccelEnabled);
        applyTouchpadPrefs(prefs, screenTouchpad);
        applyTouchpadPrefs(prefs, pointer.getCapturedTouchpad());
    }

    private void applyTouchpadPrefs(SharedPreferences prefs, Touchpad pad) {
        if (pad == null) return;
        if (pad != screenTouchpad) {
            pad.setTapFilter(prefs.getBoolean(AppSettingsStore.KEY_PAD_TAP, true),
                    prefs.getInt(AppSettingsStore.KEY_PAD_SCROLL_GUARD_MS, 0),
                    false);
        }
        pad.setAccelStrength(Math.max(0.5f,
                Math.min(10.0f, prefs.getFloat(AppSettingsStore.KEY_MOUSE_SPEED, 1.0f))));
        pad.setAccelEnabled(pointerAccelEnabled);
        pad.setScrollSpeed(prefs.getFloat(AppSettingsStore.KEY_SCROLL_SPEED, Touchpad.DEFAULT_SCROLL_SPEED));
        pad.setScrollReversed(prefs.getBoolean(AppSettingsStore.KEY_SCROLL_REVERSE, false));
        pad.setGestureThresholds(
                prefs.getFloat(AppSettingsStore.KEY_SCROLL_THRESHOLD, Touchpad.DEFAULT_SCROLL_THRESHOLD_FACTOR),
                prefs.getFloat(AppSettingsStore.KEY_MOVE_THRESHOLD, Touchpad.DEFAULT_MOVE_THRESHOLD_FACTOR));
        pad.setGestureScale(prefs.getFloat(AppSettingsStore.KEY_GESTURE_SCALE, Touchpad.DEFAULT_GESTURE_SCALE));
        pad.setMultiFingerGesturesDisabled(prefs.getBoolean(AppSettingsStore.KEY_DISABLE_MULTI_FINGER_GESTURES, false));
    }

    void updateTouchpadBounds(MotionEvent capturedEvent) {
        int width = host.getPointerViewWidth();
        int height = host.getPointerViewHeight();
        if (screenTouchpad != null) {
            screenTouchpad.setInputBounds(0f, 0f, width, height);
            screenTouchpad.setOutputSize(width, height);
        }
        host.getPointerController().updateCapturedTouchpadBounds(capturedEvent, width, height);
    }

    void onPointerCaptureChanged(boolean hasCapture) {
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
        if (!hasCapture) {
            releaseAllMouseButtons();
            host.getPointerController().resetCapturedTouchpadGesture();
        }
    }

    void dispatchDesktopTouch(MotionEvent ev) {
        if (isTouchpadMode) {
            updateTouchpadBounds(null);
            tabletBridge.dispatchTouchpadWithoutTablet(ev);
        } else {
            handleTouchEvent(ev);
        }
    }

    void releaseScreenTouches() {
        forwardedTouches.releaseAll();
        if (screenTouchpad != null) {
            screenTouchpad.cancel();
        }
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
    }

    boolean handleTouchEventFromActivity(MotionEvent event, boolean touchscreenGrabbed) {
        if (touchscreenGrabbed && event.isFromSource(InputDevice.SOURCE_TOUCHSCREEN)) {
            return true;
        }
        tabletBridge.handleTabletMotionEvent(event);
        boolean mouseEvent = isMouseEvent(event);
        CapturedPointerController pointer = host.getPointerController();
        View root = host.getRootView();
        if (mouseEvent && event.getActionMasked() == MotionEvent.ACTION_DOWN
                && pointer.pointerCaptureWanted() && root != null && !root.hasPointerCapture()) {
            pointer.requestPointerCaptureAfterClick();
        }

        if (isTouchpadMode && !mouseEvent) {
            updateTouchpadBounds(null);
            tabletBridge.dispatchTouchpadWithoutTablet(event);
            return true;
        }

        if (mouseEvent) {
            int cls = event.getClassification();
            if (cls == CLASSIFICATION_TWO_FINGER_SWIPE) return handleTouchpadScroll(event);
            if (cls == CLASSIFICATION_MULTI_FINGER_SWIPE || cls == CLASSIFICATION_PINCH) {
                return disableMultiFingerGestures || handleTouchEvent(event);
            }
            return handleMouseEvent(event);
        }
        return handleTouchEvent(event);
    }

    boolean handleGenericMotionEventFromActivity(MotionEvent event) {
        if (TabletBridge.containsTabletPointer(event)) {
            tabletBridge.handleTabletMotionEvent(event);
            return true;
        }
        if (isMouseEvent(event)) {
            int action = event.getActionMasked();
            CapturedPointerController pointer = host.getPointerController();
            View root = host.getRootView();
            if (action == MotionEvent.ACTION_BUTTON_PRESS
                    && pointer.pointerCaptureWanted() && root != null && !root.hasPointerCapture()) {
                pointer.requestPointerCaptureAfterClick();
            }
            if (action == MotionEvent.ACTION_HOVER_MOVE) {
                float[] nativeCoords = convertToNativeCoords(event.getX(), event.getY());
                pointer.setPointerPosition(event.getX(), event.getY());
                Native n = host.getNative();
                if (n != null) {
                    n.sendMouseMotion(nativeCoords[0], nativeCoords[1],
                            event.getAxisValue(MotionEvent.AXIS_RELATIVE_X),
                            event.getAxisValue(MotionEvent.AXIS_RELATIVE_Y));
                }
                return true;
            }
            if (action == MotionEvent.ACTION_SCROLL) {
                float vScroll = event.getAxisValue(MotionEvent.AXIS_VSCROLL);
                float hScroll = event.getAxisValue(MotionEvent.AXIS_HSCROLL);
                Native n = host.getNative();
                if (n != null) {
                    if (vScroll != 0) n.sendMouseScroll(0, -vScroll * 10);
                    if (hScroll != 0) n.sendMouseScroll(1, hScroll * 10);
                }
                return true;
            }
            if (action == MotionEvent.ACTION_BUTTON_PRESS || action == MotionEvent.ACTION_BUTTON_RELEASE) {
                updateMouseButtonStateFromEvent(event);
                return true;
            }
        }
        return false;
    }

    void resetLastTouchpadBtnPressed() {
        lastTouchpadBtnPressed = 0;
    }

    void updateMouseButtonState(int currentBS) {
        Native n = host.getNative();
        for (int[] btn : BUTTON_MAP) {
            boolean wasDown = (savedBS & btn[0]) != 0;
            boolean isDown = (currentBS & btn[0]) != 0;
            if (wasDown != isDown && n != null) n.sendMouseButton(btn[1], isDown);
        }
        savedBS = currentBS;
    }

    void updateMouseButtonStateFromEvent(MotionEvent event) {
        updateMouseButtonState(MainActivity.effectiveButtonState(event));
    }

    void updateTouchpadButtonStateFromEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int bs = event.getButtonState();
        if (action == MotionEvent.ACTION_BUTTON_PRESS) {
            int wire = host.getPointerController().clickpadButton(event);
            lastTouchpadBtnPressed = (wire == 0x111)
                    ? MotionEvent.BUTTON_SECONDARY : MotionEvent.BUTTON_PRIMARY;
            bs &= ~(MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY);
            bs |= lastTouchpadBtnPressed;
        } else if (action == MotionEvent.ACTION_BUTTON_RELEASE) {
            bs &= ~(MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY);
            lastTouchpadBtnPressed = 0;
        } else if (lastTouchpadBtnPressed != 0) {
            bs &= ~(MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY);
            bs |= lastTouchpadBtnPressed;
        }
        updateMouseButtonState(bs);
    }

    void releaseAllMouseButtons() {
        if (savedBS == 0) return;
        Native n = host.getNative();
        for (int[] btn : BUTTON_MAP) {
            if ((savedBS & btn[0]) != 0 && n != null) n.sendMouseButton(btn[1], false);
        }
        savedBS = 0;
    }

    boolean isMouseKeyEvent(KeyEvent event) {
        return event.isFromSource(InputDevice.SOURCE_MOUSE)
                || event.isFromSource(InputDevice.SOURCE_MOUSE_RELATIVE);
    }

    float touchpadScrollScale() {
        DisplaySessionController sc = host.getSessionController();
        boolean stretch = sc == null || sc.isAutoStretch();
        int customH = sc != null ? sc.getCustomScreenHeight() : 0;
        int vh = host.getViewHeight();
        float scale = host.getSurfaceScale();
        float nativeScale = stretch
                ? ((customH > 0 && vh > 0) ? (float) customH / vh : 0.5f)
                : (scale > 0f ? (1.0f / scale) : 0.5f);
        float dir = touchpadScrollReversed ? -1.0f : 1.0f;
        return nativeScale * touchpadScrollSpeed * 0.4f * dir;
    }

    float[] convertToNativeCoords(float x, float y) {
        DisplaySessionController sc = host.getSessionController();
        boolean stretch = sc == null || sc.isAutoStretch();
        int customW = sc != null ? sc.getCustomScreenWidth() : 0;
        View root = host.getRootView();
        if (!stretch && customW > 0 && host.getSurfaceScale() == 1f
                && root != null && root.getWidth() > 0 && root.getWidth() != customW) {
            host.relayout();
        }
        float scaleX = nativeScaleX();
        float scaleY = nativeScaleY();
        if (stretch) return new float[]{x * scaleX, y * scaleY};
        return new float[]{(x - host.getSurfaceOffsetX()) * scaleX, (y - host.getSurfaceOffsetY()) * scaleY};
    }

    private boolean isMouseEvent(MotionEvent event) {
        int source = event.getSource();
        if (event.getPointerCount() == 0) return false;
        int toolType = event.getToolType(Math.min(event.getActionIndex(), event.getPointerCount() - 1));
        if (toolType == MotionEvent.TOOL_TYPE_STYLUS || toolType == MotionEvent.TOOL_TYPE_ERASER) return false;
        if ((source & InputDevice.SOURCE_TOUCHSCREEN) == InputDevice.SOURCE_TOUCHSCREEN) return false;
        if ((source & InputDevice.SOURCE_MOUSE) != InputDevice.SOURCE_MOUSE) return false;
        return toolType == MotionEvent.TOOL_TYPE_MOUSE || toolType == MotionEvent.TOOL_TYPE_FINGER;
    }

    private boolean handleMouseEvent(MotionEvent event) {
        float dx = 0f;
        float dy = 0f;
        float[] nativeCoords = convertToNativeCoords(event.getX(), event.getY());
        if (event.getHistorySize() > 0) {
            int last = event.getHistorySize() - 1;
            dx = (event.getX() - event.getHistoricalX(0, last)) * nativeScaleX();
            dy = (event.getY() - event.getHistoricalY(0, last)) * nativeScaleY();
        }
        if (Float.isFinite(event.getX()) && Float.isFinite(event.getY())) {
            host.getPointerController().setPointerPosition(event.getX(), event.getY());
        }
        Native n = host.getNative();
        if (n != null) n.sendMouseMotion(nativeCoords[0], nativeCoords[1], dx, dy);
        updateMouseButtonStateFromEvent(event);
        return true;
    }

    private boolean handleTouchpadScroll(MotionEvent event) {
        Native n = host.getNative();
        if (n == null) return true;
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_MOVE) {
            float scrollX = 0f;
            float scrollY = 0f;
            int historySize = event.getHistorySize();
            for (int i = 0; i < historySize; i++) {
                scrollX += event.getHistoricalAxisValue(MotionEvent.AXIS_GESTURE_SCROLL_X_DISTANCE, i);
                scrollY += event.getHistoricalAxisValue(MotionEvent.AXIS_GESTURE_SCROLL_Y_DISTANCE, i);
            }
            scrollX += event.getAxisValue(MotionEvent.AXIS_GESTURE_SCROLL_X_DISTANCE);
            scrollY += event.getAxisValue(MotionEvent.AXIS_GESTURE_SCROLL_Y_DISTANCE);
            float scale = touchpadScrollScale();
            if (scrollY != 0f) n.sendMouseScroll(0, scrollY * scale);
            if (scrollX != 0f) n.sendMouseScroll(1, scrollX * scale);
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            n.sendMouseScroll(0, 0f);
            n.sendMouseScroll(1, 0f);
        }
        return true;
    }

    private boolean handleTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int pointerIdx = event.getActionIndex();
        int pointerId = event.getPointerId(pointerIdx);
        switch (action) {
            case MotionEvent.ACTION_DOWN:
                forwardedTouches.releaseAll();
                if (TabletBridge.isTabletTool(event.getToolType(pointerIdx))) return true;
                // fall through
            case MotionEvent.ACTION_POINTER_DOWN:
                if (TabletBridge.isTabletTool(event.getToolType(pointerIdx))) return true;
                float[] downCoords = convertToNativeCoords(event.getX(pointerIdx), event.getY(pointerIdx));
                forwardedTouches.send(0, pointerId, downCoords[0], downCoords[1]);
                forwardedTouches.frame();
                return true;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                if (TabletBridge.isTabletTool(event.getToolType(pointerIdx))) return true;
                float[] upCoords = convertToNativeCoords(event.getX(pointerIdx), event.getY(pointerIdx));
                forwardedTouches.send(1, pointerId, upCoords[0], upCoords[1]);
                if (action == MotionEvent.ACTION_UP) forwardedTouches.releaseAll();
                forwardedTouches.frame();
                return true;
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < event.getPointerCount(); i++) {
                    if (TabletBridge.isTabletTool(event.getToolType(i))) continue;
                    float[] moveCoords = convertToNativeCoords(event.getX(i), event.getY(i));
                    forwardedTouches.send(2, event.getPointerId(i), moveCoords[0], moveCoords[1]);
                }
                forwardedTouches.frame();
                return true;
            case MotionEvent.ACTION_CANCEL:
                forwardedTouches.releaseAll();
                return true;
        }
        return false;
    }

    private float nativeScaleX() {
        DisplaySessionController sc = host.getSessionController();
        boolean stretch = sc == null || sc.isAutoStretch();
        int customW = sc != null ? sc.getCustomScreenWidth() : 0;
        if (!stretch) return 1.0f / host.getSurfaceScale();
        int vw = host.getViewWidth();
        return (customW > 0 && vw > 0) ? (float) customW / vw : 1.0f;
    }

    private float nativeScaleY() {
        DisplaySessionController sc = host.getSessionController();
        boolean stretch = sc == null || sc.isAutoStretch();
        int customH = sc != null ? sc.getCustomScreenHeight() : 0;
        if (!stretch) return 1.0f / host.getSurfaceScale();
        int vh = host.getViewHeight();
        return (customH > 0 && vh > 0) ? (float) customH / vh : 1.0f;
    }

    private final class TouchpadOutput implements Touchpad.Output {
        private final boolean emitMotion;
        private int[] tpActions = new int[8];
        private float[] tpXs = new float[8];
        private float[] tpYs = new float[8];
        private int[] tpIds = new int[8];
        private int tpCount = 0;

        TouchpadOutput(boolean emitMotion) {
            this.emitMotion = emitMotion;
        }

        @Override public void onMotion(float dx, float dy) {
            if (emitMotion) host.getPointerController().movePointerBy(dx, dy);
        }

        @Override public void onScroll(int axis, float value) {
            Native n = host.getNative();
            if (n != null) n.sendMouseScroll(axis, value);
        }

        @Override public void onButton(int button, boolean pressed) {
            Native n = host.getNative();
            if (n != null) n.sendMouseButton(button, pressed);
        }

        @Override public void onTouch(int action, int pointerId, float x, float y) {
            float[] coords = convertToNativeCoords(x, y);
            if (tpCount == tpActions.length) {
                int newCap = tpActions.length * 2;
                tpActions = Arrays.copyOf(tpActions, newCap);
                tpXs = Arrays.copyOf(tpXs, newCap);
                tpYs = Arrays.copyOf(tpYs, newCap);
                tpIds = Arrays.copyOf(tpIds, newCap);
            }
            int i = tpCount++;
            tpActions[i] = action;
            tpXs[i] = coords[0];
            tpYs[i] = coords[1];
            tpIds[i] = pointerId;
        }

        @Override public void onTouchFrame() {
            if (tpCount == 0) {
                return;
            }
            int count = tpCount;
            tpCount = 0;
            Native n = host.getNative();
            if (n != null) {
                n.sendTouchBatch(tpActions, tpXs, tpYs, tpIds, count, true);
            }
        }

        @Override public float cursorX() { return host.getPointerController().getPointerX(); }
        @Override public float cursorY() { return host.getPointerController().getPointerY(); }
    }
}
