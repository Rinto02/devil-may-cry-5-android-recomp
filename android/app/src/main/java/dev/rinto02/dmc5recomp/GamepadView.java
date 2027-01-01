package dev.rinto02.dmc5recomp;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.util.SparseArray;
import android.view.MotionEvent;
import android.view.View;

import java.util.ArrayList;
import java.util.List;

/**
 * Emulator-style on-screen pad: two analog sticks, d-pad, face buttons,
 * shoulders, Start/Select, L3/R3, all multitouch. Button bits follow the
 * runtime PadButton order; stick Y is up-positive like XInput.
 */
final class GamepadView extends View {
    interface Listener {
        void onButton(int bit, boolean down);
        void onSticks(float lx, float ly, float rx, float ry);
    }

    private static final int BUTTON = 0, DPAD = 1, LSTICK = 2, RSTICK = 3;

    private static final class Control {
        final int kind, bit, color;
        final String label;
        float x, y, r;
        Control(int kind, int bit, String label, int color) {
            this.kind = kind;
            this.bit = bit;
            this.label = label;
            this.color = color;
        }
    }

    private static final class Touch {
        final Control control;
        float x, y;
        Touch(Control control) { this.control = control; }
    }

    private final Listener listener;
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final List<Control> controls = new ArrayList<>();
    private final SparseArray<Touch> touches = new SparseArray<>();
    private int buttons = 0;
    private float lx, ly, rx, ry;

    private final Control lt = add(BUTTON, 1 << 7, "LT", 0xFFFFFF);
    private final Control lb = add(BUTTON, 1 << 6, "LB", 0xFFFFFF);
    private final Control rb = add(BUTTON, 1 << 4, "RB", 0xFFFFFF);
    private final Control rt = add(BUTTON, 1 << 5, "RT", 0xFFFFFF);
    private final Control y = add(BUTTON, 1, "Y", 0xF5C518);
    private final Control x = add(BUTTON, 1 << 1, "X", 0x3D8BFF);
    private final Control b = add(BUTTON, 1 << 2, "B", 0xFF4D4D);
    private final Control a = add(BUTTON, 1 << 3, "A", 0x4CD964);
    private final Control select = add(BUTTON, 1 << 13, "SELECT", 0xFFFFFF);
    private final Control start = add(BUTTON, 1 << 12, "START", 0xFFFFFF);
    private final Control l3 = add(BUTTON, 1 << 14, "L3", 0xFFFFFF);
    private final Control r3 = add(BUTTON, 1 << 15, "R3", 0xFFFFFF);
    private final Control dpad = add(DPAD, 0, "", 0xFFFFFF);
    private final Control left = add(LSTICK, 0, "", 0xFFFFFF);
    private final Control right = add(RSTICK, 0, "", 0xFFFFFF);

    GamepadView(Context context, Listener listener) {
        super(context);
        this.listener = listener;
        paint.setTextAlign(Paint.Align.CENTER);
    }

    private Control add(int kind, int bit, String label, int color) {
        Control c = new Control(kind, bit, label, color);
        controls.add(c);
        return c;
    }

    private static void place(Control c, float x, float y, float r) {
        c.x = x;
        c.y = y;
        c.r = r;
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldW, int oldH) {
        // Compact + translucent (owner 2027-01-01: old layout
        // covered the screen). Center stays clear; controls hug
        // the edges, hit slack below keeps small buttons tappable.
        float u = h / 100f;
        place(lt, 8 * u, 12 * u, 4.5f * u);
        place(lb, 19 * u, 12 * u, 4.5f * u);
        place(left, 17 * u, 68 * u, 10 * u);
        place(dpad, 36 * u, 86 * u, 8 * u);
        place(l3, 8 * u, 90 * u, 4 * u);
        place(rt, w - 8 * u, 12 * u, 4.5f * u);
        place(rb, w - 19 * u, 12 * u, 4.5f * u);
        place(y, w - 16 * u, 52 * u, 4.8f * u);
        place(x, w - 26 * u, 63 * u, 4.8f * u);
        place(b, w - 6 * u, 63 * u, 4.8f * u);
        place(a, w - 16 * u, 74 * u, 4.8f * u);
        place(right, w - 38 * u, 86 * u, 9 * u);
        place(r3, w - 8 * u, 90 * u, 4 * u);
        place(select, w / 2f - 8 * u, 95 * u, 3.5f * u);
        place(start, w / 2f + 8 * u, 95 * u, 3.5f * u);
    }

