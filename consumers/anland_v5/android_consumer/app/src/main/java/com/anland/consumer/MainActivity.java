package com.anland.consumer;

import android.Manifest;
import android.app.Activity;
import android.app.ActivityManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.hardware.display.DisplayManager;
import android.content.SharedPreferences;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.FrameLayout;

import java.nio.charset.StandardCharsets;

public class MainActivity extends Activity
        implements SurfaceHolder.Callback, ImmersiveMode.Host {
    private static final String TAG = "Anland";
    private static final String KEY_USE_HUD_OVERLAY = "use_hud_overlay";

    private SurfaceView surfaceView;
    private boolean surfaceReady = false;
    private boolean displayFailed;
    private static final String PREFS_NAME = AppSettingsStore.PREFS_NAME;
    private AppSettingsStore settingsStore;
    private DisplaySessionController sessionController;
    private int viewWidth = 0;
    private int viewHeight = 0;
    private static final String KEY_USE_ROOT = AppSettingsStore.KEY_USE_ROOT;
    static final String KEY_TOPAPP = AppSettingsStore.KEY_TOPAPP_SCHEDULING;
    static final String KEY_TOPAPP_STOPS = AppSettingsStore.KEY_TOPAPP_STOPS;
    private static final String KEY_MIC_ENABLED = AppSettingsStore.KEY_MIC_ENABLED;
    private static final String KEY_CAMERA_ENABLED = AppSettingsStore.KEY_CAMERA_ENABLED;
    static final String KEY_SPEAKER_LATENCY_MS = AppSettingsStore.KEY_SPEAKER_LATENCY_MS;
    static final String KEY_MIC_LATENCY_MS = AppSettingsStore.KEY_MIC_LATENCY_MS;
    static final String KEY_AUDIO_KEEPALIVE = AppSettingsStore.KEY_AUDIO_KEEPALIVE;
    private static final int REQ_RECORD_AUDIO = 1001;
    private static final int REQ_CAMERA = 1002;
    private boolean cameraInited = false;
    static final String EXTRA_SOCKET_PATH = "socket_path";
    static final String EXTRA_WINDOW_NAME = "window_name";
    static final String EXTRA_CONTAINER_ID = "container_id";

    private Native getNative() {
        return sessionController != null ? sessionController.getNative() : null;
    }

    private Clipboard getClipboard() {
        return sessionController != null ? sessionController.getClipboard() : null;
    }

    private final InputBridgeController inputBridge = new InputBridgeController(new InputBridgeController.Host() {
        @Override public Native getNative() { return MainActivity.this.getNative(); }
        @Override public View getRootView() { return mRoot; }
        @Override public CapturedPointerController getPointerController() { return pointerController; }
        @Override public DisplaySessionController getSessionController() { return sessionController; }
        @Override public int getViewWidth() { return viewWidth; }
        @Override public int getViewHeight() { return viewHeight; }
        @Override public float getSurfaceOffsetX() { return surfaceOffsetX; }
        @Override public float getSurfaceOffsetY() { return surfaceOffsetY; }
        @Override public float getSurfaceScale() { return surfaceScale; }
        @Override public int getPointerViewWidth() { return pointerViewWidth(); }
        @Override public int getPointerViewHeight() { return pointerViewHeight(); }
        @Override public void relayout() { MainActivity.this.relayout(); }
    });
    // Media audio focus for this window (volume keys + playback priority).
    private AudioManager mAudioManager;
    private AudioFocusRequest mAudioFocusRequest;
    // Title shown in recents / freeform (setTaskDescription); default "anland".
    private String mWindowName = "anland";
    // Live windows keyed by their resolved socket path, so a launch that targets a
    // socket already on screen can focus that window instead of opening a duplicate.
    // Only touched on the main thread (onCreate / onResume / onDestroy).
    private static final java.util.Map<String, MainActivity> sWindowsBySocket =
            new java.util.HashMap<>();
    // The socket path this window is currently registered under in sWindowsBySocket.
    private String mRegisteredSocket = null;
    private static final String KEY_KEEPALIVE_GUIDE_SHOWN = AppSettingsStore.KEY_KEEPALIVE_GUIDE_SHOWN;
    private static final String KEY_AUTO_STRETCH = AppSettingsStore.KEY_AUTO_STRETCH;
    private float surfaceOffsetX = 0f;
    private float surfaceOffsetY = 0f;
    private float surfaceScale = 1f;
    private int mImeBottom = 0;   // last IME bottom inset
    private com.anland.consumer.hud.HudOverlayView mHudOverlay;
    private FrameLayout mRoot;    // content root, host of the HUD overlay
    // Cached "immersive_hud_touch" preference: read once per session instead of
    // once per evdev frame.
    private boolean immersiveHudTouch = ImmersiveMode.DEFAULT_HUD_TOUCH;
    private final GrabbedTouchRouter grabbedTouchRouter = new GrabbedTouchRouter(
            new GrabbedTouchRouter.Host() {
                @Override public boolean isImmersiveHudTouch() { return immersiveHudTouch; }
                @Override public boolean isOverlayControlAt(float x, float y) {
                    return MainActivity.this.isOverlayControlAt(x, y);
                }
                @Override public View getRootView() { return mRoot; }
                @Override public void dispatchTabletMotion(MotionEvent ev) {
                    inputBridge.tabletBridge.handleTabletMotionEvent(ev);
                }
                @Override public void dispatchDesktopTouch(MotionEvent ev) {
                    inputBridge.dispatchDesktopTouch(ev);
                }
            });
    private final KeyInputDispatcher keyDispatcher = new KeyInputDispatcher(
            new KeyInputDispatcher.Host() {
                @Override public Context getContext() { return MainActivity.this; }
                @Override public SharedPreferences getPrefs() {
                    return settingsStore != null ? settingsStore.raw()
                            : getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
                }
                @Override public Native getNative() { return MainActivity.this.getNative(); }
                @Override public ImmersiveInputController getImmersive() { return immersive; }
                @Override public Clipboard getClipboard() { return MainActivity.this.getClipboard(); }
                @Override public com.anland.consumer.hud.HudOverlayView getHudOverlay() {
                    return mHudOverlay;
                }
                @Override public View getRootView() { return mRoot; }
                @Override public void switchSessionIfNeeded() {
                    if (sessionController != null) sessionController.switchSessionIfNeeded();
                }
                @Override public void applyHudVisibility() {
                    MainActivity.this.applyHudVisibility();
                }
                @Override public void releasePointerCaptureFromBack() {
                    pointerController.releasePointerCaptureFromBack();
                }
                @Override public boolean handlePointerCaptureBackKey(KeyEvent event) {
                    return pointerController.handlePointerCaptureBackKey(event);
                }
                @Override public boolean isMouseKeyEvent(KeyEvent event) {
                    return inputBridge.isMouseKeyEvent(event);
                }
                @Override public boolean superOnKeyDown(int keyCode, KeyEvent event) {
                    return MainActivity.super.onKeyDown(keyCode, event);
                }
                @Override public boolean superOnKeyUp(int keyCode, KeyEvent event) {
                    return MainActivity.super.onKeyUp(keyCode, event);
                }
                @Override public void runOnUiThread(Runnable action) {
                    MainActivity.this.runOnUiThread(action);
                }
            });
    private float mDensity = 1f;
    // Layout JSON the current bar was built from; used to detect edits on resume.

    // ADDED: VirtualKeyboardView instance
    private VirtualKeyboardView virtualKeyboardView;

    // ==================== 触摸板相关设置 ====================
    public static final String KEY_TOUCHPAD_MODE = "touchpad_mode";
    public static final String KEY_MOUSE_ACCEL = "mouse_speed"; // 名称仍为 speed，实际控制加速度强度
    public static final String KEY_EVDEV_MOUSE_SPEED = "evdev_mouse_speed";
    public static final float DEFAULT_EVDEV_MOUSE_SPEED = 1.5f;
    // Two-finger scroll tuning, shared by the on-screen and captured touchpads.
    public static final String KEY_SCROLL_SPEED = "scroll_speed";
    public static final String KEY_SCROLL_REVERSE = "scroll_reverse";
    // Multiples of touchSlop; see Touchpad.setGestureThresholds.
    public static final String KEY_SCROLL_THRESHOLD = "touchpad_scroll_threshold";
    public static final String KEY_MOVE_THRESHOLD = "touchpad_move_threshold";
    // Magnifies declined gestures forwarded as touch; see Touchpad.setGestureScale.
    public static final String KEY_GESTURE_SCALE = "touchpad_gesture_scale";
    // Disable pinch (two-finger spread) and three-or-more-finger gestures: they
    // are swallowed instead of being forwarded to the desktop as touch.
    public static final String KEY_DISABLE_MULTI_FINGER_GESTURES =
            "disable_multi_finger_gestures";
    // Physical touchpad tap filtering. The scroll guard is measured from the
    // last scrolling event until the next deliberate tap.
    public static final String KEY_PAD_TAP = "pad_tap";
    public static final String KEY_PAD_SCROLL_GUARD_MS = "pad_scroll_guard_ms";
    // Capture an external mouse/touchpad as a relative pointer so it cannot reach
    // the Android screen edges. This is deliberately opt-in: existing installations
    // keep the old absolute-pointer behaviour until the user enables it.
    public static final String KEY_POINTER_CAPTURE = "pointer_capture";
    public static final String KEY_POINTER_ACCEL = "pointer_acceleration";

    private final CapturedPointerController pointerController = new CapturedPointerController(
            new CapturedPointerController.Host() {
                @Override public Context getContext() { return MainActivity.this; }
                @Override public View getRootView() { return mRoot; }
                @Override public Native getNative() { return MainActivity.this.getNative(); }
                @Override public ImmersiveInputController getImmersive() { return immersive; }
                @Override public int getPointerViewWidth() { return pointerViewWidth(); }
                @Override public int getPointerViewHeight() { return pointerViewHeight(); }
                @Override public float getPointerOriginX() { return pointerOriginX(); }
                @Override public float getPointerOriginY() { return pointerOriginY(); }
                @Override public float getPointerScaleX() { return pointerScaleX(); }
                @Override public float getPointerScaleY() { return pointerScaleY(); }
                @Override public float getTouchpadScrollScale() { return inputBridge.touchpadScrollScale(); }
                @Override public boolean isMouseKeyEvent(KeyEvent event) {
                    return inputBridge.isMouseKeyEvent(event);
                }
                @Override public boolean containsTabletPointer(MotionEvent event) {
                    return TabletBridge.containsTabletPointer(event);
                }
                @Override public void handleTabletMotionEvent(MotionEvent event) {
                    inputBridge.tabletBridge.handleTabletMotionEvent(event);
                }
                @Override public void releaseAllMouseButtons() {
                    inputBridge.releaseAllMouseButtons();
                }
                @Override public void updateMouseButtonStateFromEvent(MotionEvent event) {
                    inputBridge.updateMouseButtonStateFromEvent(event);
                }
                @Override public void updateTouchpadButtonStateFromEvent(MotionEvent event) {
                    inputBridge.updateTouchpadButtonStateFromEvent(event);
                }
                @Override public void resetLastTouchpadBtnPressed() { inputBridge.resetLastTouchpadBtnPressed(); }
                @Override public void runOnUiThread(Runnable action) {
                    MainActivity.this.runOnUiThread(action);
                }
            });

    // Immersive mode: a root helper grabs the physical input devices so nothing
    // reaches Android at all, and their events are replayed onto the desktop
    // through the same paths as the on-screen ones. Off unless the user both
    // enables it in Settings and presses the key they bound to it.
    private ImmersiveInputController immersive;
    private boolean immersiveActive = false;
    private boolean mResumed = false;
    private boolean touchscreenGrabbed;
    // Cached display rotation. A grabbed touchscreen reports in the panel's own
    // fixed frame, so the rotation has to be undone before its coordinates mean
    // anything on screen; reading it per contact would be wasteful.
    private int displayRotation = Surface.ROTATION_0;

    static {
        // Loads the single shared .so backing MainActivity, Native and
        // CameraServices; the last two only declare their natives.
        System.loadLibrary("anland_consumer");
    }
    // Forwards the current display refresh rate to the compositor
    // its RenderLoop. Re-fires on every onDisplayChanged (e.g. 60/90/120 switch).
    private final DisplayManager.DisplayListener displayListener =
        new DisplayManager.DisplayListener() {
            @Override public void onDisplayAdded(int displayId) {}
            @Override public void onDisplayRemoved(int displayId) {}
            @Override public void onDisplayChanged(int displayId) {
                Display d = getDisplay();
                if (d != null && d.getDisplayId() == displayId) {
                    if (sessionController != null) sessionController.pushRefreshRate();
                    updateDisplayRotation();
                }
            }
        };

    /** Keep the cached rotation current; see {@link #displayRotation}. */
    private void updateDisplayRotation() {
        Display d = getDisplay();
        if (d != null)
            displayRotation = d.getRotation();
    }

    // Called from native on_fallback (display lib dropped the connection). Always
    // enqueue the UI work: this can be called inline from push_input_event while a
    // JNI sender holds input_lock, and cancelAll sends back through that same lock.
    // The display transport already has a reconnect path; only close this window
    // after repeated root probes agree that the producer socket is really gone.
    public void onFallback(){
        Log.w(TAG, "display transport fallback");
        lifecycleHandler.post(() -> {
            // The producer connection is gone: every consumer var regresses to 0.
            // The producer resends the current value once it reconnects.
            releaseAllForwardedKeys();
            inputBridge.releaseAllMouseButtons();
            inputBridge.releaseScreenTouches();
            inputBridge.tabletBridge.resetIdentitySession();
            pointerController.resetCaptureMouseForced();
            if (mRoot != null)
                mRoot.post(pointerController::syncPointerCapture);
        });
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            lifecycleHandler.removeCallbacks(delayedFocusStop);
            scheduleAutomaticImmersiveEntry();
            Native n = getNative();
            if (n != null) n.setFocused(true);
            // Automatic immersive entry can happen from onResume() before the
            // window has received its first focus callback. Sync the policy
            // lease (and preferred display mode) whenever focus/resumed state settles.
            syncOplusRefreshRatePolicy();
        } else if (immersive != null && mResumed
                && !immersive.source().isLightweightDirect()) {
            // Focus can flicker during a SurfaceView/display transition. Give the
            // window a short chance to regain focus before releasing input; a real
            // pause still tears the session down in onPause().
            // Keyboard-only mode leaves the touchscreen free and stays active across
            // SystemUI brightness/volume overlays while the activity remains resumed.
            Log.i(TAG, "window focus lost; delaying immersive stop");
            lifecycleHandler.removeCallbacks(delayedFocusStop);
            lifecycleHandler.postDelayed(delayedFocusStop, FOCUS_STOP_DELAY_MS);
        }
        if (!hasFocus) {
            Native n = getNative();
            if (n != null) n.setFocused(false);
            grabbedTouchRouter.cancelOverlayTouches();
            inputBridge.tabletBridge.cancelAll(SystemClock.uptimeMillis());
            inputBridge.releaseAllMouseButtons();
        }
        Clipboard cb = getClipboard();
        if (hasFocus && cb != null) {
            cb.pushClipboard();
        }
        if (mRoot != null) {
            if (hasFocus)
                mRoot.post(pointerController::syncPointerCapture);
            else
                pointerController.releasePointerCapture(false);
        }
    }

    public void onDisplayError(int error) {
        lifecycleHandler.post(() -> {
            if (displayFailed || isFinishing() || isDestroyed())
                return;
            displayFailed = true;
            Log.e(TAG, "HDR display connection rejected: " + error);
            stopNativePipeline();
            View dialogView = android.view.LayoutInflater.from(this).inflate(R.layout.dialog_editorial_info, null);
            ((android.widget.TextView) dialogView.findViewById(R.id.txt_dialog_title)).setText(R.string.hdr_error_title);
            ((android.widget.TextView) dialogView.findViewById(R.id.txt_dialog_message)).setText(
                    error == 1 ? R.string.hdr_error_unsupported : R.string.hdr_error_surface);
            android.widget.Button ok = dialogView.findViewById(R.id.btn_dialog_primary);
            ok.setText(android.R.string.ok);
            android.app.AlertDialog dialog = EditorialUi.showDialog(this, dialogView, 440, 0);
            dialog.setCancelable(false);
            ok.setOnClickListener(v -> {
                dialog.dismiss();
                finish();
            });
        });
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (sessionController != null && sessionController.applyContainerIntent(intent)) {
            sessionController.switchSessionIfNeeded();
        }
    }

    private void detachNativeSurface() {
        inputBridge.tabletBridge.cancelAll(SystemClock.uptimeMillis());
        grabbedTouchRouter.cancelOverlayTouches();
        if (sessionController != null) {
            sessionController.detachNativeSurface();
        }
        inputBridge.tabletBridge.resetIdentitySession();
    }

    private void stopNativePipeline() {
        inputBridge.tabletBridge.cancelAll(SystemClock.uptimeMillis());
        grabbedTouchRouter.cancelOverlayTouches();
        if (sessionController != null) {
            sessionController.stopNativePipeline();
        }
        inputBridge.tabletBridge.resetIdentitySession();
    }

    private final Handler lifecycleHandler = new Handler(Looper.getMainLooper());
    private static final long FOCUS_STOP_DELAY_MS = 750L;
    private static final long SURFACE_STOP_DELAY_MS = 750L;
    private final AutomaticImmersiveEntry automaticImmersive = new AutomaticImmersiveEntry();
    private final Runnable automaticImmersiveEntry = this::tryAutomaticImmersiveEntry;

    private void armAutomaticImmersiveEntry() {
        automaticImmersive.arm(android.os.SystemClock.uptimeMillis());
        scheduleAutomaticImmersiveEntry();
    }

    private void scheduleAutomaticImmersiveEntry() {
        lifecycleHandler.removeCallbacks(automaticImmersiveEntry);
        if (automaticImmersive.canAttempt(mResumed, surfaceReady, hasWindowFocus()))
            lifecycleHandler.post(automaticImmersiveEntry);
    }

    private void tryAutomaticImmersiveEntry() {
        if (!automaticImmersive.canAttempt(mResumed, surfaceReady, hasWindowFocus())
                || immersive == null)
            return;
        boolean completed = immersive.enterAutomatically();
        if (automaticImmersive.retry(completed, android.os.SystemClock.uptimeMillis()))
            lifecycleHandler.postDelayed(automaticImmersiveEntry, 500L);
        else if (!completed)
            Log.w(TAG, "automatic immersive entry: input did not become ready");
    }

    private final Runnable delayedFocusStop = () -> {
        if (!hasWindowFocus() && mResumed && immersive != null) {
            Log.i(TAG, "focus remained lost; stopping immersive input");
            if (immersive.isActive())
                armAutomaticImmersiveEntry();
            immersive.stop();
            releaseAllForwardedKeys();
            releaseScreenTouches();
            OplusRefreshRateLease.release(this);
        }
    };
    private final Runnable delayedSurfaceStop = () -> {
        if (!surfaceReady && mResumed && immersive != null) {
            Log.i(TAG, "surface remained unavailable; stopping immersive input");
            if (immersive.isActive())
                armAutomaticImmersiveEntry();
            immersive.stop();
            releaseAllForwardedKeys();
            releaseScreenTouches();
            OplusRefreshRateLease.release(this);
        }
    };

    // (Re)register this window under its current socket in sWindowsBySocket. A
    // window with no Intent override resolves its socket from the saved pref, which
    // the user can change in Settings, so re-key whenever it may have moved.
    private void registerWindow() {
        if (sessionController == null) return;
        String sock = sessionController.resolveSocketPath();
        if (sock.equals(mRegisteredSocket)) return;
        if (mRegisteredSocket != null)
            sWindowsBySocket.remove(mRegisteredSocket, this);
        sWindowsBySocket.put(sock, this);
        mRegisteredSocket = sock;
    }

    @Override
    protected void attachBaseContext(Context newBase) {
        super.attachBaseContext(LocaleHelper.wrap(newBase));
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        settingsStore = AppSettingsStore.from(this);
        sessionController = new DisplaySessionController(new DisplaySessionController.Host() {
            @Override public Activity getActivity() { return MainActivity.this; }
            @Override public SurfaceView getSurfaceView() { return surfaceView; }
            @Override public boolean isSecondaryWindow() { return MainActivity.this instanceof SecondaryActivity; }
            @Override public boolean isSurfaceReady() { return surfaceReady; }
            @Override public boolean isDisplayFailed() { return displayFailed; }
            @Override public int getViewWidth() { return viewWidth; }
            @Override public int getViewHeight() { return viewHeight; }
            @Override public void setViewSize(int width, int height) {
                viewWidth = width;
                viewHeight = height;
            }
            @Override public void onDisplayRotationNeeded() { updateDisplayRotation(); }
            @Override public void onBeforeReconnect() {
                pointerController.ensurePointerPosition();
                applyCameraState();
                releaseScreenTouches();
                inputBridge.tabletBridge.resetIdentitySession();
            }
            @Override public void onAfterReconnect() {
                applyMicState();
                applyAudioLatency();
                applyAudioKeepalive();
            }
            @Override public void onTouchpadBoundsUpdate() { inputBridge.updateTouchpadBounds(null); }
            @Override public void onWindowRegistrationNeeded() { registerWindow(); }
        }, settingsStore, lifecycleHandler);

        setupMediaAudio();

        // Apply the launch parameters: socket path (overrides the saved pref) and
        // window name (task title). Read them before anything else so the dedup
        // check below sees this window's target socket.
        Intent launch = getIntent();
        if (launch != null) {
            String sock = launch.getStringExtra(EXTRA_SOCKET_PATH);
            if (sock != null && !sock.trim().isEmpty())
                sessionController.setSocketOverride(sock.trim());
            String name = launch.getStringExtra(EXTRA_WINDOW_NAME);
            if (name != null && !name.trim().isEmpty())
                mWindowName = name.trim();
            sessionController.applyContainerIntent(launch);
        }

        // Skip opening a duplicate: if another live window already targets this
        // socket, bring it to the front and drop this (freshly spawned) task.
        MainActivity existing = sWindowsBySocket.get(sessionController.resolveSocketPath());
        if (existing != null && existing != this && !existing.isFinishing()) {
            ActivityManager am = getSystemService(ActivityManager.class);
            if (am != null) am.moveTaskToFront(existing.getTaskId(), 0);
            finishAndRemoveTask();
            return;
        }

        sessionController.bind();
        setTaskDescription(new ActivityManager.TaskDescription(mWindowName));

        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN);
        // Take over inset handling: the IME insets are dispatched to our
        // OnApplyWindowInsetsListener (so we can resize the surface) instead of
        // the system auto-panning the fullscreen window.
        getWindow().setDecorFitsSystemWindows(false);

        surfaceView = new SurfaceView(this);
        // Give the content view an explicit focus target. Pointer-captured events
        // are routed along the focused-view path; the root override below then
        // intercepts them before the focused child handles them.
        surfaceView.setFocusable(true);
        surfaceView.setFocusableInTouchMode(true);

        // Pointer-captured mouse/touchpad events are dispatched by ViewRootImpl to the
        // focused view hierarchy, not to Activity.onGenericMotionEvent(). Intercept
        // them at the root before they are routed to the hidden IME or any overlay;
        // this keeps capture working even while the soft keyboard owns focus.
        FrameLayout root = new FrameLayout(this) {
            @Override
            public boolean dispatchTouchEvent(MotionEvent event) {
                if (!TabletBridge.containsTabletPointer(event))
                    return super.dispatchTouchEvent(event);

                // HUD children otherwise receive stylus DOWN first and can
                // turn it into a mouse click. Route the pen at the window edge,
                // then let only the remaining finger pointers reach the views.
                inputBridge.tabletBridge.handleTabletMotionEvent(event);
                MotionEvent fingers = TabletBridge.filterTabletPointers(event, false);
                if (fingers == null)
                    return true;
                try {
                    if (!super.dispatchTouchEvent(fingers))
                        MainActivity.this.onTouchEvent(fingers);
                    return true;
                } finally {
                    fingers.recycle();
                }
            }

            @Override
            public boolean dispatchGenericMotionEvent(MotionEvent event) {
                if (!TabletBridge.containsTabletPointer(event))
                    return super.dispatchGenericMotionEvent(event);

                // Hover and button samples can be consumed by a HUD child just
                // like touch DOWN; deliver the pen first at the window edge.
                inputBridge.tabletBridge.handleTabletMotionEvent(event);
                MotionEvent fingers = TabletBridge.filterTabletPointers(event, false);
                if (fingers == null)
                    return true;
                try {
                    if (!super.dispatchGenericMotionEvent(fingers))
                        MainActivity.this.onGenericMotionEvent(fingers);
                    return true;
                } finally {
                    fingers.recycle();
                }
            }

            @Override
            public boolean dispatchCapturedPointerEvent(MotionEvent event) {
                if (pointerController.handleCapturedPointerEvent(event))
                    return true;
                return super.dispatchCapturedPointerEvent(event);
            }

            @Override
            public void dispatchPointerCaptureChanged(boolean hasCapture) {
                super.dispatchPointerCaptureChanged(hasCapture);
                inputBridge.onPointerCaptureChanged(hasCapture);
            }
        };
        root.addView(surfaceView, new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT));

        mRoot = root;
        mDensity = getResources().getDisplayMetrics().density;

        SharedPreferences hudPrefs = settingsStore.raw();
        mHudOverlay = new com.anland.consumer.hud.HudOverlayView(this, hudPrefs,
                new com.anland.consumer.hud.HudOverlayView.HudHost() {
            @Override public void sendKey(int action, int evdevCode) {
                Native n = getNative();
                if (n != null) n.sendKey(action, evdevCode);
            }
            @Override public void sendTextInput(byte[] utf8) {
                Native n = getNative();
                if (n != null) n.sendTextInput(utf8);
            }
            @Override public void sendMouseMotion(float dx, float dy) {
                pointerController.sendCapturedTouchpadMotion(dx, dy);
            }
            @Override public void sendMouseButton(int button, boolean pressed) {
                Native n = getNative();
                if (n != null) n.sendMouseButton(button, pressed);
            }

            @Override public void sendMouseScroll(int axis, float value) {
                Native n = getNative();
                if (n != null) n.sendMouseScroll(axis, value);
            }
            @Override public void toggleSystemKeyboard() {
            }
            @Override public void toggleVirtualKeyboard() {
                MainActivity.this.toggleVirtualKeyboard();
            }
            @Override public void openSettings() {
                startActivity(new Intent(MainActivity.this, SettingsActivity.class));
            }
            @Override public void pushClipboardToRemote() {
                keyDispatcher.pushClipboardToRemote();
            }
            @Override public void pullClipboardFromRemote() {
                keyDispatcher.pullClipboardFromRemote();
            }
            @Override public void onLayoutSaved() {
                if (mRoot != null) relayout();
            }
            @Override public boolean isNativeReady() {
                return getNative() != null && surfaceReady;
            }
            @Override public void onEditModeExited() {}
        });
        root.addView(mHudOverlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        mHudOverlay.post(() -> {
            if (mHudOverlay != null) mHudOverlay.rebuildActiveLayout();
        });

        // ADDED: Create VirtualKeyboardView (hidden initially)
        virtualKeyboardView = new VirtualKeyboardView(this);
        virtualKeyboardView.setVisibility(View.GONE);
        // Hiding the keyboard hands the floating layer back to the HUD.
        virtualKeyboardView.setOnDismissListener(this::applyHudVisibility);
        virtualKeyboardView.setOnKeyEventListener(new VirtualKeyboardView.OnKeyEventListener() {
            @Override
            public void onKeyDown(int scanCode) {
                Native n = getNative();
                if (n != null) n.sendKey(0, scanCode);
            }
            @Override
            public void onKeyUp(int scanCode) {
                Native n = getNative();
                if (n != null) n.sendKey(1, scanCode);
            }
            @Override
            public void onTextInput(String text) {
                Native n = getNative();
                if (n != null && text != null && !text.isEmpty()) {
                    n.sendTextInput(text.getBytes(StandardCharsets.UTF_8));
                }
            }
            @Override
            public void onScroll(float dy) {
                Native n = getNative();
                if (n != null) n.sendMouseScroll(0, -dy * 0.5f);
            }
            @Override
            public void onClipboardPush() {
                Clipboard cb = getClipboard();
                if (cb != null && cb.forcePushClipboard()) {
                    EditorialUi.showToast(MainActivity.this, R.string.hud_clip_pushed);
                } else {
                    EditorialUi.showToast(MainActivity.this, R.string.hud_clip_empty);
                }
            }
            @Override
            public void onClipboardPull() {
                Clipboard cb = getClipboard();
                if (cb != null && cb.applyRemoteClipboard()) {
                    EditorialUi.showToast(MainActivity.this, R.string.hud_clip_pulled);
                } else {
                    EditorialUi.showToast(MainActivity.this, R.string.hud_clip_remote_empty);
                }
            }
        });
        // Add to root with no gravity – we will position manually.
        root.addView(virtualKeyboardView, new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.NO_GRAVITY
        ));
        // Reposition the virtual keyboard when the root layout size changes
        // (e.g. freeform / small-window mode resize).
        root.addOnLayoutChangeListener((v, left, top, right, bottom,
                oldLeft, oldTop, oldRight, oldBottom) -> {
            int newW = right - left;
            int newH = bottom - top;
            int oldW = oldRight - oldLeft;
            int oldH = oldBottom - oldTop;
            Log.d("VirtualKeyboard", "root layout changed: " + newW + "x" + newH
                    + " (was " + oldW + "x" + oldH + ")");
            if (newW != oldW || newH != oldH) {
                relayout();
                if (surfaceReady && getNative() != null && surfaceView != null && sessionController != null) {
                    v.post(sessionController::syncScreenSizeToSurface);
                }
                if (virtualKeyboardView != null
                        && virtualKeyboardView.getVisibility() == View.VISIBLE) {
                    positionVirtualKeyboard();
                }
            }
        });
        // Positioning happens lazily the first time the keyboard is shown
        // (see toggleVirtualKeyboard). Positioning it here would spin forever:
        // the view starts GONE and a GONE view is never measured.

        setContentView(root);
        // Establish a focused descendant after attachment so the DecorView routes
        // captured-pointer events through our content root.
        surfaceView.requestFocus();
        surfaceView.getHolder().addCallback(this);

        root.setOnApplyWindowInsetsListener((v, insets) -> {
            applyImeInset(insets);
            return v.onApplyWindowInsets(insets);
        });

        setupFullscreen();
        setupCursorHiding();

        // ===== 加载触摸板设置 =====
        sessionController.switchSessionIfNeeded();
        inputBridge.initTouchpads(this, settingsStore.raw());
        updateDisplayRotation();
        // Never starts a session by itself: the user has to enable it in Settings
        // and press the key they bound to it.
        immersive = new ImmersiveInputController(this);

        // Requesting capture before the window is attached is a no-op. The post
        // below covers the initial attach; onWindowFocusChanged() retries after a
        // focus transition (including returning from Settings).
        root.post(pointerController::syncPointerCapture);

        registerWindow();
        ensureBackgroundWhitelistAndGuide();
    }

    private void ensureBackgroundWhitelistAndGuide() {
        final String pkg = getPackageName();
        Thread worker = new Thread(() -> {
            String quotedPkg = SuCommand.shellQuote(pkg);
            String cmd = "dumpsys deviceidle whitelist +" + quotedPkg
                    + "; cmd appops set " + quotedPkg + " RUN_ANY_IN_BACKGROUND allow"
                    + "; cmd appops set " + quotedPkg + " RUN_IN_BACKGROUND allow";
            SuCommand.CommandResult res = new SuCommand.SuRunner().run(cmd, 4000L);
            if (res.unavailable || res.timedOut || res.exitCode != 0) {
                Log.w(TAG, "su background whitelist failed: exit=" + res.exitCode
                        + " unavail=" + res.unavailable + " err=" + res.stderr);
            } else {
                Log.i(TAG, "su background whitelist applied for " + pkg);
            }
            lifecycleHandler.post(this::maybeShowKeepaliveGuide);
        }, "anland-su-whitelist");
        worker.setDaemon(true);
        worker.start();
    }

    private void maybeShowKeepaliveGuide() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        if (sessionController != null) sessionController.switchSessionIfNeeded();
        if (settingsStore.isKeepaliveGuideShown()) {
            return;
        }
        SettingsActivity.showKeepaliveGuideDialog(this, () ->
                settingsStore.setKeepaliveGuideShown(true));
    }

    // ADDED: Helper to position virtual keyboard at bottom-center
    private void positionVirtualKeyboard() {
        if (virtualKeyboardView == null || mRoot == null) return;
        virtualKeyboardView.updateScreenSize();
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams)
                virtualKeyboardView.getLayoutParams();
        if (lp == null) return;

        if (virtualKeyboardView.isSplitArcMode()) {
            if (lp.width != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.height != FrameLayout.LayoutParams.MATCH_PARENT) {
                lp.width = FrameLayout.LayoutParams.MATCH_PARENT;
                lp.height = FrameLayout.LayoutParams.MATCH_PARENT;
                virtualKeyboardView.setLayoutParams(lp);
            }
            virtualKeyboardView.setTranslationX(0f);
            virtualKeyboardView.setTranslationY(0f);
            return;
        }

        if (lp.width != FrameLayout.LayoutParams.WRAP_CONTENT
                || lp.height != FrameLayout.LayoutParams.WRAP_CONTENT) {
            lp.width = FrameLayout.LayoutParams.WRAP_CONTENT;
            lp.height = FrameLayout.LayoutParams.WRAP_CONTENT;
            virtualKeyboardView.setLayoutParams(lp);
            if (virtualKeyboardView.getVisibility() == View.VISIBLE)
                virtualKeyboardView.post(this::positionVirtualKeyboard);
            return;
        }

        int w = virtualKeyboardView.getMeasuredWidth();
        int h = virtualKeyboardView.getMeasuredHeight();
        if (w <= 0 || h <= 0) {
            // Only retry while the keyboard is actually visible. A GONE view is
            // never measured (width/height stay 0), so reposting unconditionally
            // would re-queue this Runnable on the main thread every frame forever
            // and cause global jank/卡顿 even while the keyboard is hidden.
            if (virtualKeyboardView.getVisibility() == View.VISIBLE) {
                virtualKeyboardView.post(this::positionVirtualKeyboard);
            }
            return;
        }
        // Use the root layout's dimensions instead of DisplayMetrics so that
        // positioning is correct in freeform / small-window mode.
        int parentW = mRoot.getWidth();
        int parentH = mRoot.getHeight();
        if (parentW <= 0 || parentH <= 0) {
            // Root not laid out yet — retry next frame.
            if (virtualKeyboardView.getVisibility() == View.VISIBLE) {
                virtualKeyboardView.post(this::positionVirtualKeyboard);
            }
            return;
        }
        float x = (parentW - w) / 2f;
        float y = parentH - h - Math.round(50 * mDensity);
        // Clamp to visible area.
        x = Math.max(0, Math.min(x, parentW - w));
        y = Math.max(0, Math.min(y, parentH - h));
        virtualKeyboardView.setTranslationX(x);
        virtualKeyboardView.setTranslationY(y);
        Log.d("VirtualKeyboard", "positionVirtualKeyboard: x=" + x + ", y=" + y
                + " parent=" + parentW + "x" + parentH + " view=" + w + "x" + h);
    }

    private void setupFullscreen() {
        WindowInsetsController ctrl = getWindow().getInsetsController();
        if (ctrl != null) {
            ctrl.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
            ctrl.setSystemBarsBehavior(
                WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
        getWindow().getAttributes().layoutInDisplayCutoutMode =
            WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
    }

    private void setupCursorHiding() {
        surfaceView.setPointerIcon(PointerIcon.getSystemIcon(this, PointerIcon.TYPE_NULL));
    }

    /**
     * Everything a {@link Touchpad} produces, for either instance: both act on the
     * same cursor and the same remote.
     *
     * emitMotion is the one difference. A captured pad's cursor comes from its
     * relative axes (see processCapturedTouchpadMotionSample), which are reported in
     * screen pixels and do not depend on the pad's own coordinate range, so that
     * instance's recognized motion is dropped rather than applied twice.
     */
    /** Called from the native event thread when the producer sets a consumer var. */
    public void nativeSetConsumerVar(int var, int value) {
        pointerController.onConsumerVar(var, value);
    }

    private int pointerViewWidth() {
        if (viewWidth > 0)
            return viewWidth;
        if (surfaceView != null && surfaceView.getWidth() > 0)
            return surfaceView.getWidth();
        return mRoot != null ? mRoot.getWidth() : 0;
    }

    private int pointerViewHeight() {
        if (viewHeight > 0)
            return viewHeight;
        if (surfaceView != null && surfaceView.getHeight() > 0)
            return surfaceView.getHeight();
        return mRoot != null ? mRoot.getHeight() : 0;
    }

    private float pointerOriginX() {
        boolean stretch = sessionController == null || sessionController.isAutoStretch();
        return stretch ? 0f : surfaceOffsetX;
    }

    private float pointerOriginY() {
        boolean stretch = sessionController == null || sessionController.isAutoStretch();
        return stretch ? 0f : surfaceOffsetY;
    }

    private float pointerScaleX() {
        int customW = sessionController != null ? sessionController.getCustomScreenWidth() : 0;
        return (customW > 0 && pointerViewWidth() > 0)
                ? (float) customW / pointerViewWidth() : 1.0f;
    }

    private float pointerScaleY() {
        int customH = sessionController != null ? sessionController.getCustomScreenHeight() : 0;
        return (customH > 0 && pointerViewHeight() > 0)
                ? (float) customH / pointerViewHeight() : 1.0f;
    }

    /*
     * Bind hardware/system volume and media audio focus to the MUSIC stream while
     * this window is focused. Without focus, short Linux UI sounds (volume ticks,
     * key clicks) can be throttled or silenced by the audio policy; with
     * STREAM_MUSIC + USAGE_MEDIA the volume keys adjust the media stream and the
     * AAudio output keeps priority alongside music/video playback.
     */
    private void setupMediaAudio() {
        setVolumeControlStream(AudioManager.STREAM_MUSIC);
        mAudioManager = getSystemService(AudioManager.class);
        if (mAudioManager == null)
            return;

        AudioAttributes attrs = new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                .build();
        mAudioFocusRequest = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(attrs)
                .setWillPauseWhenDucked(false)
                .setOnAudioFocusChangeListener(change ->
                        Log.i(TAG, "audio focus change: " + change))
                .build();
    }

    private void requestMediaAudioFocus() {
        if (mAudioManager == null || mAudioFocusRequest == null)
            return;
        int result = mAudioManager.requestAudioFocus(mAudioFocusRequest);
        if (result != AudioManager.AUDIOFOCUS_REQUEST_GRANTED)
            Log.w(TAG, "media audio focus not granted: " + result);
    }

    private void abandonMediaAudioFocus() {
        if (mAudioManager != null && mAudioFocusRequest != null)
            mAudioManager.abandonAudioFocusRequest(mAudioFocusRequest);
    }

    @Override
    protected void onResume() {
        super.onResume();
        mResumed = true;
        // Cached while the screen is up: the immersive routing must never read
        // shared preferences from an evdev frame.
        immersiveHudTouch = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
                .getBoolean(ImmersiveMode.KEY_HUD_TOUCH, ImmersiveMode.DEFAULT_HUD_TOUCH);

        inputBridge.tabletBridge.registerDeviceListener(this, lifecycleHandler);

        requestMediaAudioFocus();

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU
                && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS)
                        != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, 1003);
        }

        // If the user edited the layout JSON in Settings, rebuild the bar so the
        // change takes effect on return to the desktop.

        // Pick up a Keyboard-floating toggle made in Settings: update the bar's
        // backdrop and re-run the layout so the surface margin tracks the new mode.
        refreshHudOverlay();
        if (virtualKeyboardView != null) {
            virtualKeyboardView.refreshKeyboardPreferences();
            if (virtualKeyboardView.getVisibility() == View.VISIBLE)
                virtualKeyboardView.post(this::positionVirtualKeyboard);
        }
        sessionController.switchSessionIfNeeded();
        sessionController.syncDisplayPreferences();
        relayout();

        setupFullscreen();
        DisplayManager dm = getSystemService(DisplayManager.class);
        if (dm != null)
            dm.registerDisplayListener(displayListener, null);
        updateDisplayRotation();
        // Bring the camera service up (or confirm it disabled) BEFORE nativeStart, so
        // the render thread's do_connect() sees a settled camera_service_is_ready()
        // and registers SERVICE_TYPE_CAMERA on the very first connect rather than a
        // later reconnect. Idempotent, so safe to call on every resume.
        applyCameraState();
        if (surfaceReady) {
            int width = surfaceView.getWidth();
            int height = surfaceView.getHeight();
            Native n = getNative();
            if (width > 0 && height > 0 && n != null) {
                viewWidth = width;
                viewHeight = height;
                n.setScreenSize(width, height);
            }
            if (sessionController.getConnectedWidth() != viewWidth
                    || sessionController.getConnectedHeight() != viewHeight) {
                sessionController.cancelPendingReconnect();
                sessionController.reconnectNow(surfaceView.getHolder().getSurface());
            }
            sessionController.pushRefreshRate();
            applyMicState();
            applyAudioLatency();
            applyAudioKeepalive();
        }

        // ===== 重新读取触摸板设置 =====
        inputBridge.setTouchpadMode(settingsStore.isTouchpadMode());
        inputBridge.applyTouchpadPrefs(settingsStore.raw());
        // A manual Back-key release lasts until the next click or lifecycle
        // transition. Returning from Settings starts a fresh capture session.
        pointerController.clearSuppressed();
        if (mRoot != null)
            mRoot.post(pointerController::syncPointerCapture);

        if (immersive != null) {
            armAutomaticImmersiveEntry();
        }

        // The socket pref may have been edited in Settings; keep our dedup key current.
        registerWindow();
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
    }

    @Override
    protected void onPause() {
        super.onPause();
        Log.i(TAG, "onPause: releasing immersive input");
        mResumed = false;
        automaticImmersive.cancel();
        lifecycleHandler.removeCallbacks(automaticImmersiveEntry);
        inputBridge.tabletBridge.cancelAll(SystemClock.uptimeMillis());
        inputBridge.tabletBridge.unregisterDeviceListener();
        lifecycleHandler.removeCallbacks(delayedFocusStop);
        lifecycleHandler.removeCallbacks(delayedSurfaceStop);
        // A session must never outlive the foreground: leaving the input devices
        // grabbed for a window the user has left is how a tablet gets bricked.
        if (immersive != null) immersive.stop();
        OplusRefreshRateLease.release(this);
        // Before the pipeline stops: a key this window forwarded and never saw
        // released has to be lifted, or the desktop holds it until the user
        // presses that key again.
        releaseAllForwardedKeys();
        releaseScreenTouches();
        pointerController.releasePointerCapture(false);
    }

    @Override
    public void onTopResumedActivityChanged(boolean isTopResumedActivity) {
        super.onTopResumedActivityChanged(isTopResumedActivity);
        if (isTopResumedActivity) {
            if (immersive != null && !immersive.isActive()) {
                armAutomaticImmersiveEntry();
            }
            return;
        }
        Log.i(TAG, "lost top resumed activity; releasing immersive input");
        automaticImmersive.cancel();
        lifecycleHandler.removeCallbacks(automaticImmersiveEntry);
        lifecycleHandler.removeCallbacks(delayedFocusStop);
        if (immersive != null) immersive.stop();
        OplusRefreshRateLease.release(this);
        releaseAllForwardedKeys();
        releaseScreenTouches();
        pointerController.releasePointerCapture(false);
    }

    @Override
    protected void onStop() {
        super.onStop();
        // IMEs can pause the activity while remaining visible. Keep the display
        // pipeline alive until the whole window leaves the screen.
        DisplayManager dm = getSystemService(DisplayManager.class);
        if (dm != null)
            dm.unregisterDisplayListener(displayListener);
        detachNativeSurface();
        abandonMediaAudioFocus();
    }

    @Override
    protected void onDestroy() {
        Log.i(TAG, "onDestroy: releasing native and immersive input");
        if (sessionController != null) sessionController.cancelPendingReconnect();
        lifecycleHandler.removeCallbacks(delayedFocusStop);
        lifecycleHandler.removeCallbacks(delayedSurfaceStop);
        mResumed = false;
        automaticImmersive.cancel();
        lifecycleHandler.removeCallbacks(automaticImmersiveEntry);
        abandonMediaAudioFocus();
        inputBridge.tabletBridge.cancelAll(SystemClock.uptimeMillis());
        inputBridge.tabletBridge.unregisterDeviceListener();
        if (immersive != null) immersive.stop();
        OplusRefreshRateLease.release(this);
        // Before the pipeline stops: a key this window forwarded and never saw
        // released has to be lifted, or the desktop holds it until the user
        // presses that key again.
        releaseAllForwardedKeys();
        releaseScreenTouches();
        pointerController.releasePointerCapture(false);
        if (mRegisteredSocket != null) {
            sWindowsBySocket.remove(mRegisteredSocket, this);
            mRegisteredSocket = null;
        }
        // Detach only this Activity's callback reference; wc_core, audio, and camera
        // remain alive in DisplaySessionService for instant hot-restore.
        if (sessionController != null) {
            sessionController.unbind();
        }
        cameraInited = false;
        super.onDestroy();
    }

    /*
     * Bring the camera service up only when the user enabled it AND CAMERA is
     * granted. The native fds/threads are created once and persist across transport
     * restarts, so this is idempotent (guarded by cameraInited). When the toggle is
     * off we never init, so do_connect() never registers SERVICE_TYPE_CAMERA and the
     * producer never sees it. Request the permission if enabled but not yet granted;
     * onRequestPermissionsResult finishes the init.
     */
    private void applyCameraState() {
        boolean want = settingsStore.isCameraEnabled();
        if (!want) {
            if (cameraInited) {
                CameraServices.nativeDestroyCameraService();
                cameraInited = false;
            }
            return;
        }
        if (cameraInited)
            return;
        if (checkSelfPermission(Manifest.permission.CAMERA)
                == PackageManager.PERMISSION_GRANTED) {
            CameraServices.nativeInitCameraService(this);
            cameraInited = true;
        } else {
            requestPermissions(new String[]{Manifest.permission.CAMERA}, REQ_CAMERA);
        }
    }

    private void applyAudioLatency() {
        if (sessionController == null) return;
        sessionController.switchSessionIfNeeded();
        Native n = getNative();
        if (n != null) {
            n.setAudioLatency(settingsStore.getSpeakerLatencyMs(), settingsStore.getMicLatencyMs());
        }
    }

    private void applyAudioKeepalive() {
        if (sessionController == null) return;
        sessionController.switchSessionIfNeeded();
        Native n = getNative();
        if (n != null) {
            n.setAudioKeepalive(settingsStore.isAudioKeepalive());
        }
    }

    private void applyMicState() {
        if (sessionController == null) return;
        sessionController.switchSessionIfNeeded();
        Native n = getNative();
        if (n == null) return;
        boolean want = settingsStore.isMicEnabled();
        if (!want) {
            n.setMicEnabled(false);
            return;
        }
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                == PackageManager.PERMISSION_GRANTED) {
            n.setMicEnabled(true);
        } else {
            requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO},
                               REQ_RECORD_AUDIO);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions,
                                           int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQ_RECORD_AUDIO) {
            boolean granted = grantResults.length > 0
                    && grantResults[0] == PackageManager.PERMISSION_GRANTED;
            Native n = getNative();
            if (n != null) n.setMicEnabled(granted);
        } else if (requestCode == REQ_CAMERA) {
            boolean granted = grantResults.length > 0
                    && grantResults[0] == PackageManager.PERMISSION_GRANTED;
            if (granted && !cameraInited && settingsStore.isCameraEnabled()) {
                CameraServices.nativeInitCameraService(this);
                cameraInited = true;
            }
        }
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        Log.i(TAG, "surfaceChanged: " + width + "x" + height);
        lifecycleHandler.removeCallbacks(delayedSurfaceStop);
        viewWidth = width;
        viewHeight = height;
        Native n = getNative();
        if (width > 0 && height > 0 && n != null)
            n.setScreenSize(width, height);
        updateDisplayRotation();
        pointerController.ensurePointerPosition();
        surfaceReady = true;
        if (sessionController != null) {
            sessionController.scheduleReconnect(holder);
        }
        scheduleAutomaticImmersiveEntry();

        // ===== 更新屏幕尺寸并重置平滑状态 =====
        inputBridge.updateTouchpadBounds(null);
        if (mRoot != null) {
            mRoot.post(pointerController::syncPointerCapture);
            if (sessionController != null) {
                mRoot.postDelayed(sessionController::syncScreenSizeToSurface, 500L);
            }
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        Log.i(TAG, "surfaceDestroyed: delaying immersive teardown");
        surfaceReady = false;
        if (mResumed && immersive != null) {
            lifecycleHandler.removeCallbacks(delayedSurfaceStop);
            lifecycleHandler.postDelayed(delayedSurfaceStop, SURFACE_STOP_DELAY_MS);
        } else {
            if (immersive != null) immersive.stop();
            OplusRefreshRateLease.release(this);
            releaseAllForwardedKeys();
            releaseScreenTouches();
        }
        pointerController.releasePointerCapture(false);
        detachNativeSurface();
    }

    @Override
    public void onConfigurationChanged(android.content.res.Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        updateDisplayRotation();
        setupFullscreen();
        if (mRoot != null) {
            mRoot.post(() -> {
                WindowInsets insets = mRoot.getRootWindowInsets();
                if (insets != null)
                    applyImeInset(insets);
                else
                    relayout();
                inputBridge.updateTouchpadBounds(null);
                if (mHudOverlay != null)
                    mHudOverlay.rebuildActiveLayout();
                if (virtualKeyboardView != null)
                    virtualKeyboardView.updateScreenSize();
                if (virtualKeyboardView != null
                        && virtualKeyboardView.getVisibility() == View.VISIBLE) {
                    positionVirtualKeyboard();
                }
            });
            if (sessionController != null) {
                mRoot.postDelayed(sessionController::syncScreenSizeToSurface, 400L);
            }
        } else {
            relayout();
        }
    }

    @Override
    public void onMultiWindowModeChanged(boolean isInMultiWindowMode,
                                         android.content.res.Configuration newConfig) {
        super.onMultiWindowModeChanged(isInMultiWindowMode, newConfig);
        if (!isInMultiWindowMode) {
            setupFullscreen();
        }
        if (mRoot != null) {
            mRoot.post(() -> {
                WindowInsets insets = mRoot.getRootWindowInsets();
                if (insets != null)
                    applyImeInset(insets);
                else
                    relayout();
            });
            if (sessionController != null) {
                mRoot.postDelayed(sessionController::syncScreenSizeToSurface, 200L);
            }
        } else {
            relayout();
        }
    }

    // Shrink the surface to the area above the soft keyboard by giving it a
    // bottom margin. The size change flows through
    // surfaceChanged -> nativeStart and the producer's resize path, so the
    // focused window relayouts into the upper region instead of hiding behind
    // the keyboard. Reset when the IME goes away.
    private void applyImeInset(WindowInsets insets) {
        int newImeBottom = insets.getInsets(WindowInsets.Type.ime()).bottom;
        boolean imeVisible = newImeBottom > 0;
        boolean wasImeVisible = mImeBottom > 0;
    
        mImeBottom = newImeBottom;
        // The HUD is a floating layer: it deliberately does NOT follow the IME,
        // so its controls stay where the user placed them.
        if (mHudOverlay != null) {
            mHudOverlay.applySystemInsets(insets);
        }
    
        relayout();
    }

    private void refreshHudOverlay() {
        if (mHudOverlay == null) return;
        mHudOverlay.loadProfile();
        mHudOverlay.rebuildActiveLayout();
        applyHudVisibility();
    }

    /**
     * The floating keyboard gets its own HUD layer instead of burying the main
     * one: while the keyboard is up the overlay switches to the keyboard layout,
     * which holds whatever the user put next to the keys (modifiers, arrows, …)
     * and is empty until they add something.
     */
    private void applyHudVisibility() {
        if (mHudOverlay == null) return;
        boolean keyboardUp = virtualKeyboardView != null
                && virtualKeyboardView.getVisibility() == View.VISIBLE;
        if (sessionController != null) sessionController.switchSessionIfNeeded();
        boolean wantHud = settingsStore.isUseHudOverlay();
        mHudOverlay.setLayer(keyboardUp
                ? com.anland.consumer.hud.HudOverlayView.LAYER_KEYBOARD
                : com.anland.consumer.hud.HudOverlayView.LAYER_HUD);
        int next = wantHud ? View.VISIBLE : View.GONE;
        if (next == View.GONE && mHudOverlay.getVisibility() != View.GONE) {
            grabbedTouchRouter.cancelOverlayTouches();
        }
        mHudOverlay.setVisibility(next);
    }

    private void relayout() {
        if (surfaceView == null) return;
        int target = mImeBottom;
        boolean stretch = sessionController == null || sessionController.isAutoStretch();

        FrameLayout.LayoutParams lp =
            (FrameLayout.LayoutParams) surfaceView.getLayoutParams();

        if (stretch) {
            boolean changed = lp.width != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.height != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.gravity != Gravity.NO_GRAVITY
                    || lp.leftMargin != 0
                    || lp.topMargin != 0
                    || lp.bottomMargin != target;
            lp.width = FrameLayout.LayoutParams.MATCH_PARENT;
            lp.height = FrameLayout.LayoutParams.MATCH_PARENT;
            lp.gravity = Gravity.NO_GRAVITY;
            lp.leftMargin = 0;
            lp.topMargin = 0;
            lp.bottomMargin = target;
            surfaceOffsetX = 0f;
            surfaceOffsetY = 0f;
            surfaceScale = 1f;
            if (changed) {
                surfaceView.setLayoutParams(lp);
            }
        } else {
            adjustSurfaceViewLayout(lp, target);
        }
    }

    private void adjustSurfaceViewLayout(FrameLayout.LayoutParams lp, int bottomMargin) {
        int customW = sessionController != null ? sessionController.getCustomScreenWidth() : 0;
        int customH = sessionController != null ? sessionController.getCustomScreenHeight() : 0;
        if (customW <= 0 || customH <= 0 || mRoot == null) {
            boolean changed = lp.width != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.height != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.gravity != Gravity.NO_GRAVITY
                    || lp.leftMargin != 0
                    || lp.topMargin != 0
                    || lp.bottomMargin != bottomMargin;
            lp.width = FrameLayout.LayoutParams.MATCH_PARENT;
            lp.height = FrameLayout.LayoutParams.MATCH_PARENT;
            lp.gravity = Gravity.NO_GRAVITY;
            lp.leftMargin = 0;
            lp.topMargin = 0;
            lp.bottomMargin = bottomMargin;
            if (changed) {
                surfaceView.setLayoutParams(lp);
            }
            surfaceOffsetX = 0f;
            surfaceOffsetY = 0f;
            surfaceScale = 1f;
            return;
        }

        int parentW = mRoot.getWidth();
        int parentH = mRoot.getHeight();
        if (parentW <= 0 || parentH <= 0) {
            mRoot.post(this::relayout);
            return;
        }
        int availH = Math.max(1, parentH - bottomMargin);

        float customRatio = (float) customW / customH;
        float screenRatio = (float) parentW / availH;

        int surfaceW, surfaceH;
        if (customRatio > screenRatio) {
            surfaceW = parentW;
            surfaceH = Math.max(1, (int) (parentW / customRatio));
        } else {
            surfaceH = availH;
            surfaceW = Math.max(1, (int) (availH * customRatio));
        }

        boolean changed = lp.width != surfaceW
                || lp.height != surfaceH
                || lp.gravity != Gravity.CENTER
                || lp.leftMargin != 0
                || lp.topMargin != 0
                || lp.bottomMargin != bottomMargin;
        lp.width = surfaceW;
        lp.height = surfaceH;
        lp.gravity = Gravity.CENTER;
        lp.leftMargin = 0;
        lp.topMargin = 0;
        lp.bottomMargin = bottomMargin;
        if (changed) {
            surfaceView.setLayoutParams(lp);
        }

        surfaceOffsetX = (parentW - surfaceW) / 2f;
        surfaceOffsetY = (availH - surfaceH) / 2f;
        surfaceScale = (float) surfaceW / customW;
    }

    private void toggleVirtualKeyboard() {
        if (virtualKeyboardView == null) return;
        if (virtualKeyboardView.getVisibility() == View.VISIBLE) {
            virtualKeyboardView.hideWithAnimation(null);
            return;
        }

        virtualKeyboardView.updateScreenSize();
        virtualKeyboardView.bringToFront();
        positionVirtualKeyboard();
        virtualKeyboardView.showWithAnimation();
        applyHudVisibility();

        InputMethodManager imm = getSystemService(InputMethodManager.class);
        if (imm != null && getCurrentFocus() != null) {
            imm.hideSoftInputFromWindow(getCurrentFocus().getWindowToken(), 0);
        }
    }

    // ---- ImmersiveMode.Host ----
    //
    // Immersive mode replays grabbed devices through the paths the on-screen
    // input already uses, so touchpad mode, the pointer sensitivity and the
    // gesture tuning apply to it without any of it being reimplemented.

    @Override
    public Context context() {
        return this;
    }

    @Override
    public int outputWidth() {
        return pointerViewWidth();
    }

    @Override
    public int outputHeight() {
        return pointerViewHeight();
    }

    /** The panel's current rate, for the session's telemetry line. */
    @Override
    public float displayRefreshHz() {
        Display d = getDisplay();
        return d != null ? d.getRefreshRate() : 0f;
    }

    // Letterboxed output starts at the surface's centering offset, the same
    // origin the virtual cursor is clamped to.
    @Override
    public float outputOriginX() {
        return pointerOriginX();
    }

    @Override
    public float outputOriginY() {
        return pointerOriginY();
    }

    @Override
    public int displayRotation() {
        return displayRotation;
    }

    /**
     * A frame from the grabbed touchscreen, already in view pixels. This is the
     * non-mouse branch of {@link #onTouchEvent} verbatim, which is the point:
     * with touchpad mode on the finger drives the cursor relatively, with it off
     * the touch maps straight onto the desktop.
     */
    @Override
    public void onGrabbedTouch(MotionEvent ev) {
        if (getNative() == null)
            return;
        grabbedTouchRouter.routeGrabbedTouch(ev);
    }

    @Override
    public void onEvdevTabletSample(int helperDevice, EvdevTabletState.Sample sample,
                                   float viewX, float viewY) {
        inputBridge.tabletBridge.onEvdevTabletSample(helperDevice, sample, viewX, viewY);
    }

    @Override
    public void cancelEvdevTabletDevice(int helperDevice, long timeMsec) {
        inputBridge.tabletBridge.cancelEvdevTabletDevice(helperDevice, timeMsec);
    }

    @Override
    public void cancelEvdevTabletTools(long timeMsec) {
        inputBridge.tabletBridge.cancelEvdevTabletTools(timeMsec);
    }

    private boolean isOverlayControlAt(float x, float y) {
        if (mHudOverlay != null && mHudOverlay.isControlAt(x, y)) return true;
        View kb = virtualKeyboardView;
        return kb != null && kb.getVisibility() == View.VISIBLE
                && x >= kb.getX() && y >= kb.getY()
                && x < kb.getX() + kb.getWidth() && y < kb.getY() + kb.getHeight();
    }

    @Override
    public void onTouchscreenGrabChanged(boolean grabbed) {
        if (touchscreenGrabbed == grabbed)
            return;
        inputBridge.tabletBridge.cancelAll(SystemClock.uptimeMillis());
        // The Android contact ids and the helper's slots belong to different
        // streams. End the old stream before accepting any of the new one.
        releaseScreenTouches();
        touchscreenGrabbed = grabbed;
    }

    private void releaseScreenTouches() {
        grabbedTouchRouter.cancelOverlayTouches();
        inputBridge.releaseScreenTouches();
    }

    @Override
    public Touchpad newGrabbedPad() {
        Touchpad pad = inputBridge.newGrabbedPad(this, getSharedPreferences(PREFS_NAME, MODE_PRIVATE));
        pad.setOutputSize(pointerViewWidth(), pointerViewHeight());
        return pad;
    }

    @Override
    public void movePointerRelative(float dx, float dy, float speedCountsPerSecond) {
        if (dx == 0f && dy == 0f)
            return;
        float density = Math.max(1.0f, getResources().getDisplayMetrics().density);
        pointerController.movePointerRelative(dx, dy, speedCountsPerSecond, density);
    }

    @Override
    public void sendKey(int action, int evdev) {
        Native n = getNative();
        if (n != null)
            n.sendKey(action, evdev);
    }

    @Override
    public void sendMouseButton(int button, boolean pressed) {
        Native n = getNative();
        if (n != null)
            n.sendMouseButton(button, pressed);
    }

    @Override
    public void sendMouseScroll(int axis, float value) {
        Native n = getNative();
        if (n != null)
            n.sendMouseScroll(axis, value);
    }

    @Override
    public void onImmersiveChanged(boolean active) {
        inputBridge.tabletBridge.cancelAll(SystemClock.uptimeMillis());
        immersiveActive = active;
        if (active) {
            automaticImmersive.cancel();
            lifecycleHandler.removeCallbacks(automaticImmersiveEntry);
            immersiveHudTouch = settingsStore.isImmersiveHudTouch();
            pointerController.releasePointerCapture(false);
            syncOplusRefreshRatePolicy();
        } else {
            syncOplusRefreshRatePolicy();
            grabbedTouchRouter.cancelOverlayTouches();
            if (mRoot != null)
                mRoot.post(pointerController::syncPointerCapture);
        }
    }

    private void syncOplusRefreshRatePolicy() {
        if (sessionController != null) {
            sessionController.syncOplusRefreshRatePolicy(
                    immersiveActive, mResumed, hasWindowFocus());
        }
    }

    // ================================================================
    // Route touchscreen gestures and ordinary (non-captured) mouse events.
    // ================================================================
    @Override
    public boolean onTouchEvent(MotionEvent event) {
        return inputBridge.handleTouchEventFromActivity(event, touchscreenGrabbed);
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent event) {
        if (inputBridge.handleGenericMotionEventFromActivity(event)) {
            return true;
        }
        return super.onGenericMotionEvent(event);
    }

    @Override
    public void onLocalShortcut(int action) {
        keyDispatcher.onLocalShortcut(action);
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        return keyDispatcher.onKeyDown(keyCode, event);
    }

    @Override
    public void onBackPressed() {
        keyDispatcher.onBackPressed();
    }

    private void releaseAllForwardedKeys() {
        keyDispatcher.releaseAllForwardedKeys();
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        return keyDispatcher.onKeyUp(keyCode, event);
    }

    /** Effective button bitmask, correcting PRESS/RELEASE actions against getButtonState. */
    static int effectiveButtonState(MotionEvent event) {
        int buttonState = event.getButtonState();
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_BUTTON_PRESS)
            buttonState |= event.getActionButton();
        else if (action == MotionEvent.ACTION_BUTTON_RELEASE)
            buttonState &= ~event.getActionButton();
        return buttonState;
    }

    public void releaseForwardedKeys() {
        releaseAllForwardedKeys();
    }
}
