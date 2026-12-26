package com.wayshim.consumer;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.util.Log;

/**
 * Audio focus, microphone, and camera permission/lifecycle helper for {@link MainActivity}.
 */
final class MainActivityMediaHelper {

    private static final String TAG = "Wayshim";
    static final int REQ_RECORD_AUDIO = 1001;
    static final int REQ_CAMERA = 1002;

    private AudioManager mAudioManager;
    private AudioFocusRequest mAudioFocusRequest;
    private boolean mCameraInited = false;

    void setupMediaAudio(Activity act) {
        act.setVolumeControlStream(AudioManager.STREAM_MUSIC);
        mAudioManager = act.getSystemService(AudioManager.class);
        if (mAudioManager == null) return;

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

    void requestMediaAudioFocus() {
        if (mAudioManager == null || mAudioFocusRequest == null) return;
        int result = mAudioManager.requestAudioFocus(mAudioFocusRequest);
        if (result != AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
            Log.w(TAG, "media audio focus not granted: " + result);
        }
    }

    void abandonMediaAudioFocus() {
        if (mAudioManager != null && mAudioFocusRequest != null) {
            mAudioManager.abandonAudioFocusRequest(mAudioFocusRequest);
        }
    }

    void resetCameraFlag() {
        mCameraInited = false;
    }

    private static String computePrimaryCameraSocket(Activity act, String waylandSocketPath) {
        String wl = (waylandSocketPath != null && !waylandSocketPath.trim().isEmpty())
                ? waylandSocketPath.trim()
                : new java.io.File(act.getCacheDir(), "wayland-0").getAbsolutePath();
        int slash = wl.lastIndexOf('/');
        String base = slash >= 0 ? wl.substring(slash + 1) : wl;
        if (base.startsWith("wayland-") && !"wayland-0".equals(base) && base.length() > 8) {
            // Only the primary non-suffixed wayland-0 socket hosts the shared camera bridge.
            return null;
        }
        String dir = slash > 0 ? wl.substring(0, slash) : "/data/local/tmp";
        return dir + "/wayshim-camera.sock";
    }

    void applyCameraState(Activity act, AppSettingsStore store, String waylandSocketPath) {
        boolean want = store.isCameraEnabled();
        if (!want) {
            if (mCameraInited) {
                CameraServices.nativeDestroyCameraService();
                mCameraInited = false;
            }
            return;
        }
        String camSock = computePrimaryCameraSocket(act, waylandSocketPath);
        if (camSock != null) {
            CameraServices.nativeSetCameraSocketPath(camSock);
        }
        if (mCameraInited) return;
        if (act.checkSelfPermission(Manifest.permission.CAMERA)
                == PackageManager.PERMISSION_GRANTED) {
            CameraServices.nativeInitCameraService(act);
            mCameraInited = true;
        } else {
            act.requestPermissions(new String[]{Manifest.permission.CAMERA}, REQ_CAMERA);
        }
    }

    void applyAudioLatency(AppSettingsStore store, DisplaySessionController sessionController, Native n) {
        if (sessionController == null) return;
        sessionController.switchSessionIfNeeded();
        if (n != null) {
            n.setAudioLatency(store.getSpeakerLatencyMs(), store.getMicLatencyMs());
        }
    }

    void applyAudioKeepalive(AppSettingsStore store, DisplaySessionController sessionController, Native n) {
        if (sessionController == null) return;
        sessionController.switchSessionIfNeeded();
        if (n != null) {
            n.setAudioKeepalive(store.isAudioKeepalive());
        }
    }

    void applyMicState(Activity act, AppSettingsStore store,
                       DisplaySessionController sessionController, Native n) {
        if (sessionController == null) return;
        sessionController.switchSessionIfNeeded();
        if (n == null) return;
        if (!store.isMicEnabled()) {
            n.setMicEnabled(false);
            return;
        }
        if (act.checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                == PackageManager.PERMISSION_GRANTED) {
            n.setMicEnabled(true);
        } else {
            act.requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO}, REQ_RECORD_AUDIO);
        }
    }

    void onRequestPermissionsResult(Activity act, AppSettingsStore store, Native n,
                                    int requestCode, int[] grantResults) {
        if (requestCode == REQ_RECORD_AUDIO) {
            boolean granted = grantResults.length > 0
                    && grantResults[0] == PackageManager.PERMISSION_GRANTED;
            if (n != null) n.setMicEnabled(granted);
        } else if (requestCode == REQ_CAMERA) {
            boolean granted = grantResults.length > 0
                    && grantResults[0] == PackageManager.PERMISSION_GRANTED;
            if (granted && !mCameraInited && store.isCameraEnabled()) {
                CameraServices.nativeInitCameraService(act);
                mCameraInited = true;
            }
        }
    }
}
