package com.wayshim.consumer;

import android.app.Activity;
import android.util.Log;
import android.view.Gravity;
import android.view.PointerIcon;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;

/**
 * Fullscreen, surface aspect-ratio layout, and virtual keyboard positioning
 * helpers for {@link MainActivity}.
 */
final class MainActivityLayoutHelper {

    float surfaceOffsetX = 0f;
    float surfaceOffsetY = 0f;
    float surfaceScale = 1f;

    void setupFullscreen(Activity act) {
        WindowInsetsController ctrl = act.getWindow().getInsetsController();
        if (ctrl != null) {
            ctrl.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
            ctrl.setSystemBarsBehavior(
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
        act.getWindow().getAttributes().layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
    }

    void setupCursorHiding(Activity act, SurfaceView surfaceView) {
        if (surfaceView != null) {
            surfaceView.setPointerIcon(PointerIcon.getSystemIcon(act, PointerIcon.TYPE_NULL));
        }
    }

    void relayout(SurfaceView surfaceView, FrameLayout root, DisplaySessionController sessionController) {
        if (surfaceView == null) return;
        boolean stretch = sessionController == null || sessionController.isAutoStretch();
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) surfaceView.getLayoutParams();

        if (stretch) {
            boolean changed = lp.width != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.height != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.gravity != Gravity.NO_GRAVITY
                    || lp.leftMargin != 0
                    || lp.topMargin != 0
                    || lp.bottomMargin != 0;
            lp.width = FrameLayout.LayoutParams.MATCH_PARENT;
            lp.height = FrameLayout.LayoutParams.MATCH_PARENT;
            lp.gravity = Gravity.NO_GRAVITY;
            lp.leftMargin = 0;
            lp.topMargin = 0;
            lp.bottomMargin = 0;
            surfaceOffsetX = 0f;
            surfaceOffsetY = 0f;
            surfaceScale = 1f;
            if (changed) surfaceView.setLayoutParams(lp);
        } else {
            adjustSurfaceViewLayout(surfaceView, root, sessionController, lp);
        }
    }

    private void adjustSurfaceViewLayout(SurfaceView surfaceView, FrameLayout root,
                                         DisplaySessionController sessionController,
                                         FrameLayout.LayoutParams lp) {
        int customW = sessionController != null ? sessionController.getCustomScreenWidth() : 0;
        int customH = sessionController != null ? sessionController.getCustomScreenHeight() : 0;
        if (customW <= 0 || customH <= 0 || root == null) {
            boolean changed = lp.width != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.height != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.gravity != Gravity.NO_GRAVITY
                    || lp.leftMargin != 0
                    || lp.topMargin != 0
                    || lp.bottomMargin != 0;
            lp.width = FrameLayout.LayoutParams.MATCH_PARENT;
            lp.height = FrameLayout.LayoutParams.MATCH_PARENT;
            lp.gravity = Gravity.NO_GRAVITY;
            lp.leftMargin = 0;
            lp.topMargin = 0;
            lp.bottomMargin = 0;
            if (changed) surfaceView.setLayoutParams(lp);
            surfaceOffsetX = 0f;
            surfaceOffsetY = 0f;
            surfaceScale = 1f;
            return;
        }

        int parentW = root.getWidth();
        int parentH = root.getHeight();
        if (parentW <= 0 || parentH <= 0) {
            root.post(() -> relayout(surfaceView, root, sessionController));
            return;
        }
        int availH = Math.max(1, parentH);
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
                || lp.bottomMargin != 0;
        lp.width = surfaceW;
        lp.height = surfaceH;
        lp.gravity = Gravity.CENTER;
        lp.leftMargin = 0;
        lp.topMargin = 0;
        lp.bottomMargin = 0;
        if (changed) surfaceView.setLayoutParams(lp);

        surfaceOffsetX = (parentW - surfaceW) / 2f;
        surfaceOffsetY = (availH - surfaceH) / 2f;
        surfaceScale = (float) surfaceW / customW;
    }

    void positionVirtualKeyboard(VirtualKeyboardView vk, FrameLayout root, float density) {
        if (vk == null || root == null) return;
        vk.updateScreenSize();
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) vk.getLayoutParams();
        if (lp == null) return;

        if (vk.isSplitArcMode()) {
            if (lp.width != FrameLayout.LayoutParams.MATCH_PARENT
                    || lp.height != FrameLayout.LayoutParams.MATCH_PARENT) {
                lp.width = FrameLayout.LayoutParams.MATCH_PARENT;
                lp.height = FrameLayout.LayoutParams.MATCH_PARENT;
                vk.setLayoutParams(lp);
            }
            vk.setTranslationX(0f);
            vk.setTranslationY(0f);
            return;
        }

        if (lp.width != FrameLayout.LayoutParams.WRAP_CONTENT
                || lp.height != FrameLayout.LayoutParams.WRAP_CONTENT) {
            lp.width = FrameLayout.LayoutParams.WRAP_CONTENT;
            lp.height = FrameLayout.LayoutParams.WRAP_CONTENT;
            vk.setLayoutParams(lp);
            if (vk.getVisibility() == View.VISIBLE) {
                vk.post(() -> positionVirtualKeyboard(vk, root, density));
            }
            return;
        }

        int w = vk.getMeasuredWidth();
        int h = vk.getMeasuredHeight();
        if (w <= 0 || h <= 0) {
            if (vk.getVisibility() == View.VISIBLE) {
                vk.post(() -> positionVirtualKeyboard(vk, root, density));
            }
            return;
        }
        int parentW = root.getWidth();
        int parentH = root.getHeight();
        if (parentW <= 0 || parentH <= 0) {
            if (vk.getVisibility() == View.VISIBLE) {
                vk.post(() -> positionVirtualKeyboard(vk, root, density));
            }
            return;
        }
        float x = (parentW - w) / 2f;
        float y = parentH - h - Math.round(50 * density);
        x = Math.max(0, Math.min(x, parentW - w));
        y = Math.max(0, Math.min(y, parentH - h));
        vk.setTranslationX(x);
        vk.setTranslationY(y);
        Log.d("VirtualKeyboard", "positionVirtualKeyboard: x=" + x + ", y=" + y
                + " parent=" + parentW + "x" + parentH + " view=" + w + "x" + h);
    }
}
