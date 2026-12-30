package org.gattic.pspc;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.ByteArrayOutputStream;

/** App-private paths, bundled runtime data and preference defaults. */
final class PspcEnv {
    static final String PREFS = "pspc_settings";
    static final String KEY_VOLUME = "volume";
    static final String KEY_TOUCH = "touch_controls";
    static final String KEY_NETWORK = "network";
    static final String KEY_ADHOC = "adhoc_server";
    static final String KEY_FIRMWARE = "firmware";
    static final String KEY_NP_SERVER = "np_server";
    static final String KEY_NP_ID = "np_online_id";
    static final String KEY_FOLDER_URI = "folder_uri";
    static final String KEY_CRASH_REPORTS = "crash_reports";
    static final String KEY_CRASH_ASKED = "crash_reports_asked";
    static final String KEY_CRASH_SERVER = "crash_server";

    private PspcEnv() {}

    static File root(Context c) {
        return new File(c.getFilesDir(), "pspc");
    }

    static File dataDir(Context c) {
        return new File(root(c), "data");
    }

    static File cacheDir(Context c) {
        return new File(root(c), "cache");
    }

    static File crashDir(Context c) {
        return new File(root(c), "state/crashes");
    }

    static File contentDir(Context c) {
        return new File(cacheDir(c), "content");
    }

    static File gamesDir(Context c) {
        File base = c.getExternalFilesDir(null);
        if (base == null) base = c.getFilesDir();
        return new File(base, "Games");
    }

    static void ensureRoots(Context c) {
        File root = root(c);
        new File(root, "config").mkdirs();
        new File(root, "data").mkdirs();
        new File(root, "cache").mkdirs();
        new File(root, "state").mkdirs();
        new File(root, "data/ms0").mkdirs();
        new File(root, "data/flash0").mkdirs();
        new File(root, "data/flash1").mkdirs();
        new File(root, "cache/aot").mkdirs();
        new File(root, "cache/decrypted").mkdirs();
        new File(root, "cache/content").mkdirs();
        gamesDir(c).mkdirs();
    }

    /** Copies the bundled NID database and other runtime tables into the private data root. */
    static void ensureAssets(Context c) {
        ensureRoots(c);
        File data = dataDir(c);
        data.mkdirs();
        try {
            String[] names = c.getAssets().list("data");
            if (names == null) return;
            byte[] buffer = new byte[65536];
            for (String name : names) {
                File out = new File(data, name);
                byte[] bytes;
                try (InputStream in = c.getAssets().open("data/" + name)) {
                    ByteArrayOutputStream holder = new ByteArrayOutputStream();
                    int n;
                    while ((n = in.read(buffer)) > 0) holder.write(buffer, 0, n);
                    bytes = holder.toByteArray();
                }
                if (out.isFile() && out.length() == bytes.length) continue;
                File temp = new File(data, name + ".tmp");
                try (FileOutputStream fos = new FileOutputStream(temp)) {
                    fos.write(bytes);
                }
                if (!temp.renameTo(out)) {
                    try (FileOutputStream fos = new FileOutputStream(out)) {
                        fos.write(bytes);
                    }
                    temp.delete();
                }
            }
        } catch (IOException ignored) {
            // The runtime still reports missing tables on boot if assets cannot be read.
        }
    }

    static int parseFirmware(String text, int fallback) {
        if (text == null) return fallback;
        String s = text.trim();
        int dot = s.indexOf('.');
        if (dot <= 0 || dot + 1 >= s.length()) return fallback;
        try {
            int major = Integer.parseInt(s.substring(0, dot).trim());
            int minor = Integer.parseInt(s.substring(dot + 1).trim());
            if (major < 0 || major > 255 || minor < 0 || minor > 99) return fallback;
            return (major << 24) | ((minor / 10) << 16) | ((minor % 10) << 8) | 0x10;
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static int volume(Context c) {
        return Math.max(0, Math.min(100, prefs(c).getInt(KEY_VOLUME, 100)));
    }

    static boolean touchControls(Context c) {
        return prefs(c).getBoolean(KEY_TOUCH, true);
    }

    static boolean network(Context c) {
        return prefs(c).getBoolean(KEY_NETWORK, true);
    }

    static String adhocServer(Context c) {
        String v = prefs(c).getString(KEY_ADHOC, "localhost");
        return v == null || v.trim().isEmpty() ? "localhost" : v.trim();
    }

    static int firmwareVersion(Context c) {
        return parseFirmware(prefs(c).getString(KEY_FIRMWARE, "6.60"), 0x06060010);
    }

    static String npServer(Context c) {
        String v = prefs(c).getString(KEY_NP_SERVER, "");
        return v == null ? "" : v.trim();
    }

    static String npOnlineId(Context c) {
        String v = prefs(c).getString(KEY_NP_ID, "");
        return v == null ? "" : v.trim();
    }

    static String folderUri(Context c) {
        String v = prefs(c).getString(KEY_FOLDER_URI, "");
        return v == null ? "" : v;
    }

    static boolean crashReports(Context c) {
        return prefs(c).getBoolean(KEY_CRASH_REPORTS, false);
    }

    static boolean crashAsked(Context c) {
        return prefs(c).getBoolean(KEY_CRASH_ASKED, false);
    }

    static String crashEndpoint(Context c) {
        String v = prefs(c).getString(KEY_CRASH_SERVER, "");
        if (v != null) {
            v = v.trim();
            if (v.startsWith("https://") && v.length() > 8) return v;
        }
        String built = BuildConfig.PSPC_CRASH_URL;
        built = built == null ? "" : built.trim();
        return built.startsWith("https://") && built.length() > 8 ? built : "";
    }
}
