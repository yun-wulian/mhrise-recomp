package io.github.iamwilmar.mhriseport;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.DashPathEffect;
import android.graphics.Paint;
import android.graphics.RectF;
import android.os.SystemClock;
import android.view.MotionEvent;
import android.view.View;

import java.util.ArrayList;
import java.util.List;

// The HUD layout's editor (Settings → Display → HUD layout → Drag to edit): a dashed frame over each part of the
// game's interface on the screen now (HP, the minimap, the item bar, a menu's window...), dragged with one finger and
// sized with two (or the − and + at the top). The selected one has handles: a corner sizes it keeping its shape, a
// side changes only its width (left, right) or its height (top, bottom). A part is one of the game's own panels, so it
// has one place wherever it shows. The game follows within half a second, as it reads mhr.ini; the frames follow the
// finger at once.
//
// The canvas is the game's interface (1920x1080, wider when the game's window is), laid over the game's picture on the
// screen: 16:9 in the middle by default, or the shape Settings → Display → Aspect ratio gives it.
final class HudEditor extends View {
    interface Host {
        void hudEditorClosed();

        // Where the game's window is on the screen (it can leave out the camera's cutout, which this view covers)
        android.graphics.Rect gameArea();
    }

    private static final float FRAME_PAD = 3;
    private static final long SAVE_EVERY_MS = 50, REFRESH_EVERY_MS = 200;

    private final Host host;
    private final HudLayout layout;
    private final Ini ini;
    private final String[] toolbar;
    private final Paint frame = new Paint(Paint.ANTI_ALIAS_FLAG), fill = new Paint(), text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF picture = new RectF(), box = new RectF();
    private final RectF[] buttons = new RectF[5];
    private final float density;
    private final boolean chinese;
    private List<HudLayout.Part> parts = new ArrayList<>();
    private HudLayout.Part selected;
    private float lastX, lastY, startSpan, startDist;
    private int startWidth, startHeight;
    // The handle being dragged: a corner (both sizes), a side (one of them), or none
    private static final int NO_HANDLE = 0, CORNER = 1, SIDE_X = 2, SIDE_Y = 3;
    private int handle = NO_HANDLE;
    private boolean pinching, touching;
    private long savedAt;
    private final Runnable refresh = new Runnable() {
        @Override
        public void run() {
            if (!touching) reload();
            postDelayed(this, REFRESH_EVERY_MS);
        }
    };

    HudEditor(Context context, Ini ini, java.io.File folder, boolean chinese, Host host) {
        super(context);
        this.host = host;
        this.ini = ini;
        this.layout = new HudLayout(ini, folder);
        this.chinese = chinese;
        toolbar = chinese ? new String[] {"−", "+", "重置", "全部重置", "完成"} : new String[] {"−", "+", "Reset", "Reset all", "Done"};
        for (int i = 0; i < buttons.length; i++) buttons[i] = new RectF();
        density = context.getResources().getDisplayMetrics().density;
        frame.setStyle(Paint.Style.STROKE);
        frame.setStrokeWidth(2 * density);
        text.setTextSize(14 * density);
        text.setColor(SettingsMenu.CREAM);
        text.setTextAlign(Paint.Align.CENTER);
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        layout.setEnabled(true);
        layout.setEditing(true);
        post(refresh);
    }

    void close() {
        removeCallbacks(refresh);
        layout.setEditing(false);
    }

    private void reload() {
        List<HudLayout.Part> now = layout.onScreen();
        if (selected != null) {
            HudLayout.Part again = null;
            for (HudLayout.Part p : now)
                if (p.id.equals(selected.id)) {  // (the game's place from the new list, the placement as the finger left it)
                    p.dx = selected.dx;
                    p.dy = selected.dy;
                    p.width = selected.width;
                    p.height = selected.height;
                    again = p;
                }
            selected = again;
        }
        parts = now;
        invalidate();
    }

