package kr.pe.podo.u5emu;

import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.Charset;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;

/** The emulator (src/main/cpp/u5jni.c). */
final class Native {
    static { System.loadLibrary("u5emu"); }
    static final int UP = 3, DOWN = 4, LEFT = 2, RIGHT = 1, OK = 5, BACK = 6, POWER = 8, MORE = 10;
    static final int ON = 0, BOOTING = 1, OFF = 2, FAILED = 3;
    static final int STOPPED = 0, PLAYING = 3, PAUSED = 4, SEEKING = 5;

    static native void start(byte[] firmware, byte[] state, byte[] music, int secondsEast, int startVolume, boolean resume);
    static native void stop();
    static native void button(int button, boolean down);
    static native void powerCycle();
    /** 1..30: the volume after every switch-on from now on; 0: the firmware's own (the last one, 15 at most). */
    static native void startVolume(int v);
    static native void setVisible(boolean v);
    static native void allowMic(boolean v);
    static native int screen(int[] argb, int serial);
    static native void status(int[] out);
    private static native byte[] text(int which);

    /** What the player is doing, read in one go. */
    static final class Status {
        final int power, speed, state, elapsed, total, index, count, rate, kbps;
        final boolean recording, loaded, asleep;
        final String note, title, artist, album;

        Status() {
            int[] v = new int[13];
            status(v);
            power = v[0]; recording = v[1] != 0; speed = v[2]; loaded = v[3] != 0; state = v[4]; elapsed = v[5]; total = v[6];
            index = v[7]; count = v[8]; rate = v[11]; kbps = v[12]; asleep = v[10] != 0;
            note = decode(0, false);
            String t = decode(2, (v[9] & 1) != 0);
            if (t.isEmpty()) t = decode(1, false).replaceFirst("\\.[A-Za-z0-9]{2,4}$", "");
            title = t; artist = decode(3, (v[9] & 2) != 0); album = decode(4, (v[9] & 4) != 0);
        }
        boolean playing() { return power == ON && loaded && (state == PLAYING || state == SEEKING); }
    }

    /** Old Korean tags are in CP949. */
    private static String decode(int which, boolean local) {
        byte[] b = text(which);
        if (!local) return new String(b, StandardCharsets.UTF_8);
        for (String n : new String[] {"x-windows-949", "MS949", "EUC-KR"}) {
            try {
                if (Charset.isSupported(n)) return Charset.forName(n).newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                        .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(b)).toString();
            } catch (CharacterCodingException ignored) { }
        }
        return new String(b, StandardCharsets.ISO_8859_1);
    }
    private Native() { }
}
