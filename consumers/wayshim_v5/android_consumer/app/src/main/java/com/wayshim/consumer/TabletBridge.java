package com.wayshim.consumer;

import android.content.Context;
import android.hardware.input.InputManager;
import android.os.Handler;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.MotionEvent;

import java.util.Arrays;

/**
 * Translates Android stylus/eraser MotionEvents and root-grabbed evdev tablet
 * samples into {@link TabletInput} frames, and filters stylus pointers out of
 * multi-touch streams before they reach {@link Touchpad}.
 */
final class TabletBridge {
    interface Host {
        Native getNative();
        float[] convertToNativeCoords(float x, float y);
        void dispatchScreenTouchpad(MotionEvent event);
    }

    private static final int MAX_RAW_TABLET_DEVICES = 32;

    private final Host host;
    private final TabletInput tabletInput;
    private final InputManager.InputDeviceListener deviceListener;
    private InputManager inputManager;
    private boolean deviceListenerRegistered;
    private final int[] rawTabletDeviceIds = new int[MAX_RAW_TABLET_DEVICES];
    private int nextRawTabletDeviceId = 1;

    TabletBridge(Host host) {
        this.host = host;
        this.tabletInput = new TabletInput(frame -> {
            Native nativeHandle = host.getNative();
            if (nativeHandle != null) {
                nativeHandle.sendTabletSample(frame.toolId, frame.toolType, frame.capabilities,
                        frame.deviceId, frame.x, frame.y, frame.pressure,
                        frame.tiltX, frame.tiltY, frame.distance,
                        frame.flags, frame.buttons, frame.timeMsec);
            }
        });
        this.deviceListener = new InputManager.InputDeviceListener() {
            @Override public void onInputDeviceAdded(int deviceId) { }

            @Override public void onInputDeviceRemoved(int deviceId) {
                tabletInput.cancelDevice(deviceId, SystemClock.uptimeMillis());
            }

            @Override public void onInputDeviceChanged(int deviceId) {
                tabletInput.cancelDevice(deviceId, SystemClock.uptimeMillis());
            }
        };
    }

    void registerDeviceListener(Context context, Handler handler) {
        if (inputManager == null) {
            inputManager = context.getSystemService(InputManager.class);
        }
        if (inputManager != null && !deviceListenerRegistered) {
            inputManager.registerInputDeviceListener(deviceListener, handler);
            deviceListenerRegistered = true;
        }
    }

    void unregisterDeviceListener() {
        if (inputManager != null && deviceListenerRegistered) {
            inputManager.unregisterInputDeviceListener(deviceListener);
            deviceListenerRegistered = false;
        }
    }

    void cancelAll(long timeMsec) {
        tabletInput.cancelAll(timeMsec);
    }

    void resetIdentitySession() {
        tabletInput.resetSession();
        Arrays.fill(rawTabletDeviceIds, 0);
        nextRawTabletDeviceId = 1;
    }

    private int rawTabletDeviceId(int helperDevice) {
        // Android InputDevice ids are nonnegative. Allocate a new high-bit id
        // when the helper reuses a slot for a hotplugged physical device.
        if (helperDevice < 0 || helperDevice >= rawTabletDeviceIds.length)
            return 0x80000000 | (helperDevice & 0x7fffffff);
        if (rawTabletDeviceIds[helperDevice] == 0) {
            if (nextRawTabletDeviceId <= 0)
                return 0;
            rawTabletDeviceIds[helperDevice] = 0x80000000 | nextRawTabletDeviceId++;
        }
        return rawTabletDeviceIds[helperDevice];
    }

    void onEvdevTabletSample(int helperDevice, EvdevTabletState.Sample sample,
                             float viewX, float viewY) {
        if (host.getNative() == null || sample == null)
            return;
        float[] nativeCoords = host.convertToNativeCoords(viewX, viewY);
        tabletInput.update(new TabletInput.Sample(rawTabletDeviceId(helperDevice),
                sample.pointerId, sample.toolType, sample.capabilities,
                nativeCoords[0], nativeCoords[1], sample.pressure,
                sample.tiltX, sample.tiltY, sample.distance,
                sample.proximity, sample.tipDown, sample.tipState, false,
                sample.buttons, sample.timeMsec));
    }

