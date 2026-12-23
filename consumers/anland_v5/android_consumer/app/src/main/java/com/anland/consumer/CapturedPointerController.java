package com.anland.consumer;

import android.content.Context;
import android.content.SharedPreferences;
import android.util.SparseArray;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.widget.Toast;

/**
 * Manages virtual pointer coordinates, Android Pointer Capture state,
 * relative mouse / raw hardware touchpad delta scaling, and click-drag
 * tracking.
 */
final class CapturedPointerController {
    interface Host {
        Context getContext();
        View getRootView();
        Native getNative();
        ImmersiveInputController getImmersive();
        int getPointerViewWidth();
        int getPointerViewHeight();
        float getPointerOriginX();
        float getPointerOriginY();
        float getPointerScaleX();
        float getPointerScaleY();
        float getTouchpadScrollScale();
        boolean isMouseKeyEvent(KeyEvent event);
        boolean containsTabletPointer(MotionEvent event);
        void handleTabletMotionEvent(MotionEvent event);
        void releaseAllMouseButtons();
        void updateMouseButtonStateFromEvent(MotionEvent event);
        void updateTouchpadButtonStateFromEvent(MotionEvent event);
        void resetLastTouchpadBtnPressed();
        void runOnUiThread(Runnable action);
    }

    private static final int CONSUMER_VAR_CAPTURE_MOUSE = 1;
    /** Raw mouse speed at which half of the configured acceleration is applied. */
    private static final float RELATIVE_ACCEL_REFERENCE_COUNTS_PER_S = 1000f;

    private final Host host;

    private Touchpad capturedTouchpad;
    private int capturedPadDeviceId = -1;

    private boolean pointerCaptureEnabled = false;
    private boolean pointerCaptureSuppressed = false;
    private volatile boolean captureMouseForced = false;

    private boolean pointerCaptureBackUpPending = false;
    private boolean pointerCaptureBackWildcard = false;
    private int pointerCaptureBackDeviceId = 0;
    private long pointerCaptureBackDownTime = 0L;

    private float pointerX = Float.NaN;
    private float pointerY = Float.NaN;

    private float capturedTouchpadAccel = 1.0f;
    private float evdevMouseSpeed = MainActivity.DEFAULT_EVDEV_MOUSE_SPEED;
    private boolean pointerAccelEnabled = false;

    private boolean capturedTouchpadBaselineValid = false;
    private int capturedTouchpadBaselinePointers = 0;
    private float capturedTouchpadLastCentroidX = 0f;
    private float capturedTouchpadLastCentroidY = 0f;
    private final float[] capturedTouchpadResolvedDelta = new float[2];

    private final SparseArray<Float> buttonDragLastX = new SparseArray<>();
    private final SparseArray<Float> buttonDragLastY = new SparseArray<>();

    CapturedPointerController(Host host) {
        this.host = host;
    }

    void initTouchpad(Touchpad pad) {
        this.capturedTouchpad = pad;
    }

    Touchpad getCapturedTouchpad() {
        return capturedTouchpad;
    }

    int clickpadButton(MotionEvent event) {
        return capturedTouchpad != null ? capturedTouchpad.clickpadButton(event) : 0x110; // BTN_LEFT
    }

    void applyPrefs(SharedPreferences prefs, float capturedTouchpadAccel,
                    float evdevMouseSpeed, boolean pointerAccelEnabled) {
        this.capturedTouchpadAccel = capturedTouchpadAccel;
        this.evdevMouseSpeed = evdevMouseSpeed;
        this.pointerAccelEnabled = pointerAccelEnabled;
        this.pointerCaptureEnabled = prefs.getBoolean(MainActivity.KEY_POINTER_CAPTURE, false);
    }

    void setPointerCaptureEnabled(boolean enabled) {
        this.pointerCaptureEnabled = enabled;
    }

    void clearSuppressed() {
        this.pointerCaptureSuppressed = false;
    }

    void resetCaptureMouseForced() {
        this.captureMouseForced = false;
    }

