package com.gabarsolon.questir;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ComposeShader;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.PorterDuff;
import android.graphics.RectF;
import android.graphics.Shader;
import android.view.MotionEvent;
import android.view.View;

/** A small HSV picker: saturation (across) and brightness (down) in a square for the
 *  current hue, and a hue bar under it. Reports every change. */
final class ColourPicker extends View {
    interface Listener { void onColour(int rgb, boolean fromUser); }

    private final float[] hsv = {120f, 0.8f, 0.8f};
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), marker = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF square = new RectF(), bar = new RectF();
    private Listener listener;
    private int dragging; // 0 none, 1 square, 2 hue bar

    ColourPicker(Context context) {
        super(context);
        marker.setStyle(Paint.Style.STROKE);
        marker.setStrokeWidth(4f);
        marker.setColor(Color.WHITE);
    }

    void setListener(Listener l) { listener = l; }
    int colour() { return Color.HSVToColor(hsv); }
    void setColour(int rgb) { Color.colorToHSV(rgb, hsv); invalidate(); }

    @Override protected void onMeasure(int widthSpec, int heightSpec) {
        int width = MeasureSpec.getSize(widthSpec);
        setMeasuredDimension(width, Math.min(width, 420));
    }

    @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        float barHeight = h * 0.16f, gap = h * 0.05f;
        square.set(0, 0, w, h - barHeight - gap);
        bar.set(0, h - barHeight, w, h);
    }

    @Override protected void onDraw(Canvas canvas) {
        int pure = Color.HSVToColor(new float[]{hsv[0], 1f, 1f});
        Shader across = new LinearGradient(square.left, 0, square.right, 0, Color.WHITE, pure, Shader.TileMode.CLAMP);
        Shader down = new LinearGradient(0, square.top, 0, square.bottom, Color.WHITE, Color.BLACK, Shader.TileMode.CLAMP);
        fill.setShader(new ComposeShader(across, down, PorterDuff.Mode.MULTIPLY));
        canvas.drawRect(square, fill);
        int[] hues = new int[7];
        for (int i = 0; i < 7; i++) hues[i] = Color.HSVToColor(new float[]{i * 60f % 360f, 1f, 1f});
        fill.setShader(new LinearGradient(bar.left, 0, bar.right, 0, hues, null, Shader.TileMode.CLAMP));
        canvas.drawRect(bar, fill);
        fill.setShader(null);
        float x = square.left + hsv[1] * square.width(), y = square.top + (1f - hsv[2]) * square.height();
        canvas.drawCircle(x, y, 14f, marker);
        float hx = bar.left + hsv[0] / 360f * bar.width();
        canvas.drawRect(hx - 5f, bar.top - 4f, hx + 5f, bar.bottom + 4f, marker);
    }

    @Override public boolean onTouchEvent(MotionEvent event) {
        if (!isEnabled()) return false;
        float x = event.getX(), y = event.getY();
        if (event.getAction() == MotionEvent.ACTION_DOWN) {
            dragging = square.contains(x, y) ? 1 : bar.contains(x, y) || y > square.bottom ? 2 : 0;
            if (dragging != 0 && getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
        }
        if (dragging == 0) return false;
        if (dragging == 1) {
            hsv[1] = clamp((x - square.left) / square.width());
            hsv[2] = clamp(1f - (y - square.top) / square.height());
        } else hsv[0] = clamp((x - bar.left) / bar.width()) * 359.9f;
        if (event.getAction() == MotionEvent.ACTION_UP || event.getAction() == MotionEvent.ACTION_CANCEL) dragging = 0;
        invalidate();
        if (listener != null) listener.onColour(colour(), true);
        return true;
    }

    private static float clamp(float v) { return v < 0f ? 0f : v > 1f ? 1f : v; }
}
