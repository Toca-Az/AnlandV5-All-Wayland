package com.wayshim.consumer;

import android.view.MotionEvent;

/**
 * Shared helper for splitting a {@link MotionEvent} into a subset of its
 * pointers while rewriting masked actions and preserving optional history.
 */
final class MotionEventFilter {
    interface PointerPredicate {
        boolean test(MotionEvent event, int pointerIndex);
    }

    private MotionEventFilter() {}

    static MotionEvent filterPointers(MotionEvent source, PointerPredicate keepPredicate,
                                      boolean preserveHistory, int buttonStateMask) {
        int pointerCount = source.getPointerCount();
        int[] keep = new int[pointerCount];
        int count = 0;
        for (int i = 0; i < pointerCount; i++) {
            if (keepPredicate.test(source, i))
                keep[count++] = i;
        }
        if (count == 0)
            return null;

        int action = source.getActionMasked();
        int sourceIndex = source.getActionIndex();
        int newActionIndex = -1;
        for (int i = 0; i < count; i++) {
            if (keep[i] == sourceIndex) {
                newActionIndex = i;
                break;
            }
        }

        int filteredAction;
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
                filteredAction = newActionIndex < 0 ? MotionEvent.ACTION_MOVE
                        : newActionIndex == 0 && count == 1 ? MotionEvent.ACTION_DOWN
                        : MotionEvent.ACTION_POINTER_DOWN
                                | (newActionIndex << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
                filteredAction = newActionIndex < 0 ? MotionEvent.ACTION_MOVE
                        : count == 1 ? MotionEvent.ACTION_UP
                        : MotionEvent.ACTION_POINTER_UP
                                | (newActionIndex << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
                break;
            case MotionEvent.ACTION_MOVE:
                filteredAction = MotionEvent.ACTION_MOVE;
                break;
            case MotionEvent.ACTION_CANCEL:
                filteredAction = MotionEvent.ACTION_CANCEL;
                break;
            case MotionEvent.ACTION_HOVER_ENTER:
            case MotionEvent.ACTION_HOVER_MOVE:
            case MotionEvent.ACTION_HOVER_EXIT:
            case MotionEvent.ACTION_SCROLL:
                filteredAction = action;
                break;
            case MotionEvent.ACTION_BUTTON_PRESS:
            case MotionEvent.ACTION_BUTTON_RELEASE:
                int actionButton = source.getActionButton();
                boolean maskedButton = (actionButton & buttonStateMask) == 0;
                filteredAction = maskedButton ? MotionEvent.ACTION_MOVE : action;
                break;
            default:
                return null;
        }

        MotionEvent.PointerProperties[] properties = new MotionEvent.PointerProperties[count];
        MotionEvent.PointerCoords[] coordinates = new MotionEvent.PointerCoords[count];
        for (int i = 0; i < count; i++) {
            properties[i] = new MotionEvent.PointerProperties();
            source.getPointerProperties(keep[i], properties[i]);
            coordinates[i] = new MotionEvent.PointerCoords();
        }

        int historyCount = preserveHistory ? source.getHistorySize() : 0;
        boolean hasHistory = historyCount > 0;
        long firstTime = hasHistory ? source.getHistoricalEventTime(0) : source.getEventTime();
        for (int i = 0; i < count; i++) {
            if (hasHistory)
                source.getHistoricalPointerCoords(keep[i], 0, coordinates[i]);
            else
                source.getPointerCoords(keep[i], coordinates[i]);
        }

        MotionEvent result = MotionEvent.obtain(source.getDownTime(), firstTime,
                hasHistory ? MotionEvent.ACTION_MOVE : filteredAction, count,
                properties, coordinates, source.getMetaState(),
                source.getButtonState() & buttonStateMask,
                source.getXPrecision(), source.getYPrecision(), source.getDeviceId(),
                source.getEdgeFlags(), source.getSource(), source.getFlags());
        if (hasHistory) {
            for (int history = 1; history < historyCount; history++) {
                for (int i = 0; i < count; i++)
                    source.getHistoricalPointerCoords(keep[i], history, coordinates[i]);
                result.addBatch(source.getHistoricalEventTime(history), coordinates,
                        source.getMetaState());
            }
            for (int i = 0; i < count; i++)
                source.getPointerCoords(keep[i], coordinates[i]);
            result.addBatch(source.getEventTime(), coordinates, source.getMetaState());
            result.setAction(filteredAction);
        }
        return result;
    }
}
