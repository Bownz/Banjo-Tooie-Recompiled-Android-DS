package io.github.bownz.btrecomp;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.view.PixelCopy;
import android.view.SurfaceView;
import android.view.View;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.FileWriter;
import java.io.IOException;
import java.lang.ref.WeakReference;
import java.util.Locale;

/**
 * Glitch reports for testing (0.9.70; user, 3 Dec: "a strategy where I can show you any
 * graphical issues"). A report (the bottom screen's Glitch button, or both stick buttons pressed
 * together on a controller) saves into files/glitch/g-NN:
 *  - top.png: the game screen as shown, copied from its surface (PixelCopy: no screen
 *    recording, which broke the game);
 *  - bottom.png: the bottom screen, when there is one;
 *  - ring-*.jpg: with Video > Glitch Capture on, small frames 10 a second from 2 s before the
 *    press to 1 s after it, so a one-frame flash that's already gone is still caught;
 *  - info.txt: when, version, where Banjo was, the Mark snapshot's number, and a label if one is
 *    tapped afterwards (Flash, Texture, Jitter, Geometry, Map).
 * A Mark snapshot (all of the game's memory) is saved too, and a BTGlitch line goes into the log
 * beside the Perf lines. Share Log packs it all (glitch/ in the zip).
 */
final class GlitchReporter {
    private static final String TAG = "BTGlitch";
    static final String[] LABELS = { "Flash", "Texture", "Jitter", "Geometry", "Map" };

    private static final int RING = 90;            // 3 s at 30 a second (0.9.84; 10 a second missed one-frame flashes)
    private static final int RING_WIDTH = 400;
    private static final long PERIOD_MS = 33;

    private static HandlerThread thread;
    private static Handler worker;
    private static WeakReference<SurfaceView> surfaceRef = new WeakReference<>(null);
    private static WeakReference<View> bottomRef = new WeakReference<>(null);

    private static final Bitmap[] ring = new Bitmap[RING];
    private static final long[] ringAt = new long[RING];
    private static int ringNext;
    private static boolean copying;
    private static boolean capturing;

    private static int reports;            // this run
    private static long lastReportAt = -10000;
    private static volatile int lastReport;    // its number, for the label chips
    private static volatile long lastReportUptime = -100000;

    private GlitchReporter() {}

    private static synchronized Handler worker() {
        if (worker == null) {
            thread = new HandlerThread("bt-glitch", android.os.Process.THREAD_PRIORITY_BACKGROUND);
            thread.start();
            worker = new Handler(thread.getLooper());
        }
        return worker;
    }

    /** The game's surface (BTActivity, when it's created). */
    static void setSurface(SurfaceView v) {
        surfaceRef = new WeakReference<>(v);
    }

    /** The bottom screen, while it's shown. */
    static void setBottom(View v) {
        bottomRef = new WeakReference<>(v);
    }

    /** Starts or stops the rolling frames (BTActivity's resume/pause, and the setting). */
    static void setCapturing(boolean on) {
        Handler h = worker();
        h.post(() -> {
            if (capturing == on) return;
            capturing = on;
            h.removeCallbacks(tick);
            if (on) {
                h.post(tick);
            } else {
                synchronized (ring) {
                    for (int i = 0; i < RING; i++) {
                        ringAt[i] = 0;
                    }
                }
            }
        });
    }

    /** Video > Glitch Capture (bit 512 of the bottom-screen settings). */
    static boolean captureSetting() {
        return (GameState.bottomSettings() & 512) != 0;
    }

    private static final Runnable tick = new Runnable() {
        @Override
        public void run() {
            if (!capturing) return;
            worker.postDelayed(this, PERIOD_MS);
            if (!captureSetting()) return;
            SurfaceView sv = surfaceRef.get();
            if (sv == null || copying || sv.getHolder() == null || sv.getHolder().getSurface() == null
                    || !sv.getHolder().getSurface().isValid() || sv.getWidth() <= 0 || sv.getHeight() <= 0) {
                return;
            }
            final int slot;
            final Bitmap dst;
            synchronized (ring) {
                slot = ringNext;
                int h = Math.max(1, Math.round(RING_WIDTH * sv.getHeight() / (float) sv.getWidth()));
                Bitmap b = ring[slot];
                if (b == null || b.getHeight() != h) {
                    if (b != null) b.recycle();
                    b = Bitmap.createBitmap(RING_WIDTH, h, Bitmap.Config.ARGB_8888);
                    ring[slot] = b;
                }
                ringAt[slot] = 0;   // being written
                dst = b;
            }
            copying = true;
            final long at = SystemClock.uptimeMillis();
            try {
                PixelCopy.request(sv, dst, result -> {
                    copying = false;
                    if (result == PixelCopy.SUCCESS) {
                        synchronized (ring) {
                            ringAt[slot] = at;
                            ringNext = (slot + 1) % RING;
                        }
                    }
                }, worker);
            } catch (RuntimeException e) {
                copying = false;
            }
        }
    };

    /** The number of the last report if it was within ms, else 0 (for the label chips). */
    static int recent(long ms) {
        return SystemClock.uptimeMillis() - lastReportUptime < ms ? lastReport : 0;
    }

