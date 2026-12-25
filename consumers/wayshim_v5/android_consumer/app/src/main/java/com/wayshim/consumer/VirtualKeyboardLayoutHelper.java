package com.wayshim.consumer;

import android.content.SharedPreferences;
import android.graphics.Rect;
import android.graphics.RectF;

import java.util.List;

/**
 * Geometry, cluster offset, and hit-testing calculations for {@link VirtualKeyboardView}.
 */
final class VirtualKeyboardLayoutHelper {

    private VirtualKeyboardLayoutHelper() {}

    static int layoutPortraitKeys(int viewW, int viewH, int dragHandleHeight, int padding,
                                  List<VirtualKeyboardKey> keys) {
        int totalRows = KeyboardKeySpecs.STANDARD_ROWS.length;
        if (totalRows == 0) return 20;

        int availH = viewH - dragHandleHeight - padding * (totalRows + 1);
        if (availH < 20) availH = 20;
        int keyHeight = availH / totalRows;
        if (keyHeight < 20) keyHeight = 20;

        int keyIndex = 0;
        for (int row = 0; row < totalRows; row++) {
            String[] rowLabels = KeyboardKeySpecs.STANDARD_ROWS[row];
            int numKeys = rowLabels.length;

            float totalWeight = 0;
            for (int c = 0; c < numKeys; c++) {
                totalWeight += keys.get(keyIndex + c).weight;
            }
            if (totalWeight <= 0) totalWeight = 1.0f;

            int rowWidth = viewW - padding * (numKeys + 1);
            if (rowWidth < 10) rowWidth = viewW;
            float unit = rowWidth / totalWeight;

            int rowY = dragHandleHeight + padding + row * (keyHeight + padding);
            if (rowY < 0) rowY = 0;

            int x = padding;
            for (int c = 0; c < numKeys; c++) {
                VirtualKeyboardKey k = keys.get(keyIndex + c);
                int w = (int) (unit * k.weight);
                if (w < 25) w = 25;
                if (c == numKeys - 1) {
                    w = viewW - x - padding;
                    if (w < 25) w = 25;
                }
                k.rect.set(x, rowY, x + w, rowY + keyHeight);
                x += w + padding;
            }
            keyIndex += numKeys;
        }
        return keyHeight;
    }

