package com.wayshim.consumer.hud;

import android.content.Context;
import android.graphics.RectF;
import android.view.View;
import android.widget.FrameLayout;

import com.wayshim.consumer.EditorialUi;
import com.wayshim.consumer.R;

import java.util.ArrayList;
import java.util.List;

/**
 * Group container geometry, drag-into-group, and sibling snap-bounds helpers
 * for {@link HudOverlayView}.
 */
final class HudGroupHelper {

    private HudGroupHelper() {}

    static boolean canJoinGroup(HudButton model) {
        return model != null && HudButton.WIDGET_STANDARD.equals(model.widgetType);
    }

    static HudGroupView findGroupUnder(FrameLayout container,
                                       float left, float top, int width, int height) {
        if (container == null) return null;
        float cx = left + width * 0.5f;
        float cy = top + height * 0.5f;
        for (int i = container.getChildCount() - 1; i >= 0; i--) {
            View child = container.getChildAt(i);
            if (!(child instanceof HudGroupView)) continue;
            if (cx >= child.getX() && cx <= child.getX() + child.getWidth()
                    && cy >= child.getY() && cy <= child.getY() + child.getHeight()) {
                return (HudGroupView) child;
            }
        }
        return null;
    }

    static void ensureGroupFits(HudButton group) {
        if (group == null || group.children == null || group.children.isEmpty()) return;
        final int gap = 4;
        final int maxSizeDp = 480;
        int pad = Math.max(0, group.padDp);
        int maxW = 0;
        int maxH = 0;
        for (HudButton child : group.children) {
            maxW = Math.max(maxW, child.widthDp);
            maxH = Math.max(maxH, child.heightDp);
        }
        if (maxW <= 0 || maxH <= 0) return;
        if (maxW + pad * 2 > group.widthDp) {
            group.widthDp = Math.min(maxSizeDp, maxW + pad * 2);
        }
        int contentW = Math.max(1, group.widthDp - pad * 2);
        int cols = Math.max(1, (contentW + gap) / (maxW + gap));
        cols = Math.min(cols, group.children.size());
        int rows = (group.children.size() + cols - 1) / cols;
        int neededH = pad * 2 + rows * maxH + Math.max(0, rows - 1) * gap;
        if (neededH > group.heightDp) {
            group.heightDp = Math.min(maxSizeDp, neededH);
        }
    }

    static List<RectF> getSiblingBounds(FrameLayout container, HudLayout layout, HudButton exclude) {
        List<RectF> list = new ArrayList<>();
        if (container == null || layout == null) return list;
        for (int i = 0; i < container.getChildCount(); i++) {
            View child = container.getChildAt(i);
            if (i < layout.floatingButtons.size()) {
                HudButton b = layout.floatingButtons.get(i);
                if (b != exclude) {
                    list.add(new RectF(child.getX(), child.getY(),
                            child.getX() + child.getWidth(), child.getY() + child.getHeight()));
                }
            }
        }
        return list;
    }

    static void showMoveIntoGroupChooser(Context ctx, HudLayout activeLayout, HudButton group,
                                          java.util.function.Consumer<HudButton> onPick) {
        if (group == null) return;
        final List<HudButton> candidates = new ArrayList<>();
        final List<CharSequence> labels = new ArrayList<>();
        for (HudButton b : activeLayout.floatingButtons) {
            if (b == group || !HudButton.WIDGET_STANDARD.equals(b.widgetType)) continue;
            candidates.add(b);
            boolean hasLabel = b.label != null && !b.label.isEmpty();
            labels.add(hasLabel ? b.label : ctx.getString(R.string.hud_widget_button));
        }
        if (candidates.isEmpty()) {
            EditorialUi.showToast(ctx, R.string.hud_group_no_candidates);
            return;
        }
        EditorialUi.showListDialog(ctx, R.string.hud_group_move_in_title,
                labels.toArray(new CharSequence[0]), -1,
                which -> onPick.accept(candidates.get(which)));
    }
}
