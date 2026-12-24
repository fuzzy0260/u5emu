package kr.pe.podo.u5emu;

import android.Manifest;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.DocumentsContract;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Where things are: the firmware (in the app's own storage), the saved state, and the music folder. */
final class Setup {
    static final List<String> FILES = Arrays.asList("sec2_play.bin", "sys_50.bin", "sys_60.bin", "sys_70.bin", "hidden_0B.bin", "hidden_0C.bin");

    static File firmware(Context c) { return new File(c.getFilesDir(), "firmware"); }
    static File state(Context c) { return new File(c.getFilesDir(), "player.state"); }
    private static SharedPreferences prefs(Context c) { return c.getSharedPreferences("setup", Context.MODE_PRIVATE); }

    static File music(Context c) {
        String p = prefs(c).getString("music", null);
        if (p != null) return new File(p);
        File f = new File(Environment.getExternalStorageDirectory(), "u5emu"), old = new File(f.getParentFile(), "YP-U5");
        return !f.isDirectory() && old.isDirectory() ? old : f;             // YP-U5: the name up to version 0.2
    }
    static void setMusic(Context c, File f) { prefs(c).edit().putString("music", f.getPath()).apply(); }

    static boolean landscape(Context c) { return prefs(c).getBoolean("landscape", false); }
    static void setLandscape(Context c, boolean v) { prefs(c).edit().putBoolean("landscape", v).apply(); }

    /** Start at full volume; otherwise the firmware goes back to 15 when the last volume was higher. */
    static boolean fullVolume(Context c) { return prefs(c).getBoolean("full_volume", true); }
    static void setFullVolume(Context c, boolean v) { prefs(c).edit().putBoolean("full_volume", v).apply(); }
    static int startVolume(Context c) { return fullVolume(c) ? 30 : 0; }

    /** Go on exactly where the last session ended; otherwise the player starts afresh, with its settings kept. */
    static boolean resume(Context c) { return prefs(c).getBoolean("resume", false); }
    static void setResume(Context c, boolean v) { prefs(c).edit().putBoolean("resume", v).apply(); }

    /** Leaving the app leaves the player's display behind in a small window. */
    static boolean pip(Context c) { return prefs(c).getBoolean("pip", true); }
    static void setPip(Context c, boolean v) { prefs(c).edit().putBoolean("pip", v).apply(); }

    static boolean hasFirmware(Context c) {
        for (String n : FILES) if (!new File(firmware(c), n).isFile()) return false;
        return true;
    }
    static boolean ready(Context c) { return canUseFiles(c) && hasFirmware(c); }
    static boolean canUseFiles(Context c) {
        return Build.VERSION.SDK_INT >= 30 ? Environment.isExternalStorageManager()
                : c.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED
                && c.checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED;
    }

    /** Unpacks u5firmware.zip (made by tools/make_phone_zip.py). Nothing is replaced unless the zip is complete. */
    static void importFirmware(Context c, Uri zip) throws IOException {
        File tmp = new File(c.getFilesDir(), "firmware.tmp");
        delete(tmp);
        if (!tmp.mkdirs()) throw new IOException("mkdir");
        Set<String> got = new HashSet<>();
        try (InputStream in = c.getContentResolver().openInputStream(zip); ZipInputStream z = new ZipInputStream(in)) {
            byte[] b = new byte[1 << 16];
            for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                String n = e.getName();
                if (!FILES.contains(n) || !got.add(n)) continue;
                long total = 0;
                try (FileOutputStream o = new FileOutputStream(new File(tmp, n))) {
                    for (int k; (k = z.read(b)) > 0; ) {
                        total += k;
                        if (total > (65L << 20)) throw new IOException(n + " is too big");
                        o.write(b, 0, k);
                    }
                }
            }
        }
        if (!got.containsAll(FILES)) { delete(tmp); throw new IOException(c.getString(R.string.bad_zip)); }
        File fw = firmware(c);
        delete(fw);
        if (!tmp.renameTo(fw)) throw new IOException("rename");
        state(c).delete();                                       // it belongs to the firmware image it was made with
    }
    private static void delete(File f) {
        File[] l = f.listFiles();
        if (l != null) for (File x : l) x.delete();
        f.delete();
    }

    /** The real path behind a folder picked in the system's dialog, or null (cloud folders have none). */
    static File path(Uri tree) {
        if (!"com.android.externalstorage.documents".equals(tree.getAuthority())) return null;
        String[] id = DocumentsContract.getTreeDocumentId(tree).split(":", 2);
        File root = id[0].equals("primary") ? Environment.getExternalStorageDirectory() : new File("/storage", id[0]);
        File f = id.length > 1 && !id[1].isEmpty() ? new File(root, id[1]) : root;
        return f.isDirectory() ? f : null;
    }
    private Setup() { }
}