    static void layoutSplitArc(VirtualKeyboardView host, int viewW, int viewH,
                               SharedPreferences prefs, float density,
                               int symbolLayer, boolean rh, boolean touchScrollEnabled) {
        if (viewW <= 0 || viewH <= 0) return;

        float bottomMarginDp = prefs.getFloat("keyboard_bottom_margin_dp", 8f);
        float customKeyHDp = prefs.getFloat("keyboard_key_height_dp", 42f);

        float u = 38f * density;
        float keyH = customKeyHDp * density;
        float gap = 5f * density;
        float indent = 0.5f * u;
        float capsW = 1.5f * u;
        float bkspW = 1.5f * u;
        float enterW = 1.5f * u;
        float margin = 8f * density;
        float rightMargin = viewW - margin;

        float row3Bottom = viewH - bottomMarginDp * density;
        float row3Top = row3Bottom - keyH;
        float row2Bottom = row3Top - gap;
        float row2Top = row2Bottom - keyH;
        float row1Bottom = row2Top - gap;
        float row1Top = row1Bottom - keyH;
        float row0Bottom = row1Top - gap;
        float row0Top = row0Bottom - keyH;

        for (VirtualKeyboardKey k : host.mArcKeys) {
            if (k.isRight) continue;
            k.keyHeight = keyH;
            k.keyWidth = u;
            float kLeft, kTop;
            if (k.ringIndex == 2) {
                kLeft = margin + k.colIndex * (u + gap);
                kTop = row0Top;
            } else if (k.ringIndex == 1) {
                kLeft = margin + indent + k.colIndex * (u + gap);
                kTop = row1Top;
            } else {
                kLeft = margin + capsW + gap + k.colIndex * (u + gap);
                kTop = row2Top;
            }
            k.rect.set(Math.round(kLeft), Math.round(kTop), Math.round(kLeft + u), Math.round(kTop + keyH));
            k.currentCx = k.rect.centerX();
            k.currentCy = k.rect.centerY();
        }

        if (host.mCapsKey != null) {
            host.mCapsKey.keyHeight = keyH;
            host.mCapsKey.keyWidth = capsW;
            host.mCapsKey.rect.set(Math.round(margin), Math.round(row2Top),
                    Math.round(margin + capsW), Math.round(row2Bottom));
            host.mCapsKey.currentCx = host.mCapsKey.rect.centerX();
            host.mCapsKey.currentCy = host.mCapsKey.rect.centerY();
            if (symbolLayer == 1) host.mCapsKey.currentLabel = "=\\<";
            else if (symbolLayer == 2) host.mCapsKey.currentLabel = "?123";
            else host.mCapsKey.currentLabel = "Caps";
        }

        if (host.mSymbolToggleKey != null) {
            host.mSymbolToggleKey.keyHeight = keyH;
            host.mSymbolToggleKey.keyWidth = capsW;
            host.mSymbolToggleKey.rect.set(Math.round(margin), Math.round(row3Top),
                    Math.round(margin + capsW), Math.round(row3Bottom));
            host.mSymbolToggleKey.currentLabel = (symbolLayer == 0) ? "?123" : "ABC";
        }

        float commaLeft = margin + capsW + gap;
        if (host.mCommaKey != null) {
            host.mCommaKey.keyHeight = keyH;
            host.mCommaKey.keyWidth = u;
            host.mCommaKey.rect.set(Math.round(commaLeft), Math.round(row3Top),
                    Math.round(commaLeft + u), Math.round(row3Bottom));
            host.mCommaKey.currentLabel = ",";
        }

        float spaceLeft = commaLeft + u + gap;
        float spaceW = Math.max(76f * density, 2.0f * u);
        if (host.mLeftSpaceKey != null) {
            host.mLeftSpaceKey.keyHeight = keyH;
            host.mLeftSpaceKey.keyWidth = spaceW;
            host.mLeftSpaceKey.rect.set(Math.round(spaceLeft), Math.round(row3Top),
                    Math.round(spaceLeft + spaceW), Math.round(row3Bottom));
            host.mLeftSpaceKey.currentLabel = "";
        }

        float minusLeft = spaceLeft + spaceW + gap;
        if (host.mMinusKey != null) {
            host.mMinusKey.keyHeight = keyH;
            host.mMinusKey.keyWidth = u;
            host.mMinusKey.rect.set(Math.round(minusLeft), Math.round(row3Top),
                    Math.round(minusLeft + u), Math.round(row3Bottom));
            host.mMinusKey.currentLabel = "-";
        }

        for (VirtualKeyboardKey k : host.mArcKeys) {
            if (!k.isRight) continue;
            k.keyHeight = keyH;
            k.keyWidth = u;
            float kRight, kTop;
            if (k.ringIndex == 2) {
                kRight = rightMargin - (k.ringTotalKeys - 1 - k.colIndex) * (u + gap);
                kTop = row0Top;
            } else if (k.ringIndex == 1) {
                kRight = (rightMargin - indent) - (k.ringTotalKeys - 1 - k.colIndex) * (u + gap);
                kTop = row1Top;
            } else {
                kRight = (rightMargin - bkspW - gap) - (k.ringTotalKeys - 1 - k.colIndex) * (u + gap);
                kTop = row2Top;
            }
            float kLeft = kRight - u;
            k.rect.set(Math.round(kLeft), Math.round(kTop), Math.round(kRight), Math.round(kTop + keyH));
            k.currentCx = k.rect.centerX();
            k.currentCy = k.rect.centerY();
        }

        if (host.mBkspKey != null) {
            host.mBkspKey.keyHeight = keyH;
            host.mBkspKey.keyWidth = bkspW;
            host.mBkspKey.rect.set(Math.round(rightMargin - bkspW), Math.round(row2Top),
                    Math.round(rightMargin), Math.round(row2Bottom));
            host.mBkspKey.currentCx = host.mBkspKey.rect.centerX();
            host.mBkspKey.currentCy = host.mBkspKey.rect.centerY();
        }

        if (host.mEnterKey != null) {
            host.mEnterKey.keyHeight = keyH;
            host.mEnterKey.keyWidth = enterW;
            host.mEnterKey.rect.set(Math.round(rightMargin - enterW), Math.round(row3Top),
                    Math.round(rightMargin), Math.round(row3Bottom));
            host.mEnterKey.currentCx = host.mEnterKey.rect.centerX();
            host.mEnterKey.currentCy = host.mEnterKey.rect.centerY();
        }

        float periodRight = rightMargin - enterW - gap;
        if (host.mPeriodKey != null) {
            host.mPeriodKey.keyHeight = keyH;
            host.mPeriodKey.keyWidth = u;
            host.mPeriodKey.rect.set(Math.round(periodRight - u), Math.round(row3Top),
                    Math.round(periodRight), Math.round(row3Bottom));
            host.mPeriodKey.currentLabel = ".";
        }

        float spaceRRight = periodRight - u - gap;
        if (host.mRightSpaceKey != null) {
            host.mRightSpaceKey.keyHeight = keyH;
            host.mRightSpaceKey.keyWidth = spaceW;
            host.mRightSpaceKey.rect.set(Math.round(spaceRRight - spaceW), Math.round(row3Top),
                    Math.round(spaceRRight), Math.round(row3Bottom));
            host.mRightSpaceKey.currentLabel = "";
        }

        float disW = 52f * density;
        float disRight = spaceRRight - spaceW - gap;
        if (host.mCornerDismissKey != null) {
            host.mCornerDismissKey.keyHeight = keyH;
            host.mCornerDismissKey.keyWidth = disW;
            host.mCornerDismissKey.rect.set(Math.round(disRight - disW), Math.round(row3Top),
                    Math.round(disRight), Math.round(row3Bottom));
        }

        if (host.mTouchScrollPadKey != null) {
            if (touchScrollEnabled) {
                host.mTouchScrollPadKey.keyHeight = (2 * keyH) + gap;
                host.mTouchScrollPadKey.keyWidth = u;
                host.mTouchScrollPadKey.isRight = !rh;
                if (rh) {
                    float fRight = margin + indent + 3 * (u + gap) + u;
                    float padLeft = fRight + gap;
                    host.mTouchScrollPadKey.rect.set(Math.round(padLeft), Math.round(row1Top),
                            Math.round(padLeft + u), Math.round(row2Bottom));
                } else {
                    float hLeft = (rightMargin - indent) - 3 * (u + gap) - u;
                    float padRight = hLeft - gap;
                    host.mTouchScrollPadKey.rect.set(Math.round(padRight - u), Math.round(row1Top),
                            Math.round(padRight), Math.round(row2Bottom));
                }
                host.mTouchScrollPadKey.currentCx = host.mTouchScrollPadKey.rect.centerX();
                host.mTouchScrollPadKey.currentCy = host.mTouchScrollPadKey.rect.centerY();
            } else {
                host.mTouchScrollPadKey.rect.set(0, 0, 0, 0);
                host.mTouchScrollPadKey.currentCx = -1000f;
                host.mTouchScrollPadKey.currentCy = -1000f;
            }
        }

        float wingColW = 44f * density;
        float wingBtnH = 32f * density;
        float wingSpacing = 4f * density;
        float wingBottom = row0Top - 10f * density;
        float wingRow1Top = wingBottom - wingBtnH;
        float wingRow0Top = wingRow1Top - wingSpacing - wingBtnH;
        float wingTop = Math.max(8f * density, wingRow0Top);

        for (VirtualKeyboardKey k : host.mWingKeys) {
            if (k.isRight) continue;
            int col = k.wingIndex % 3;
            int row = k.wingIndex / 3;
            float kLeft = margin + col * (wingColW + wingSpacing);
            float kTop = wingTop + row * (wingBtnH + wingSpacing);
            k.beveledPath = null;
            k.wingBounds.set(kLeft, kTop, kLeft + wingColW, kTop + wingBtnH);
        }

        for (VirtualKeyboardKey k : host.mWingKeys) {
            if (!k.isRight) continue;
            int col;
            int row;
            if (k.wingIndex >= 12) {
                col = -1;
                row = k.wingIndex - 12;
            } else {
                int idx = k.wingIndex - 6;
                col = idx % 3;
                row = idx / 3;
            }
            float kRight = rightMargin - (2 - col) * (wingColW + wingSpacing);
            float kLeft = kRight - wingColW;
            float kTop = wingTop + row * (wingBtnH + wingSpacing);
            k.beveledPath = null;
            k.wingBounds.set(kLeft, kTop, kRight, kTop + wingBtnH);
        }

        applyHalfOffset(host, false, host.mSplitLeftPctX * viewW, host.mSplitLeftPctY * viewH, density);
        applyHalfOffset(host, true, host.mSplitRightPctX * viewW, host.mSplitRightPctY * viewH, density);
    }