    // The game's picture in this view: in the middle of the game's window, in the shape the aspect ratio setting gives it
    private final int[] origin = new int[2];
    private void measurePicture() {
        android.graphics.Rect area = host.gameArea();
        getLocationOnScreen(origin);
        if (area == null || area.isEmpty()) area = new android.graphics.Rect(origin[0], origin[1], origin[0] + getWidth(), origin[1] + getHeight());
        float left = area.left - origin[0], top = area.top - origin[1];
        float w = area.width(), h = area.height();
        float aspect = 16f / 9f;
        if (ini.on("aspect_4_3")) aspect = 4f / 3f;  // (in the renderer's order: picture_rect)
        else if (ini.on("aspect_16_10")) aspect = 16f / 10f;
        else if (ini.on("aspect_21_9")) aspect = 21f / 9f;
        else if (ini.on("aspect_stretch")) aspect = w / h;
        float pw = Math.min(w, h * aspect), ph = pw / aspect;
        picture.set(left + (w - pw) / 2, top + (h - ph) / 2, left + (w + pw) / 2, top + (h + ph) / 2);
    }

    private float sx() {
        return picture.width() / layout.canvasWidth;
    }

    private float sy() {
        return picture.height() / layout.canvasHeight;
    }

    private void frameOf(HudLayout.Part p, RectF out) {
        float[] b = p.placed();
        out.set(picture.left + b[0] * sx(), picture.top + b[1] * sy(), picture.left + b[2] * sx(), picture.top + b[3] * sy());
        out.inset(-FRAME_PAD * density, -FRAME_PAD * density);  // (round the part, its middle where the part's is)
    }

    @Override
    protected void onDraw(Canvas c) {
        measurePicture();
        frame.setPathEffect(new DashPathEffect(new float[] {6 * density, 4 * density}, 0));
        for (HudLayout.Part p : parts) {
            frameOf(p, box);
            boolean on = p == selected;
            if (on) {
                fill.setColor(0x40E2B65C);
                c.drawRect(box, fill);
            }
            frame.setColor(on ? SettingsMenu.GOLD : SettingsMenu.EDGE);
            c.drawRect(box, frame);
            if (on) drawHandles(c, box);
        }
        frame.setPathEffect(null);
        drawToolbar(c);
    }

    // The handles' places on a frame: four corners, then the middles of the left, right, top and bottom sides
    private static float[][] handlePoints(RectF b) {
        return new float[][] {{b.left, b.top}, {b.right, b.top}, {b.left, b.bottom}, {b.right, b.bottom},
                {b.left, b.centerY()}, {b.right, b.centerY()}, {b.centerX(), b.top}, {b.centerX(), b.bottom}};
    }

    private void drawHandles(Canvas c, RectF b) {
        float r = 6 * density;
        for (float[] h : handlePoints(b)) {
            fill.setColor(SettingsMenu.GOLD);
            c.drawRect(h[0] - r, h[1] - r, h[0] + r, h[1] + r, fill);
        }
    }

    // The selected frame's handle under the finger (the corners first: on a small frame they sit close to the sides)
    private int handleAt(float x, float y) {
        if (selected == null) return NO_HANDLE;
        frameOf(selected, box);
        float reach = 22 * density;
        float[][] points = handlePoints(box);
        for (int i = 0; i < points.length; i++)
            if (Math.abs(x - points[i][0]) <= reach && Math.abs(y - points[i][1]) <= reach)
                return i < 4 ? CORNER : i < 6 ? SIDE_X : SIDE_Y;
        return NO_HANDLE;
    }