    boolean pointerCaptureWanted() {
        ImmersiveInputController immersive = host.getImmersive();
        boolean directPointers = immersive != null && immersive.usesDirectPointers();
        return !directPointers && (pointerCaptureEnabled || captureMouseForced);
    }

    void onConsumerVar(int var, int value) {
        host.runOnUiThread(() -> {
            if (var == CONSUMER_VAR_CAPTURE_MOUSE) {
                captureMouseForced = (value != 0);
                View root = host.getRootView();
                if (root != null)
                    root.post(this::syncPointerCapture);
            }
        });
    }

    void syncPointerCapture() {
        View root = host.getRootView();
        if (root == null)
            return;

        boolean shouldCapture = pointerCaptureWanted()
                && !pointerCaptureSuppressed
                && root.hasWindowFocus();
        if (shouldCapture) {
            if (!root.hasPointerCapture()) {
                root.requestPointerCapture();
            }
        } else if (root.hasPointerCapture()) {
            root.releasePointerCapture();
        }
    }

    void releasePointerCapture(boolean suppressUntilClick) {
        if (suppressUntilClick)
            pointerCaptureSuppressed = true;
        host.releaseAllMouseButtons();
        resetCapturedTouchpadGesture();
        View root = host.getRootView();
        if (root != null && root.hasPointerCapture())
            root.releasePointerCapture();
    }

    void releasePointerCaptureFromBack() {
        releasePointerCapture(true);
        trackPointerCaptureBack(null);
        showPointerCaptureReleasedToast();
    }

    void requestPointerCaptureAfterClick() {
        View root = host.getRootView();
        if (!pointerCaptureWanted() || root == null)
            return;
        pointerCaptureSuppressed = false;
        root.post(this::syncPointerCapture);
    }

    boolean handlePointerCaptureBackKey(KeyEvent event) {
        if (event.getKeyCode() != KeyEvent.KEYCODE_BACK || host.isMouseKeyEvent(event)
                || isKeyboardBackKey(event))
            return false;

        if (event.getAction() == KeyEvent.ACTION_DOWN) {
            if (event.getRepeatCount() > 0)
                return matchesTrackedPointerCaptureBack(event);

            clearPointerCaptureBackTracking();
            View root = host.getRootView();
            if (root != null && root.hasPointerCapture()) {
                releasePointerCapture(true);
                trackPointerCaptureBack(event);
                showPointerCaptureReleasedToast();
                return true;
            }
            return false;
        }

        if (event.getAction() == KeyEvent.ACTION_UP
                && matchesTrackedPointerCaptureBack(event)) {
            clearPointerCaptureBackTracking();
            return true;
        }
        return false;
    }

    private void clearPointerCaptureBackTracking() {
        pointerCaptureBackUpPending = false;
        pointerCaptureBackWildcard = false;
        pointerCaptureBackDeviceId = 0;
        pointerCaptureBackDownTime = 0L;
    }

    private void trackPointerCaptureBack(KeyEvent event) {
        pointerCaptureBackUpPending = true;
        pointerCaptureBackWildcard = event == null;
        if (event != null) {
            pointerCaptureBackDeviceId = event.getDeviceId();
            pointerCaptureBackDownTime = event.getDownTime();
        }
    }

    private boolean matchesTrackedPointerCaptureBack(KeyEvent event) {
        return pointerCaptureBackUpPending
                && (pointerCaptureBackWildcard
                    || (pointerCaptureBackDeviceId == event.getDeviceId()
                        && pointerCaptureBackDownTime == event.getDownTime()));
    }

    private static boolean isKeyboardBackKey(KeyEvent event) {
        if (event.getScanCode() == 0)
            return false;
        InputDevice device = InputDevice.getDevice(event.getDeviceId());
        return device != null && !device.isVirtual()
                && device.getKeyboardType() == InputDevice.KEYBOARD_TYPE_ALPHABETIC;
    }

