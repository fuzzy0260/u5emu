package kr.pe.podo.u5emu;

import android.Manifest;
import android.annotation.SuppressLint;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.Settings;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.GridLayout;
import android.widget.LinearLayout;
import android.widget.PopupMenu;
import android.widget.TextView;
import java.io.File;
import java.util.Locale;

/** The player: its display and its buttons. Before that, the first-time setup. */
public final class MainActivity extends Activity implements Choreographer.FrameCallback {
    private static final int ZIP = 1, FOLDER = 2, MIC = 3, NOTIFY = 4;
    private Lcd lcd;
    private TextView song, info;
    private boolean shown, askedMic, askedNotify, importing;
    private int tick;

    @Override protected void onCreate(Bundle b) { super.onCreate(b); }

    @Override protected void onStart() {
        super.onStart();
        shown = true;
        if (!importing) build();
    }
    @Override protected void onStop() {
        super.onStop();
        shown = false;
        PlayerService.visible = false;
        Native.setVisible(false);
        Choreographer.getInstance().removeFrameCallback(this);
    }

    private void build() {
        Choreographer.getInstance().removeFrameCallback(this);
        lcd = null;
        if (!Setup.ready(this)) { setupScreen(); return; }
        File m = Setup.music(this);
        if (!m.isDirectory()) new File(m, "Music").mkdirs();
        playerScreen();
        PlayerService.visible = true;
        Native.setVisible(true);
        PlayerService.start(this);
        if (Build.VERSION.SDK_INT >= 33 && !askedNotify && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            askedNotify = true;                                  // the player works without it, only the notification is missing
            requestPermissions(new String[] {Manifest.permission.POST_NOTIFICATIONS}, NOTIFY);
        }
        Choreographer.getInstance().postFrameCallback(this);
    }

    private int dp(float v) { return Math.round(v * getResources().getDisplayMetrics().density); }
    private LinearLayout page() {
        LinearLayout l = new LinearLayout(this);
        l.setOrientation(LinearLayout.VERTICAL);
        l.setGravity(Gravity.CENTER);
        l.setBackgroundColor(0xFF17181A);
        l.setOnApplyWindowInsetsListener((v, i) -> {
            android.graphics.Insets s = i.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            v.setPadding(s.left + dp(16), s.top + dp(16), s.right + dp(16), s.bottom + dp(16));
            return i;
        });
        setContentView(l);
        return l;
    }
    private TextView label(LinearLayout l, String t, int color, float size) {
        TextView v = new TextView(this);
        v.setText(t); v.setTextColor(color); v.setTextSize(size); v.setPadding(0, dp(6), 0, dp(6)); v.setGravity(Gravity.CENTER);
        l.addView(v, new LinearLayout.LayoutParams(-1, -2));
        return v;
    }
    private void step(LinearLayout l, int text, View.OnClickListener c) {
        Button b = new Button(this);
        b.setText(text); b.setAllCaps(false); b.setOnClickListener(c);
        l.addView(b, new LinearLayout.LayoutParams(-1, -2));
    }