    private void drawToolbar(Canvas c) {
        float h = 40 * density, gap = 6 * density;
        float[] widths = {48, 48, 80, 100, 80};
        float total = gap * (widths.length - 1);
        for (float w : widths) total += w * density;
        float x = (getWidth() - total) / 2, y = 8 * density;
        for (int i = 0; i < buttons.length; i++) {
            buttons[i].set(x, y, x + widths[i] * density, y + h);
            boolean usable = i >= 3 || selected != null;
            fill.setColor(usable ? 0xF02C1614 : 0x902C1614);
            c.drawRoundRect(buttons[i], 6 * density, 6 * density, fill);
            frame.setColor(SettingsMenu.EDGE);
            c.drawRoundRect(buttons[i], 6 * density, 6 * density, frame);
            text.setAlpha(usable ? 255 : 110);
            c.drawText(toolbar[i], buttons[i].centerX(), buttons[i].centerY() + text.getTextSize() / 3, text);
            text.setAlpha(255);
            x += widths[i] * density + gap;
        }
        if (selected != null)
            c.drawText(selected.label(chinese) + "   " + selected.dx + ", " + selected.dy + "   " + selected.width + " % × "
                    + selected.height + " %", getWidth() / 2f, y + h + 22 * density, text);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN: {
                float x = e.getX(), y = e.getY();
                for (int i = 0; i < buttons.length; i++)
                    if (buttons[i].contains(x, y)) {
                        press(i);
                        return true;
                    }
                touching = true;
                pinching = false;
                handle = handleAt(x, y);
                if (handle != NO_HANDLE) {  // sized from where the finger took the handle, about the frame's middle
                    frameOf(selected, box);
                    startWidth = selected.width;
                    startHeight = selected.height;
                    startDist = handle == SIDE_X ? Math.abs(x - box.centerX())
                              : handle == SIDE_Y ? Math.abs(y - box.centerY())
                              : (float) Math.hypot(x - box.centerX(), y - box.centerY());
                    if (startDist < density) handle = NO_HANDLE;
                }
                if (handle == NO_HANDLE) select(pieceAt(x, y));
                lastX = x;
                lastY = y;
                invalidate();
                return true;
            }
            case MotionEvent.ACTION_POINTER_DOWN:
                if (selected != null && e.getPointerCount() == 2) {
                    pinching = true;
                    handle = NO_HANDLE;
                    startSpan = span(e);
                    startWidth = selected.width;
                    startHeight = selected.height;
                }
                return true;
            case MotionEvent.ACTION_MOVE: {
                if (!touching || selected == null) return true;
                HudLayout.Part p = selected;
                if (pinching && e.getPointerCount() >= 2 && startSpan > 0) {
                    p.resize(span(e) / startSpan, startWidth, startHeight);
                } else if (handle != NO_HANDLE) {
                    frameOf(p, box);
                    float x = e.getX(), y = e.getY();
                    if (handle == SIDE_X)
                        p.width = clamp(Math.round(startWidth * Math.abs(x - box.centerX()) / startDist), HudLayout.MIN_SIZE, HudLayout.MAX_SIZE);
                    else if (handle == SIDE_Y)
                        p.height = clamp(Math.round(startHeight * Math.abs(y - box.centerY()) / startDist), HudLayout.MIN_SIZE, HudLayout.MAX_SIZE);
                    else
                        p.resize((float) Math.hypot(x - box.centerX(), y - box.centerY()) / startDist, startWidth, startHeight);
                } else if (!pinching) {
                    int dx = Math.round((e.getX() - lastX) / sx());
                    int dy = Math.round((e.getY() - lastY) / sy());
                    p.dx = clamp(p.dx + dx, -3840, 3840);
                    p.dy = clamp(p.dy + dy, -1080, 1080);
                    lastX += dx * sx();
                    lastY += dy * sy();
                }
                if (SystemClock.uptimeMillis() - savedAt >= SAVE_EVERY_MS) save();
                invalidate();
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL:
                if (selected != null) save();
                touching = pinching = false;
                handle = NO_HANDLE;
                return true;
            default:
                return true;
        }
    }

    private void select(HudLayout.Part p) {
        selected = p;
    }

    private void press(int button) {
        if (button == 4) {
            host.hudEditorClosed();
            return;
        }
        if (button == 3) {
            layout.resetAll();
            selected = null;
            reload();
            return;
        }
        if (selected == null) return;
        if (button == 0 || button == 1)  // 5 % of the width each press, the height along with it
            selected.resize((selected.width + (button == 0 ? -5f : 5f)) / selected.width, selected.width, selected.height);
        if (button == 2) layout.reset(selected);
        else save();
        invalidate();
    }

    // The smallest frame under the finger (a part over a larger one is the one meant)
    private HudLayout.Part pieceAt(float x, float y) {
        HudLayout.Part best = null;
        float bestArea = Float.MAX_VALUE;
        for (HudLayout.Part p : parts) {
            frameOf(p, box);
            float area = box.width() * box.height();
            if (box.contains(x, y) && area < bestArea) {
                best = p;
                bestArea = area;
            }
        }
        return best;
    }

    private void save() {
        layout.save(selected);
        savedAt = SystemClock.uptimeMillis();
    }

    private static float span(MotionEvent e) {
        return (float) Math.hypot(e.getX(0) - e.getX(1), e.getY(0) - e.getY(1));
    }

    private static int clamp(int v, int lo, int hi) {
        return Math.max(lo, Math.min(hi, v));
    }
}
