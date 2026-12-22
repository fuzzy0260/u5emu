package kr.pe.podo.u5emu;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.util.Log;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Iterator;
import java.util.Map;
import org.json.JSONException;
import org.json.JSONObject;

/** The whole player, drawn from the pictures in design/assets. Its buttons are where they are on the real one. */
@SuppressLint("ViewConstructor")
final class DeviceView extends View implements MainActivity.Display {
    private static final String[] LAYERS = {"shadow.png", "body.png", "side_top.png", "side_bottom.png", "ring.png"};
    private static final int MAX_POINTERS = 10;

    private final JSONObject layout;
    private final int lit;
    private final Map<String, Bitmap> pictures = new HashMap<>();
    private final Map<String, Rect> places = new HashMap<>();
    private final String[] pressed = new String[16];                    // button number -> picture while held
    private final int[] held = new int[MAX_POINTERS];                   // finger -> button number
    private final int[] px = new int[128 * 64];
    private Bitmap lcd;                                                 // as large as on the screen: every dot has a gap around it
    private int[] dots;
    private int dot;
    private final Paint sharp = new Paint(), smooth = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Rect screen = new Rect();
    private String scale = "";
    private byte[] map = new byte[0];
    private int mapW, serial = -1;
    private float left, top, zoom = 1;

    DeviceView(Context c) throws IOException, JSONException {
        super(c);
        try (InputStream in = c.getAssets().open("layout.json")) { 
            ByteArrayOutputStream o = new ByteArrayOutputStream();
            byte[] b = new byte[8192];
            for (int n; (n = in.read(b)) > 0; ) o.write(b, 0, n);
            layout = new JSONObject(new String(o.toByteArray(), StandardCharsets.UTF_8));
        }
        lit = Color.parseColor(layout.getJSONObject("colors").getString("lit")) & 0xFFFFFF;
        setBackgroundColor(Color.parseColor(layout.getJSONObject("colors").getString("background")));
        sharp.setFilterBitmap(false);
    }