    private void showPointerCaptureReleasedToast() {
        Toast.makeText(host.getContext(), R.string.pointer_capture_released,
                Toast.LENGTH_SHORT).show();
    }

    void ensurePointerPosition() {
        int width = host.getPointerViewWidth();
        int height = host.getPointerViewHeight();
        if (width <= 0 || height <= 0)
            return;
        float originX = host.getPointerOriginX();
        float originY = host.getPointerOriginY();
        if (!Float.isFinite(pointerX))
            pointerX = originX + width / 2f;
        if (!Float.isFinite(pointerY))
            pointerY = originY + height / 2f;
        pointerX = Math.max(originX, Math.min(pointerX, originX + width));
        pointerY = Math.max(originY, Math.min(pointerY, originY + height));
    }

    void setPointerPosition(float x, float y) {
        pointerX = x;
        pointerY = y;
        ensurePointerPosition();
    }

    float getPointerX() {
        ensurePointerPosition();
        return pointerX;
    }

    float getPointerY() {
        ensurePointerPosition();
        return pointerY;
    }

    void movePointerBy(float dx, float dy) {
        if (!Float.isFinite(dx) || !Float.isFinite(dy)
                || (dx == 0f && dy == 0f))
            return;
        ensurePointerPosition();
        int width = host.getPointerViewWidth();
        int height = host.getPointerViewHeight();
        if (width <= 0 || height <= 0)
            return;

        float originX = host.getPointerOriginX();
        float originY = host.getPointerOriginY();
        pointerX = Math.max(originX, Math.min(pointerX + dx, originX + width));
        pointerY = Math.max(originY, Math.min(pointerY + dy, originY + height));
        float scaleX = host.getPointerScaleX();
        float scaleY = host.getPointerScaleY();
        Native nativeHandle = host.getNative();
        if (nativeHandle != null) {
            nativeHandle.sendMouseMotion((pointerX - originX) * scaleX,
                    (pointerY - originY) * scaleY,
                    dx * scaleX, dy * scaleY);
        }
    }

    void movePointerRelative(float dx, float dy, float speedCountsPerSecond, float density) {
        float scale = captureMouseForced
                ? evdevMouseSpeed
                : computePointerScale(evdevMouseSpeed,
                        speedCountsPerSecond / RELATIVE_ACCEL_REFERENCE_COUNTS_PER_S);
        movePointerBy(dx * scale * density, dy * scale * density);
    }

    void updateCapturedTouchpadBounds(MotionEvent capturedEvent, int width, int height) {
        if (capturedTouchpad == null)
            return;
        capturedTouchpad.setOutputSize(width, height);
        if (capturedEvent == null || capturedEvent.getDeviceId() == capturedPadDeviceId)
            return;
        InputDevice.MotionRange xRange = capturedPadRange(capturedEvent,
                MotionEvent.AXIS_X);
        InputDevice.MotionRange yRange = capturedPadRange(capturedEvent,
                MotionEvent.AXIS_Y);
        if (xRange == null || yRange == null
                || xRange.getRange() <= 0f || yRange.getRange() <= 0f)
            return;
        capturedPadDeviceId = capturedEvent.getDeviceId();
        capturedTouchpad.setInputBounds(xRange.getMin(), yRange.getMin(),
                xRange.getRange(), yRange.getRange());
    }

    void resetCapturedTouchpadGesture() {
        if (capturedTouchpad != null)
            capturedTouchpad.cancel();
        capturedTouchpadBaselineValid = false;
        capturedTouchpadBaselinePointers = 0;
        capturedTouchpadLastCentroidX = 0f;
        capturedTouchpadLastCentroidY = 0f;
        host.resetLastTouchpadBtnPressed();
    }

