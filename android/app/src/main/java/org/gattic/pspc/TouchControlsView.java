package org.gattic.pspc;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.util.SparseArray;
import android.view.MotionEvent;
import android.view.View;

/** On-screen PSP controls: D-pad, analog nub, face buttons, L/R and Start/Select. */
final class TouchControlsView extends View {
    interface Listener {
        void onControls(int buttons, int lx, int ly);
    }

    private static final int REGION_NONE = 0;
    private static final int REGION_ANALOG = -1;
    private static final int REGION_DPAD = -2;

    private static final int BTN_SELECT = 0x000001;
    private static final int BTN_START = 0x000008;
    private static final int BTN_UP = 0x000010;
    private static final int BTN_RIGHT = 0x000020;
    private static final int BTN_DOWN = 0x000040;
    private static final int BTN_LEFT = 0x000080;
    private static final int BTN_L = 0x000100;
    private static final int BTN_R = 0x000200;
    private static final int BTN_TRIANGLE = 0x001000;
    private static final int BTN_CIRCLE = 0x002000;
    private static final int BTN_CROSS = 0x004000;
    private static final int BTN_SQUARE = 0x008000;

    private static final class Pointer {
        int region;
        float x, y;
    }

    private final SparseArray<Pointer> pointers = new SparseArray<>();
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint label = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF rect = new RectF();
    private Listener listener;

    private float dpadCx, dpadCy, dpadReach, dpadThick;
    private float analogCx, analogCy, analogR;
    private float faceCx, faceCy, faceDist, faceR;
    private float selectCx, selectCy, startCx, buttonR;
    private float lLeft, lTop, lRight, lBottom, rLeft, rTop, rRight, rBottom;

    private int buttons;
    private int lx = 128, ly = 128;
    private boolean analogActive;

    TouchControlsView(Context context) {
        super(context);
        setFocusable(false);
        fill.setStyle(Paint.Style.FILL);
        stroke.setStyle(Paint.Style.STROKE);
        stroke.setStrokeWidth(Math.max(2f, getResources().getDisplayMetrics().density * 1.5f));
        stroke.setColor(Color.argb(150, 255, 255, 255));
        label.setTextAlign(Paint.Align.CENTER);
        label.setColor(Color.argb(235, 255, 255, 255));
        label.setFakeBoldText(true);
    }

    void setListener(Listener listener) {
        this.listener = listener;
    }