    private static void applyHalfOffset(VirtualKeyboardView host, boolean right,
                                        float dx, float dy, float density) {
        RectF bounds = right ? host.mRightClusterRect : host.mLeftClusterRect;
        bounds.setEmpty();
        int idx = Math.round(dx);
        int idy = Math.round(dy);

        for (VirtualKeyboardKey k : host.mArcKeys) {
            if (k.isRight != right) continue;
            offsetKey(host, k, idx, idy);
            unionRect(bounds, k.rect);
        }
        for (VirtualKeyboardKey k : host.mWingKeys) {
            if (k.isRight != right) continue;
            k.wingBounds.offset(dx, dy);
            if (!k.wingBounds.isEmpty()) {
                if (bounds.isEmpty()) bounds.set(k.wingBounds);
                else bounds.union(k.wingBounds);
            }
        }
        if (right) {
            addHalfKey(host, bounds, host.mBkspKey, idx, idy);
            addHalfKey(host, bounds, host.mEnterKey, idx, idy);
            addHalfKey(host, bounds, host.mPeriodKey, idx, idy);
            addHalfKey(host, bounds, host.mRightSpaceKey, idx, idy);
            addHalfKey(host, bounds, host.mCornerDismissKey, idx, idy);
        } else {
            addHalfKey(host, bounds, host.mCapsKey, idx, idy);
            addHalfKey(host, bounds, host.mSymbolToggleKey, idx, idy);
            addHalfKey(host, bounds, host.mCommaKey, idx, idy);
            addHalfKey(host, bounds, host.mLeftSpaceKey, idx, idy);
            addHalfKey(host, bounds, host.mMinusKey, idx, idy);
        }
        if (host.mTouchScrollPadKey != null && host.mTouchScrollPadKey.isRight == right) {
            addHalfKey(host, bounds, host.mTouchScrollPadKey, idx, idy);
        }

        if (!bounds.isEmpty()) {
            int pad = Math.round(6f * density);
            bounds.inset(-pad, -pad);
        }
    }

