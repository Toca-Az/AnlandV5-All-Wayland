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
import android.util.DisplayMetrics;   // ADDED

import com.anland.consumer.theme.M3;

import java.nio.charset.StandardCharsets;

public class MainActivity extends Activity
        implements SurfaceHolder.Callback, ImmersiveMode.Host {
    private static final String TAG = "Anland";
    private static final String KEY_USE_HUD_OVERLAY = "use_hud_overlay";

    private SurfaceView surfaceView;
    private boolean surfaceReady = false;
    private boolean displayFailed;
    // System-clipboard bridge; also the target for the native clipboard callbacks.
    private Clipboard clipboard;
    private static final String PREFS_NAME = "anland_settings";
    private int customScreenWidth = 0;
    private int customScreenHeight = 0;
    private int viewWidth = 0;
    private int viewHeight = 0;
    private static final long RECONNECT_DEBOUNCE_MS = 350L;
    private static final long RECONNECT_COOLDOWN_MS = 1200L;
    private Runnable pendingReconnect;
    private long lastReconnectTimeMs;
    private int connectedW;
    private int connectedH;
    private static final String KEY_SOCKET_PATH = "socket_path";
    private static final String KEY_USE_ROOT = "use_root";
    static final String KEY_TOPAPP = "topapp_scheduling";
    static final String KEY_TOPAPP_STOPS = "topapp_stops";
    private static final String KEY_MIC_ENABLED = "mic_enabled";
    private static final String KEY_CAMERA_ENABLED = "camera_enabled";
    // Latency presets in ms; 0 = engine default. Shared with SettingsActivity.
    static final String KEY_SPEAKER_LATENCY_MS = "speaker_latency_ms";
    static final String KEY_MIC_LATENCY_MS = "mic_latency_ms";
    // Audio keep-alive toggle. Shared with SettingsActivity.
    static final String KEY_AUDIO_KEEPALIVE = "audio_keepalive";
    private static final int REQ_RECORD_AUDIO = 1001;
    private static final int REQ_CAMERA = 1002;
    // Camera service fds/threads are created once and persist across reconnects;
    // this guards that one-time init (see applyCameraState).
    private boolean cameraInited = false;
    private String getDefaultSocketPath() {
        return new java.io.File(getCacheDir(), "wayland-0").getAbsolutePath();
    }
    // Multi-instance launch parameters. A secondary window is started with these
    // Intent extras (see SecondaryActivity / SettingsActivity); the launcher icon
    // starts MainActivity with none, i.e. the default socket and window name "anland".
    static final String EXTRA_SOCKET_PATH = "socket_path";
    static final String EXTRA_WINDOW_NAME = "window_name";
    static final String EXTRA_CONTAINER_ID = "container_id";
    // This window's own native transport instance (hosted by DisplaySessionService).
    private Native mNative;
    private String mBoundSocketPath;
    private DisplaySessionService mSessionService;
    private boolean mSessionBound = false;
    private final Runnable mSessionStateListener = () -> {
        if (mSessionService != null && !(MainActivity.this instanceof SecondaryActivity)) {
            switchSessionIfNeeded();
        }
    };
    private final android.content.ServiceConnection mSessionConnection =
            new android.content.ServiceConnection() {
                @Override
                public void onServiceConnected(android.content.ComponentName name,
                                               android.os.IBinder service) {
                    if (isFinishing() || isDestroyed()) {
                        return;
                    }
                    mSessionService = ((DisplaySessionService.LocalBinder) service).getService();
                    mSessionService.addSessionStateListener(mSessionStateListener);
                    DisplaySessionService.SessionEntry entry =
                            mSessionService.acquireSession(resolveSocketPath());
                    mBoundSocketPath = entry.socketPath;
                    mNative = entry.nativeHandle;
                    clipboard = entry.clipboard;
                    applyConnectionConfig();
                    mSessionService.syncConfiguredSessions();
                    switchSessionIfNeeded();
                    if (hasWindowFocus() && clipboard != null) {
                        clipboard.pushClipboard();
                    }
                    if (surfaceReady && surfaceView != null) {
                        if (viewWidth > 0 && viewHeight > 0) {
                            mNative.setScreenSize(viewWidth, viewHeight);
                        }
                        scheduleReconnect(surfaceView.getHolder());
                    }
                }

                @Override
                public void onServiceDisconnected(android.content.ComponentName name) {
                    if (mSessionService != null) {
                        mSessionService.removeSessionStateListener(mSessionStateListener);
                    }
                    mSessionService = null;
                }
            };
    private final TabletBridge tabletBridge = new TabletBridge(new TabletBridge.Host() {
        @Override public Native getNative() { return mNative; }
        @Override public float[] convertToNativeCoords(float x, float y) {
            return MainActivity.this.convertToNativeCoords(x, y);
        }
        @Override public void dispatchScreenTouchpad(MotionEvent event) {
            if (screenTouchpad != null)
                screenTouchpad.onTouch(event);
        }
    });
    private final TouchLedger forwardedTouches = new TouchLedger(new TouchLedger.Sender() {
        @Override public void touch(int action, int id, float x, float y) {
            if (mNative != null)
                mNative.sendTouch(action, x, y, id);
        }
        @Override public void frame() {
            if (mNative != null)
                mNative.sendTouchFrame();
        }
    });
    // Media audio focus for this window (volume keys + playback priority).
    private AudioManager mAudioManager;
    private AudioFocusRequest mAudioFocusRequest;
    // Socket path from the launch Intent; overrides the saved pref when non-null.
    private String mSocketOverride = null;
    // Title shown in recents / freeform (setTaskDescription); default "anland".
    private String mWindowName = "anland";
    // Live windows keyed by their resolved socket path, so a launch that targets a
    // socket already on screen can focus that window instead of opening a duplicate.
    // Only touched on the main thread (onCreate / onResume / onDestroy).
    private static final java.util.Map<String, MainActivity> sWindowsBySocket =
            new java.util.HashMap<>();
    // The socket path this window is currently registered under in sWindowsBySocket.
    private String mRegisteredSocket = null;
    // When on, the soft keyboard floats over the display instead of shrinking
    // it, so the surface keeps its full size. See relayout().
    private static final String KEY_KEEPALIVE_GUIDE_SHOWN = "keepalive_guide_shown";
    private static final String KEY_AUTO_STRETCH = "auto_stretch";
    private boolean autoStretch = true;
    private float surfaceOffsetX = 0f;
    private float surfaceOffsetY = 0f;
    private float surfaceScale = 1f;
    private int displayScale120 = 120;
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
                    tabletBridge.handleTabletMotionEvent(ev);
                }
                @Override public void dispatchDesktopTouch(MotionEvent ev) {
                    if (isTouchpadMode) {
                        updateTouchpadBounds(null);
                        tabletBridge.dispatchTouchpadWithoutTablet(ev);
                    } else {
                        handleTouchEvent(ev);
                    }
                }
            });
    private final KeyInputDispatcher keyDispatcher = new KeyInputDispatcher(
            new KeyInputDispatcher.Host() {
                @Override public Context getContext() { return MainActivity.this; }
                @Override public SharedPreferences getPrefs() {
                    return getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
                }
                @Override public Native getNative() { return mNative; }
                @Override public ImmersiveInputController getImmersive() { return immersive; }
                @Override public Clipboard getClipboard() { return clipboard; }
                @Override public com.anland.consumer.hud.HudOverlayView getHudOverlay() {
                    return mHudOverlay;
                }
                @Override public View getRootView() { return mRoot; }
                @Override public void switchSessionIfNeeded() {
                    MainActivity.this.switchSessionIfNeeded();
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
                    return MainActivity.this.isMouseKeyEvent(event);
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

    public static MainActivity sInstance;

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

    // Routing gate: when on, non-mouse touches go to the on-screen touchpad.
    private boolean isTouchpadMode = true;
    private boolean disableMultiFingerGestures = false;
    // The two touch devices, same gesture logic, different input space (see
    // Touchpad): the on-screen one reads the screen, the captured one reads a
    // physical pad's own coordinate range.
    private Touchpad screenTouchpad;
    private final CapturedPointerController pointerController = new CapturedPointerController(
            new CapturedPointerController.Host() {
                @Override public Context getContext() { return MainActivity.this; }
                @Override public View getRootView() { return mRoot; }
                @Override public Native getNative() { return mNative; }
                @Override public ImmersiveInputController getImmersive() { return immersive; }
                @Override public int getPointerViewWidth() { return pointerViewWidth(); }
                @Override public int getPointerViewHeight() { return pointerViewHeight(); }
                @Override public float getPointerOriginX() { return pointerOriginX(); }
                @Override public float getPointerOriginY() { return pointerOriginY(); }
                @Override public float getPointerScaleX() { return pointerScaleX(); }
                @Override public float getPointerScaleY() { return pointerScaleY(); }
                @Override public float getTouchpadScrollScale() { return touchpadScrollScale(); }
                @Override public boolean isMouseKeyEvent(KeyEvent event) {
                    return MainActivity.this.isMouseKeyEvent(event);
                }
                @Override public boolean containsTabletPointer(MotionEvent event) {
                    return TabletBridge.containsTabletPointer(event);
                }
                @Override public void handleTabletMotionEvent(MotionEvent event) {
                    tabletBridge.handleTabletMotionEvent(event);
                }
                @Override public void releaseAllMouseButtons() {
                    MainActivity.this.releaseAllMouseButtons();
                }
                @Override public void updateMouseButtonStateFromEvent(MotionEvent event) {
                    MainActivity.this.updateMouseButtonStateFromEvent(event);
                }
                @Override public void updateTouchpadButtonStateFromEvent(MotionEvent event) {
                    MainActivity.this.updateTouchpadButtonStateFromEvent(event);
                }
                @Override public void resetLastTouchpadBtnPressed() { lastTouchpadBtnPressed = 0; }
                @Override public void runOnUiThread(Runnable action) {
                    MainActivity.this.runOnUiThread(action);
                }
            });

    private boolean pointerAccelEnabled = false;
    private float touchpadScrollSpeed = Touchpad.DEFAULT_SCROLL_SPEED;
    private boolean touchpadScrollReversed = false;

    // Single-button (clickpad) touchpads report every physical press as
    // BUTTON_PRIMARY and cannot tell left from right. On press we ask the
    // Touchpad for the pressing finger (the slowest contact, held still to click)
    // and pick left/right from its position, latching the choice here for the
    // whole press. Release always drops the latched button, so a finger drifting
    // across the midline before lift-off cannot strand a held button.
    private int lastTouchpadBtnPressed = 0;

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
                    pushRefreshRate();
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
            releaseAllMouseButtons();
            forwardedTouches.releaseAll();
            tabletBridge.cancelAll(SystemClock.uptimeMillis());
            tabletBridge.resetIdentitySession();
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
            // Become the accessibility-key target and the focused instance, so real
            // camera frames route to this window (others get blank frames).
            sInstance = this;
            if (mNative != null) mNative.setFocused(true);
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
            if (mNative != null) mNative.setFocused(false);
            grabbedTouchRouter.cancelOverlayTouches();
            tabletBridge.cancelAll(SystemClock.uptimeMillis());
            releaseAllMouseButtons();
        }
        if (hasFocus && clipboard != null) {
            clipboard.pushClipboard();
        }
        if (mRoot != null) {
            if (hasFocus)
                mRoot.post(pointerController::syncPointerCapture);
            else
                pointerController.releasePointerCapture(false);
        }
    }

    private void pushRefreshRate() {
        Display d = getDisplay();
        if (d != null && mNative != null)
            mNative.setRefreshRate(d.getRefreshRate());
    }

    // Called by the native render thread on fatal display/surface error.
    public void onDisplayError(int error) {
        lifecycleHandler.post(() -> {
            if (displayFailed || isFinishing() || isDestroyed())
                return;
            displayFailed = true;
            Log.e(TAG, "HDR display connection rejected: " + error);
            stopNativePipeline();
            new android.app.AlertDialog.Builder(this)
                    .setTitle(R.string.hdr_error_title)
                    .setMessage(error == 1 ? R.string.hdr_error_unsupported
                                          : R.string.hdr_error_surface)
                    .setCancelable(false)
                    .setPositiveButton(android.R.string.ok, (dialog, which) -> finish())
                    .show();
        });
    }

    // Push the current connection settings (socket path / root mode) to native
    // before (re)connecting. The root helper is the executable bundled in the
    // app's native lib dir; the bridge is a unix socket in our cache dir that
    // the helper, launched via su, uses to hand back the daemon fd.
    private void applyConnectionConfig() {
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        String sock = resolveSocketPath();
        boolean useRoot = prefs.getBoolean(KEY_USE_ROOT, true);
        String helperPath = getApplicationInfo().nativeLibraryDir + "/libfdhelper.so";
        String bridgePath = getCacheDir().getAbsolutePath() + "/anland_fdbridge.sock";
        boolean topApp = prefs.getBoolean(KEY_TOPAPP, false);
        if (!prefs.contains(KEY_TOPAPP) && prefs.contains("topapp")) {
            topApp = prefs.getBoolean("topapp", false);
            prefs.edit().putBoolean(KEY_TOPAPP, topApp).remove("topapp").apply();
        }
        String topAppStops = prefs.getString(KEY_TOPAPP_STOPS, "").trim();
        String topAppPath = getApplicationInfo().nativeLibraryDir + "/libsettopapp.so";
        mNative.configure(sock, useRoot, helperPath, bridgePath, topApp, topAppPath,
                topAppStops, false, false);
        int customW = prefs.getInt("custom_width", 0);
        int customH = prefs.getInt("custom_height", 0);
        customScreenWidth = prefs.getInt("custom_width", 0);
        customScreenHeight = prefs.getInt("custom_height", 0);
        autoStretch = prefs.getBoolean(KEY_AUTO_STRETCH, true);
        displayScale120 = prefs.getInt(SettingsActivity.KEY_DISPLAY_SCALE_120, 120);
        mNative.setCustomResolution(customW, customH);
        mNative.setDisplayScale(displayScale120);
    }

    // The daemon socket this window targets: the launch-Intent override if any,
    // else the saved pref, else the built-in default. Never null/blank. This is
    // both the native connection target and this window's dedup key.
    private String resolveSocketPath() {
        String sock = mSocketOverride;
        if (sock != null && !sock.trim().isEmpty()) {
            return sock.trim();
        }
        if (this instanceof SecondaryActivity) {
            return new java.io.File(getCacheDir(), "wayland-anland-1").getAbsolutePath();
        }
        if (mSessionService != null) {
            String latest = mSessionService.getLatestConnectedSocketPath();
            if (latest != null) {
                return latest;
            }
        }
        return ContainerSessionStore.resolveSocketPath(
                this, ContainerSessionStore.getActiveContainerId(this));
    }

    private boolean applyContainerIntent(Intent intent) {
        if (intent == null || (this instanceof SecondaryActivity)) {
            return false;
        }
        String sock = intent.getStringExtra(EXTRA_SOCKET_PATH);
        if (sock != null && !sock.trim().isEmpty()) {
            return false;
        }
        String cid = intent.getStringExtra(EXTRA_CONTAINER_ID);
        if (cid == null || cid.trim().isEmpty()) {
            return false;
        }
        mSocketOverride = null;
        ContainerSessionStore.setActiveContainerId(this, cid);
        if (mSessionService != null) {
            mSessionService.promoteSession(ContainerSessionStore.resolveSocketPath(this, cid));
        }
        return true;
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (applyContainerIntent(intent)) {
            switchSessionIfNeeded();
        }
    }

    private void switchSessionIfNeeded() {
        if (mSessionService == null || (this instanceof SecondaryActivity)) {
            return;
        }
        if (mSocketOverride != null && !mSocketOverride.trim().isEmpty()) {
            return;
        }
        String desiredSocket = resolveSocketPath();
        if (mBoundSocketPath != null && mBoundSocketPath.equals(desiredSocket)) {
            return;
        }
        cancelPendingReconnect();
        if (mNative != null) {
            mNative.setFocused(false);
        }
        if (mBoundSocketPath != null) {
            mSessionService.detachSurface(mBoundSocketPath);
            mSessionService.unbindActivity(mBoundSocketPath);
        }
        DisplaySessionService.SessionEntry newEntry = mSessionService.acquireSession(desiredSocket);
        mBoundSocketPath = newEntry.socketPath;
        mNative = newEntry.nativeHandle;
        clipboard = newEntry.clipboard;
        applyConnectionConfig();
        mSessionService.syncConfiguredSessions();
        if (surfaceReady && surfaceView != null
                && surfaceView.getHolder().getSurface() != null
                && surfaceView.getHolder().getSurface().isValid()) {
            if (viewWidth > 0 && viewHeight > 0) {
                mNative.setScreenSize(viewWidth, viewHeight);
            }
            startNative(surfaceView.getHolder().getSurface());
            if (hasWindowFocus()) {
                mNative.setFocused(true);
                if (clipboard != null) {
                    clipboard.pushClipboard();
                }
            }
        }
    }

    private void startNative(android.view.Surface surface) {
        if (displayFailed)
            return;
        if (viewWidth > 0 && viewHeight > 0)
            mNative.setScreenSize(viewWidth, viewHeight);
        android.view.SurfaceControl sc = (surfaceView != null)
                ? surfaceView.getSurfaceControl() : null;
        if (sc != null && !sc.isValid())
            sc = null;
        mNative.start(surface, sc, clipboard, this);
        if (mSessionService != null && mBoundSocketPath != null) {
            mSessionService.markSessionStarted(mBoundSocketPath);
        }
        if (hasWindowFocus()) {
            mNative.setFocused(true);
        }
        connectedW = viewWidth;
        connectedH = viewHeight;
        lastReconnectTimeMs = android.os.SystemClock.uptimeMillis();
    }

    private void cancelPendingReconnect() {
        if (pendingReconnect != null) {
            lifecycleHandler.removeCallbacks(pendingReconnect);
            pendingReconnect = null;
        }
    }

    private void detachNativeSurface() {
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
        grabbedTouchRouter.cancelOverlayTouches();
        cancelPendingReconnect();
        if (mNative != null)
            mNative.detachSurface();
        tabletBridge.resetIdentitySession();
        connectedW = 0;
        connectedH = 0;
    }

    private void stopNativePipeline() {
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
        grabbedTouchRouter.cancelOverlayTouches();
        cancelPendingReconnect();
        if (mNative != null)
            mNative.stop();
        tabletBridge.resetIdentitySession();
        connectedW = 0;
        connectedH = 0;
    }

    private void scheduleReconnect(SurfaceHolder holder) {
        if (displayFailed || mNative == null)
            return;
        final android.view.Surface surface = holder.getSurface();
        if (surface == null || !surface.isValid())
            return;
        cancelPendingReconnect();
        pendingReconnect = () -> {
            pendingReconnect = null;
            reconnectNow(surface);
        };
        if (connectedW == 0 && connectedH == 0)
            lifecycleHandler.post(pendingReconnect);
        else
            lifecycleHandler.postDelayed(pendingReconnect, RECONNECT_DEBOUNCE_MS);
    }

    private void reconnectNow(android.view.Surface surface) {
        if (displayFailed || !surfaceReady || mNative == null || surface == null || !surface.isValid())
            return;
        long now = android.os.SystemClock.uptimeMillis();
        if (viewWidth == connectedW && viewHeight == connectedH
                && now - lastReconnectTimeMs < RECONNECT_COOLDOWN_MS)
            return;

        updateDisplayRotation();
        pointerController.ensurePointerPosition();
        applyCameraState();
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
        releaseScreenTouches();
        tabletBridge.resetIdentitySession();
        connectedW = 0;
        connectedH = 0;
        applyConnectionConfig();
        startNative(surface);
        pushRefreshRate();
        applyMicState();
        applyAudioLatency();
        applyAudioKeepalive();
    }

    private void syncScreenSizeToSurface() {
        if (!surfaceReady || mNative == null || surfaceView == null)
            return;
        int width = surfaceView.getWidth();
        int height = surfaceView.getHeight();
        if (width <= 0 || height <= 0 || (width == viewWidth && height == viewHeight))
            return;
        viewWidth = width;
        viewHeight = height;
        mNative.setScreenSize(width, height);
        updateDisplayRotation();
        updateTouchpadBounds(null);
        scheduleReconnect(surfaceView.getHolder());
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
        String sock = resolveSocketPath();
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

        setupMediaAudio();

        // Apply the launch parameters: socket path (overrides the saved pref) and
        // window name (task title). Read them before anything else so the dedup
        // check below sees this window's target socket.
        Intent launch = getIntent();
        if (launch != null) {
            String sock = launch.getStringExtra(EXTRA_SOCKET_PATH);
            if (sock != null && !sock.trim().isEmpty())
                mSocketOverride = sock.trim();
            String name = launch.getStringExtra(EXTRA_WINDOW_NAME);
            if (name != null && !name.trim().isEmpty())
                mWindowName = name.trim();
            applyContainerIntent(launch);
        }

        // Skip opening a duplicate: if another live window already targets this
        // socket, bring it to the front and drop this (freshly spawned) task.
        MainActivity existing = sWindowsBySocket.get(resolveSocketPath());
        if (existing != null && existing != this && !existing.isFinishing()) {
            ActivityManager am = getSystemService(ActivityManager.class);
            if (am != null) am.moveTaskToFront(existing.getTaskId(), 0);
            finishAndRemoveTask();
            return;
        }

        sInstance = this;

        // Bind to DisplaySessionService (ForegroundService) which owns wc_core across
        // Activity lifecycle transitions and Recents swipe-aways.
        Intent sessionIntent = new Intent(this, DisplaySessionService.class);
        startForegroundService(sessionIntent);
        mSessionBound = bindService(sessionIntent, mSessionConnection, BIND_AUTO_CREATE);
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
                tabletBridge.handleTabletMotionEvent(event);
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
                tabletBridge.handleTabletMotionEvent(event);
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
                tabletBridge.cancelAll(SystemClock.uptimeMillis());
                if (!hasCapture) {
                    releaseAllMouseButtons();
                    pointerController.resetCapturedTouchpadGesture();
                }
            }
        };
        root.addView(surfaceView, new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT));

        mRoot = root;
        mDensity = getResources().getDisplayMetrics().density;

        SharedPreferences hudPrefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        mHudOverlay = new com.anland.consumer.hud.HudOverlayView(this, hudPrefs,
                new com.anland.consumer.hud.HudOverlayView.HudHost() {
            @Override public void sendKey(int action, int evdevCode) {
                if (mNative != null) mNative.sendKey(action, evdevCode);
            }
            @Override public void sendTextInput(byte[] utf8) {
                if (mNative != null) mNative.sendTextInput(utf8);
            }
            @Override public void sendMouseMotion(float dx, float dy) {
                pointerController.sendCapturedTouchpadMotion(dx, dy);
            }
            @Override public void sendMouseButton(int button, boolean pressed) {
                if (mNative != null) mNative.sendMouseButton(button, pressed);
            }

            @Override public void sendMouseScroll(int axis, float value) {
                if (mNative != null) mNative.sendMouseScroll(axis, value);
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
                return mNative != null && surfaceReady;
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
                if (mNative != null) mNative.sendKey(0, scanCode);
            }
            @Override
            public void onKeyUp(int scanCode) {
                if (mNative != null) mNative.sendKey(1, scanCode);
            }
            @Override
            public void onTextInput(String text) {
                if (mNative != null && text != null && !text.isEmpty()) {
                    mNative.sendTextInput(text.getBytes(StandardCharsets.UTF_8));
                }
            }
            @Override
            public void onScroll(float dy) {
                if (mNative != null) mNative.sendMouseScroll(0, -dy * 0.5f);
            }
            @Override
            public void onClipboardPush() {
                if (clipboard != null && clipboard.forcePushClipboard()) {
                    android.widget.Toast.makeText(MainActivity.this,
                            R.string.hud_clip_pushed, android.widget.Toast.LENGTH_SHORT).show();
                } else {
                    android.widget.Toast.makeText(MainActivity.this,
                            R.string.hud_clip_empty, android.widget.Toast.LENGTH_SHORT).show();
                }
            }
            @Override
            public void onClipboardPull() {
                if (clipboard != null && clipboard.applyRemoteClipboard()) {
                    android.widget.Toast.makeText(MainActivity.this,
                            R.string.hud_clip_pulled, android.widget.Toast.LENGTH_SHORT).show();
                } else {
                    android.widget.Toast.makeText(MainActivity.this,
                            R.string.hud_clip_remote_empty, android.widget.Toast.LENGTH_SHORT).show();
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
                if (surfaceReady && mNative != null && surfaceView != null) {
                    v.post(this::syncScreenSizeToSurface);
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
        switchSessionIfNeeded();
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        isTouchpadMode = prefs.getBoolean(KEY_TOUCHPAD_MODE, false);
        screenTouchpad = new Touchpad(this, new TouchpadOutput(true), true);
        pointerController.initTouchpad(new Touchpad(this, new TouchpadOutput(false), false));
        applyTouchpadPrefs(prefs);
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
        switchSessionIfNeeded();
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        if (prefs.getBoolean(KEY_KEEPALIVE_GUIDE_SHOWN, false)) {
            return;
        }
        SettingsActivity.showKeepaliveGuideDialog(this, () ->
                prefs.edit().putBoolean(KEY_KEEPALIVE_GUIDE_SHOWN, true).apply());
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
        float y = parentH - h - M3.dp(this, 50);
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
    private final class TouchpadOutput implements Touchpad.Output {
        private final boolean emitMotion;

        TouchpadOutput(boolean emitMotion) {
            this.emitMotion = emitMotion;
        }

        @Override
        public void onMotion(float dx, float dy) {
            if (emitMotion)
                pointerController.movePointerBy(dx, dy);
        }

        @Override
        public void onScroll(int axis, float value) {
            if (mNative != null)
                mNative.sendMouseScroll(axis, value);
        }

        @Override
        public void onButton(int button, boolean pressed) {
            if (mNative != null)
                mNative.sendMouseButton(button, pressed);
        }

        @Override
        public void onTouch(int action, int pointerId, float x, float y) {
            if (mNative == null)
                return;
            float[] coords = convertToNativeCoords(x, y);
            mNative.sendTouch(action, coords[0], coords[1], pointerId);
        }

        @Override
        public void onTouchFrame() {
            if (mNative != null)
                mNative.sendTouchFrame();
        }

        @Override
        public float cursorX() {
            return pointerController.getPointerX();
        }

        @Override
        public float cursorY() {
            return pointerController.getPointerY();
        }
    }

    /**
     * Push the touchpad tuning preferences to both instances. Called from onCreate
     * and again on resume, so edits made in Settings take effect on return.
     */
    private void applyTouchpadPrefs(SharedPreferences prefs) {
        float capturedTouchpadAccel = Math.max(0.5f,
                Math.min(10.0f, prefs.getFloat(KEY_MOUSE_ACCEL, 1.0f)));
        float evdevMouseSpeed = Math.max(0.5f,
                Math.min(10.0f, prefs.getFloat(KEY_EVDEV_MOUSE_SPEED, DEFAULT_EVDEV_MOUSE_SPEED)));
        pointerAccelEnabled = prefs.getBoolean(KEY_POINTER_ACCEL, false);
        touchpadScrollSpeed = Math.max(0.05f,
                Math.min(5.0f, prefs.getFloat(KEY_SCROLL_SPEED, Touchpad.DEFAULT_SCROLL_SPEED)));
        touchpadScrollReversed = prefs.getBoolean(KEY_SCROLL_REVERSE, false);
        disableMultiFingerGestures = prefs.getBoolean(KEY_DISABLE_MULTI_FINGER_GESTURES, false);
        pointerController.applyPrefs(prefs, capturedTouchpadAccel, evdevMouseSpeed, pointerAccelEnabled);
        applyTouchpadPrefs(prefs, screenTouchpad);
        applyTouchpadPrefs(prefs, pointerController.getCapturedTouchpad());
    }

    /** The same tuning for one pad, so an immersive session's pad shares it. */
    private void applyTouchpadPrefs(SharedPreferences prefs, Touchpad pad) {
        if (pad == null)
            return;
        // Physical pads retain taps by default. Only a stream committed to
        // scrolling (or explicitly disabled taps) suppresses synthetic clicks.
        if (pad != screenTouchpad)
            pad.setTapFilter(prefs.getBoolean(KEY_PAD_TAP, true),
                    prefs.getInt(KEY_PAD_SCROLL_GUARD_MS, 0),
                    false);
        pad.setAccelStrength(Math.max(0.5f,
                Math.min(10.0f, prefs.getFloat(KEY_MOUSE_ACCEL, 1.0f))));
        pad.setAccelEnabled(pointerAccelEnabled);
        pad.setScrollSpeed(prefs.getFloat(KEY_SCROLL_SPEED,
                Touchpad.DEFAULT_SCROLL_SPEED));
        pad.setScrollReversed(prefs.getBoolean(KEY_SCROLL_REVERSE, false));
        pad.setGestureThresholds(
                prefs.getFloat(KEY_SCROLL_THRESHOLD,
                        Touchpad.DEFAULT_SCROLL_THRESHOLD_FACTOR),
                prefs.getFloat(KEY_MOVE_THRESHOLD,
                        Touchpad.DEFAULT_MOVE_THRESHOLD_FACTOR));
        pad.setGestureScale(prefs.getFloat(KEY_GESTURE_SCALE,
                Touchpad.DEFAULT_GESTURE_SCALE));
        pad.setMultiFingerGesturesDisabled(
                prefs.getBoolean(KEY_DISABLE_MULTI_FINGER_GESTURES, false));
    }

    /**
     * Keep both instances' coordinate spaces current. The on-screen touchpad reads
     * the view itself, so its input space is the output; a physical pad's is its own
     * motion range, looked up once per device.
     */
    private void updateTouchpadBounds(MotionEvent capturedEvent) {
        int width = pointerViewWidth();
        int height = pointerViewHeight();
        if (screenTouchpad != null) {
            screenTouchpad.setInputBounds(0f, 0f, width, height);
            screenTouchpad.setOutputSize(width, height);
        }
        pointerController.updateCapturedTouchpadBounds(capturedEvent, width, height);
    }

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
        return autoStretch ? 0f : surfaceOffsetX;
    }

    private float pointerOriginY() {
        return autoStretch ? 0f : surfaceOffsetY;
    }

    private float pointerScaleX() {
        return (customScreenWidth > 0 && pointerViewWidth() > 0)
                ? (float) customScreenWidth / pointerViewWidth() : 1.0f;
    }

    private float pointerScaleY() {
        return (customScreenHeight > 0 && pointerViewHeight() > 0)
                ? (float) customScreenHeight / pointerViewHeight() : 1.0f;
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

        tabletBridge.registerDeviceListener(this, lifecycleHandler);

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
        switchSessionIfNeeded();
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        autoStretch = prefs.getBoolean(KEY_AUTO_STRETCH, true);
        int newCustomW = prefs.getInt("custom_width", 0);
        int newCustomH = prefs.getInt("custom_height", 0);
        int newScale120 = prefs.getInt(SettingsActivity.KEY_DISPLAY_SCALE_120, 120);
        if (mNative != null) {
            if (newCustomW != customScreenWidth || newCustomH != customScreenHeight) {
                customScreenWidth = newCustomW;
                customScreenHeight = newCustomH;
                mNative.setCustomResolution(customScreenWidth, customScreenHeight);
            }
            if (newScale120 != displayScale120) {
                displayScale120 = newScale120;
                mNative.setDisplayScale(displayScale120);
            }
        }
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
            if (width > 0 && height > 0) {
                viewWidth = width;
                viewHeight = height;
                mNative.setScreenSize(width, height);
            }
            if (connectedW != viewWidth || connectedH != viewHeight) {
                cancelPendingReconnect();
                reconnectNow(surfaceView.getHolder().getSurface());
            }
            pushRefreshRate();
            applyMicState();
            applyAudioLatency();
            applyAudioKeepalive();
        }

        // ===== 重新读取触摸板设置 =====
        isTouchpadMode = prefs.getBoolean(KEY_TOUCHPAD_MODE, false);
        applyTouchpadPrefs(prefs);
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
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
        tabletBridge.unregisterDeviceListener();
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
        cancelPendingReconnect();
        lifecycleHandler.removeCallbacks(delayedFocusStop);
        lifecycleHandler.removeCallbacks(delayedSurfaceStop);
        mResumed = false;
        automaticImmersive.cancel();
        lifecycleHandler.removeCallbacks(automaticImmersiveEntry);
        abandonMediaAudioFocus();
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
        tabletBridge.unregisterDeviceListener();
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
        if (mNative != null) {
            mNative.setActivityTarget(null);
            mNative = null;
        }
        clipboard = null;
        if (mSessionService != null) {
            mSessionService.removeSessionStateListener(mSessionStateListener);
        }
        if (mSessionBound) {
            unbindService(mSessionConnection);
            mSessionBound = false;
        }
        mSessionService = null;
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
        boolean want = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
                .getBoolean(KEY_CAMERA_ENABLED, false);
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

    /*
     * Forward the mic only when the user enabled it AND RECORD_AUDIO is granted.
     * If enabled but not yet granted, request it; onRequestPermissionsResult applies
     * the result. Safe to call after every nativeStart (re)connect.
     */
    /* Push the speaker/mic latency presets to native (which forwards them to the
     * producer's PipeWire nodes). Safe to call after every (re)connect and whenever
     * the user changes a preset. */
    private void applyAudioLatency() {
        switchSessionIfNeeded();
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        int speakerMs = prefs.getInt(KEY_SPEAKER_LATENCY_MS, 0);
        int micMs = prefs.getInt(KEY_MIC_LATENCY_MS, 0);
        mNative.setAudioLatency(speakerMs, micMs);
    }

    private void applyAudioKeepalive() {
        switchSessionIfNeeded();
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        mNative.setAudioKeepalive(prefs.getBoolean(KEY_AUDIO_KEEPALIVE, false));
    }

    private void applyMicState() {
        switchSessionIfNeeded();
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        boolean want = prefs.getBoolean(KEY_MIC_ENABLED, false);
        if (!want) {
            mNative.setMicEnabled(false);
            return;
        }
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                == PackageManager.PERMISSION_GRANTED) {
            mNative.setMicEnabled(true);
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
            mNative.setMicEnabled(granted);
        } else if (requestCode == REQ_CAMERA) {
            boolean granted = grantResults.length > 0
                    && grantResults[0] == PackageManager.PERMISSION_GRANTED;
            if (granted && !cameraInited && getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
                    .getBoolean(KEY_CAMERA_ENABLED, false)) {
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
        if (width > 0 && height > 0 && mNative != null)
            mNative.setScreenSize(width, height);
        updateDisplayRotation();
        pointerController.ensurePointerPosition();
        surfaceReady = true;
        scheduleReconnect(holder);
        scheduleAutomaticImmersiveEntry();

        // ===== 更新屏幕尺寸并重置平滑状态 =====
        updateTouchpadBounds(null);
        if (mRoot != null) {
            mRoot.post(pointerController::syncPointerCapture);
            mRoot.postDelayed(this::syncScreenSizeToSurface, 500L);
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
                updateTouchpadBounds(null);
                if (mHudOverlay != null)
                    mHudOverlay.rebuildActiveLayout();
                if (virtualKeyboardView != null)
                    virtualKeyboardView.updateScreenSize();
                if (virtualKeyboardView != null
                        && virtualKeyboardView.getVisibility() == View.VISIBLE) {
                    positionVirtualKeyboard();
                }
            });
            mRoot.postDelayed(this::syncScreenSizeToSurface, 400L);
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
            mRoot.postDelayed(this::syncScreenSizeToSurface, 200L);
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
        switchSessionIfNeeded();
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        boolean wantHud = prefs.getBoolean(KEY_USE_HUD_OVERLAY, true);
        mHudOverlay.setLayer(keyboardUp
                ? com.anland.consumer.hud.HudOverlayView.LAYER_KEYBOARD
                : com.anland.consumer.hud.HudOverlayView.LAYER_HUD);
        int next = wantHud ? View.VISIBLE : View.GONE;
        if (next == View.GONE && mHudOverlay.getVisibility() != View.GONE) {
            // A widget hidden under the finger never sees its ACTION_UP, so the
            // gesture has to be cancelled here instead of ending in limbo.
            grabbedTouchRouter.cancelOverlayTouches();
        }
        mHudOverlay.setVisibility(next);
    }

    // Recompute the surface bottom margin from the current IME inset.
    // Floating mode: the soft keyboard overlays the display, so the surface
    // keeps its full size (target 0). Default mode: shrink it above the IME.
    private void relayout() {
        if (surfaceView == null) return;
        int target = mImeBottom;

        FrameLayout.LayoutParams lp =
            (FrameLayout.LayoutParams) surfaceView.getLayoutParams();

        if (autoStretch) {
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
        if (customScreenWidth <= 0 || customScreenHeight <= 0 || mRoot == null) {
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

        float customRatio = (float) customScreenWidth / customScreenHeight;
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
        surfaceScale = (float) surfaceW / customScreenWidth;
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
        if (mNative == null)
            return;
        grabbedTouchRouter.routeGrabbedTouch(ev);
    }

    @Override
    public void onEvdevTabletSample(int helperDevice, EvdevTabletState.Sample sample,
                                   float viewX, float viewY) {
        tabletBridge.onEvdevTabletSample(helperDevice, sample, viewX, viewY);
    }

    @Override
    public void cancelEvdevTabletDevice(int helperDevice, long timeMsec) {
        tabletBridge.cancelEvdevTabletDevice(helperDevice, timeMsec);
    }

    @Override
    public void cancelEvdevTabletTools(long timeMsec) {
        tabletBridge.cancelEvdevTabletTools(timeMsec);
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
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
        // The Android contact ids and the helper's slots belong to different
        // streams. End the old stream before accepting any of the new one.
        releaseScreenTouches();
        touchscreenGrabbed = grabbed;
    }

    private void releaseScreenTouches() {
        // The grab flapped: both streams start over, so no pointer id from the
        // previous one may keep a HUD control latched.
        grabbedTouchRouter.cancelOverlayTouches();
        forwardedTouches.releaseAll();
        if (screenTouchpad != null)
            screenTouchpad.cancel();
    }

    /**
     * A {@link Touchpad} for a grabbed physical pad. Its recognized motion is the
     * cursor here (emitMotion), unlike Android's captured pad, whose movement
     * comes from the driver's own relative axes; and its taps are the only click
     * source, since the tap-to-click Android would have done is bypassed.
     */
    @Override
    public Touchpad newGrabbedPad() {
        Touchpad pad = new Touchpad(this, new TouchpadOutput(true), true);
        applyTouchpadPrefs(getSharedPreferences(PREFS_NAME, MODE_PRIVATE), pad);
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
        if (mNative != null)
            mNative.sendKey(action, evdev);
    }

    @Override
    public void sendMouseButton(int button, boolean pressed) {
        if (mNative != null)
            mNative.sendMouseButton(button, pressed);
    }

    @Override
    public void sendMouseScroll(int axis, float value) {
        if (mNative != null)
            mNative.sendMouseScroll(axis, value);
    }

    @Override
    public void onImmersiveChanged(boolean active) {
        tabletBridge.cancelAll(SystemClock.uptimeMillis());
        immersiveActive = active;
        if (active) {
            // A manual start consumes a pending automatic attempt too. Its exit
            // must not be undone by an availability retry already on the queue.
            automaticImmersive.cancel();
            lifecycleHandler.removeCallbacks(automaticImmersiveEntry);
            immersiveHudTouch = getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
                    .getBoolean(ImmersiveMode.KEY_HUD_TOUCH, ImmersiveMode.DEFAULT_HUD_TOUCH);
            // The pointer is grabbed at the evdev level for the whole session, so
            // Android's capture is dropped for its duration. The user's "capture
            // external pointer" setting is left alone and takes effect again as
            // soon as the session ends.
            pointerController.releasePointerCapture(false);
            syncOplusRefreshRatePolicy();
        } else {
            syncOplusRefreshRatePolicy();
            // A control held through the grabbed stream will never get its
            // ACTION_UP once Android owns the panel again.
            grabbedTouchRouter.cancelOverlayTouches();
            if (mRoot != null)
                mRoot.post(pointerController::syncPointerCapture);
        }
    }

    private void syncOplusRefreshRatePolicy() {
        boolean want = immersiveActive && mResumed && hasWindowFocus()
                && isOplusRefreshRateLockEnabled();
        if (want) {
            OplusRefreshRateLease.acquire(this);
            setPreferredMaxRefreshRate(true);
        } else {
            OplusRefreshRateLease.release(this);
            setPreferredMaxRefreshRate(false);
        }
    }

    private void setPreferredMaxRefreshRate(boolean enable) {
        if (android.os.Build.VERSION.SDK_INT < android.os.Build.VERSION_CODES.M)
            return;
        android.view.Window window = getWindow();
        if (window == null)
            return;
        android.view.WindowManager.LayoutParams lp = window.getAttributes();
        int targetModeId = 0;
        if (enable) {
            android.view.Display display = getWindowManager().getDefaultDisplay();
            if (display != null) {
                android.view.Display.Mode current = display.getMode();
                float bestRate = current != null ? current.getRefreshRate() : 0f;
                int bestId = 0;
                for (android.view.Display.Mode m : display.getSupportedModes()) {
                    if (current != null
                            && (m.getPhysicalWidth() != current.getPhysicalWidth()
                                || m.getPhysicalHeight() != current.getPhysicalHeight())) {
                        continue;
                    }
                    if (m.getRefreshRate() > bestRate) {
                        bestRate = m.getRefreshRate();
                        bestId = m.getModeId();
                    }
                }
                if (bestId != 0) {
                    targetModeId = bestId;
                } else if (current != null) {
                    targetModeId = current.getModeId();
                }
            }
        }
        if (lp.preferredDisplayModeId != targetModeId) {
            lp.preferredDisplayModeId = targetModeId;
            window.setAttributes(lp);
        }
    }

    private boolean isOplusRefreshRateLockEnabled() {
        return getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
                .getBoolean(OplusRefreshRateLease.KEY_ENABLED,
                        OplusRefreshRateLease.DEFAULT_ENABLED);
    }

    // ================================================================
    // Route touchscreen gestures and ordinary (non-captured) mouse events.
    // ================================================================
    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (touchscreenGrabbed && event.isFromSource(InputDevice.SOURCE_TOUCHSCREEN))
            return true; // Android may still dispatch the tail queued before EVIOCGRAB.
        tabletBridge.handleTabletMotionEvent(event);
        boolean mouseEvent = isMouseEvent(event);
        if (mouseEvent && event.getActionMasked() == MotionEvent.ACTION_DOWN
                && pointerController.pointerCaptureWanted() && mRoot != null
                && !mRoot.hasPointerCapture()) {
            // A Back-key release leaves the pointer free long enough for the user
            // to move/click normally; the next click starts a new capture session.
            pointerController.requestPointerCaptureAfterClick();
        }

        // ===== 触摸板模式优先处理（仅针对非鼠标触摸事件） =====
        if (isTouchpadMode && !mouseEvent) {
            // Bounds are refreshed here as well as in surfaceChanged: the IME inset
            // resizes the surface without going through it on every path.
            updateTouchpadBounds(null);
            tabletBridge.dispatchTouchpadWithoutTablet(event);
            return true;
        }

        if (mouseEvent) {
            int cls = event.getClassification();
            if (cls == CLASSIFICATION_TWO_FINGER_SWIPE)
                return handleTouchpadScroll(event);
            if (cls == CLASSIFICATION_MULTI_FINGER_SWIPE || cls == CLASSIFICATION_PINCH)
                return disableMultiFingerGestures || handleTouchEvent(event);
            return handleMouseEvent(event);
        }
        return handleTouchEvent(event);
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent event) {
        if (TabletBridge.containsTabletPointer(event)) {
            tabletBridge.handleTabletMotionEvent(event);
            return true;
        }
        if (isMouseEvent(event)) {
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_BUTTON_PRESS
                    && pointerController.pointerCaptureWanted() && mRoot != null
                    && !mRoot.hasPointerCapture()) {
                pointerController.requestPointerCaptureAfterClick();
            }
            if (action == MotionEvent.ACTION_HOVER_MOVE) {
                float[] nativeCoords = convertToNativeCoords(event.getX(), event.getY());
                pointerController.setPointerPosition(event.getX(), event.getY());
                mNative.sendMouseMotion(nativeCoords[0], nativeCoords[1],
                                      event.getAxisValue(MotionEvent.AXIS_RELATIVE_X),
                                      event.getAxisValue(MotionEvent.AXIS_RELATIVE_Y));
                return true;
            }
            if (action == MotionEvent.ACTION_SCROLL) {
                float vScroll = event.getAxisValue(MotionEvent.AXIS_VSCROLL);
                float hScroll = event.getAxisValue(MotionEvent.AXIS_HSCROLL);
                if (vScroll != 0)
                    mNative.sendMouseScroll(0, -vScroll * 10);
                if (hScroll != 0)
                    mNative.sendMouseScroll(1, hScroll * 10);
                return true;
            }
            if (action == MotionEvent.ACTION_BUTTON_PRESS
                    || action == MotionEvent.ACTION_BUTTON_RELEASE) {
                updateMouseButtonStateFromEvent(event);
                return true;
            }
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

    // Some OEM ROMs (notably Xiaomi/HyperOS) dispatch Back via onBackPressed()
    // instead of onKeyDown(). Release an active pointer capture here; otherwise
    // keep swallowing Back (same approach as Termux-X11) so the Activity does not
    // unexpectedly finish via gesture navigation.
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

    private static final int CLASSIFICATION_TWO_FINGER_SWIPE = 3;
    private static final int CLASSIFICATION_MULTI_FINGER_SWIPE = 4;
    private static final int CLASSIFICATION_PINCH = 5;

    private int savedBS = 0;

    private static final int[][] BUTTON_MAP = {
        {MotionEvent.BUTTON_PRIMARY,   0x110}, // BTN_LEFT
        {MotionEvent.BUTTON_SECONDARY, 0x111}, // BTN_RIGHT
        {MotionEvent.BUTTON_TERTIARY,  0x112}, // BTN_MIDDLE
        {MotionEvent.BUTTON_BACK,      0x113}, // BTN_SIDE
        {MotionEvent.BUTTON_FORWARD,   0x114}, // BTN_EXTRA
    };

    private void updateMouseButtonState(int currentBS) {
        for (int[] btn : BUTTON_MAP) {
            boolean wasDown = (savedBS & btn[0]) != 0;
            boolean isDown  = (currentBS & btn[0]) != 0;
            if (wasDown != isDown && mNative != null)
                mNative.sendMouseButton(btn[1], isDown);
        }
        savedBS = currentBS;
    }

    // ACTION_BUTTON_RELEASE may report a stale buttonState on some touchpad
    // drivers. Use the explicit action button as a correction when available.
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

    private void updateMouseButtonStateFromEvent(MotionEvent event) {
        updateMouseButtonState(effectiveButtonState(event));
    }

    /**
     * Touchpad button state with clickpad left/right resolution. Reached only for
     * SOURCE_TOUCHPAD events in capture mode. A single-button pad reports every
     * press as BUTTON_PRIMARY, so on PRESS the Touchpad picks the pressing finger
     * (the slowest contact) and returns left/right from its position; that choice
     * is latched in {@link #lastTouchpadBtnPressed}. On RELEASE the latch is
     * dropped regardless of where the finger now rests, so a finger drifting
     * across the midline cannot strand a held button.
     */
    private void updateTouchpadButtonStateFromEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int bs = event.getButtonState();
        if (action == MotionEvent.ACTION_BUTTON_PRESS) {
            int wire = pointerController.clickpadButton(event);
            lastTouchpadBtnPressed = (wire == 0x111) // BTN_RIGHT
                    ? MotionEvent.BUTTON_SECONDARY : MotionEvent.BUTTON_PRIMARY;
            bs &= ~(MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY);
            bs |= lastTouchpadBtnPressed;
        } else if (action == MotionEvent.ACTION_BUTTON_RELEASE) {
            // Release exactly what we pressed: the latch, not the current position.
            bs &= ~(MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY);
            lastTouchpadBtnPressed = 0;
        } else if (lastTouchpadBtnPressed != 0) {
            // While held, keep the latched button instead of the hardware's
            // generic primary so the compositor sees a consistent left/right.
            bs &= ~(MotionEvent.BUTTON_PRIMARY | MotionEvent.BUTTON_SECONDARY);
            bs |= lastTouchpadBtnPressed;
        }
        updateMouseButtonState(bs);
    }

    private void releaseAllMouseButtons() {
        if (savedBS == 0)
            return;
        for (int[] btn : BUTTON_MAP) {
            if ((savedBS & btn[0]) != 0 && mNative != null)
                mNative.sendMouseButton(btn[1], false);
        }
        savedBS = 0;
    }

    /**
     * Releases keys this window forwarded, for callers that end interception
     * without a lifecycle transition to hang it off.
     *
     * <p>The accessibility service can stop -- the switch turned off, the
     * activity going away, the system reclaiming it -- between a key's press and
     * its release. Nothing else lifts a key in that window, so the desktop holds
     * it down until the user presses that same key again.
     */
    public void releaseForwardedKeys() {
        releaseAllForwardedKeys();
    }

    private boolean isMouseEvent(MotionEvent event) {
        int source = event.getSource();
        if (event.getPointerCount() == 0)
            return false;
        int toolType = event.getToolType(Math.min(event.getActionIndex(),
                event.getPointerCount() - 1));
        // Pens are sent through the tablet protocol before this mouse/touch split.
        if (toolType == MotionEvent.TOOL_TYPE_STYLUS
                || toolType == MotionEvent.TOOL_TYPE_ERASER)
            return false;
        if ((source & InputDevice.SOURCE_TOUCHSCREEN) == InputDevice.SOURCE_TOUCHSCREEN)
            return false;
        if ((source & InputDevice.SOURCE_MOUSE) != InputDevice.SOURCE_MOUSE)
            return false;
        return toolType == MotionEvent.TOOL_TYPE_MOUSE
            || toolType == MotionEvent.TOOL_TYPE_FINGER;
    }

    private boolean isMouseKeyEvent(KeyEvent event) {
        return event.isFromSource(InputDevice.SOURCE_MOUSE)
                || event.isFromSource(InputDevice.SOURCE_MOUSE_RELATIVE);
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
            pointerController.setPointerPosition(event.getX(), event.getY());
        }
        mNative.sendMouseMotion(nativeCoords[0], nativeCoords[1], dx, dy);

        updateMouseButtonStateFromEvent(event);
        return true;
    }

    private float touchpadScrollScale() {
        float nativeScale;
        if (autoStretch) {
            nativeScale = (customScreenHeight > 0 && viewHeight > 0)
                    ? (float) customScreenHeight / viewHeight : 0.5f;
        } else {
            nativeScale = (surfaceScale > 0f) ? (1.0f / surfaceScale) : 0.5f;
        }
        float dir = touchpadScrollReversed ? -1.0f : 1.0f;
        return nativeScale * touchpadScrollSpeed * 0.4f * dir;
    }

    private boolean handleTouchpadScroll(MotionEvent event) {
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
            if (scrollY != 0f)
                mNative.sendMouseScroll(0, scrollY * scale);
            if (scrollX != 0f)
                mNative.sendMouseScroll(1, scrollX * scale);
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            mNative.sendMouseScroll(0, 0f);
            mNative.sendMouseScroll(1, 0f);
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
                if (TabletBridge.isTabletTool(event.getToolType(pointerIdx)))
                    return true;
                // fall through
            case MotionEvent.ACTION_POINTER_DOWN:
                if (TabletBridge.isTabletTool(event.getToolType(pointerIdx)))
                    return true;
                float[] downCoords = convertToNativeCoords(event.getX(pointerIdx), event.getY(pointerIdx));
                forwardedTouches.send(0, pointerId, downCoords[0], downCoords[1]);
                forwardedTouches.frame();
                return true;
            
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                if (TabletBridge.isTabletTool(event.getToolType(pointerIdx)))
                    return true;
                float[] upCoords = convertToNativeCoords(event.getX(pointerIdx), event.getY(pointerIdx));
                forwardedTouches.send(1, pointerId, upCoords[0], upCoords[1]);
                if (action == MotionEvent.ACTION_UP)
                    forwardedTouches.releaseAll();
                forwardedTouches.frame();
                return true;
            
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < event.getPointerCount(); i++) {
                    if (TabletBridge.isTabletTool(event.getToolType(i)))
                        continue;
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
        if (!autoStretch)
            return 1.0f / surfaceScale;
        return (customScreenWidth > 0 && viewWidth > 0)
                ? (float) customScreenWidth / viewWidth : 1.0f;
    }

    private float nativeScaleY() {
        if (!autoStretch)
            return 1.0f / surfaceScale;
        return (customScreenHeight > 0 && viewHeight > 0)
                ? (float) customScreenHeight / viewHeight : 1.0f;
    }

    private float[] convertToNativeCoords(float x, float y) {
        if (!autoStretch && customScreenWidth > 0 && surfaceScale == 1f
                && mRoot != null && mRoot.getWidth() > 0 && mRoot.getWidth() != customScreenWidth) {
            relayout();
        }
        float scaleX = nativeScaleX();
        float scaleY = nativeScaleY();
        if (autoStretch) {
            return new float[]{x * scaleX, y * scaleY};
        }
        return new float[]{(x - surfaceOffsetX) * scaleX, (y - surfaceOffsetY) * scaleY};
    }
    
}
