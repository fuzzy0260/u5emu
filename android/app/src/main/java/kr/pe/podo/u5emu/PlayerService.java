package kr.pe.podo.u5emu;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.graphics.drawable.Icon;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.media.MediaMetadata;
import android.media.session.MediaSession;
import android.media.session.PlaybackState;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;
import java.nio.charset.StandardCharsets;
import java.util.Objects;
import java.util.TimeZone;

/** Keeps the player running with the screen off, and gives the phone its media controls. */
public final class PlayerService extends Service {
    static final String PLAY = "kr.pe.podo.u5emu.PLAY", NEXT = "kr.pe.podo.u5emu.NEXT", PREV = "kr.pe.podo.u5emu.PREV", QUIT = "kr.pe.podo.u5emu.QUIT";
    private static final String CHANNEL = "player";
    private static final int ID = 1;
    static boolean running, visible;

    private final Handler h = new Handler(Looper.getMainLooper());
    private MediaSession session;
    private PowerManager.WakeLock wake;
    private AudioManager am;
    private AudioFocusRequest focus;
    private boolean hasFocus, resume, foreground, micType;
    private String shown = "";
    private long posAt;
    private int posWas;

    static void start(Context c) { c.startForegroundService(new Intent(c, PlayerService.class)); }

    /** Presses a button for a moment, as a finger would. */
    static void tap(int button) {
        Native.button(button, true);
        new Handler(Looper.getMainLooper()).postDelayed(() -> Native.button(button, false), 150);
    }

    /** The player may still be starting: its buttons work a little after it is on. */
    private void tapWhenOn(int button, int tries) {
        if (new Native.Status().power != Native.BOOTING) { tap(button); return; }
        if (tries > 0) h.postDelayed(() -> { if (new Native.Status().power == Native.BOOTING) tapWhenOn(button, tries - 1);
            else h.postDelayed(() -> { if (button != Native.OK || !new Native.Status().playing()) tap(button); }, 5000);         // it often plays on by itself
        }, 1000);
    }

    @Override public IBinder onBind(Intent i) { return null; }

