package com.wayshim.consumer.hud;

import android.app.AlertDialog;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.DashPathEffect;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.LayoutInflater;
import android.view.View;
import android.widget.Button;
import android.widget.TextView;

import com.wayshim.consumer.EditorialUi;
import com.wayshim.consumer.R;

import java.util.List;

/**
 * Pure architectural drafting canvas renderer and first-time notice dialog
 * helper for {@link HudOverlayView}.
 */
final class HudDraftingRenderer {
    private final Paint mGuidePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mSelfGuidePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mSelectBorderPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mHandleDotPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mQuickActionBgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mQuickActionTextPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mGridPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    HudDraftingRenderer(float density) {
        mGuidePaint.setColor(0xFF5B1987);
        mGuidePaint.setStrokeWidth(2f);
        mGuidePaint.setStyle(Paint.Style.STROKE);
        mGuidePaint.setPathEffect(new DashPathEffect(new float[]{8, 8}, 0));

        mSelfGuidePaint.setColor(0xFF4A4256);
        mSelfGuidePaint.setStrokeWidth(2f);
        mSelfGuidePaint.setStyle(Paint.Style.STROKE);
        mSelfGuidePaint.setPathEffect(new DashPathEffect(new float[]{4, 4}, 0));

        mSelectBorderPaint.setColor(0xFF5B1987);
        mSelectBorderPaint.setStrokeWidth(1.5f * density);
        mSelectBorderPaint.setStyle(Paint.Style.STROKE);

        mHandleDotPaint.setColor(0xFF5B1987);
        mHandleDotPaint.setStyle(Paint.Style.FILL);

        mQuickActionTextPaint.setTextSize(10.5f * density);
        mQuickActionTextPaint.setTypeface(Typeface.MONOSPACE);
        mQuickActionTextPaint.setTextAlign(Paint.Align.CENTER);

        mGridPaint.setColor(0x55D9D9D9);
        mGridPaint.setStrokeWidth(1f);
        mGridPaint.setStyle(Paint.Style.STROKE);
    }

