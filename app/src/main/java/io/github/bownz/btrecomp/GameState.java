package io.github.bownz.btrecomp;

/**
 * Banjo-Tooie's game state for the bottom screen, read from the game's memory by
 * android/jni/game_state.cpp. Read-only: nothing here changes the game.
 *
 * Only addresses found in the game's memory are read (position, area, pause so far). Values the
 * bottom screen will show but whose memory location hasn't been found yet are {@link #UNKNOWN}; the bottom screen shows a dash for
 * them. They're being found with the temporary probe ({@link #probeMark()}).
 */
final class GameState {
    static final int UNKNOWN = -1;

    private GameState() {}

    private static native int nativeFrameCount();
    private static native int nativePresentedFrames();
    private static native int nativeProbeMark(String snapshotDir);
    private static native int nativeBottomSettings();
    private static native int nativePlayer(float[] out);
    private static native boolean nativePaused();
    private static native boolean nativeCutscene();
    private static native boolean nativeOnMenu();
    private static native void nativeBackgroundThread();
    private static native boolean nativeEntryPoint(float[] out);
    private static native int[] nativeBuildMap(int maxSize, float capY, int key, float[] info);
    private static native void nativeSetMapStyle(int style);
    private static native int[] nativeAtlasModels();
    private static native int nativeAtlasFingerprint(int asset);
    private static native int nativeCurrentFingerprint();
    private static native Object[] nativeAtlasBuildBoth(int asset, float capY, float[] info);
    private static native boolean nativeGameRunning();
    private static native void nativeFastThread();
    private static native int[] nativeBuildDetail(int key, float x0, float z0, float x1, float z1, int maxSize, float[] info);
    private static native byte[] nativeWaterMask(int key);
    private static native int[] nativeBackdrop(int key, float[] info);
    private static native boolean nativeMapWantsSeed(int key, float x, float y, float z);
    private static native int nativeAreaObjects(float[] out);
    private static native boolean nativeMapShowsLevelAbove(int key, float x, float y, float z);
    private static native boolean nativeFloorAbove(float x, float y, float z);
    private static native float nativeOverhead(float x, float y, float z);
    private static native String nativeAreaName();
    private static native int nativeN64Buttons();
    private static native int nativeMapGeometryId();

    /** The game's frame counter, or -1 before the game runs. */
    static int frameCount() {
        try {
            return nativeFrameCount();
        } catch (UnsatisfiedLinkError e) {
            return -1;
        }
    }

    /** Frames shown on screen so far (RT64's count, including in-between frames), or -1. */
    static int presentedFrames() {
        try {
            return nativePresentedFrames();
        } catch (UnsatisfiedLinkError e) {
            return -1;
        }
    }

    /**
     * TEMPORARY: logs (tag BTProbe) the memory that changed a little since the last mark, and
     * saves a snapshot of the game's memory to Android/data/<app>/files/probe (pull-probe.bat).
     * Returns the mark's number, or -1 if the game isn't running.
     */
    static int probeMark(android.content.Context context) {
        java.io.File base = context.getExternalFilesDir(null);
        String dir = base != null ? new java.io.File(base, "probe").getAbsolutePath() : null;
        try {
            return nativeProbeMark(dir);
        } catch (UnsatisfiedLinkError e) {
            return -1;
        }
    }

    private static native void nativeProbeSampling(boolean on);
    private static native int nativeSnapshot(String snapshotDir);

    /** A snapshot of the game's memory only (glitch reports), numbered like Mark's; -1 if none. */
    static int snapshot(android.content.Context context) {
        java.io.File base = context.getExternalFilesDir(null);
        String dir = base != null ? new java.io.File(base, "probe").getAbsolutePath() : null;
        try {
            return nativeSnapshot(dir);
        } catch (UnsatisfiedLinkError e) {
            return -1;
        }
    }

    /** Turns the probe's change counter on or off (the Mark button turns it on; reports don't need it). */
    static void probeSampling(boolean on) {
        try {
            nativeProbeSampling(on);
        } catch (UnsatisfiedLinkError e) {
            // not available
        }
    }

    /** Bit 1 Bottom Screen Buttons, bit 2 Dim During Cutscenes, bit 4 Video > Show FPS. */
    static int bottomSettings() {
        try {
            return nativeBottomSettings();
        } catch (UnsatisfiedLinkError e) {
            return 3;
        }
    }

    // ---- To be read from memory once verified -------------------------------------------

    /** The hub and the worlds, for the caption above the bottom screen's puzzle. */
    static final String[] WORLDS = {
        "Isle o' Hags", "Mayahem Temple", "Glitter Gulch Mine", "Witchyworld", "Jolly Roger's Lagoon",
        "Terrydactyland", "Grunty Industries", "Hailfire Peaks", "Cloud Cuckooland", "Cauldron Keep",
    };

    /** Index into {@link #WORLDS}, or UNKNOWN. */
    static int world() { return UNKNOWN; }