    void cancelEvdevTabletDevice(int helperDevice, long timeMsec) {
        if (helperDevice < 0 || helperDevice >= rawTabletDeviceIds.length)
            return;
        int deviceId = rawTabletDeviceIds[helperDevice];
        if (deviceId != 0)
            tabletInput.cancelDevice(deviceId, timeMsec);
        rawTabletDeviceIds[helperDevice] = 0;
    }

    void cancelEvdevTabletTools(long timeMsec) {
        for (int deviceId : rawTabletDeviceIds) {
            if (deviceId != 0)
                tabletInput.cancelDevice(deviceId, timeMsec);
        }
    }

    static boolean isTabletTool(int toolType) {
        return toolType == MotionEvent.TOOL_TYPE_STYLUS
                || toolType == MotionEvent.TOOL_TYPE_ERASER;
    }

    static boolean containsTabletPointer(MotionEvent event) {
        for (int i = 0; i < event.getPointerCount(); i++) {
            if (isTabletTool(event.getToolType(i)))
                return true;
        }
        return false;
    }

    /** Convert every pen pointer, including historical samples, without mouse emulation. */
    void handleTabletMotionEvent(MotionEvent event) {
        int action = event.getActionMasked();
        long eventTime = event.getEventTime();
        if (action == MotionEvent.ACTION_CANCEL) {
            tabletInput.cancelDevice(event.getDeviceId(), eventTime);
            return;
        }
        if (!containsTabletPointer(event))
            return;

        int capabilities = tabletCapabilities(event);
        int buttons = tabletButtons(event);
        if (action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_HOVER_MOVE) {
            for (int history = 0; history < event.getHistorySize(); history++) {
                long time = event.getHistoricalEventTime(history);
                for (int pointer = 0; pointer < event.getPointerCount(); pointer++) {
                    if (isTabletTool(event.getToolType(pointer)))
                        sendTabletPointerSample(event, pointer, history, capabilities,
                                buttons, action, time);
                }
            }
        }
        for (int pointer = 0; pointer < event.getPointerCount(); pointer++) {
            if (isTabletTool(event.getToolType(pointer)))
                sendTabletPointerSample(event, pointer, -1, capabilities,
                        buttons, action, eventTime);
        }
    }

    void dispatchTouchpadWithoutTablet(MotionEvent event) {
        if (!containsTabletPointer(event) || event.getActionMasked() == MotionEvent.ACTION_CANCEL) {
            host.dispatchScreenTouchpad(event);
            return;
        }
        MotionEvent fingers = filterTabletPointers(event, false);
        if (fingers == null)
            return;
        try {
            host.dispatchScreenTouchpad(fingers);
        } finally {
            fingers.recycle();
        }
    }

    /** Makes a well-formed event for one tool class while preserving batched samples. */
    static MotionEvent filterTabletPointers(MotionEvent source, boolean keepTablet) {
        int buttonMask = keepTablet
                ? ~0
                : ~(MotionEvent.BUTTON_STYLUS_PRIMARY | MotionEvent.BUTTON_STYLUS_SECONDARY);
        return MotionEventFilter.filterPointers(
                source,
                (ev, idx) -> isTabletTool(ev.getToolType(idx)) == keepTablet,
                true,
                buttonMask);
    }