    void drawEditOverlay(Canvas canvas, float w, float h, float density,
                         List<Float> activeVerticalGuides, List<Float> activeHorizontalGuides,
                         List<Float> activeSelfVerticalGuides, List<Float> activeSelfHorizontalGuides,
                         View selectedView, HudButton selectedButton) {
        // 1. Lilac drafting paper backdrop (#F5F2F8)
        canvas.drawColor(0xF5F5F2F8);

        // 2. Minor (16dp) & Major (64dp) architectural drafting grid
        float minor = 16f * density;
        float major = 64f * density;
        mGridPaint.setColor(0x66D9D9D9);
        mGridPaint.setStrokeWidth(1f);
        for (float gx = minor; gx < w; gx += minor) {
            canvas.drawLine(gx, 0, gx, h, mGridPaint);
        }
        for (float gy = minor; gy < h; gy += minor) {
            canvas.drawLine(0, gy, w, gy, mGridPaint);
        }
        mGridPaint.setColor(0x334A4256);
        mGridPaint.setStrokeWidth(1f * density);
        for (float gx = major; gx < w; gx += major) {
            canvas.drawLine(gx, 0, gx, h, mGridPaint);
        }
        for (float gy = major; gy < h; gy += major) {
            canvas.drawLine(0, gy, w, gy, mGridPaint);
        }

        // 2b. Outer architectural drafting sheet border + center axis ticks
        float margin = 10f * density;
        float tick = 6f * density;
        mGridPaint.setColor(0x884A4256);
        mGridPaint.setStrokeWidth(1f * density);
        canvas.drawRect(margin, margin, w - margin, h - margin, mGridPaint);
        canvas.drawLine(w * 0.5f, margin, w * 0.5f, margin + tick, mGridPaint);
        canvas.drawLine(w * 0.5f, h - margin - tick, w * 0.5f, h - margin, mGridPaint);
        canvas.drawLine(margin, h * 0.5f, margin + tick, h * 0.5f, mGridPaint);
        canvas.drawLine(w - margin - tick, h * 0.5f, w - margin, h * 0.5f, mGridPaint);

        // 3. Magnetic alignment guidelines
        for (float x : activeVerticalGuides) {
            canvas.drawLine(x, 0, x, h, mGuidePaint);
        }
        for (float y : activeHorizontalGuides) {
            canvas.drawLine(0, y, w, y, mGuidePaint);
        }
        for (float x : activeSelfVerticalGuides) {
            canvas.drawLine(x, 0, x, h, mSelfGuidePaint);
        }
        for (float y : activeSelfHorizontalGuides) {
            canvas.drawLine(0, y, w, y, mSelfGuidePaint);
        }

        // 4. Selection box, square handles, dimension callout, and quick actions
        if (selectedView != null && selectedButton != null) {
            float bw = selectedView.getWidth();
            float bh = selectedView.getHeight();
            if (bw <= 0 || bh <= 0) {
                bw = selectedButton.widthDp * density;
                bh = selectedButton.heightDp * density;
            }
            float pad = 3f * density;
            float left = selectedView.getX() - pad;
            float top = selectedView.getY() - pad;
            float right = selectedView.getX() + bw + pad;
            float bottom = selectedView.getY() + bh + pad;

            canvas.drawRect(left, top, right, bottom, mSelectBorderPaint);

            float hs = 3.5f * density;
            canvas.drawRect(left - hs, top - hs, left + hs, top + hs, mHandleDotPaint);
            canvas.drawRect(right - hs, bottom - hs, right + hs, bottom + hs, mHandleDotPaint);

            mQuickActionTextPaint.setColor(0xFF5B1987);
            String dimLabel = Math.round(bw / density) + " × " + Math.round(bh / density) + " dp";
            canvas.drawText(dimLabel, (left + right) * 0.5f, top - 6f * density, mQuickActionTextPaint);

            float pillH = 26f * density;
            float pillW = 46f * density;
            float pillY = bottom + 8f * density;
            float gap = 6f * density;
            float centerX = (left + right) * 0.5f;
            float p2 = centerX - pillW * 0.5f;
            float p1 = p2 - gap - pillW;
            float p3 = p2 + pillW + gap;

            drawActionPillWithIcon(canvas, p1, pillY, pillW, pillH, 0xFFFFFFFF, 0xFF5B1987, HudVectorIcons.ICON_CUSTOM, 0xFF5B1987, density);
            drawActionPillWithIcon(canvas, p2, pillY, pillW, pillH, 0xFFFFFFFF, 0xFF121212, HudVectorIcons.ICON_COPY, 0xFF121212, density);
            drawActionPillWithIcon(canvas, p3, pillY, pillW, pillH, 0xFFFFFFFF, 0xFF4A4256, HudVectorIcons.ICON_DELETE, 0xFF5B1987, density);
        }
    }

    private void drawActionPillWithIcon(Canvas canvas, float x, float y, float w, float h,
                                        int bgColor, int strokeColor, String iconId, int iconColor, float density) {
        RectF r = new RectF(x, y, x + w, y + h);
        mQuickActionBgPaint.setStyle(Paint.Style.FILL);
        mQuickActionBgPaint.setColor(bgColor);
        canvas.drawRect(r, mQuickActionBgPaint);

        mQuickActionBgPaint.setStyle(Paint.Style.STROKE);
        mQuickActionBgPaint.setStrokeWidth(1f * density);
        mQuickActionBgPaint.setColor(strokeColor);
        canvas.drawRect(r, mQuickActionBgPaint);

        mQuickActionTextPaint.setColor(iconColor);
        HudVectorIcons.drawIcon(canvas, iconId, x + w * 0.5f, y + h * 0.5f, 15f * density, mQuickActionTextPaint);
    }

    static void showFirstTimeNoticeDialog(Context ctx, Runnable onAcknowledged) {
        View dialogView = LayoutInflater.from(ctx).inflate(R.layout.dialog_editorial_info, null);
        ((TextView) dialogView.findViewById(R.id.txt_dialog_title)).setText(R.string.hud_overlay_orientation_title);
        ((TextView) dialogView.findViewById(R.id.txt_dialog_message)).setText(R.string.hud_overlay_orientation_message);
        Button gotIt = dialogView.findViewById(R.id.btn_dialog_primary);
        gotIt.setText(R.string.hud_overlay_got_it);

        AlertDialog dialog = EditorialUi.showDialog(ctx, dialogView, 440, 0);
        dialog.setCancelable(false);
        gotIt.setOnClickListener(v -> {
            if (onAcknowledged != null) onAcknowledged.run();
            dialog.dismiss();
        });
    }
}
