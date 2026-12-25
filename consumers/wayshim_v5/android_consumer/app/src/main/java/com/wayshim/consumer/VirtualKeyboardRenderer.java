package com.wayshim.consumer;

import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;

import java.util.List;

/**
 * Editorial pewter/violet rendering for {@link VirtualKeyboardView} in both
 * portrait floating and landscape split-arc layouts.
 */
final class VirtualKeyboardRenderer {
    static final int MD_SURFACE = 0xD92B2830;
    static final int MD_SURFACE_CONTAINER_HIGH = 0xEB6E6B75;
    static final int MD_SURFACE_CONTAINER = 0xEB45424C;
    static final int MD_PRIMARY_CONTAINER = 0xFF7B2CBF;
    static final int MD_ON_SURFACE = 0xFFFFFFFF;
    static final int MD_ON_SURFACE_VARIANT = 0xFFE2DCEB;
    static final int MD_ON_PRIMARY_CONTAINER = 0xFFFFFFFF;
    static final int MD_OUTLINE_VARIANT = 0xCC121212;

    static final float KEY_CORNER_DP = 0f;
    static final float WING_CORNER_DP = 0f;
    static final float BACKDROP_CORNER_DP = 0f;
    static final float HANDLE_WIDTH_DP = 40f;
    static final float HANDLE_HEIGHT_DP = 2f;

    static final int COLOR_TEXT_MUTED = MD_ON_SURFACE_VARIANT;
    static final int COLOR_PRIMARY = 0xFFB87BFF;
    static final int COLOR_SECONDARY = 0xFFD8C2FF;

    private final Paint bgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint keyBgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint subTextPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint handlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint keyStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint iconPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    VirtualKeyboardRenderer() {
        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setAntiAlias(true);
        textPaint.setTypeface(Typeface.MONOSPACE);
        textPaint.setColor(MD_ON_SURFACE);
        textPaint.clearShadowLayer();

        subTextPaint.setTextAlign(Paint.Align.CENTER);
        subTextPaint.setAntiAlias(true);
        subTextPaint.setTypeface(Typeface.MONOSPACE);
        subTextPaint.setColor(MD_ON_SURFACE_VARIANT);

        keyBgPaint.setAntiAlias(true);
        keyBgPaint.setStyle(Paint.Style.FILL);

        handlePaint.setColor(MD_ON_SURFACE_VARIANT);
        handlePaint.setAntiAlias(true);

        keyStrokePaint.setStyle(Paint.Style.STROKE);
        keyStrokePaint.setStrokeWidth(1);
        keyStrokePaint.setColor(MD_OUTLINE_VARIANT);
    }

    void drawPortrait(Canvas canvas, int width, int height, int dragHandleHeight,
                      int keyHeight, int theme, float density, int capsState,
                      List<VirtualKeyboardKey> keys) {
        if (keys.isEmpty()) return;

        if (theme != VirtualKeyboardView.THEME_TRANSPARENT_FULL) {
            bgPaint.setColor(MD_SURFACE);
            float rBg = Math.round(BACKDROP_CORNER_DP * density);
            canvas.drawRoundRect(0, 0, width, height, rBg, rBg, bgPaint);
        }

        handlePaint.setColor(MD_ON_SURFACE_VARIANT);
        handlePaint.setAlpha(0x66);
        float hw = Math.round(HANDLE_WIDTH_DP * density) / 2f;
        float hh = Math.round(HANDLE_HEIGHT_DP * density) / 2f;
        float hcx = width / 2f;
        float hcy = dragHandleHeight / 2f;
        canvas.drawRoundRect(hcx - hw, hcy - hh, hcx + hw, hcy + hh, hh, hh, handlePaint);

        float keyRadius = Math.round(KEY_CORNER_DP * density);
        for (VirtualKeyboardKey k : keys) {
            Rect r = k.rect;
            drawKeySurface(canvas, r.left, r.top, r.right, r.bottom,
                    keyRadius, k, 255, false, theme, density);

            if (!VirtualKeyboardIcons.drawKeyIcon(
                    canvas, k.internalLabel, iconPaint, MD_ON_SURFACE_VARIANT, COLOR_PRIMARY,
                    r.centerX(), r.centerY(), Math.min(r.width(), keyHeight) * 0.32f,
                    255, density, capsState)) {
                textPaint.setColor(resolveKeyTextColor(k));
                float textSize = keyHeight * 0.4f;
                if (textSize <= 0) textSize = 20;
                textPaint.setTextSize(textSize);
                textPaint.setFakeBoldText(false);
                float cx = r.centerX();
                float cy = r.centerY() - ((textPaint.descent() + textPaint.ascent()) / 2);
                String display = k.currentLabel != null ? k.currentLabel : k.defaultLabel;
                canvas.drawText(display, cx, cy, textPaint);
            }
        }
    }