    /** Takes the largest size that fits; the pictures are only shrunk when even the smallest does not. */
    @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
        try {
            JSONObject all = layout.getJSONObject("scales");
            float m = 12 * getResources().getDisplayMetrics().density;
            String best = null, least = null;
            int bw = 0, lw = Integer.MAX_VALUE;
            for (Iterator<String> i = all.keys(); i.hasNext(); ) {
                String k = i.next();
                Rect b = rect(all.getJSONObject(k).getJSONObject("body"));
                if (b.width() < lw) { lw = b.width(); least = k; }
                if (b.width() + 2 * m <= w && b.height() + 2 * m <= h && b.width() > bw) { bw = b.width(); best = k; }
            }
            String use = best != null ? best : least;
            JSONObject s = all.getJSONObject(use);
            if (!use.equals(scale)) load(use, s);
            Rect b = rect(s.getJSONObject("body"));
            zoom = best != null ? 1 : Math.max(0.1f, Math.min((w - 2 * m) / b.width(), (h - 2 * m) / b.height()));
            left = Math.round((w - b.width() * zoom) / 2 - b.left * zoom);
            top = Math.round((h - b.height() * zoom) / 2 - b.top * zoom);
        } catch (IOException | JSONException e) { Log.e("u5emu", "assets", e); }
    }
    private static Rect rect(JSONObject o) throws JSONException {
        int x = o.getInt("x"), y = o.getInt("y");
        return new Rect(x, y, x + o.getInt("w"), y + o.getInt("h"));
    }
    private void load(String name, JSONObject s) throws IOException, JSONException {
        long t = System.currentTimeMillis();
        pictures.clear();
        places.clear();
        JSONObject l = s.getJSONObject("layers"), b = s.getJSONObject("buttons");
        for (Iterator<String> i = l.keys(); i.hasNext(); ) {
            String k = i.next();
            pictures.put(k, picture(name + "/" + k, Bitmap.Config.HARDWARE));
            places.put(k, rect(l.getJSONObject(k)));
        }
        for (Iterator<String> i = b.keys(); i.hasNext(); ) {
            JSONObject o = b.getJSONObject(i.next());
            pressed[o.getInt("code")] = o.getString("pressed");
        }
        screen.set(rect(s.getJSONObject("screen")));
        dot = s.getJSONObject("screen").getInt("pixel");
        dots = new int[128 * dot * 64 * dot];
        lcd = Bitmap.createBitmap(128 * dot, 64 * dot, Bitmap.Config.ARGB_8888);
        serial = -1;
        Bitmap m = picture(name + "/button_map.png", Bitmap.Config.ARGB_8888);
        mapW = m.getWidth();
        map = new byte[mapW * m.getHeight()];
        int[] row = new int[mapW];
        for (int y = 0; y < m.getHeight(); y++) {
            m.getPixels(row, 0, mapW, 0, y, mapW, 1);
            for (int x = 0; x < mapW; x++) map[y * mapW + x] = (byte) row[x];
        }
        m.recycle();
        scale = name;
        Log.i("u5emu", "pictures " + name + " loaded in " + (System.currentTimeMillis() - t) + " ms");
    }
    private Bitmap picture(String path, Bitmap.Config c) throws IOException {
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inScaled = false;
        o.inPreferredConfig = c;
        try (InputStream in = getContext().getAssets().open(path)) {
            Bitmap b = BitmapFactory.decodeStream(in, null, o);
            if (b == null) throw new IOException(path);
            return b;
        }
    }

    @Override public void refresh() {
        if (lcd == null) return;
        int s = Native.screen(px, serial);
        if (s == serial) return;
        serial = s;
        int w = 128 * dot, on = dot > 3 ? dot - 1 : dot;                 // the last column and row of a dot stay clear, so the glass shows as a fine grid
        for (int y = 0; y < 64; y++) {
            int row = y * dot * w;
            for (int x = 0; x < 128; x++) Arrays.fill(dots, row + x * dot, row + x * dot + on, (px[y * 128 + x] & 0xFF) << 24 | lit);
            for (int k = 1; k < on; k++) System.arraycopy(dots, row, dots, row + k * w, w);
        }
        lcd.setPixels(dots, 0, w, 0, 0, w, 64 * dot);
        invalidate();
    }

    @Override protected void onDraw(Canvas c) {
        if (scale.isEmpty()) return;
        c.translate(left, top);
        c.scale(zoom, zoom);
        for (String n : LAYERS) draw(c, n);
        for (int b : held) if (b != 0) draw(c, pressed[b]);
        c.drawBitmap(lcd, null, screen, zoom == 1 ? sharp : smooth);
        draw(c, "glare.png");
    }
    private void draw(Canvas c, String n) {
        Bitmap b = pictures.get(n);
        Rect r = places.get(n);
        if (b != null && r != null) c.drawBitmap(b, null, r, smooth);
    }

    private int buttonAt(float x, float y) {
        int u = (int) ((x - left) / zoom), v = (int) ((y - top) / zoom), i = v * mapW + u;
        int b = u < 0 || u >= mapW || v < 0 || i >= map.length ? 0 : map[i] & 0xFF;
        return b < pressed.length && pressed[b] != null ? b : 0;
    }
    private boolean isHeld(int b) {
        for (int h : held) if (h == b) return true;
        return false;
    }
    private void release(int finger) {
        int b = held[finger];
        held[finger] = 0;
        if (b != 0 && !isHeld(b)) Native.button(b, false);
        invalidate();
    }

    /** A finger keeps the button it came down on until it is lifted. */
    @SuppressLint("ClickableViewAccessibility")
    @Override public boolean onTouchEvent(MotionEvent e) {
        int a = e.getActionMasked(), i = e.getActionIndex(), f = e.getPointerId(i);
        if (a == MotionEvent.ACTION_CANCEL) { releaseAll(); return true; }
        if (f >= MAX_POINTERS) return true;
        if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_POINTER_DOWN) {
            int b = buttonAt(e.getX(i), e.getY(i));
            if (b == 0) return true;
            if (!isHeld(b)) { Native.button(b, true); performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY); }
            held[f] = b;
            invalidate();
        } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_POINTER_UP) release(f);
        return true;
    }
    private void releaseAll() { for (int f = 0; f < MAX_POINTERS; f++) release(f); }
    @Override protected void onDetachedFromWindow() { releaseAll(); super.onDetachedFromWindow(); }
}