    private Control hit(float px, float py) {
        Control best = null;
        float bestScore = 1.45f; // a little slack around each control
        for (Control c : controls) {
            float score = (float) Math.hypot(px - c.x, py - c.y) / c.r;
            if (score < bestScore) {
                best = c;
                bestScore = score;
            }
        }
        return best;
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int index = event.getActionIndex();
        if (action == MotionEvent.ACTION_DOWN
                || action == MotionEvent.ACTION_POINTER_DOWN) {
            Control c = hit(event.getX(index), event.getY(index));
            if (c != null) touches.put(event.getPointerId(index), new Touch(c));
        }
        for (int i = 0; i < event.getPointerCount(); i++) {
            Touch t = touches.get(event.getPointerId(i));
            if (t != null) {
                t.x = event.getX(i);
                t.y = event.getY(i);
            }
        }
        if (action == MotionEvent.ACTION_UP
                || action == MotionEvent.ACTION_POINTER_UP) {
            touches.remove(event.getPointerId(index));
        } else if (action == MotionEvent.ACTION_CANCEL) {
            touches.clear();
        }
        publish();
        return true;
    }

    /** Drop every held control (focus loss). */
    void releaseAll() {
        touches.clear();
        publish();
    }

    private void publish() {
        int now = 0;
        float nlx = 0, nly = 0, nrx = 0, nry = 0;
        for (int i = 0; i < touches.size(); i++) {
            Touch t = touches.valueAt(i);
            Control c = t.control;
            float dx = (t.x - c.x) / c.r;
            float dy = (t.y - c.y) / c.r;
            if (c.kind == BUTTON) {
                now |= c.bit;
            } else if (c.kind == DPAD) {
                if (dy < -0.3f) now |= 1 << 8;
                if (dy > 0.3f) now |= 1 << 9;
                if (dx < -0.3f) now |= 1 << 10;
                if (dx > 0.3f) now |= 1 << 11;
            } else {
                float len = (float) Math.hypot(dx, dy);
                if (len > 1) {
                    dx /= len;
                    dy /= len;
                }
                if (c.kind == LSTICK) {
                    nlx = dx;
                    nly = -dy;
                } else {
                    nrx = dx;
                    nry = -dy;
                }
            }
        }
        int changed = now ^ buttons;
        buttons = now;
        for (int bit = 1; bit <= (1 << 15); bit <<= 1) {
            if ((changed & bit) != 0) listener.onButton(bit, (now & bit) != 0);
        }
        if (nlx != lx || nly != ly || nrx != rx || nry != ry) {
            lx = nlx;
            ly = nly;
            rx = nrx;
            ry = nry;
            listener.onSticks(lx, ly, rx, ry);
        }
        invalidate();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        for (Control c : controls) {
            if (c.kind == BUTTON) {
                circle(canvas, c.x, c.y, c.r, c.color, (buttons & c.bit) != 0 ? 90 : 18);
                paint.setStyle(Paint.Style.FILL);
                paint.setColor(0xB0000000 | c.color);
                paint.setTextSize(c.label.length() > 2 ? c.r * 0.5f : c.r * 0.9f);
                canvas.drawText(c.label, c.x, c.y + paint.getTextSize() * 0.35f, paint);
            } else if (c.kind == DPAD) {
                circle(canvas, c.x, c.y, c.r, c.color, 14);
                float arm = c.r * 0.32f, reach = c.r * 0.9f;
                paint.setStyle(Paint.Style.FILL);
                paint.setColor(0x60FFFFFF);
                canvas.drawRect(c.x - arm, c.y - reach, c.x + arm, c.y + reach, paint);
                canvas.drawRect(c.x - reach, c.y - arm, c.x - arm, c.y + arm, paint);
                canvas.drawRect(c.x + arm, c.y - arm, c.x + reach, c.y + arm, paint);
            } else {
                circle(canvas, c.x, c.y, c.r, c.color, 16);
                float sx = c.kind == LSTICK ? lx : rx;
                float sy = c.kind == LSTICK ? ly : ry;
                circle(canvas, c.x + sx * c.r * 0.6f, c.y - sy * c.r * 0.6f,
                        c.r * 0.48f, c.color, 55);
            }
        }
    }

    private void circle(Canvas canvas, float cx, float cy, float r, int rgb, int alpha) {
        paint.setStyle(Paint.Style.FILL);
        paint.setColor((alpha << 24) | rgb);
        canvas.drawCircle(cx, cy, r, paint);
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(r * 0.05f);
        paint.setColor(0x60000000 | rgb);
        canvas.drawCircle(cx, cy, r, paint);
    }
}