    /** Whether the game is paused (instant; stays off in dialogue and cutscenes). */
    static boolean paused() {
        try {
            return nativePaused();
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    private static final float[] playerBuffer = new float[4];
    private static int playerArea = UNKNOWN;

    /** Reads Banjo's position and the area together; call before position() and area(). */
    static synchronized void refreshPlayer() {
        try {
            playerArea = nativePlayer(playerBuffer);
        } catch (UnsatisfiedLinkError e) {
            playerArea = UNKNOWN;
        }
    }

    /** Banjo's position {x, y, z} in the current area (as of refreshPlayer()), or null. */
    static synchronized float[] position() {
        return playerArea >= 0 ? new float[] { playerBuffer[0], playerBuffer[1], playerBuffer[2] } : null;
    }

    /** Where Banjo entered the current area {x, y, z}, or null. */
    static float[] entryPoint() {
        float[] p = new float[3];
        try {
            return nativeEntryPoint(p) ? p : null;
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
    }

    /** Which way Banjo faces, in degrees (0 = +z, 90 = +x), or NaN. */
    static synchronized float facing() {
        return playerArea >= 0 ? playerBuffer[3] : Float.NaN;
    }

    /** The current area (the game's map id, e.g. 0xAF Spiral Mountain), or UNKNOWN. */
    static synchronized int area() { return playerArea; }

    /** The current area's map picture (map_render.cpp) and where it sits in the world. */
    static final class MapImage {
        final android.graphics.Bitmap bitmap;
        final float minX, minZ, scale;   // world x, z at the picture's top-left; pixels per world unit
        final int key;                   // the build it came from (for detail tiles); -1 when loaded from a file
        final android.graphics.Bitmap water;   // where the water is (alpha), or null
        /** The soft glow drawn under the map (the level's surroundings, blurred), or null. */
        volatile MapImage backdrop;
        /** Parchment background: the ink outline and shadow around the level, once worked out. */
        volatile MapImage ink;
        volatile boolean inkRequested;

        MapImage(android.graphics.Bitmap bitmap, float minX, float minZ, float scale) {
            this(bitmap, minX, minZ, scale, -1, null);
        }

        MapImage(android.graphics.Bitmap bitmap, float minX, float minZ, float scale, int key, android.graphics.Bitmap water) {
            this.bitmap = bitmap;
            this.minX = minX;
            this.minZ = minZ;
            this.scale = scale;
            this.key = key;
            this.water = water;
        }

        /** World width and height covered. */
        float worldW() { return bitmap.getWidth() / scale; }
        float worldH() { return bitmap.getHeight() / scale; }
    }

    /** No floor layer: the whole area (for buildMap). */
    static final float WHOLE = 1e9f;

    private static final java.util.concurrent.atomic.AtomicInteger buildKeys = new java.util.concurrent.atomic.AtomicInteger(1);

    /**
     * Draws the current area's map, at most maxSize pixels across; slow (call off the UI thread).
     * capY: leave out everything entirely above it (the storey Banjo is on), or WHOLE.
     */
    static MapImage buildMap(int maxSize, float capY) {
        float[] info = new float[5];
        int key = buildKeys.getAndIncrement();
        int[] pixels;
        byte[] waterBytes;
        try {
            pixels = nativeBuildMap(maxSize, capY, key, info);
            waterBytes = pixels == null ? null : nativeWaterMask(key);
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
        int w = (int) info[0], h = (int) info[1];
        if (pixels == null || w <= 0 || h <= 0 || pixels.length != w * h) {
            return null;
        }
        android.graphics.Bitmap bitmap = android.graphics.Bitmap.createBitmap(pixels, w, h, android.graphics.Bitmap.Config.ARGB_8888);
        MapImage map = new MapImage(bitmap, info[2], info[3], info[4], key, waterMask(waterBytes, w, h));
        float[] bdInfo = new float[5];
        int[] bd = nativeBackdrop(key, bdInfo);
        int bw = (int) bdInfo[0], bh = (int) bdInfo[1];
        if (bd != null && bw > 0 && bh > 0 && bd.length == bw * bh) {
            map.backdrop = new MapImage(android.graphics.Bitmap.createBitmap(bd, bw, bh, android.graphics.Bitmap.Config.ARGB_8888),
                bdInfo[2], bdInfo[3], bdInfo[4]);
        }
        return map;
    }

    /** Map Style: true = Atlas (map_atlas.cpp), false = Classic. */
    /** Live builds' look: 1 = atlas painting (also for Illustrated, which only the ROM draws), 0 = classic. */
    static void setMapStyle(boolean atlas) {
        try {
            nativeSetMapStyle(atlas ? 1 : 0);
        } catch (UnsatisfiedLinkError e) {
            // older library
        }
    }

    /** The ROM's level map models (asset numbers), or null before the ROM is loaded. */
    static int[] atlasModels() {
        try {
            return nativeAtlasModels();
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
    }

    static int atlasFingerprint(int asset) {
        try {
            return nativeAtlasFingerprint(asset);
        } catch (UnsatisfiedLinkError e) {
            return 0;
        }
    }

    /** Fingerprint of the area loaded now (its collision list), 0 if none. */
    static int currentFingerprint() {
        try {
            return nativeCurrentFingerprint();
        } catch (UnsatisfiedLinkError e) {
            return 0;
        }
    }

    /** Whether the game has started (the launcher is done). */
    static boolean gameRunning() {
        try {
            return nativeGameRunning();
        } catch (UnsatisfiedLinkError e) {
            return true;
        }
    }

    /** The calling thread runs on the faster cores at normal priority (see nativeFastThread). */
    static void fastThread() {
        try {
            nativeFastThread();
        } catch (UnsatisfiedLinkError e) {
            // older library
        }
    }

    /**
     * One level model's map drawn from the ROM, in both styles: {classic, atlas} (sharing one
     * backdrop), or null. storeysOut (3 floats) gets the heights between its storeys (NaN where none).
     */
    /** {classic, atlas, illustrated (or null)}; the illustrated one has its own placement. */
    static MapImage[] atlasBuildBoth(int asset, float capY, float[] storeysOut) {
        float[] info = new float[18];
        Object[] parts;
        try {
            parts = nativeAtlasBuildBoth(asset, capY, info);
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
        int w = (int) info[0], h = (int) info[1];
        if (parts == null || parts.length < 3 || w <= 0 || h <= 0) {
            return null;
        }
        int[] classic = (int[]) parts[0], atlas = (int[]) parts[1], bd = (int[]) parts[2];
        if (classic == null || atlas == null || classic.length != w * h || atlas.length != w * h) {
            return null;
        }
        if (storeysOut != null) {
            System.arraycopy(info, 5, storeysOut, 0, Math.min(3, storeysOut.length));
        }
        MapImage backdrop = null;
        int bw = (int) info[8], bh = (int) info[9];
        if (bd != null && bw > 0 && bh > 0 && bd.length == bw * bh) {
            backdrop = new MapImage(android.graphics.Bitmap.createBitmap(bd, bw, bh, android.graphics.Bitmap.Config.ARGB_8888),
                info[10], info[11], info[12]);
        }
        MapImage[] out = new MapImage[3];
        out[0] = new MapImage(android.graphics.Bitmap.createBitmap(classic, w, h, android.graphics.Bitmap.Config.ARGB_8888), info[2], info[3], info[4]);
        out[1] = new MapImage(android.graphics.Bitmap.createBitmap(atlas, w, h, android.graphics.Bitmap.Config.ARGB_8888), info[2], info[3], info[4]);
        out[0].backdrop = backdrop;
        out[1].backdrop = backdrop;
        int iw = (int) info[13], ih = (int) info[14];
        int[] il = parts.length > 3 ? (int[]) parts[3] : null;
        if (il != null && iw > 0 && ih > 0 && il.length == iw * ih) {
            // Its own canopy is its background: no backdrop.
            out[2] = new MapImage(android.graphics.Bitmap.createBitmap(il, iw, ih, android.graphics.Bitmap.Config.ARGB_8888), info[15], info[16], info[17]);
        }
        return out;
    }

    /** An alpha-only bitmap from one byte per pixel, or null. */
    private static android.graphics.Bitmap waterMask(byte[] bytes, int w, int h) {
        if (bytes == null || bytes.length != w * h) {
            return null;
        }
        boolean any = false;
        for (byte b : bytes) {
            if (b != 0) { any = true; break; }
        }
        if (!any) {
            return null;
        }
        try {
            android.graphics.Bitmap m = android.graphics.Bitmap.createBitmap(w, h, android.graphics.Bitmap.Config.ALPHA_8);
            if (m.getRowBytes() == w) {
                m.copyPixelsFromBuffer(java.nio.ByteBuffer.wrap(bytes));
            } else {
                java.nio.ByteBuffer buf = java.nio.ByteBuffer.allocate(m.getRowBytes() * h);
                for (int y = 0; y < h; y++) {
                    buf.position(y * m.getRowBytes());
                    buf.put(bytes, y * w, w);
                }
                buf.rewind();
                m.copyPixelsFromBuffer(buf);
            }
            return m;
        } catch (RuntimeException e) {
            return null;
        }
    }

    /**
     * A sharper close-up of part of a map built this session (key), covering world (x0, z0) to
     * (x1, z1) at up to maxSize pixels across; null if that build isn't the latest. Slow.
     */
    static MapImage buildDetail(int key, float x0, float z0, float x1, float z1, int maxSize) {
        if (key < 0) {
            return null;
        }
        float[] info = new float[5];
        int[] pixels;
        try {
            pixels = nativeBuildDetail(key, x0, z0, x1, z1, maxSize, info);
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
        int w = (int) info[0], h = (int) info[1];
        if (pixels == null || w <= 0 || h <= 0 || pixels.length != w * h) {
            return null;
        }
        android.graphics.Bitmap bitmap = android.graphics.Bitmap.createBitmap(pixels, w, h, android.graphics.Bitmap.Config.ARGB_8888);
        return new MapImage(bitmap, info[2], info[3], info[4], key, null);
    }

    /** Z on the N64 controller. */
    static final int BUTTON_Z = 0x2000;

    /** Player 1's N64 buttons as the game last read them (every controller and touch combined). */
    static int n64Buttons() {
        try {
            return nativeN64Buttons();
        } catch (UnsatisfiedLinkError e) {
            return 0;
        }
    }

    /** Whether walkable floor lies directly above (x, z), more than 200 units over y. */
    /** Height of the lowest solid thing right over (x, y, z) (roof, arch, hat), or NaN. */
    static float overhead(float x, float y, float z) {
        try {
            return nativeOverhead(x, y, z);
        } catch (UnsatisfiedLinkError e) {
            return Float.NaN;
        }
    }

    static boolean floorAbove(float x, float y, float z) {
        try {
            return nativeFloorAbove(x, y, z);
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    /** The area's name as the game writes it on entering ("ISLE O' HAGS ( JINJO VILLAGE )"), or null. */
    static String areaName() {
        try {
            return nativeAreaName();
        } catch (UnsatisfiedLinkError e) {
            return null;
        }
    }

    /** Changes when the area's collision data does (0 when there's none). */
    static int mapGeometryId() {
        try {
            return nativeMapGeometryId();
        } catch (UnsatisfiedLinkError e) {
            return 0;
        }
    }

    /**
     * Whether Banjo stands on ground the map built with this key left out (ground well above
     * the area's main level). The point is remembered for the area: build the map again and
     * that ground joins the play area.
     */
    static boolean mapWantsSeed(int key, float x, float y, float z) {
        try {
            return nativeMapWantsSeed(key, x, y, z);
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    // Kinds of things on the map (areaObjects), as the native side numbers them.
    static final int OBJ_JIGGY = 1, OBJ_NOTES = 2, OBJ_CLEF = 3, OBJ_JINJO = 4, OBJ_GLOWBO = 5,
        OBJ_HONEYCOMB = 6, OBJ_EGGS = 7, OBJ_FEATHERS = 8, OBJ_MUMBO_PAD = 9, OBJ_JAMJARS = 10, OBJ_FLIGHT_PAD = 11, OBJ_JUMP_PAD = 12, OBJ_GOLD_FEATHERS = 13, OBJ_EMPTY_HONEYCOMB = 14, OBJ_WARP_PAD = 15, OBJ_SILO = 16, OBJ_DOOR = 17, OBJ_CHEATO = 18, OBJ_SWITCH_FEATHERS = 19, OBJ_ENEMY = 20;

    private static native int[] nativeSprite(int index, int frame);
    private static native int[] nativeModelIcon(int asset, int size);
    private static native int[] nativeModelSide(int asset, int height);
    private static native int[] nativeModelView(int asset, float yaw, float pitch, int height);
    private static native int[] nativeFeatherCache(int variant, int height);

    private static final java.util.HashMap<Integer, android.graphics.Bitmap> sprites = new java.util.HashMap<>();

    /**
     * One of the game's own sprites (the HUD's icons), decoded from the player's ROM on the
     * device; null if it can't be read. Cached: the ROM doesn't change while the app runs.
     */
    static android.graphics.Bitmap sprite(int index) {
        synchronized (sprites) {
            if (sprites.containsKey(index)) return sprites.get(index);
            android.graphics.Bitmap b = null;
            try {
                int[] d = nativeSprite(index, 0);
                if (d != null && d.length > 2 && d[0] > 0 && d[1] > 0 && d.length == 2 + d[0] * d[1]) {
                    b = android.graphics.Bitmap.createBitmap(d, 2, d[0], d[0], d[1], android.graphics.Bitmap.Config.ARGB_8888);
                }
            } catch (UnsatisfiedLinkError | IllegalArgumentException e) {
                b = null;
            }
            sprites.put(index, b);
            return b;
        }
    }

    private static final java.util.HashMap<Integer, android.graphics.Bitmap> modelIcons = new java.util.HashMap<>();
    private static final java.util.concurrent.ExecutorService iconWorker = java.util.concurrent.Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "BT icons");
        t.setDaemon(true);
        return t;
    });

    /**
     * A small model from the player's ROM (a pad) drawn from above, as an icon (map_atlas.cpp).
     * Null until it's drawn: the first call starts it in the background (then onReady runs on
     * that thread). Cached; null for good if it can't be drawn.
     */
    static android.graphics.Bitmap modelIcon(int asset, Runnable onReady) {
        return modelIcon(asset, 128, onReady);
    }

    static android.graphics.Bitmap modelIcon(int asset, int size, Runnable onReady) {
        final int key = asset * 4096 + size;
        synchronized (modelIcons) {
            if (modelIcons.containsKey(key)) return modelIcons.get(key);
            modelIcons.put(key, null);
        }
        iconWorker.execute(() -> {
            android.graphics.Bitmap b = null;
            try {
                int[] d = nativeModelIcon(asset, size);
                if (d != null && d.length > 2 && d[0] > 0 && d[1] > 0 && d.length == 2 + d[0] * d[1]) {
                    b = android.graphics.Bitmap.createBitmap(d, 2, d[0], d[0], d[1], android.graphics.Bitmap.Config.ARGB_8888);
                }
            } catch (UnsatisfiedLinkError | RuntimeException e) {
                b = null;
            }
            if (b != null) {
                synchronized (modelIcons) {
                    modelIcons.put(key, b);
                }
                if (onReady != null) onReady.run();
            }
        });
        return null;
    }

    private static final java.util.HashMap<Integer, android.graphics.Bitmap> sideIcons = new java.util.HashMap<>();

    /**
     * A small model from the player's ROM seen from the side as a gold, pixelled icon (the treble
     * clef, model 1773), height pixels tall. Made on the icon worker: null until ready, then
     * onReady runs. Null for good if it can't be made.
     */
    static android.graphics.Bitmap modelSide(int asset, int height, Runnable onReady) {
        final int key = asset * 4096 + height;
        synchronized (sideIcons) {
            if (sideIcons.containsKey(key)) return sideIcons.get(key);
            sideIcons.put(key, null);
        }
        iconWorker.execute(() -> {
            android.graphics.Bitmap b = null;
            try {
                int[] d = nativeModelSide(asset, height);
                if (d != null && d.length > 2 && d[0] > 0 && d[1] > 0 && d.length == 2 + d[0] * d[1]) {
                    b = android.graphics.Bitmap.createBitmap(d, 2, d[0], d[0], d[1], android.graphics.Bitmap.Config.ARGB_8888);
                }
            } catch (UnsatisfiedLinkError | RuntimeException e) {
                b = null;
            }
            if (b != null) {
                synchronized (sideIcons) {
                    sideIcons.put(key, b);
                }
                if (onReady != null) onReady.run();
            }
        });
        return null;
    }

    private static final java.util.HashMap<Integer, android.graphics.Bitmap> cacheIcons = new java.util.HashMap<>();
    private static final java.util.HashMap<Integer, Long> cacheIconTried = new java.util.HashMap<>();

    /**
     * A feather cache as the game draws it (its nest model with the feather model in it, from the
     * player's ROM, map_atlas.cpp): variant 0 red, 1 gold, 2 the cache that switches (red and gold).
     * Made on the icon worker: null until ready, then onReady runs. Tried again after 5 s if it
     * couldn't be made (no ROM yet).
     */
    static android.graphics.Bitmap featherCache(int variant, int height, Runnable onReady) {
        final int key = variant * 4096 + height;
        synchronized (cacheIcons) {
            android.graphics.Bitmap have = cacheIcons.get(key);
            if (have != null) return have;
            Long tried = cacheIconTried.get(key);
            long now = android.os.SystemClock.uptimeMillis();
            if (tried != null && (tried < 0 || now - tried < 5000)) return null;   // building, or failed just now
            cacheIconTried.put(key, -1L);
        }
        iconWorker.execute(() -> {
            android.graphics.Bitmap b = null;
            try {
                int[] d = nativeFeatherCache(variant, height);
                if (d != null && d.length > 2 && d[0] > 0 && d[1] > 0 && d.length == 2 + d[0] * d[1]) {
                    b = android.graphics.Bitmap.createBitmap(d, 2, d[0], d[0], d[1], android.graphics.Bitmap.Config.ARGB_8888);
                }
            } catch (UnsatisfiedLinkError | RuntimeException e) {
                b = null;
            }
            synchronized (cacheIcons) {
                if (b != null) cacheIcons.put(key, b);
                cacheIconTried.put(key, android.os.SystemClock.uptimeMillis());
            }
            if (b != null && onReady != null) onReady.run();
        });
        return null;
    }

    /**
     * A small model from the player's ROM from any angle (0.9.78): turned yaw degrees, tipped
     * pitch degrees towards the viewer (90 = from above), in the clef's gold, height pixels tall.
     * The Jiggy (model 1551) face-on for the pause book's puzzle. Made on the icon worker: null
     * until ready, then onReady runs.
     */
    static android.graphics.Bitmap modelView(int asset, float yaw, float pitch, int height, Runnable onReady) {
        final int key = 0x40000000 | (asset << 12) ^ (Math.round(yaw) * 31 + Math.round(pitch) * 7) << 4 ^ height;
        synchronized (sideIcons) {
            if (sideIcons.containsKey(key)) return sideIcons.get(key);
            sideIcons.put(key, null);
        }
        iconWorker.execute(() -> {
            android.graphics.Bitmap b = null;
            try {
                int[] d = nativeModelView(asset, yaw, pitch, height);
                if (d != null && d.length > 2 && d[0] > 0 && d[1] > 0 && d.length == 2 + d[0] * d[1]) {
                    b = android.graphics.Bitmap.createBitmap(d, 2, d[0], d[0], d[1], android.graphics.Bitmap.Config.ARGB_8888);
                }
            } catch (UnsatisfiedLinkError | RuntimeException e) {
                b = null;
            }
            if (b != null) {
                synchronized (sideIcons) {
                    sideIcons.put(key, b);
                }
                if (onReady != null) onReady.run();
            }
        });
        return null;
    }

    private static final float[] objectBuffer = new float[4 * 512];

    /**
     * The current area's collectibles and landmarks from the game's list of what's placed in
     * it: x, y, z, kind (OBJ_*) per thing. Things already collected are still listed.
     */
    static float[] areaObjects() {
        try {
            synchronized (objectBuffer) {
                int n = nativeAreaObjects(objectBuffer);
                return java.util.Arrays.copyOf(objectBuffer, Math.max(0, n) * 4);
            }
        } catch (UnsatisfiedLinkError e) {
            return new float[0];
        }
    }

    /** Moves the calling thread to the slowest cores at the lowest priority (map builders). */
    static void backgroundThread() {
        try {
            nativeBackgroundThread();
        } catch (UnsatisfiedLinkError e) {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_LOWEST);
        }
    }

    /** Whether the game is on its title screen or file select (no map to show). */
    static boolean onMenu() {
        try {
            return nativeOnMenu();
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    /** Whether the map built with this key shows, at Banjo's spot, a level well above him. */
    static boolean mapShowsLevelAbove(int key, float x, float y, float z) {
        try {
            return nativeMapShowsLevelAbove(key, x, y, z);
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    /** Whether a cutscene is playing (the player has no control; see game_state.cpp). */
    static boolean cutscene() {
        try {
            return nativeCutscene();
        } catch (UnsatisfiedLinkError e) {
            return false;
        }
    }

    private static native int nativeProgressBits(int first, int count);

    /**
     * Each area id's world (an index into WORLDS) and place name (null: the world's main area),
     * from the map table of the Banjo-Tooie Archipelago client (jjjj12212/AP_Banjo-Tooie,
     * worlds/banjo_tooie/assets/connector_banjo_tooie_bizhawk.lua, MIT licence; 0.9.81, user 3 Dec:
     * Glitter Gulch Mine's places had no subtitle). Spiral Mountain's areas count as Isle o' Hags.
     */
    private static final Object[][] AREAS = {
        { 0x0AD, 0, "Grunty's Lair" },
        { 0x0AE, 0, "Behind the waterfall" },
        { 0x0AF, 0, "Spiral Mountain" },
        { 0x0B6, 1, "Humba's Wigwam" },
        { 0x0B7, 1, "Mumbo's Skull" },
        { 0x0B8, 1, null },
        { 0x0B9, 1, "Prison Compound" },
        { 0x0BB, 1, "Mayan Kickball Stadium (Lobby)" },
        { 0x0C4, 1, "Jade Snake Grove" },
        { 0x0C5, 1, "Treasure Chamber" },
        { 0x0C7, 2, null },
        { 0x0CA, 2, "Fuel Depot" },
        { 0x0CB, 2, "Crushing Shed" },
        { 0x0CC, 2, "Flooded Caves" },
        { 0x0CD, 2, "Water Storage" },
        { 0x0CE, 2, "Waterfall Cavern" },
        { 0x0CF, 2, "Power Hut Basement" },
        { 0x0D1, 2, "Inside Chuffy's Boiler" },
        { 0x0D2, 2, "Gloomy Caverns" },
        { 0x0D3, 2, "Generator Cavern" },
        { 0x0D4, 2, "Power Hut" },
        { 0x0D5, 3, "Wumba's Wigwam" },
        { 0x0D6, 3, null },
        { 0x0D7, 2, "Train Station" },
        { 0x0D8, 2, "Prospector's Hut" },
        { 0x0D9, 2, "Mumbo's Skull" },
        { 0x0DA, 2, "Toxic Gas Cave" },
        { 0x0DB, 2, "Canary Mary's Cave" },
        { 0x0DD, 3, "Dodgem Dome Lobby" },
        { 0x0E1, 3, "Crazy Castle Stockade" },
        { 0x0E3, 3, "Pump Room" },
        { 0x0E6, 3, "Star Spinner" },
        { 0x0E7, 3, "The Inferno" },
        { 0x0E9, 2, "Humba's Wigwam" },
        { 0x0EA, 3, "Cave of Horrors" },
        { 0x0EB, 3, "Haunted Cavern" },
        { 0x0EC, 3, "Train Station" },
        { 0x0ED, 4, "Jolly's" },
        { 0x0EE, 4, "Pawno's Emporium" },
        { 0x0EF, 4, "Mumbo's Skull" },
        { 0x0F4, 4, "Ancient Swimming Baths" },
        { 0x0F6, 4, "Electric Eel's lair" },
        { 0x0F7, 4, "Seaweed Sanctum" },
        { 0x0F8, 4, "Inside the Big Fish" },
        { 0x0F9, 3, "Big Top Tent" },
        { 0x0FA, 4, "Temple of the Fishes" },
        { 0x0FC, 4, "Lord Woo Fak Fak's Lair" },
        { 0x0FF, 4, "Blubber's Wave Race Hire" },
        { 0x100, 6, null },
        { 0x101, 6, "Floor 1" },
        { 0x102, 6, "Train Station" },
        { 0x103, 6, "Workers' Quarters" },
        { 0x104, 6, "Trash Compactor" },
        { 0x105, 6, "Elevator Shaft" },
        { 0x106, 6, "Floor 2" },
        { 0x107, 6, "Floor 2 Electromagnetic Chamber" },
        { 0x108, 6, "Floor 3" },
        { 0x109, 6, "Floor 3 (Boiler Plant)" },
        { 0x10A, 6, "Floor 3 (Packing Room)" },
        { 0x10B, 6, "Floor 4" },
        { 0x10D, 6, "Floor 4 (Quality Control)" },
        { 0x10E, 6, "Floor 5" },
        { 0x10F, 6, "Basement" },
        { 0x110, 6, "Basement (Repair Depot)" },
        { 0x111, 6, "Basement (Waste Disposal)" },
        { 0x112, 5, null },
        { 0x113, 5, "Terry's Nest" },
        { 0x114, 5, "Train Station" },
        { 0x115, 5, "Oogle Boogles' Cave" },
        { 0x116, 5, "Inside the Mountain" },
        { 0x117, 5, "River Passage" },
        { 0x118, 5, "Styracosaurus Family Cave" },
        { 0x119, 5, "Unga Bunga Cave" },
        { 0x11A, 5, "Stomping Plains" },
        { 0x11B, 5, "Bonfire Cavern" },
        { 0x120, 4, "Humba's Wigwam" },
        { 0x121, 2, "Chuffy's Wagon" },
        { 0x123, 5, "Inside Chompa's Belly" },
        { 0x127, 7, "Lava Side" },
        { 0x128, 7, "Icy Side" },
        { 0x129, 7, "Lava Train Station" },
        { 0x12A, 7, "Icy Side Station" },
        { 0x12B, 7, "Chilli Billi" },
        { 0x12C, 7, "Chilly Willy" },
        { 0x12D, 7, "Kickball Stadium lobby" },
        { 0x131, 7, "Boggy's Igloo" },
        { 0x132, 7, "Icicle Grotto" },
        { 0x133, 7, "Inside the Volcano" },
        { 0x134, 7, "Mumbo's Skull" },
        { 0x135, 7, "Humba's Wigwam" },
        { 0x136, 8, null },
        { 0x137, 8, "Inside the Trash Can" },
        { 0x138, 8, "Inside the Cheese Wedge" },
        { 0x139, 8, "Zubbas' Nest" },
        { 0x13A, 8, "Central Cavern" },
        { 0x13D, 8, "Inside the Pot o' Gold" },
        { 0x13E, 8, "Mumbo's Skull" },
        { 0x13F, 8, "Mingy Jongo's Skull" },
        { 0x140, 8, "Wumba's Wigwam" },
        { 0x141, 0, "Digger Tunnel" },
        { 0x142, 0, "Jinjo Village" },
        { 0x143, 0, "Bottles' House" },
        { 0x14F, 0, "Wooded Hollow" },
        { 0x150, 0, "Heggy's Egg Shed" },
        { 0x151, 0, "Jiggywiggy's Temple" },
        { 0x152, 0, "Plateau" },
        { 0x153, 0, "Honey B's Hive" },
        { 0x154, 0, "Pine Grove" },
        { 0x155, 0, "Cliff Top" },
        { 0x157, 0, "Humba's Wigwam" },
        { 0x15A, 0, "Wasteland" },
        { 0x15B, 0, "Pine Grove Digger Tunnel" },
        { 0x15C, 0, "Quagmire" },
        { 0x15D, 9, null },
        { 0x162, 6, "Clinker's Cavern" },
        { 0x163, 2, "Ordnance Storage Entrance" },
        { 0x171, 5, "Mumbo's Skull" },
        { 0x176, 3, "Mumbo's Skull" },
        { 0x177, 1, "Targitzan's Slightly Sacred Chamber" },
        { 0x178, 1, "Inside Targitzan's Temple" },
        { 0x179, 1, "Temple Lobby" },
        { 0x17A, 1, "Targitzan's Really Sacred Chamber" },
        { 0x181, 4, "Sea Bottom Cavern" },
        { 0x187, 6, "Sewer Entrance" },
        { 0x1A6, 4, "Smuggler's cavern" },
        { 0x1A7, 4, null },
        { 0x1A8, 4, "Atlantis" },
        { 0x1A9, 4, "Sea Bottom" },
        { 0x173, 0, "Banjo's House" },
    };
    private static final java.util.HashMap<Integer, Object[]> AREA_BY_ID = new java.util.HashMap<>();
    static {
        for (Object[] a : AREAS) AREA_BY_ID.put((Integer) a[0], a);
    }

    /** The world an area belongs to, or UNKNOWN when it isn't in the table. */
    static int areaWorldOf(int area) {
        Object[] a = AREA_BY_ID.get(area);
        return a == null ? UNKNOWN : (Integer) a[1];
    }

    /** The place's name (null for a world's main area or an area not in the table). */
    static String areaPlaceOf(int area) {
        Object[] a = AREA_BY_ID.get(area);
        return a == null ? null : (String) a[2];
    }

    /** Whether the area is in the table. */
    static boolean areaKnown(int area) {
        return AREA_BY_ID.containsKey(area);
    }

    /** The title screen (0x18B) or file select (0x158): not a place in any world. */
    static boolean titleArea(int area) {
        return area == 0x18B || area == 0x158;
    }

    /**
     * The progress bits each collectible uses, per world (0.9.73-74). Each kind's bits run in the
     * order of WORLDS from Mayahem Temple (index 1) to Cloud Cuckooland (8), then Isle o' Hags
     * (with Spiral Mountain) last. Mayahem Temple's are confirmed by live marks (13 Nov, 30 Nov):
     * Jiggy 9 -> 560, Jinjo 5 -> 464, Glowbo 1 -> 535, honeycomb 1 -> 506, Cheato page 1 -> 691,
     * notes 1063-1079. The rest follow the game's totals (90 Jiggies, 45 Jinjos, 17 Glowbos,
     * 25 Cheato pages, 25 honeycombs), and the user's save fits (set bits only in MT's and the
     * next world's blocks, plus one at the end of each range: Isle o' Hags / Spiral Mountain).
     * {first bit of the MT block, per world, Isle o' Hags' first bit, Isle o' Hags' count}.
     */
    private static int[] layout(int item) {
        switch (item) {
            case JIGGIES: return new int[] { 552, 10, 632, 10 };
            case JINJOS: return new int[] { 460, 5, 500, 5 };
            case GLOWBOS: return new int[] { 535, 2, 551, 1 };
            case CHEATO_PAGES: return new int[] { 691, 3, 715, 1 };
            case HONEYCOMBS: return new int[] { 506, 3, 530, 1 };
            default: return null;
        }
    }

    private static int bits(int first, int n) {
        int m = nativeProgressBits(first, n);
        return m < 0 ? UNKNOWN : Integer.bitCount(m);
    }

    /**
     * A collectible's count in a world (an index into WORLDS; -1 for all worlds), or UNKNOWN.
     * Notes: 17 bits per world from 1063 (16 nests x 5, then the treble clef x 20); Isle o' Hags'
     * notes aren't known (UNKNOWN). Cauldron Keep has none of these (UNKNOWN).
     */
    static int count(int item, int world) {
        try {
            if (world < 0) {
                int sum = 0;
                boolean any = false;
                for (int w = 0; w < WORLDS.length; w++) {
                    int v = count(item, w);
                    if (v >= 0) { sum += v; any = true; }
                }
                return any ? sum : UNKNOWN;
            }
            if (item == NOTES) {
                if (world < 1 || world > 8) return UNKNOWN;
                int m = nativeProgressBits(1063 + 17 * (world - 1), 17);
                if (m < 0) return UNKNOWN;
                return 5 * Integer.bitCount(m & 0xFFFF) + ((m & 0x10000) != 0 ? 20 : 0);
            }
            int[] l = layout(item);
            if (l == null) return UNKNOWN;
            if (world >= 1 && world <= 8) return bits(l[0] + l[1] * (world - 1), l[1]);
            if (world == 0) return bits(l[2], l[3]);
        } catch (UnsatisfiedLinkError e) {
            return UNKNOWN;
        }
        return UNKNOWN;
    }

    /** How many there are of a collectible in a world (-1: all worlds), or UNKNOWN. */
    static int total(int item, int world) {
        if (world < 0) {
            int sum = 0;
            for (int w = 0; w < WORLDS.length; w++) {
                int v = total(item, w);
                if (v > 0) sum += v;
            }
            return sum > 0 ? sum : UNKNOWN;
        }
        if (item == NOTES) return world >= 1 && world <= 8 ? 100 : UNKNOWN;
        int[] l = layout(item);
        if (l == null) return UNKNOWN;
        if (world >= 1 && world <= 8) return l[1];
        if (world == 0) return l[3];
        return UNKNOWN;
    }

    // Collectibles, as used by count().
    static final int JIGGIES = 0, NOTES = 1, GLOWBOS = 2, JINJOS = 3, CHEATO_PAGES = 4, HONEYCOMBS = 5;
    static final int EGGS = 6, FEATHERS = 7;
}