    // ---- first-time setup
    private void setupScreen() {
        LinearLayout l = page();
        label(l, getString(R.string.app_name), Color.WHITE, 24);
        if (!Environment.isExternalStorageManager()) {
            label(l, getString(R.string.need_files, Setup.music(this).getPath()), 0xFFCCCCCC, 15);
            step(l, R.string.allow_files, v -> startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + getPackageName()))));
        } else {
            label(l, getString(R.string.need_firmware), 0xFFCCCCCC, 15);
            step(l, R.string.pick_zip, v -> pickZip());
        }
    }
    private void pickZip() { startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), ZIP); }

    @Override protected void onActivityResult(int req, int res, Intent d) {
        if (res != RESULT_OK || d == null || d.getData() == null) return;
        Uri u = d.getData();
        if (req == FOLDER) {
            File f = Setup.path(u);
            if (f == null) { message(getString(R.string.bad_folder)); return; }
            PlayerService.halt(this);
            Setup.setMusic(this, f);
            if (shown) build();
        } else if (req == ZIP) {
            PlayerService.halt(this);
            importing = true;
            label(page(), getString(R.string.importing), Color.WHITE, 18);
            Context app = getApplicationContext();
            new Thread(() -> {
                String e = null;
                try { Setup.importFirmware(app, u); } catch (Exception x) { e = String.valueOf(x.getMessage()); }
                String err = e;
                runOnUiThread(() -> { importing = false; if (isDestroyed()) return; if (shown) build(); if (err != null) message(getString(R.string.import_failed, err)); });
            }).start();
        }
    }
    private void message(String t) { new AlertDialog.Builder(this).setMessage(t).setPositiveButton(android.R.string.ok, null).show(); }

    // ---- the player
    private void playerScreen() {
        LinearLayout l = page();
        lcd = new Lcd(this);
        l.addView(lcd, new LinearLayout.LayoutParams(-1, -2));
        song = label(l, "", 0xFFE0E0E0, 15);
        song.setMinLines(2);
        info = label(l, "", 0xFF8FA08F, 12);
        GridLayout g = new GridLayout(this);
        g.setColumnCount(3);
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(-2, -2);
        p.topMargin = dp(12);
        l.addView(g, p);
        key(g, "…", Native.MORE, 0, 0); key(g, "▲", Native.UP, 0, 1); key(g, "↩", Native.BACK, 0, 2);
        key(g, "◀", Native.LEFT, 1, 0); key(g, "OK", Native.OK, 1, 1); key(g, "▶", Native.RIGHT, 1, 2);
        key(g, getString(R.string.power), Native.POWER, 2, 0); key(g, "▼", Native.DOWN, 2, 1);
        TextView menu = cell(g, "☰", 2, 2);
        menu.setContentDescription(getString(R.string.menu));
        menu.setOnClickListener(this::menu);
    }
    private TextView cell(GridLayout g, String t, int row, int col) {
        TextView v = new TextView(this);
        v.setText(t); v.setTextColor(Color.WHITE); v.setTextSize(22); v.setGravity(Gravity.CENTER);
        StateListDrawable s = new StateListDrawable();
        s.addState(new int[] {android.R.attr.state_pressed}, round(0xFF6A7078));
        s.addState(new int[] {}, round(0xFF34373B));
        v.setBackground(s);
        GridLayout.LayoutParams p = new GridLayout.LayoutParams(GridLayout.spec(row, GridLayout.CENTER), GridLayout.spec(col, GridLayout.CENTER));
        p.width = dp(92); p.height = dp(72); p.setMargins(dp(5), dp(5), dp(5), dp(5));
        g.addView(v, p);
        return v;
    }
    private GradientDrawable round(int c) { GradientDrawable d = new GradientDrawable(); d.setColor(c); d.setCornerRadius(dp(14)); return d; }

    @SuppressLint("ClickableViewAccessibility")
    private void key(GridLayout g, String t, int button, int row, int col) {
        cell(g, t, row, col).setOnTouchListener((v, e) -> {
            int a = e.getActionMasked();
            if (a == MotionEvent.ACTION_DOWN) { v.setPressed(true); v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY); Native.button(button, true); }
            else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) { v.setPressed(false); Native.button(button, false); }
            return true;
        });
    }

    private void menu(View v) {
        PopupMenu m = new PopupMenu(this, v);
        m.getMenu().add(0, 1, 0, R.string.menu_rescan);
        m.getMenu().add(0, 2, 1, R.string.menu_folder);
        m.getMenu().add(0, 3, 2, R.string.menu_firmware);
        m.getMenu().add(0, 4, 3, R.string.menu_quit);
        m.setOnMenuItemClickListener(i -> {
            switch (i.getItemId()) {
                case 1: Native.powerCycle(); break;
                case 2: startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), FOLDER); break;
                case 3:
                    new AlertDialog.Builder(this).setMessage(R.string.firmware_warning).setNegativeButton(android.R.string.cancel, null)
                            .setPositiveButton(android.R.string.ok, (d, w) -> pickZip()).show();
                    break;
                case 4: PlayerService.halt(this); finishAndRemoveTask(); break;
            }
            return true;
        });
        m.show();
    }

    @Override public void doFrame(long t) {
        if (!shown || lcd == null) return;
        Choreographer.getInstance().postFrameCallback(this);
        lcd.refresh();
        if (tick++ % 12 != 0) return;
        Native.Status s = new Native.Status();
        String a = "", b;
        if (s.loaded && s.power == Native.ON) a = (s.artist.isEmpty() ? s.title : s.artist + " - " + s.title) + "\n" + clock(s.elapsed) + " / " + clock(s.total) + "   " + s.index + "/" + s.count;
        if (s.power == Native.OFF) b = getString(R.string.is_off);
        else if (s.power == Native.FAILED) b = getString(R.string.failed, s.note);
        else if (s.power == Native.BOOTING) b = getString(R.string.booting);
        else b = getString(R.string.speed, s.speed) + (s.note.isEmpty() ? "" : "   " + s.note);
        if (!a.contentEquals(song.getText())) song.setText(a);
        if (!b.contentEquals(info.getText())) info.setText(b);
        if (s.recording && !askedMic && checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            askedMic = true;
            requestPermissions(new String[] {Manifest.permission.RECORD_AUDIO}, MIC);
        }
    }
    @Override public void onRequestPermissionsResult(int req, String[] p, int[] r) { if (req == MIC && r.length > 0) Native.allowMic(r[0] == PackageManager.PERMISSION_GRANTED); }
    private static String clock(int ms) { return String.format(Locale.ROOT, "%d:%02d", ms / 60000, ms / 1000 % 60); }

    /** The 128 x 64 display, enlarged without smoothing. */
    private static final class Lcd extends View {
        private final int[] px = new int[128 * 64];
        private final Bitmap bmp = Bitmap.createBitmap(128, 64, Bitmap.Config.ARGB_8888);
        private final Paint paint = new Paint();
        private final Rect to = new Rect();
        private int serial = -1;

        Lcd(Context c) { super(c); paint.setFilterBitmap(false); setBackgroundColor(Color.BLACK); }
        void refresh() {
            int s = Native.screen(px, serial);
            if (s == serial) return;
            serial = s;
            bmp.setPixels(px, 0, 128, 0, 0, 128, 64);
            invalidate();
        }
        @Override protected void onMeasure(int w, int h) { int x = MeasureSpec.getSize(w); setMeasuredDimension(x, Math.max(1, x / 128) * 64 + Math.round(12 * getResources().getDisplayMetrics().density)); }
        @Override protected void onDraw(Canvas c) {
            int k = Math.max(1, getWidth() / 128), x = (getWidth() - 128 * k) / 2, y = (getHeight() - 64 * k) / 2;
            to.set(x, y, x + 128 * k, y + 64 * k);
            c.drawBitmap(bmp, null, to, paint);
        }
    }
}
