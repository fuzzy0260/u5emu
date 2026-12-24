package kr.pe.podo.u5emu;

import android.Manifest;
import android.annotation.SuppressLint;
import android.app.Activity;
import android.app.AlertDialog;
import android.app.PictureInPictureParams;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.provider.Settings;
import android.text.SpannableString;
import android.text.TextUtils;
import android.text.style.ForegroundColorSpan;
import android.text.style.RelativeSizeSpan;
import android.util.Log;
import android.util.Rational;
import android.util.TypedValue;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.GridLayout;
import android.widget.ImageButton;
import android.widget.LinearLayout;
import android.widget.PopupMenu;
import android.widget.TextView;
import android.widget.Toast;
import java.io.File;
import java.io.IOException;
import java.text.DecimalFormat;
import java.text.DecimalFormatSymbols;
import java.util.Locale;
import org.json.JSONException;

/** The player: its display and its buttons. Before that, the first-time setup. */
public final class MainActivity extends Activity implements Choreographer.FrameCallback {
    private static final int ZIP = 1, FOLDER = 2, MIC = 3, NOTIFY = 4, FILES = 5;
    interface Display {
        void refresh();
        /** The player's display shows something (it switches itself off after a while). */
        boolean lit();
        /** Where the display is inside this view. */
        Rect glass();
    }
    private static final int KEEP_ON = WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON;
    private boolean keeping;
    private Display lcd;
    private TextView song, info;
    private boolean shown, askedMic, askedNotify, askedFiles, importing;
    private int tick;
    private long litAt;
    private boolean on, away, pipSet;               // the player is on; one of our own dialogs is in front; leaving opens the small window
    private final Rect pipFrom = new Rect();

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        setOrientation(Setup.ready(this) && Setup.landscape(this));
    }
    /** Upright: large keys. Lying: the player itself. The phone's own rotation setting does not matter. */
    private void setOrientation(boolean landscape) {
        setRequestedOrientation(landscape ? ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE : ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
    }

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

    // ---- the small window over other apps. The phone draws its own media keys on it, from the service's media session.
    private boolean wantPip() { return shown && on && !away && !importing && lcd != null && Setup.pip(this) && getPackageManager().hasSystemFeature(PackageManager.FEATURE_PICTURE_IN_PICTURE); }
    private void updatePip() {
        if (Build.VERSION.SDK_INT < 31 || isInPictureInPictureMode()) return;
        boolean want = wantPip();
        Rect r = want ? glass() : new Rect(pipFrom);
        if (want == pipSet && r.equals(pipFrom)) return;
        pipSet = want;
        pipFrom.set(r);
        setPictureInPictureParams(new PictureInPictureParams.Builder().setAspectRatio(new Rational(Dots.W, Dots.H)).setSourceRectHint(r).setAutoEnterEnabled(want).setSeamlessResizeEnabled(false).build());
    }
    private Rect glass() {
        Rect r = lcd.glass();
        int[] at = new int[2];
        ((View) lcd).getLocationInWindow(at);
        r.offset(at[0], at[1]);
        return r;
    }
    @Override protected void onUserLeaveHint() {
        super.onUserLeaveHint();
        if (Build.VERSION.SDK_INT >= 31 || !wantPip()) return;             // newer phones do it by themselves
        try { enterPictureInPictureMode(new PictureInPictureParams.Builder().setAspectRatio(new Rational(Dots.W, Dots.H)).setSourceRectHint(glass()).build()); }
        catch (IllegalStateException e) { Log.w("u5emu", "small window: " + e); }
    }
    @Override public void onPictureInPictureModeChanged(boolean in, Configuration c) {
        super.onPictureInPictureModeChanged(in, c);
        if (shown && !importing && Setup.ready(this)) showPlayer();
    }
    /** Our own file dialogs and permission questions are not "leaving". */
    private void stay() { away = true; updatePip(); }
    @Override public void startActivityForResult(Intent i, int req, Bundle b) { stay(); super.startActivityForResult(i, req, b); }
    @Override protected void onResume() { super.onResume(); away = false; }

    private void build() {
        Choreographer.getInstance().removeFrameCallback(this);
        lcd = null; song = info = null;
        if (!Setup.ready(this)) { setOrientation(false); bars(true); setupScreen(); return; }
        File m = Setup.music(this);
        if (!m.isDirectory()) new File(m, "Music").mkdirs();
        showPlayer();
        PlayerService.visible = true;
        Native.setVisible(true);
        PlayerService.start(this);
        if (Build.VERSION.SDK_INT >= 33 && !askedNotify && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            stay();
            askedNotify = true;                                  // the player works without it, only the notification is missing
            requestPermissions(new String[] {Manifest.permission.POST_NOTIFICATIONS}, NOTIFY);
        }
        Choreographer.getInstance().postFrameCallback(this);
    }

    private int dp(float v) { return Math.round(v * getResources().getDisplayMetrics().density); }
    @SuppressWarnings("deprecation")
    private void bars(boolean show) {
        if (Build.VERSION.SDK_INT < 30) {
            getWindow().getDecorView().setSystemUiVisibility(show ? 0 : View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
            return;
        }
        WindowInsetsController w = getWindow().getDecorView().getWindowInsetsController();
        if (w == null) return;
        w.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        if (show) w.show(WindowInsets.Type.systemBars()); else w.hide(WindowInsets.Type.systemBars());
    }
    private LinearLayout page() {
        LinearLayout l = new LinearLayout(this);
        l.setOrientation(LinearLayout.VERTICAL);
        l.setGravity(Gravity.CENTER);
        l.setBackgroundColor(0xFF17181A);
        l.setPadding(dp(16), dp(16), dp(16), dp(16));           // up to Android 10 the window itself stays clear of the bars
        if (Build.VERSION.SDK_INT >= 30) l.setOnApplyWindowInsetsListener((v, i) -> {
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
        if (!Setup.canUseFiles(this) && Build.VERSION.SDK_INT < 30) {
            label(l, getString(R.string.need_storage, Setup.music(this).getPath()), 0xFFCCCCCC, 15);
            step(l, R.string.allow_files, v -> askFiles());
        } else if (!Setup.canUseFiles(this)) {
            label(l, getString(R.string.need_files, Setup.music(this).getPath()), 0xFFCCCCCC, 15);
            step(l, R.string.allow_files, v -> startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + getPackageName()))));
        } else {
            label(l, getString(R.string.need_firmware), 0xFFCCCCCC, 15);
            step(l, R.string.pick_zip, v -> pickZip());
        }
    }
    private void askFiles() {
        boolean refused = askedFiles && !shouldShowRequestPermissionRationale(Manifest.permission.WRITE_EXTERNAL_STORAGE);      // "do not ask again": only the settings help
        askedFiles = true;
        if (refused) startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.parse("package:" + getPackageName())));
        else requestPermissions(new String[] {Manifest.permission.READ_EXTERNAL_STORAGE, Manifest.permission.WRITE_EXTERNAL_STORAGE}, FILES);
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
    private void showPlayer() {
        boolean land = Setup.landscape(this);
        lcd = null; song = info = null;
        if (isInPictureInPictureMode()) {
            Lcd view = new Lcd(this, true);
            setContentView(view);
            lcd = view;
            return;
        }
        setOrientation(land);
        if (land) try { deviceScreen(); } catch (IOException | JSONException e) { Log.e("u5emu", "device screen", e); land = false; setOrientation(false); }
        if (!land) playerScreen();
        bars(!land);
    }
    private void rotate(View v) {
        Setup.setLandscape(this, !Setup.landscape(this));
        showPlayer();
    }
    /** The app's own two buttons, kept apart from the player's. */
    private LinearLayout tools() {
        LinearLayout l = new LinearLayout(this);
        tool(l, R.drawable.ic_rotate, R.string.rotate, this::rotate);
        tool(l, R.drawable.ic_menu, R.string.menu, this::menu);
        return l;
    }
    private void tool(LinearLayout l, int icon, int text, View.OnClickListener c) {
        ImageButton b = new ImageButton(this);
        b.setImageResource(icon);
        b.setContentDescription(getString(text));
        TypedValue t = new TypedValue();
        getTheme().resolveAttribute(android.R.attr.selectableItemBackgroundBorderless, t, true);
        b.setBackgroundResource(t.resourceId);
        b.setAlpha(0.8f);
        b.setOnClickListener(c);
        l.addView(b, new LinearLayout.LayoutParams(dp(52), dp(52)));
    }

    /** Lying: the picture of the player over the whole screen. */
    private void deviceScreen() throws IOException, JSONException {
        DeviceView d = new DeviceView(this);
        FrameLayout f = new FrameLayout(this);
        f.addView(d, new FrameLayout.LayoutParams(-1, -1));
        f.addView(tools(), new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.END));
        song = new TextView(this);
        song.setTextColor(0xFFD8DBE0); song.setTextSize(14); song.setMaxLines(2); song.setEllipsize(TextUtils.TruncateAt.END);
        f.addView(song, new FrameLayout.LayoutParams(-2, -2, Gravity.TOP | Gravity.START));
        info = new TextView(this);
        info.setTextColor(0xFF9AA0A8); info.setTextSize(13); info.setPadding(dp(24), 0, 0, dp(16));
        f.addView(info, new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.START));
        f.getChildAt(1).setPadding(0, dp(8), dp(16), 0);
        song.setPadding(dp(24), dp(14), dp(150), 0);
        if (Build.VERSION.SDK_INT >= 30) f.getChildAt(1).setOnApplyWindowInsetsListener((v, i) -> {
            android.graphics.Insets s = i.getInsets(WindowInsets.Type.displayCutout());
            v.setPadding(0, s.top + dp(8), s.right + dp(16), 0);
            f.getChildAt(3).setPadding(s.left + dp(24), 0, 0, s.bottom + dp(16));
            f.getChildAt(2).setPadding(s.left + dp(24), s.top + dp(14), dp(150), 0);
            return i;
        });
        setContentView(f);
        lcd = d;
    }

    /** Upright: the display and large keys. */
    private void playerScreen() {
        LinearLayout l = page();
        LinearLayout.LayoutParams end = new LinearLayout.LayoutParams(-2, -2);
        end.gravity = Gravity.END;
        l.addView(tools(), end);
        l.addView(new View(this), new LinearLayout.LayoutParams(1, 0, 1));
        Lcd view = new Lcd(this, false);
        lcd = view;
        l.addView(view, new LinearLayout.LayoutParams(-1, -2));
        song = label(l, "", 0xFFE0E0E0, 15);
        song.setMinLines(2);
        info = label(l, "", 0xFF8FA08F, 12);
        GridLayout g = new GridLayout(this);
        g.setColumnCount(3);
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(-2, -2);
        p.topMargin = dp(12);
        l.addView(g, p);
        SpannableString more = new SpannableString("···/●");
        more.setSpan(new ForegroundColorSpan(0xFFE0344A), 4, 5, 0);
        more.setSpan(new RelativeSizeSpan(0.6f), 4, 5, 0);
        key(g, more, Native.MORE, 0, 0).setContentDescription(getString(R.string.more));
        key(g, "▲", Native.UP, 0, 1);
        key(g, "↩", Native.BACK, 0, 2).setContentDescription(getString(R.string.back));
        key(g, "◀", Native.LEFT, 1, 0); key(g, "OK", Native.OK, 1, 1); key(g, "▶", Native.RIGHT, 1, 2);
        key(g, getString(R.string.power), Native.POWER, 2, 0); key(g, "▼", Native.DOWN, 2, 1);
        l.addView(new View(this), new LinearLayout.LayoutParams(1, 0, 1));
    }
    private TextView cell(GridLayout g, CharSequence t, int row, int col) {
        TextView v = new TextView(this);
        v.setText(t); v.setTextColor(Color.WHITE); v.setTextSize(22); v.setGravity(Gravity.CENTER);
        StateListDrawable s = new StateListDrawable();
        s.addState(new int[] {android.R.attr.state_pressed}, round(0xFF6A7078));
        s.addState(new int[] {}, round(0xFF34373B));
        v.setBackground(s);
        GridLayout.LayoutParams p = new GridLayout.LayoutParams(GridLayout.spec(row, GridLayout.CENTER), GridLayout.spec(col, GridLayout.CENTER));
        Configuration z = getResources().getConfiguration();      // small screens: smaller keys, so that everything fits
        int h = Math.max(z.screenWidthDp, z.screenHeightDp), w = Math.min(z.screenWidthDp, z.screenHeightDp);
        p.width = dp(Math.min(92, (w - 32) / 3 - 10)); p.height = dp(Math.max(36, Math.min(72, (h - 220 - w / 2) / 3 - 10))); p.setMargins(dp(5), dp(5), dp(5), dp(5));
        g.addView(v, p);
        return v;
    }
    private GradientDrawable round(int c) { GradientDrawable d = new GradientDrawable(); d.setColor(c); d.setCornerRadius(dp(14)); return d; }

    @SuppressLint("ClickableViewAccessibility")
    private TextView key(GridLayout g, CharSequence t, int button, int row, int col) {
        TextView k = cell(g, t, row, col);
        k.setOnTouchListener((v, e) -> {
            int a = e.getActionMasked();
            if (a == MotionEvent.ACTION_DOWN) { v.setPressed(true); v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY); Native.button(button, true); }
            else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) { v.setPressed(false); Native.button(button, false); }
            return true;
        });
        return k;
    }

    private void menu(View v) {
        PopupMenu m = new PopupMenu(this, v);
        m.getMenu().add(0, 1, 0, R.string.menu_rescan);
        m.getMenu().add(0, 2, 1, R.string.menu_folder);
        m.getMenu().add(0, 3, 2, R.string.menu_firmware);
        m.getMenu().add(0, 5, 3, R.string.menu_volume).setCheckable(true).setChecked(Setup.fullVolume(this));
        m.getMenu().add(0, 6, 4, R.string.menu_pip).setCheckable(true).setChecked(Setup.pip(this));
        m.getMenu().add(0, 7, 5, R.string.menu_resume).setCheckable(true).setChecked(Setup.resume(this));
        m.getMenu().add(0, 4, 6, R.string.menu_quit);
        m.setOnMenuItemClickListener(i -> {
            switch (i.getItemId()) {
                case 1: Native.powerCycle(); break;
                case 2: startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), FOLDER); break;
                case 3:
                    new AlertDialog.Builder(this).setMessage(R.string.firmware_warning).setNegativeButton(android.R.string.cancel, null)
                            .setPositiveButton(android.R.string.ok, (d, w) -> pickZip()).show();
                    break;
                case 5:
                    Setup.setFullVolume(this, !Setup.fullVolume(this));
                    Native.startVolume(Setup.startVolume(this));
                    Toast.makeText(this, Setup.fullVolume(this) ? R.string.volume_on : R.string.volume_off, Toast.LENGTH_LONG).show();
                    break;
                case 6: Setup.setPip(this, !Setup.pip(this)); updatePip(); break;
                case 7:
                    Setup.setResume(this, !Setup.resume(this));
                    Toast.makeText(this, Setup.resume(this) ? R.string.resume_on : R.string.resume_off, Toast.LENGTH_LONG).show();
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
        // the phone's screen stays on as long as the player's does; short dark moments between two pictures do not count
        if (lcd.lit()) litAt = SystemClock.uptimeMillis();
        boolean keep = SystemClock.uptimeMillis() - litAt < 2000 && litAt != 0 && !isInPictureInPictureMode();
        if (keep != keeping) { keeping = keep; if (keep) getWindow().addFlags(KEEP_ON); else getWindow().clearFlags(KEEP_ON); }
        Native.Status s = new Native.Status();
        on = s.power == Native.ON || s.power == Native.BOOTING;
        updatePip();
        if (song == null) return;
        String a = "", b;
        if (s.loaded && s.power == Native.ON) a = (s.artist.isEmpty() ? s.title : s.artist + " - " + s.title) + "\n" + clock(s.elapsed) + " / " + clock(s.total) + "   " + s.index + "/" + s.count;
        if (s.power == Native.OFF) b = getString(R.string.is_off);
        else if (s.power == Native.FAILED) b = getString(R.string.failed, s.note);
        else if (s.power == Native.BOOTING) b = getString(R.string.booting);
        else {
            b = getString(R.string.speed, s.speed);
            if (s.loaded && s.kbps > 0) b = s.kbps + " kbps   " + b;
            if (s.loaded && s.rate > 0) b = new DecimalFormat("0.###", DecimalFormatSymbols.getInstance(Locale.ROOT)).format(s.rate / 1000.0) + " kHz   " + b;
            if (!s.note.isEmpty()) b += "   " + s.note;
        }
        if (!a.contentEquals(song.getText())) song.setText(a);
        if (!b.contentEquals(info.getText())) info.setText(b);
        if (s.recording && !askedMic && checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            askedMic = true;
            stay();
            requestPermissions(new String[] {Manifest.permission.RECORD_AUDIO}, MIC);
        }
    }
    @Override public void onRequestPermissionsResult(int req, String[] p, int[] r) {
        if (req == MIC && r.length > 0) Native.allowMic(r[0] == PackageManager.PERMISSION_GRANTED);
        if (req == FILES && shown && !importing) build();
    }
    private static String clock(int ms) { return String.format(Locale.ROOT, "%d:%02d", ms / 60000, ms / 1000 % 60); }

    /** The display alone: as large as fits in whole pixels per dot, or filling the small window. */
    private static final class Lcd extends View implements Display {
        private Dots dots;
        private final boolean fill;
        private final Rect at = new Rect();
        private final Paint paint = new Paint();

        Lcd(Context c, boolean fill) { super(c); this.fill = fill; setBackgroundColor(Color.BLACK); }
        @Override public Rect glass() { return new Rect(at); }
        @Override public boolean lit() { return dots != null && dots.lit(); }
        @Override public void refresh() { if (dots != null && dots.refresh()) invalidate(); }
        @Override protected void onMeasure(int w, int h) {
            if (fill) { super.onMeasure(w, h); return; }
            int x = MeasureSpec.getSize(w); setMeasuredDimension(x, Math.max(1, x / Dots.W) * Dots.H + Math.round(12 * getResources().getDisplayMetrics().density));
        }
        @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
            float room = fill ? Math.min((float) w / Dots.W, (float) h / Dots.H) : w / Dots.W;
            int k = Math.max(1, (int) room);
            boolean whole = !fill || k >= room * 0.92f;             // otherwise the picture is stretched, and even gaps are not possible
            dots = whole ? new Dots(k, Color.WHITE) : new Dots(k + 1, Color.WHITE, false);
            int pw = whole ? k * Dots.W : Math.round(room * Dots.W), ph = whole ? k * Dots.H : Math.round(room * Dots.H);
            at.set((w - pw) / 2, (h - ph) / 2, (w - pw) / 2 + pw, (h - ph) / 2 + ph);
            paint.setFilterBitmap(!whole);
        }
        @Override protected void onDraw(Canvas c) {
            if (dots != null) c.drawBitmap(dots.bitmap, null, at, paint);
        }
    }
}