    boolean handleCapturedPointerEvent(MotionEvent event) {
        if (host.containsTabletPointer(event)) {
            host.handleTabletMotionEvent(event);
            return true;
        }
        boolean touchpad = event.isFromSource(InputDevice.SOURCE_TOUCHPAD);
        boolean relativeMouse = !touchpad
                && event.isFromSource(InputDevice.SOURCE_MOUSE_RELATIVE);
        if (!relativeMouse && !touchpad)
            return false;
        Native nativeHandle = host.getNative();
        if (nativeHandle == null)
            return true;

        if (touchpad)
            return handleCapturedTouchpadEvent(event);

        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_HOVER_MOVE) {
            InputDevice dev = event.getDevice();
            boolean isTouchpadDevice = dev != null
                    && dev.supportsSource(InputDevice.SOURCE_TOUCHPAD);
            for (int i = 0; i < event.getHistorySize(); i++) {
                float hx = event.getHistoricalX(0, i);
                float hy = event.getHistoricalY(0, i);
                if (isTouchpadDevice)
                    sendCapturedTouchpadMotion(hx, hy);
                else
                    sendCapturedMouseMotion(hx, hy);
            }
            if (isTouchpadDevice)
                sendCapturedTouchpadMotion(event.getX(), event.getY());
            else
                sendCapturedMouseMotion(event.getX(), event.getY());
        }

        if (action == MotionEvent.ACTION_SCROLL) {
            float vScroll = event.getAxisValue(MotionEvent.AXIS_VSCROLL);
            float hScroll = event.getAxisValue(MotionEvent.AXIS_HSCROLL);
            if (vScroll != 0f)
                nativeHandle.sendMouseScroll(0, -vScroll * 10f);
            if (hScroll != 0f)
                nativeHandle.sendMouseScroll(1, hScroll * 10f);
        }