    private static void addHalfKey(VirtualKeyboardView host, RectF bounds,
                                   VirtualKeyboardKey k, int dx, int dy) {
        if (k == null || k.rect.isEmpty()) return;
        offsetKey(host, k, dx, idy_fix(dy));
        unionRect(bounds, k.rect);
    }

    private static int idy_fix(int dy) {
        return dy;
    }

    private static void offsetKey(VirtualKeyboardView host, VirtualKeyboardKey k, int dx, int dy) {
        if (k == null || k.rect.isEmpty()) return;
        k.rect.offset(dx, dy);
        if (k.isArc || k == host.mTouchScrollPadKey) {
            k.currentCx += dx;
            k.currentCy += dy;
        }
    }

    private static void unionRect(RectF bounds, Rect r) {
        if (r.isEmpty()) return;
        if (bounds.isEmpty()) {
            bounds.set(r.left, r.top, r.right, r.bottom);
            return;
        }
        if (r.left < bounds.left) bounds.left = r.left;
        if (r.top < bounds.top) bounds.top = r.top;
        if (r.right > bounds.right) bounds.right = r.right;
        if (r.bottom > bounds.bottom) bounds.bottom = r.bottom;
    }

    static VirtualKeyboardKey findKeyAt(VirtualKeyboardView host, float x, float y,
                                        boolean splitArcMode, boolean touchScrollEnabled) {
        int ix = (int) x;
        int iy = (int) y;
        if (splitArcMode) {
            if (touchScrollEnabled && host.mTouchScrollPadKey != null
                    && host.mTouchScrollPadKey.rect.contains(ix, iy)) {
                return host.mTouchScrollPadKey;
            }
            if (host.mCapsKey != null && host.mCapsKey.rect.contains(ix, iy)) return host.mCapsKey;
            if (host.mBkspKey != null && host.mBkspKey.rect.contains(ix, iy)) return host.mBkspKey;
            if (host.mEnterKey != null && host.mEnterKey.rect.contains(ix, iy)) return host.mEnterKey;
            if (host.mLeftSpaceKey != null && host.mLeftSpaceKey.rect.contains(ix, iy)) return host.mLeftSpaceKey;
            if (host.mRightSpaceKey != null && host.mRightSpaceKey.rect.contains(ix, iy)) return host.mRightSpaceKey;
            if (host.mCommaKey != null && host.mCommaKey.rect.contains(ix, iy)) return host.mCommaKey;
            if (host.mMinusKey != null && host.mMinusKey.rect.contains(ix, iy)) return host.mMinusKey;
            if (host.mPeriodKey != null && host.mPeriodKey.rect.contains(ix, iy)) return host.mPeriodKey;
            if (host.mSymbolToggleKey != null && host.mSymbolToggleKey.rect.contains(ix, iy)) return host.mSymbolToggleKey;
            if (host.mCornerDismissKey != null && host.mCornerDismissKey.rect.contains(ix, iy)) return host.mCornerDismissKey;
            for (VirtualKeyboardKey k : host.mWingKeys) {
                if (k.wingBounds.contains(x, y)) return k;
            }
            for (VirtualKeyboardKey k : host.mArcKeys) {
                if (k.rect.contains(ix, iy)) return k;
            }
            return null;
        }
        for (VirtualKeyboardKey k : host.keys) {
            if (k.rect.contains(ix, iy)) return k;
        }
        return null;
    }

    static float distanceToRect(RectF r, float x, float y) {
        if (r == null || r.isEmpty()) return Float.MAX_VALUE;
        float dx = Math.max(Math.max(r.left - x, 0f), x - r.right);
        float dy = Math.max(Math.max(r.top - y, 0f), y - r.bottom);
        return (float) Math.hypot(dx, dy);
    }

    static float[] clampHalfOffset(RectF current, float oldPctX, float oldPctY,
                                   float pctX, float pctY, int w, int h,
                                   RectF tmp, int keepPx) {
        if (current.isEmpty()) return new float[]{pctX, pctY};
        tmp.set(current);
        tmp.offset((pctX - oldPctX) * w, (pctY - oldPctY) * h);

        float shiftX = 0f;
        float shiftY = 0f;
        if (tmp.right < keepPx) shiftX = keepPx - tmp.right;
        else if (tmp.left > w - keepPx) shiftX = (w - keepPx) - tmp.left;
        if (tmp.bottom < keepPx) shiftY = keepPx - tmp.bottom;
        else if (tmp.top > h - keepPx) shiftY = (h - keepPx) - tmp.top;

        return new float[]{pctX + shiftX / w, pctY + shiftY / h};
    }
}