    private void sendTabletPointerSample(MotionEvent event, int pointer, int history,
                                         int capabilities, int buttons, int action,
                                         long timeMsec) {
        int tool = event.getToolType(pointer) == MotionEvent.TOOL_TYPE_ERASER
                ? TabletInput.TOOL_ERASER : TabletInput.TOOL_PEN;
        boolean current = history < 0;
        int actionIndex = event.getActionIndex();
        float pressure = normalizedTabletAxis(event, MotionEvent.AXIS_PRESSURE,
                pointer, history);
        boolean hoveringAction = action == MotionEvent.ACTION_HOVER_ENTER
                || action == MotionEvent.ACTION_HOVER_MOVE
                || action == MotionEvent.ACTION_HOVER_EXIT;
        boolean tipDown = !hoveringAction && pressure > 0f;
        if (current && pointer == actionIndex) {
            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN)
                tipDown = true;
            else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP)
                tipDown = false;
        }
        boolean proximity = !(current && pointer == actionIndex
                && action == MotionEvent.ACTION_HOVER_EXIT);
        int sampleButtons = proximity ? buttons : 0;

        float x = current ? event.getX(pointer) : event.getHistoricalX(pointer, history);
        float y = current ? event.getY(pointer) : event.getHistoricalY(pointer, history);
        float[] nativeCoords = host.convertToNativeCoords(x, y);

        float tiltX = 0f;
        float tiltY = 0f;
        if ((capabilities & TabletInput.CAP_TILT) != 0) {
            float tilt = tabletAxis(event, MotionEvent.AXIS_TILT, pointer, history);
            float orientation = tabletAxis(event, MotionEvent.AXIS_ORIENTATION, pointer, history);
            float[] projected = TabletInput.projectTilt(tilt, orientation);
            tiltX = projected[0];
            tiltY = projected[1];
        }
        float distance = (capabilities & TabletInput.CAP_DISTANCE) != 0
                ? normalizedTabletAxis(event, MotionEvent.AXIS_DISTANCE, pointer, history) : 0f;

        int tipState = TabletInput.TIP_STATE_UNKNOWN;
        if (hoveringAction)
            tipState = TabletInput.TIP_STATE_UP;
        else if (current && pointer == actionIndex
                && (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN))
            tipState = TabletInput.TIP_STATE_DOWN;
        else if (current && pointer == actionIndex
                && (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP))
            tipState = TabletInput.TIP_STATE_UP;

        tabletInput.update(new TabletInput.Sample(event.getDeviceId(), event.getPointerId(pointer),
                tool, capabilities, nativeCoords[0], nativeCoords[1], pressure,
                tiltX, tiltY, distance, proximity, tipDown, tipState,
                false, sampleButtons, timeMsec));
    }

    private static int tabletButtons(MotionEvent event) {
        int state = event.getButtonState();
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_BUTTON_PRESS)
            state |= event.getActionButton();
        else if (action == MotionEvent.ACTION_BUTTON_RELEASE)
            state &= ~event.getActionButton();
        int buttons = 0;
        if ((state & MotionEvent.BUTTON_STYLUS_PRIMARY) != 0)
            buttons |= TabletInput.BUTTON_PRIMARY;
        if ((state & MotionEvent.BUTTON_STYLUS_SECONDARY) != 0)
            buttons |= TabletInput.BUTTON_SECONDARY;
        return buttons;
    }

    private static int tabletCapabilities(MotionEvent event) {
        int capabilities = 0;
        if (tabletMotionRange(event, MotionEvent.AXIS_PRESSURE) != null)
            capabilities |= TabletInput.CAP_PRESSURE;
        if (tabletMotionRange(event, MotionEvent.AXIS_TILT) != null
                && tabletMotionRange(event, MotionEvent.AXIS_ORIENTATION) != null)
            capabilities |= TabletInput.CAP_TILT;
        if (tabletMotionRange(event, MotionEvent.AXIS_DISTANCE) != null)
            capabilities |= TabletInput.CAP_DISTANCE;
        return capabilities;
    }

    private static InputDevice.MotionRange tabletMotionRange(MotionEvent event, int axis) {
        InputDevice device = event.getDevice();
        if (device == null)
            return null;
        InputDevice.MotionRange range = device.getMotionRange(axis, event.getSource());
        return range != null ? range : device.getMotionRange(axis);
    }

    private static float tabletAxis(MotionEvent event, int axis, int pointer, int history) {
        return history < 0 ? event.getAxisValue(axis, pointer)
                : event.getHistoricalAxisValue(axis, pointer, history);
    }

    private static float normalizedTabletAxis(MotionEvent event, int axis, int pointer,
                                              int history) {
        float value = tabletAxis(event, axis, pointer, history);
        InputDevice.MotionRange range = tabletMotionRange(event, axis);
        if (range != null && range.getMax() > range.getMin())
            value = (value - range.getMin()) / (range.getMax() - range.getMin());
        return Float.isFinite(value) ? Math.max(0f, Math.min(1f, value)) : 0f;
    }
}