    @Override public void onCreate() {
        am = getSystemService(AudioManager.class);
        NotificationChannel ch = new NotificationChannel(CHANNEL, getString(R.string.app_name), NotificationManager.IMPORTANCE_LOW);
        ch.setShowBadge(false);
        getSystemService(NotificationManager.class).createNotificationChannel(ch);
        wake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "u5emu:player");
        wake.setReferenceCounted(false);
        session = new MediaSession(this, "u5emu");
        session.setCallback(new MediaSession.Callback() {
            @Override public void onPlay() { if (!new Native.Status().playing()) tap(Native.OK); }
            @Override public void onPause() { resume = false; if (new Native.Status().playing()) tap(Native.OK); }
            @Override public void onStop() { onPause(); }
            @Override public void onSkipToNext() { tap(Native.RIGHT); }
            @Override public void onSkipToPrevious() { tap(Native.LEFT); }
        }, h);
        focus = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                .setOnAudioFocusChangeListener(this::onFocus, h).build();
        registerReceiver(noisy, new IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY));
    }

    private final BroadcastReceiver noisy = new BroadcastReceiver() {
        @Override public void onReceive(Context c, Intent i) { if (new Native.Status().playing()) tap(Native.OK); }
    };

    private void onFocus(int change) {
        boolean playing = new Native.Status().playing();
        if (change == AudioManager.AUDIOFOCUS_LOSS || change == AudioManager.AUDIOFOCUS_LOSS_TRANSIENT) {
            hasFocus = change != AudioManager.AUDIOFOCUS_LOSS;
            resume = playing && change == AudioManager.AUDIOFOCUS_LOSS_TRANSIENT;
            if (playing) tap(Native.OK);
        } else if (change == AudioManager.AUDIOFOCUS_GAIN && resume) {
            resume = false;
            if (!playing) tap(Native.OK);
        }
    }

    @Override public int onStartCommand(Intent i, int flags, int id) {
        String a = i == null ? null : i.getAction();
        if (QUIT.equals(a) || !Setup.ready(this)) { goForeground(new Native.Status()); quit(); return START_NOT_STICKY; }
        boolean fresh = !running;
        if (fresh) {
            Native.allowMic(checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED);
            Native.setVisible(visible);
            Native.start(utf(Setup.firmware(this).getPath()), utf(Setup.state(this).getPath()), utf(Setup.music(this).getPath()),
                    TimeZone.getDefault().getOffset(System.currentTimeMillis()) / 1000, Setup.startVolume(this), Setup.resume(this));
            running = true;
            session.setActive(true);
        }
        goForeground(new Native.Status());
        int b = PLAY.equals(a) ? Native.OK : NEXT.equals(a) ? Native.RIGHT : PREV.equals(a) ? Native.LEFT : 0;
        if (b != 0) h.postDelayed(() -> tapWhenOn(b, 40), fresh ? 1500 : 0);
        h.removeCallbacks(poll);
        h.post(poll);
        return START_NOT_STICKY;
    }
    private static byte[] utf(String s) { return s.getBytes(StandardCharsets.UTF_8); }

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            Native.Status s = new Native.Status();
            boolean playing = s.playing(), busy = playing || s.recording || s.power == Native.BOOTING;
            if (busy && !wake.isHeld()) wake.acquire();
            if (!busy && wake.isHeld() && s.asleep) wake.release();        // the emulator saves before it goes to sleep
            if (playing && !hasFocus) hasFocus = am.requestAudioFocus(focus) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
            update(s);
            boolean want = busy || visible;
            if (want && !foreground) goForeground(s);
            if (!want && s.asleep && foreground) { stopForeground(STOP_FOREGROUND_DETACH); foreground = false; }
            if (foreground && s.recording != micType) goForeground(s);
            h.postDelayed(this, visible || busy ? 250 : 1000);
        }
    };

    private void goForeground(Native.Status s) {
        boolean mic = s.recording && checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
        micType = s.recording;
        try {
            if (Build.VERSION.SDK_INT >= 30) startForeground(ID, notification(s), ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK | (mic ? ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE : 0));
            else startForeground(ID, notification(s));           // older ones know no microphone type
            foreground = true;
        }
        catch (RuntimeException e) { Log.w("u5emu", "foreground: " + e); }      // not allowed from the background: try again when visible
    }

    /** Media metadata, position and notification, only when something changed. */
    private void update(Native.Status s) {
        String now = s.title + '\n' + s.artist + '\n' + s.album + '\n' + s.total + '\n' + s.index + '\n' + s.loaded + s.playing() + s.power;
        long t = System.currentTimeMillis();
        long expected = posWas + (s.playing() ? t - posAt : 0);
        boolean changed = !Objects.equals(now, shown);
        if (!changed && Math.abs(expected - s.elapsed) < 1500) return;
        posAt = t; posWas = s.elapsed;
        int st = !s.loaded || s.power != Native.ON ? PlaybackState.STATE_STOPPED : s.playing() ? PlaybackState.STATE_PLAYING : PlaybackState.STATE_PAUSED;
        session.setPlaybackState(new PlaybackState.Builder().setState(st, s.elapsed, s.playing() ? 1f : 0f)
                .setActions(PlaybackState.ACTION_PLAY | PlaybackState.ACTION_PAUSE | PlaybackState.ACTION_PLAY_PAUSE | PlaybackState.ACTION_STOP
                        | PlaybackState.ACTION_SKIP_TO_NEXT | PlaybackState.ACTION_SKIP_TO_PREVIOUS).build());
        if (!changed) return;
        shown = now;
        session.setMetadata(new MediaMetadata.Builder().putString(MediaMetadata.METADATA_KEY_TITLE, s.loaded ? s.title : getString(R.string.app_name))
                .putString(MediaMetadata.METADATA_KEY_ARTIST, s.artist).putString(MediaMetadata.METADATA_KEY_ALBUM, s.album)
                .putLong(MediaMetadata.METADATA_KEY_DURATION, s.total).putLong(MediaMetadata.METADATA_KEY_TRACK_NUMBER, s.index)
                .putLong(MediaMetadata.METADATA_KEY_NUM_TRACKS, s.count).build());
        getSystemService(NotificationManager.class).notify(ID, notification(s));
    }

    private PendingIntent action(String a) {
        return PendingIntent.getForegroundService(this, a.hashCode(), new Intent(this, PlayerService.class).setAction(a), PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
    }
    private Notification.Action button(int icon, int text, String a) {
        return new Notification.Action.Builder(Icon.createWithResource(this, icon), getString(text), action(a)).build();
    }
    private Notification notification(Native.Status s) {
        boolean p = s.playing();
        return new Notification.Builder(this, CHANNEL).setSmallIcon(R.drawable.ic_player)
                .setContentTitle(s.loaded ? s.title : getString(R.string.app_name)).setContentText(s.artist)
                .setContentIntent(PendingIntent.getActivity(this, 0, new Intent(this, MainActivity.class), PendingIntent.FLAG_IMMUTABLE))
                .setDeleteIntent(action(QUIT)).setOngoing(p).setVisibility(Notification.VISIBILITY_PUBLIC).setShowWhen(false)
                .addAction(button(android.R.drawable.ic_media_previous, R.string.previous, PREV))
                .addAction(button(p ? android.R.drawable.ic_media_pause : android.R.drawable.ic_media_play, p ? R.string.pause : R.string.play, PLAY))
                .addAction(button(android.R.drawable.ic_media_next, R.string.next, NEXT))
                .setStyle(new Notification.MediaStyle().setMediaSession(session.getSessionToken()).setShowActionsInCompactView(0, 1, 2)).build();
    }

    @Override public void onTaskRemoved(Intent i) { if (!new Native.Status().playing()) quit(); }

    private void quit() {
        h.removeCallbacks(poll);
        if (running) { Native.stop(); running = false; }
        stopForeground(STOP_FOREGROUND_REMOVE);
        foreground = false;
        stopSelf();
    }
    /** Stops the emulator and saves; used before the setup changes. */
    static void halt(Context c) {
        if (running) { Native.stop(); running = false; }
        c.stopService(new Intent(c, PlayerService.class));
    }

    @Override public void onDestroy() {
        h.removeCallbacksAndMessages(null);
        if (running) { Native.stop(); running = false; }
        unregisterReceiver(noisy);
        am.abandonAudioFocusRequest(focus);
        session.release();
        if (wake.isHeld()) wake.release();
    }
}