        if (action == MotionEvent.ACTION_CANCEL)
            host.releaseAllMouseButtons();
        else
            host.updateMouseButtonStateFromEvent(event);
        return true;
    }

    private boolean handleCapturedTouchpadEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int pointerCount = event.getPointerCount();
        boolean hasButton = event.getButtonState() != 0
                || action == MotionEvent.ACTION_BUTTON_PRESS
                || action == MotionEvent.ACTION_BUTTON_RELEASE;
        boolean canceled = action == MotionEvent.ACTION_CANCEL
                || ((action == MotionEvent.ACTION_POINTER_UP
                    || action == MotionEvent.ACTION_UP)
                    && (event.getFlags() & MotionEvent.FLAG_CANCELED) != 0);
        boolean explicitScroll = (action == MotionEvent.ACTION_MOVE
                || action == MotionEvent.ACTION_HOVER_MOVE)
                && hasCapturedTouchpadScrollAxes(event);
        boolean scrollEvent = action == MotionEvent.ACTION_SCROLL || explicitScroll;

        boolean leftOrRightHeld = (MainActivity.effectiveButtonState(event)
                & (MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY)) != 0;
        if (!leftOrRightHeld) {
            buttonDragLastX.clear();
            buttonDragLastY.clear();
        }

        if (canceled) {
            if (capturedTouchpad != null)
                capturedTouchpad.cancel();
            capturedTouchpadBaselineValid = false;
        } else if (scrollEvent) {
            if (capturedTouchpad != null)
                capturedTouchpad.cancel();
            for (int i = 0; i < event.getHistorySize(); i++)
                sendCapturedTouchpadScrollAxes(event, i);
            sendCapturedTouchpadScrollAxes(event, -1);
            capturedTouchpadBaselineValid = false;
        } else if (hasButton) {
            if (capturedTouchpad != null)
                capturedTouchpad.cancel();
        } else if (capturedTouchpad != null) {
            updateCapturedTouchpadBounds(event, host.getPointerViewWidth(),
                    host.getPointerViewHeight());
            capturedTouchpad.onTouch(event);
        }

        if (!canceled && !scrollEvent
                && (capturedTouchpad == null || !capturedTouchpad.isForwardingTouch())) {
            switch (action) {
                case MotionEvent.ACTION_DOWN:
                    setCapturedTouchpadBaseline(event, -1);
                    for (int i = 0; i < event.getHistorySize(); i++) {
                        float rx = capturedTouchpadAxis(event, MotionEvent.AXIS_RELATIVE_X, 0, i);
                        float ry = capturedTouchpadAxis(event, MotionEvent.AXIS_RELATIVE_Y, 0, i);
                        if (rx != 0f || ry != 0f) sendCapturedTouchpadMotion(rx, ry);
                    }
                    {
                        float rx = capturedTouchpadAxis(event, MotionEvent.AXIS_RELATIVE_X, 0, -1);
                        float ry = capturedTouchpadAxis(event, MotionEvent.AXIS_RELATIVE_Y, 0, -1);
                        if (rx != 0f || ry != 0f) sendCapturedTouchpadMotion(rx, ry);
                    }
                    buttonDragLastX.clear();
                    buttonDragLastY.clear();
                    break;
                case MotionEvent.ACTION_POINTER_DOWN:
                    capturedTouchpadBaselineValid = false;
                    buttonDragLastX.clear();
                    buttonDragLastY.clear();
                    break;
                case MotionEvent.ACTION_POINTER_UP:
                    if (pointerCount == 2) {
                        int remIdx = (event.getActionIndex() == 0) ? 1 : 0;
                        capturedTouchpadLastCentroidX = event.getX(remIdx);
                        capturedTouchpadLastCentroidY = event.getY(remIdx);
                        capturedTouchpadBaselinePointers = 1;
                        capturedTouchpadBaselineValid = true;
                    } else {
                        capturedTouchpadBaselineValid = false;
                    }
                    buttonDragLastX.clear();
                    buttonDragLastY.clear();
                    break;
                case MotionEvent.ACTION_MOVE:
                case MotionEvent.ACTION_HOVER_MOVE:
                    if (pointerCount == 1) {
                        for (int i = 0; i < event.getHistorySize(); i++)
                            processCapturedTouchpadMotionSample(event, i);
                        processCapturedTouchpadMotionSample(event, -1);
                    } else if (leftOrRightHeld) {
                        processCapturedTouchpadButtonDrag(event);
                    }
                    break;
                case MotionEvent.ACTION_UP:
                    capturedTouchpadBaselineValid = false;
                    buttonDragLastX.clear();
                    buttonDragLastY.clear();
                    break;
            }
        }

        if (action == MotionEvent.ACTION_CANCEL) {
            host.resetLastTouchpadBtnPressed();
            host.releaseAllMouseButtons();
        } else {
            host.updateTouchpadButtonStateFromEvent(event);
        }
        return true;
    }

    private void processCapturedTouchpadMotionSample(MotionEvent event, int historyPos) {
        if (event.getPointerCount() != 1)
            return;
        float dx = capturedTouchpadAxis(event, MotionEvent.AXIS_RELATIVE_X, 0, historyPos);
        float dy = capturedTouchpadAxis(event, MotionEvent.AXIS_RELATIVE_Y, 0, historyPos);
        float[] fallback = applyCapturedTouchpadAbsoluteFallback(event, historyPos, dx, dy);
        sendCapturedTouchpadMotion(fallback[0], fallback[1]);
    }

    private void processCapturedTouchpadButtonDrag(MotionEvent event) {
        int pointerCount = event.getPointerCount();
        if (pointerCount < 2)
            return;
        float scaleX = capturedTouchpadCoordinateScale(event, MotionEvent.AXIS_X, true);
        float scaleY = capturedTouchpadCoordinateScale(event, MotionEvent.AXIS_Y, false);

        for (int i = buttonDragLastX.size() - 1; i >= 0; i--) {
            int id = buttonDragLastX.keyAt(i);
            if (event.findPointerIndex(id) < 0) {
                buttonDragLastX.removeAt(i);
                buttonDragLastY.delete(id);
            }
        }

        float bestDx = 0f, bestDy = 0f;
        float bestMag = -1f;
        for (int i = 0; i < pointerCount; i++) {
            int id = event.getPointerId(i);
            float lastX = buttonDragLastX.get(id, Float.NaN);
            float lastY = buttonDragLastY.get(id, Float.NaN);
            if (Float.isNaN(lastX) || Float.isNaN(lastY))
                continue;
            float dx = (event.getX(i) - lastX) * scaleX;
            float dy = (event.getY(i) - lastY) * scaleY;
            float mag = dx * dx + dy * dy;
            if (mag > bestMag) {
                bestMag = mag;
                bestDx = dx;
                bestDy = dy;
            }
        }

        for (int i = 0; i < pointerCount; i++) {
            int id = event.getPointerId(i);
            buttonDragLastX.put(id, event.getX(i));
            buttonDragLastY.put(id, event.getY(i));
        }

        if (bestMag > 0f)
            sendCapturedTouchpadMotion(bestDx, bestDy);
    }

    private static InputDevice.MotionRange capturedPadRange(MotionEvent event, int axis) {
        InputDevice device = event.getDevice();
        if (device == null)
            return null;
        InputDevice.MotionRange range = device.getMotionRange(
                axis, InputDevice.SOURCE_TOUCHPAD);
        return range != null ? range : device.getMotionRange(axis);
    }

    private float[] applyCapturedTouchpadAbsoluteFallback(MotionEvent event,
                                                           int historyPos,
                                                           float dx, float dy) {
        int pointerCount = event.getPointerCount();
        float centroidX = capturedTouchpadCentroid(event, historyPos, true);
        float centroidY = capturedTouchpadCentroid(event, historyPos, false);
        if (dx == 0f && dy == 0f
                && capturedTouchpadBaselineValid
                && capturedTouchpadBaselinePointers == pointerCount) {
            dx = (centroidX - capturedTouchpadLastCentroidX)
                    * capturedTouchpadCoordinateScale(event, MotionEvent.AXIS_X, true);
            dy = (centroidY - capturedTouchpadLastCentroidY)
                    * capturedTouchpadCoordinateScale(event, MotionEvent.AXIS_Y, false);
        }
        capturedTouchpadLastCentroidX = centroidX;
        capturedTouchpadLastCentroidY = centroidY;
        capturedTouchpadBaselinePointers = pointerCount;
        capturedTouchpadBaselineValid = true;
        capturedTouchpadResolvedDelta[0] = dx;
        capturedTouchpadResolvedDelta[1] = dy;
        return capturedTouchpadResolvedDelta;
    }

    private float capturedTouchpadCoordinateScale(MotionEvent event, int axis,
                                                   boolean xAxis) {
        InputDevice device = event.getDevice();
        if (device == null)
            return 0f;
        InputDevice.MotionRange range = device.getMotionRange(
                axis, InputDevice.SOURCE_TOUCHPAD);
        if (range == null)
            range = device.getMotionRange(axis);
        float span = range == null ? 0f : range.getRange();
        int size = xAxis ? host.getPointerViewWidth() : host.getPointerViewHeight();
        return span > 0f && size > 0 ? size / span : 0f;
    }

    private float computePointerScale(float baseSpeed, float speedRatio) {
        if (!pointerAccelEnabled)
            return baseSpeed;
        float scale = 1.0f + (baseSpeed - 1.0f) * (speedRatio / (1.0f + speedRatio));
        return Math.max(0.3f, Math.min(10.0f, scale));
    }

    private void sendCapturedPointerMotion(float dx, float dy, float baseSpeed) {
        if (dx == 0f && dy == 0f)
            return;
        float scale;
        if (captureMouseForced) {
            scale = baseSpeed;
        } else {
            float distance = (float) Math.hypot(dx, dy);
            scale = computePointerScale(baseSpeed, distance / 10.0f);
        }
        movePointerBy(dx * scale, dy * scale);
    }

    private void sendCapturedMouseMotion(float dx, float dy) {
        sendCapturedPointerMotion(dx, dy, evdevMouseSpeed);
    }

    void sendCapturedTouchpadMotion(float dx, float dy) {
        sendCapturedPointerMotion(dx, dy, capturedTouchpadAccel);
    }

    private void sendCapturedTouchpadScrollAxes(MotionEvent event, int historyPos) {
        if (event.getPointerCount() <= 0)
            return;
        Native nativeHandle = host.getNative();
        if (nativeHandle == null)
            return;
        float vScroll = capturedTouchpadAxis(event, MotionEvent.AXIS_VSCROLL, 0, historyPos);
        float hScroll = capturedTouchpadAxis(event, MotionEvent.AXIS_HSCROLL, 0, historyPos);
        if (vScroll != 0f || hScroll != 0f) {
            if (vScroll != 0f)
                nativeHandle.sendMouseScroll(0, -vScroll * 10f);
            if (hScroll != 0f)
                nativeHandle.sendMouseScroll(1, hScroll * 10f);
            return;
        }

        float gestureX = capturedTouchpadAxis(event,
                MotionEvent.AXIS_GESTURE_SCROLL_X_DISTANCE, 0, historyPos);
        float gestureY = capturedTouchpadAxis(event,
                MotionEvent.AXIS_GESTURE_SCROLL_Y_DISTANCE, 0, historyPos);
        float scale = host.getTouchpadScrollScale();
        if (gestureY != 0f)
            nativeHandle.sendMouseScroll(0, gestureY * scale);
        if (gestureX != 0f)
            nativeHandle.sendMouseScroll(1, gestureX * scale);
    }

    private boolean hasCapturedTouchpadScrollAxes(MotionEvent event) {
        if (event.getPointerCount() <= 0)
            return false;
        for (int i = 0; i < event.getHistorySize(); i++) {
            if (capturedTouchpadAxis(event, MotionEvent.AXIS_VSCROLL, 0, i) != 0f
                    || capturedTouchpadAxis(event, MotionEvent.AXIS_HSCROLL, 0, i) != 0f
                    || capturedTouchpadAxis(event,
                            MotionEvent.AXIS_GESTURE_SCROLL_X_DISTANCE, 0, i) != 0f
                    || capturedTouchpadAxis(event,
                            MotionEvent.AXIS_GESTURE_SCROLL_Y_DISTANCE, 0, i) != 0f)
                return true;
        }
        return capturedTouchpadAxis(event, MotionEvent.AXIS_VSCROLL, 0, -1) != 0f
                || capturedTouchpadAxis(event, MotionEvent.AXIS_HSCROLL, 0, -1) != 0f
                || capturedTouchpadAxis(event,
                        MotionEvent.AXIS_GESTURE_SCROLL_X_DISTANCE, 0, -1) != 0f
                || capturedTouchpadAxis(event,
                        MotionEvent.AXIS_GESTURE_SCROLL_Y_DISTANCE, 0, -1) != 0f;
    }

    private static float capturedTouchpadAxis(MotionEvent event, int axis,
                                              int pointerIndex, int historyPos) {
        return historyPos >= 0
                ? event.getHistoricalAxisValue(axis, pointerIndex, historyPos)
                : event.getAxisValue(axis, pointerIndex);
    }

    private static float capturedTouchpadCentroid(MotionEvent event, int historyPos,
                                                  boolean xAxis) {
        int pointerCount = event.getPointerCount();
        if (pointerCount <= 0)
            return 0f;
        float total = 0f;
        for (int i = 0; i < pointerCount; i++) {
            if (historyPos >= 0) {
                total += xAxis ? event.getHistoricalX(i, historyPos)
                        : event.getHistoricalY(i, historyPos);
            } else {
                total += xAxis ? event.getX(i) : event.getY(i);
            }
        }
        return total / pointerCount;
    }

    private void setCapturedTouchpadBaseline(MotionEvent event, int historyPos) {
        capturedTouchpadLastCentroidX = capturedTouchpadCentroid(event, historyPos, true);
        capturedTouchpadLastCentroidY = capturedTouchpadCentroid(event, historyPos, false);
        capturedTouchpadBaselinePointers = event.getPointerCount();
        capturedTouchpadBaselineValid = capturedTouchpadBaselinePointers > 0;
    }
}