    /** A report: see the class comment. Returns its number, or 0 (one already just now). */
    static int report(Context context, String how) {
        final long now = SystemClock.uptimeMillis();
        if (now - lastReportAt < 1500) return 0;
        lastReportAt = now;
        final Context app = context.getApplicationContext();
        File base = app.getExternalFilesDir(null);
        if (base == null) return 0;
        final File root = new File(base, "glitch");
        if (reports == 0) deleteTree(root);   // the first report of a run clears the old ones
        final int n = ++reports;
        final File dir = new File(root, String.format(Locale.US, "g-%02d", n));
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        lastReport = n;
        lastReportUptime = now;

        // The game's memory (the probe's Mark), on this thread like the Mark button.
        final int mark = GameState.probeMark(app);
        // A report only needs the snapshot: don't leave the probe's change counter running for
        // the rest of the session (it compares all 8 MB of memory 10 times a second; 0.9.114).
        GameState.probeSampling(false);
        float[] p = GameState.position();
        final String where = String.format(Locale.US, "area 0x%X at %s", GameState.area(),
            p != null ? String.format(Locale.US, "%.0f %.0f %.0f", p[0], p[1], p[2]) : "?");
        final String stamp = new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US).format(new java.util.Date());
        Log.i(TAG, String.format(Locale.US, "GLITCH %d (%s) %s, %s, mark %d, capture %s", n, how, stamp, where, mark,
            captureSetting() ? "on" : "off"));
        Handler h = worker();
        h.post(() -> writeInfo(dir, n, how, stamp, where, mark, app));

        // The game screen at full size.
        SurfaceView sv = surfaceRef.get();
        if (sv != null && sv.getWidth() > 0 && sv.getHeight() > 0 && sv.getHolder().getSurface().isValid()) {
            try {
                final Bitmap top = Bitmap.createBitmap(sv.getWidth(), sv.getHeight(), Bitmap.Config.ARGB_8888);
                PixelCopy.request(sv, top, result -> {
                    if (result == PixelCopy.SUCCESS) save(top, new File(dir, "top.png"), true);
                    else Log.w(TAG, "GLITCH " + n + ": top screen copy failed (" + result + ")");
                    top.recycle();
                }, h);
            } catch (RuntimeException | OutOfMemoryError e) {
                Log.w(TAG, "GLITCH " + n + ": top screen copy failed: " + e);
            }
        }
        // The bottom screen, drawn into a bitmap on its own (UI) thread.
        final View bottom = bottomRef.get();
        if (bottom != null && bottom.getWidth() > 0 && bottom.getHeight() > 0) {
            bottom.post(() -> {
                try {
                    Bitmap b = Bitmap.createBitmap(bottom.getWidth(), bottom.getHeight(), Bitmap.Config.ARGB_8888);
                    bottom.draw(new Canvas(b));
                    h.post(() -> {
                        save(b, new File(dir, "bottom.png"), true);
                        b.recycle();
                    });
                } catch (RuntimeException | OutOfMemoryError e) {
                    Log.w(TAG, "GLITCH " + n + ": bottom screen copy failed: " + e);
                }
            });
        }
        // The rolling frames: 2 s before the press, and 1 s after it once that has passed.
        h.postDelayed(() -> saveRing(dir, now - 2000, now + 1000, now), 1100);

        Toast.makeText(app, "Glitch " + n + " saved", Toast.LENGTH_SHORT).show();
        return n;
    }

    /** A label for report n (the chips on the bottom screen). */
    static void label(Context context, int n, String label) {
        Log.i(TAG, "GLITCH " + n + " label " + label);
        File base = context.getExternalFilesDir(null);
        if (base == null) return;
        File info = new File(new File(new File(base, "glitch"), String.format(Locale.US, "g-%02d", n)), "info.txt");
        worker().post(() -> {
            try (FileWriter w = new FileWriter(info, true)) {
                w.write("label: " + label + "\n");
            } catch (IOException ignored) {
            }
        });
    }

    private static void writeInfo(File dir, int n, String how, String stamp, String where, int mark, Context c) {
        try (FileWriter w = new FileWriter(new File(dir, "info.txt"), false)) {
            w.write("glitch " + n + "\n");
            w.write("time: " + stamp + "\n");
            w.write("reported with: " + how + "\n");
            w.write("version: " + Diagnostics.version(c) + "\n");
            w.write("device: " + android.os.Build.MANUFACTURER + " " + android.os.Build.MODEL + "\n");
            w.write("where: " + where + "\n");
            w.write("mark snapshot: " + (mark > 0 ? String.format(Locale.US, "probe/mark-%02d.bin.gz", mark) : "none") + "\n");
            w.write("glitch capture: " + (captureSetting() ? "on" : "off") + "\n");
        } catch (IOException e) {
            Log.w(TAG, "GLITCH " + n + ": info.txt: " + e);
        }
    }

    private static void saveRing(File dir, long from, long to, long press) {
        Bitmap[] copies = new Bitmap[RING];
        long[] at = new long[RING];
        int count = 0;
        synchronized (ring) {
            for (int i = 0; i < RING; i++) {
                if (ring[i] != null && ringAt[i] >= from && ringAt[i] <= to) {
                    try {
                        copies[count] = ring[i].copy(Bitmap.Config.ARGB_8888, false);
                        at[count] = ringAt[i];
                        count++;
                    } catch (OutOfMemoryError ignored) {
                        break;
                    }
                }
            }
        }
        for (int i = 0; i < count; i++) {
            if (copies[i] == null) continue;
            long d = at[i] - press;
            String name = String.format(Locale.US, "ring-%s%04dms.jpg", d < 0 ? "m" : "p", Math.abs(d));
            save(copies[i], new File(dir, name), false);
            copies[i].recycle();
        }
    }

    private static void save(Bitmap b, File f, boolean png) {
        try (FileOutputStream out = new FileOutputStream(f)) {
            b.compress(png ? Bitmap.CompressFormat.PNG : Bitmap.CompressFormat.JPEG, png ? 100 : 80, out);
        } catch (IOException e) {
            Log.w(TAG, "couldn't save " + f + ": " + e);
        }
    }

    private static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null) {
            for (File k : kids) deleteTree(k);
        }
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }
}
