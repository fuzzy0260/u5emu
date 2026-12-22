package kr.pe.podo.u5emu;

import android.graphics.Bitmap;
import java.util.Arrays;

/** The player's 128 x 64 display as a picture in which every dot has a thin gap around it, as on the OLED. */
final class Dots {
    static final int W = 128, H = 64;
    final int dot;
    final Bitmap bitmap;
    private final int color, on;
    private final int[] px = new int[W * H], out;
    private int serial = -1;
    private boolean lit;

    /** dot = pixels from one dot to the next; color = RGB of a fully lit dot. Dark dots are transparent. */
    Dots(int dot, int color) { this(dot, color, dot >= 4); }
    Dots(int dot, int color, boolean gaps) {
        this.dot = dot;
        on = gaps ? dot - Math.max(1, Math.round(dot / 5f)) : dot;
        this.color = color & 0xFFFFFF;
        out = new int[W * dot * H * dot];
        bitmap = Bitmap.createBitmap(W * dot, H * dot, Bitmap.Config.ARGB_8888);
    }

    /** Something is shown; the player switches its display off after a while. */
    boolean lit() { return lit; }

    /** Takes the current picture; true if it is a new one. */
    boolean refresh() {
        int s = Native.screen(px, serial);
        if (s == serial) return false;
        serial = s;
        lit = false;
        int w = W * dot;
        for (int y = 0; y < H; y++) {
            int row = y * dot * w;
            for (int x = 0; x < W; x++) {
                int v = px[y * W + x] & 0xFF;
                if (v != 0) lit = true;
                Arrays.fill(out, row + x * dot, row + x * dot + on, v << 24 | color);
            }
            for (int k = 1; k < on; k++) System.arraycopy(out, row, out, row + k * w, w);
        }
        bitmap.setPixels(out, 0, w, 0, 0, w, H * dot);
        return true;
    }
}