    void drawSplitArc(Canvas canvas, VirtualKeyboardView host, float animProgress,
                      int theme, float density, int symbolLayer, int capsState,
                      boolean capsOrShiftActive, boolean touchScrollEnabled) {
        int alpha = Math.max(0, Math.min(255, Math.round(255 * animProgress)));
        float slideOffset = (1f - animProgress) * 24f * density;
        float cr = KEY_CORNER_DP * density;

        if (theme != VirtualKeyboardView.THEME_TRANSPARENT_FULL) {
            drawHalfBackdrop(canvas, host.mLeftClusterRect, slideOffset, alpha, density);
            drawHalfBackdrop(canvas, host.mRightClusterRect, slideOffset, alpha, density);
        }

        for (VirtualKeyboardKey k : host.mArcKeys) {
            Rect r = k.rect;
            float top = r.top + slideOffset;
            float bottom = r.bottom + slideOffset;

            drawKeySurface(canvas, r.left, top, r.right, bottom, cr, k, alpha, false, theme, density);

            textPaint.setColor(resolveKeyTextColor(k));
            textPaint.setAlpha(alpha);
            textPaint.setTextSize(16f * density);
            textPaint.setFakeBoldText(false);
            float cx = r.centerX();
            float cy = ((top + bottom) / 2f) - ((textPaint.descent() + textPaint.ascent()) / 2f);
            String display = getLetterDisplay(k, symbolLayer, capsOrShiftActive);
            canvas.drawText(display, cx, cy, textPaint);

            if (k.longPressNumber != null) {
                subTextPaint.setAlpha(Math.round(0xCC * (alpha / 255f)));
                subTextPaint.setTextSize(9f * density);
                canvas.drawText(k.longPressNumber, r.right - 6f * density, top + 11f * density, subTextPaint);
            }
        }

        if (host.mCapsKey != null) {
            drawSpecialButton(canvas, host.mCapsKey, alpha, slideOffset, cr, theme, density);
            VirtualKeyboardIcons.drawShiftIcon(canvas, iconPaint, MD_ON_SURFACE_VARIANT,
                    host.mCapsKey.rect.centerX(), host.mCapsKey.rect.centerY() + slideOffset,
                    host.mCapsKey.rect.height() * 0.42f, alpha, density, capsState);
        }
        if (host.mBkspKey != null) {
            drawSpecialButton(canvas, host.mBkspKey, alpha, slideOffset, cr, theme, density);
            VirtualKeyboardIcons.drawBackspaceIcon(canvas, iconPaint, MD_ON_SURFACE_VARIANT,
                    host.mBkspKey.rect.centerX(), host.mBkspKey.rect.centerY() + slideOffset,
                    host.mBkspKey.rect.height() * 0.40f, alpha, density);
        }
        if (host.mEnterKey != null) {
            drawSpecialButton(canvas, host.mEnterKey, alpha, slideOffset, cr, theme, density);
            VirtualKeyboardIcons.drawEnterIcon(canvas, iconPaint, MD_ON_SURFACE_VARIANT,
                    host.mEnterKey.rect.centerX(), host.mEnterKey.rect.centerY() + slideOffset,
                    host.mEnterKey.rect.height() * 0.40f, alpha, density);
        }
        if (host.mSymbolToggleKey != null) {
            drawSpecialButton(canvas, host.mSymbolToggleKey, alpha, slideOffset, cr, theme, density);
            drawCenteredLabel(canvas, host.mSymbolToggleKey.currentLabel,
                    host.mSymbolToggleKey.rect.centerX(),
                    host.mSymbolToggleKey.rect.centerY() + slideOffset,
                    COLOR_SECONDARY, 12.5f * density, alpha);
        }
        if (host.mCommaKey != null) {
            drawSpecialButton(canvas, host.mCommaKey, alpha, slideOffset, cr, theme, density);
            drawCenteredLabel(canvas, ",", host.mCommaKey.rect.centerX(),
                    host.mCommaKey.rect.centerY() + slideOffset,
                    COLOR_TEXT_MUTED, 14f * density, alpha);
        }
        if (host.mPeriodKey != null) {
            drawSpecialButton(canvas, host.mPeriodKey, alpha, slideOffset, cr, theme, density);
            drawCenteredLabel(canvas, ".", host.mPeriodKey.rect.centerX(),
                    host.mPeriodKey.rect.centerY() + slideOffset,
                    COLOR_TEXT_MUTED, 14f * density, alpha);
        }
        if (host.mLeftSpaceKey != null) {
            drawSpecialButton(canvas, host.mLeftSpaceKey, alpha, slideOffset, cr, theme, density);
        }
        if (host.mMinusKey != null) {
            drawSpecialButton(canvas, host.mMinusKey, alpha, slideOffset, cr, theme, density);
            drawCenteredLabel(canvas, "-", host.mMinusKey.rect.centerX(),
                    host.mMinusKey.rect.centerY() + slideOffset,
                    COLOR_TEXT_MUTED, 14f * density, alpha);
        }
        if (host.mRightSpaceKey != null) {
            drawSpecialButton(canvas, host.mRightSpaceKey, alpha, slideOffset, cr, theme, density);
        }
        if (host.mCornerDismissKey != null) {
            drawSpecialButton(canvas, host.mCornerDismissKey, alpha, slideOffset, cr, theme, density);
            VirtualKeyboardIcons.drawDismissIcon(canvas, COLOR_PRIMARY,
                    host.mCornerDismissKey.rect.centerX(),
                    host.mCornerDismissKey.rect.centerY() + slideOffset, alpha, density);
        }

        if (touchScrollEnabled && host.mTouchScrollPadKey != null
                && host.mTouchScrollPadKey.rect.width() > 0) {
            drawSpecialButton(canvas, host.mTouchScrollPadKey, alpha, slideOffset, cr, theme, density);
            drawScrollPadGlyph(canvas, host.mTouchScrollPadKey, slideOffset, alpha, density);
        }

        float wingSlideY = (1f - animProgress) * -16f * density;
        float wingCr = WING_CORNER_DP * density;
        for (VirtualKeyboardKey k : host.mWingKeys) {
            canvas.save();
            canvas.translate(0, wingSlideY);
            RectF r = k.wingBounds;
            drawKeySurface(canvas, r.left, r.top, r.right, r.bottom, wingCr, k, alpha, false, theme, density);
            textPaint.setColor(resolveKeyMutedTextColor(k));
            textPaint.setAlpha(alpha);
            textPaint.setTextSize(12f * density);
            textPaint.setFakeBoldText(true);
            float cx = k.wingBounds.centerX();
            float cy = k.wingBounds.centerY() - ((textPaint.descent() + textPaint.ascent()) / 2f);
            String display = k.currentLabel != null ? k.currentLabel : k.defaultLabel;
            canvas.drawText(display, cx, cy, textPaint);
            canvas.restore();
        }
    }