    boolean isAnalogActive() {
        return analogActive;
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        float width = Math.max(1, w), height = Math.max(1, h);
        dpadCx = width * 0.125f;
        dpadCy = height * 0.64f;
        dpadReach = height * 0.17f;
        dpadThick = height * 0.115f;
        analogCx = width * 0.30f;
        analogCy = height * 0.75f;
        analogR = height * 0.12f;
        faceCx = width * 0.875f;
        faceCy = height * 0.64f;
        faceDist = height * 0.105f;
        faceR = height * 0.057f;
        selectCx = width * 0.425f;
        startCx = width * 0.575f;
        selectCy = height * 0.105f;
        buttonR = height * 0.048f;
        lLeft = width * 0.025f;
        lTop = height * 0.07f;
        lRight = width * 0.12f;
        lBottom = height * 0.20f;
        rLeft = width * 0.88f;
        rTop = lTop;
        rRight = width * 0.975f;
        rBottom = lBottom;
        label.setTextSize(height * 0.040f);
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        final int action = event.getActionMasked();
        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                int index = event.getActionIndex();
                int id = event.getPointerId(index);
                float x = event.getX(index), y = event.getY(index);
                int region = regionAt(x, y);
                if (region != REGION_NONE) {
                    Pointer p = new Pointer();
                    p.region = region;
                    p.x = x;
                    p.y = y;
                    pointers.put(id, p);
                    updateState();
                }
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                for (int i = 0; i < event.getPointerCount(); i++) {
                    Pointer p = pointers.get(event.getPointerId(i));
                    if (p == null) continue;
                    p.x = event.getX(i);
                    p.y = event.getY(i);
                }
                updateState();
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int index = event.getActionIndex();
                pointers.remove(event.getPointerId(index));
                updateState();
                return true;
            }
            case MotionEvent.ACTION_CANCEL: {
                pointers.clear();
                updateState();
                return true;
            }
            default:
                return true;
        }
    }

    private int regionAt(float x, float y) {
        if (inRect(x, y, lLeft, lTop, lRight, lBottom)) return BTN_L;
        if (inRect(x, y, rLeft, rTop, rRight, rBottom)) return BTN_R;
        float startDist = dist2(x, y, startCx, selectCy);
        if (startDist <= square(buttonR * 1.35f)) return BTN_START;
        float selectDist = dist2(x, y, selectCx, selectCy);
        if (selectDist <= square(buttonR * 1.35f)) return BTN_SELECT;
        if (dist2(x, y, faceCx, faceCy - faceDist) <= square(faceR * 1.35f)) return BTN_TRIANGLE;
        if (dist2(x, y, faceCx + faceDist, faceCy) <= square(faceR * 1.35f)) return BTN_CIRCLE;
        if (dist2(x, y, faceCx, faceCy + faceDist) <= square(faceR * 1.35f)) return BTN_CROSS;
        if (dist2(x, y, faceCx - faceDist, faceCy) <= square(faceR * 1.35f)) return BTN_SQUARE;
        if (Math.abs(x - dpadCx) <= dpadReach * 1.15f && Math.abs(y - dpadCy) <= dpadReach * 1.15f)
            return REGION_DPAD;
        if (dist2(x, y, analogCx, analogCy) <= square(analogR * 1.3f)) return REGION_ANALOG;
        return REGION_NONE;
    }

    private int dpadDirection(Pointer p) {
        float dx = p.x - dpadCx, dy = p.y - dpadCy;
        if (Math.max(Math.abs(dx), Math.abs(dy)) < dpadThick * 0.25f) return 0;
        if (Math.abs(dx) > Math.abs(dy)) return dx > 0 ? BTN_RIGHT : BTN_LEFT;
        return dy > 0 ? BTN_DOWN : BTN_UP;
    }

    private void updateState() {
        int newButtons = 0;
        int newLx = 128, newLy = 128;
        boolean newAnalog = false;
        for (int i = 0; i < pointers.size(); i++) {
            Pointer p = pointers.valueAt(i);
            if (p.region == REGION_DPAD) {
                newButtons |= dpadDirection(p);
            } else if (p.region == REGION_ANALOG) {
                float dx = (p.x - analogCx) / (analogR * 0.82f);
                float dy = (p.y - analogCy) / (analogR * 0.82f);
                float len = (float) Math.sqrt(dx * dx + dy * dy);
                if (len > 1f) {
                    dx /= len;
                    dy /= len;
                }
                if (len < 0.14f) {
                    dx = 0;
                    dy = 0;
                }
                newLx = Math.max(0, Math.min(255, Math.round(128 + dx * 127)));
                newLy = Math.max(0, Math.min(255, Math.round(128 + dy * 127)));
                newAnalog = true;
            } else if (p.region > 0) {
                newButtons |= p.region;
            }
        }
        if (newButtons != buttons || newLx != lx || newLy != ly || newAnalog != analogActive) {
            buttons = newButtons;
            lx = newLx;
            ly = newLy;
            analogActive = newAnalog;
            invalidate();
            if (listener != null) listener.onControls(buttons, lx, ly);
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        final float w = getWidth(), h = getHeight();
        if (w <= 0 || h <= 0) return;

        // D-pad cross.
        drawRoundRect(canvas, dpadCx - dpadThick * 0.5f, dpadCy - dpadReach, dpadCx + dpadThick * 0.5f,
                dpadCy + dpadReach, (buttons & (BTN_UP | BTN_DOWN)) != 0);
        drawRoundRect(canvas, dpadCx - dpadReach, dpadCy - dpadThick * 0.5f, dpadCx + dpadReach,
                dpadCy + dpadThick * 0.5f, (buttons & (BTN_LEFT | BTN_RIGHT)) != 0);
        label.setTextSize(h * 0.038f);
        drawText(canvas, "▲", dpadCx, dpadCy - dpadReach * 0.72f);
        drawText(canvas, "▼", dpadCx, dpadCy + dpadReach * 0.72f);
        drawText(canvas, "◀", dpadCx - dpadReach * 0.72f, dpadCy);
        drawText(canvas, "▶", dpadCx + dpadReach * 0.72f, dpadCy);

        // Analog nub.
        fill.setColor(Color.argb(55, 255, 255, 255));
        canvas.drawCircle(analogCx, analogCy, analogR, fill);
        canvas.drawCircle(analogCx, analogCy, analogR, stroke);
        float knobX = analogCx + (lx - 128) / 127f * analogR * 0.58f;
        float knobY = analogCy + (ly - 128) / 127f * analogR * 0.58f;
        fill.setColor(analogActive ? Color.argb(170, 79, 142, 247) : Color.argb(100, 255, 255, 255));
        canvas.drawCircle(knobX, knobY, analogR * 0.42f, fill);
        label.setTextSize(h * 0.030f);
        drawText(canvas, "ANALOG", analogCx, analogCy + analogR + h * 0.032f);

        // Face buttons.
        drawFace(canvas, faceCx, faceCy - faceDist, faceR, BTN_TRIANGLE, "△");
        drawFace(canvas, faceCx + faceDist, faceCy, faceR, BTN_CIRCLE, "○");
        drawFace(canvas, faceCx, faceCy + faceDist, faceR, BTN_CROSS, "✕");
        drawFace(canvas, faceCx - faceDist, faceCy, faceR, BTN_SQUARE, "□");

        // L / R.
        drawRoundRect(canvas, lLeft, lTop, lRight, lBottom, (buttons & BTN_L) != 0);
        drawRoundRect(canvas, rLeft, rTop, rRight, rBottom, (buttons & BTN_R) != 0);
        label.setTextSize(h * 0.040f);
        drawText(canvas, "L", (lLeft + lRight) / 2f, (lTop + lBottom) / 2f);
        drawText(canvas, "R", (rLeft + rRight) / 2f, (rTop + rBottom) / 2f);

        // Start / Select.
        drawCircleButton(canvas, selectCx, selectCy, buttonR, (buttons & BTN_SELECT) != 0);
        drawCircleButton(canvas, startCx, selectCy, buttonR, (buttons & BTN_START) != 0);
        label.setTextSize(h * 0.026f);
        drawText(canvas, "SELECT", selectCx, selectCy);
        drawText(canvas, "START", startCx, selectCy);
    }

    private void drawFace(Canvas canvas, float cx, float cy, float radius, int bit, String glyph) {
        fill.setColor((buttons & bit) != 0 ? Color.argb(175, 79, 142, 247) : Color.argb(70, 255, 255, 255));
        canvas.drawCircle(cx, cy, radius, fill);
        canvas.drawCircle(cx, cy, radius, stroke);
        label.setTextSize(radius * 1.35f);
        drawText(canvas, glyph, cx, cy);
    }

    private void drawCircleButton(Canvas canvas, float cx, float cy, float radius, boolean pressed) {
        fill.setColor(pressed ? Color.argb(175, 79, 142, 247) : Color.argb(70, 255, 255, 255));
        canvas.drawCircle(cx, cy, radius, fill);
        canvas.drawCircle(cx, cy, radius, stroke);
    }

    private void drawRoundRect(Canvas canvas, float left, float top, float right, float bottom, boolean pressed) {
        fill.setColor(pressed ? Color.argb(175, 79, 142, 247) : Color.argb(70, 255, 255, 255));
        rect.set(left, top, right, bottom);
        float radius = Math.min(right - left, bottom - top) * 0.22f;
        canvas.drawRoundRect(rect, radius, radius, fill);
        canvas.drawRoundRect(rect, radius, radius, stroke);
    }

    private void drawText(Canvas canvas, String text, float cx, float cy) {
        Paint.FontMetrics fm = label.getFontMetrics();
        canvas.drawText(text, cx, cy - (fm.ascent + fm.descent) / 2f, label);
    }

    private static boolean inRect(float x, float y, float left, float top, float right, float bottom) {
        return x >= left && x <= right && y >= top && y <= bottom;
    }

    private static float dist2(float x1, float y1, float x2, float y2) {
        float dx = x1 - x2, dy = y1 - y2;
        return dx * dx + dy * dy;
    }

    private static float square(float v) {
        return v * v;
    }
}
