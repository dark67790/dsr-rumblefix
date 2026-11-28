package rumblefix;

import android.os.Build;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.Log;
import android.view.InputDevice;

import java.util.ArrayList;
import java.util.List;

/** Called from native: set(handle, amp 0..255). Handle 0 = left motor, 1 = right motor. */
public final class Rumble {
    private static final String TAG = "rumblefix";
    private static final int[] level = new int[2];
    private static List<Vibrator> pads = new ArrayList<Vibrator>();
    private static int padId = -1;
    private static long lastScan;
    private static String lastNote = "";
    private static String lastErr = "";

    private Rumble() {}

    public static void set(int handle, int amp) {
        if (handle < 0 || handle > 1) return;
        level[handle] = Math.max(0, Math.min(255, amp));
        findPads();
        int n = pads.size();
        for (int i = 0; i < n; i++) {
            int a = n >= 2 ? level[i] : Math.max(level[0], level[1]);
            try {
                Vibrator v = pads.get(i);
                if (a <= 0) v.cancel();
                else v.vibrate(VibrationEffect.createOneShot(1000, a));
            } catch (RuntimeException e) {
                String s = e.toString();
                if (!s.equals(lastErr)) {
                    lastErr = s;
                    Log.w(TAG, "vibrate failed: " + s);
                }
            }
        }
    }

    private static void findPads() {
        if (padId >= 0 && InputDevice.getDevice(padId) != null) return;
        long now = System.currentTimeMillis();
        if (now - lastScan < 2000) return;
        lastScan = now;
        pads = new ArrayList<Vibrator>();
        padId = -1;
        String note = "no gamepad with a vibrator found";
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual()) continue;
            int s = d.getSources();
            if ((s & InputDevice.SOURCE_GAMEPAD) != InputDevice.SOURCE_GAMEPAD
                    && (s & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) continue;
            List<Vibrator> found = vibratorsOf(d);
            if (found.isEmpty()) continue;
            pads = found;
            padId = id;
            note = "using " + d.getName() + " (" + found.size() + " vibrator(s))";
            break;
        }
        if (!note.equals(lastNote)) {
            lastNote = note;
            Log.i(TAG, note);
        }
    }

    @SuppressWarnings("deprecation")
    private static List<Vibrator> vibratorsOf(InputDevice d) {
        List<Vibrator> out = new ArrayList<Vibrator>();
        if (Build.VERSION.SDK_INT >= 31) {
            VibratorManager m = d.getVibratorManager();
            for (int vid : m.getVibratorIds()) {
                out.add(m.getVibrator(vid));
                if (out.size() == 2) break;
            }
        }
        if (out.isEmpty()) {
            Vibrator v = d.getVibrator();
            if (v != null && v.hasVibrator()) out.add(v);
        }
        return out;
    }
}