    private void drawHalfBackdrop(Canvas canvas, RectF bounds, float slideOffset,
                                  int alpha, float density) {
        if (bounds == null || bounds.isEmpty()) return;
        bgPaint.setColor(MD_SURFACE);
        bgPaint.setAlpha(Math.round(0.42f * alpha));
        float radius = Math.round(BACKDROP_CORNER_DP * density);
        canvas.drawRoundRect(bounds.left, bounds.top + slideOffset,
                bounds.right, bounds.bottom + slideOffset, radius, radius, bgPaint);
    }

    private void drawCenteredLabel(Canvas canvas, String label, float cx, float midY,
                                   int color, float textSize, int alpha) {
        textPaint.setColor(color);
        textPaint.setAlpha(alpha);
        textPaint.setTextSize(textSize);
        textPaint.setFakeBoldText(false);
        float cy = midY - ((textPaint.descent() + textPaint.ascent()) / 2f);
        canvas.drawText(label, cx, cy, textPaint);
    }

    private void drawScrollPadGlyph(Canvas canvas, VirtualKeyboardKey pad,
                                    float slideOffset, int alpha, float density) {
        float padCx = pad.rect.centerX();
        float padCy = pad.rect.centerY() + slideOffset;
        float padH = pad.rect.height();
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        p.setColor(COLOR_PRIMARY);
        p.setAlpha(Math.round(0xCC * (alpha / 255f)));
        p.setStyle(Paint.Style.STROKE);
        p.setStrokeWidth(2f * density);
        p.setStrokeCap(Paint.Cap.ROUND);
        float trackH = padH * 0.30f;
        canvas.drawLine(padCx, padCy - trackH, padCx, padCy + trackH, p);
        p.setStrokeWidth(1.6f * density);
        canvas.drawLine(padCx - 4f * density, padCy - trackH + 5f * density, padCx, padCy - trackH, p);
        canvas.drawLine(padCx + 4f * density, padCy - trackH + 5f * density, padCx, padCy - trackH, p);
        canvas.drawLine(padCx - 4f * density, padCy + trackH - 5f * density, padCx, padCy + trackH, p);
        canvas.drawLine(padCx + 4f * density, padCy + trackH - 5f * density, padCx, padCy + trackH, p);
    }

    private void drawSpecialButton(Canvas canvas, VirtualKeyboardKey k, int alpha,
                                   float slideOffset, float cr, int theme, float density) {
        if (k == null) return;
        Rect r = k.rect;
        drawKeySurface(canvas, r.left, r.top + slideOffset, r.right, r.bottom + slideOffset,
                cr, k, alpha, true, theme, density);
    }

    private void drawKeySurface(Canvas canvas, float l, float t, float r, float b,
                                float radiusPx, VirtualKeyboardKey k, int alpha,
                                boolean actionKey, int theme, float density) {
        boolean highlighted = k.pressed || k.modActive;
        keyBgPaint.setAlpha(alpha);
        if (theme == VirtualKeyboardView.THEME_FILLED || highlighted) {
            keyBgPaint.setStyle(Paint.Style.FILL);
            keyBgPaint.setColor(highlighted ? MD_PRIMARY_CONTAINER
                    : (actionKey ? MD_SURFACE_CONTAINER : MD_SURFACE_CONTAINER_HIGH));
            canvas.drawRoundRect(l, t, r, b, radiusPx, radiusPx, keyBgPaint);
            keyStrokePaint.setStyle(Paint.Style.STROKE);
            keyStrokePaint.setStrokeWidth(Math.max(1f, Math.round(density)));
            keyStrokePaint.setColor(highlighted ? COLOR_PRIMARY : MD_OUTLINE_VARIANT);
            keyStrokePaint.setAlpha(alpha);
            canvas.drawRoundRect(l, t, r, b, radiusPx, radiusPx, keyStrokePaint);
        } else if (theme == VirtualKeyboardView.THEME_BORDER_ONLY) {
            keyStrokePaint.setStyle(Paint.Style.STROKE);
            keyStrokePaint.setStrokeWidth(Math.max(1f, Math.round(density)));
            keyStrokePaint.setColor(MD_OUTLINE_VARIANT);
            keyStrokePaint.setAlpha(alpha);
            canvas.drawRoundRect(l, t, r, b, radiusPx, radiusPx, keyStrokePaint);
        }
    }

    private int resolveKeyTextColor(VirtualKeyboardKey k) {
        return (k.pressed || k.modActive) ? MD_ON_PRIMARY_CONTAINER : MD_ON_SURFACE;
    }

    private int resolveKeyMutedTextColor(VirtualKeyboardKey k) {
        return (k.pressed || k.modActive) ? MD_ON_PRIMARY_CONTAINER : MD_ON_SURFACE_VARIANT;
    }

    private String getLetterDisplay(VirtualKeyboardKey k, int symbolLayer, boolean capsOrShiftActive) {
        if (k == null) return "";
        String label = k.currentLabel != null ? k.currentLabel : k.defaultLabel;
        if (symbolLayer > 0) return label;
        if (label != null && label.length() == 1 && Character.isLetter(label.charAt(0))) {
            return capsOrShiftActive ? label.toUpperCase() : label.toLowerCase();
        }
        return label;
    }
}
