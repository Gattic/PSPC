package org.gattic.pspc;

import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.TimeZone;
import java.util.concurrent.atomic.AtomicInteger;

/** Builds and queues user-submitted bug reports: same sections as crash reports, with
 * the sanitized description in place of the crash details and call stack. */
final class BugReporter {
    static final int MAX_DESCRIPTION = 8192;
    private static final AtomicInteger sSequence = new AtomicInteger();

    private BugReporter() {}

    /** Sanitizes user text: redacts the saved network token, replaces control/format
     * characters, normalizes line endings and caps the length. */
    static String sanitize(Context context, String input) {
        if (input == null) return "";
        String text = input.replace("\r\n", "\n").replace('\r', '\n');
        String token = PspcEnv.npToken(context);
        if (token != null && token.length() >= 4) text = text.replace(token, "[redacted]");
        StringBuilder out = new StringBuilder(Math.min(text.length(), MAX_DESCRIPTION));
        int i = 0;
        while (i < text.length()) {
            int cp = text.codePointAt(i);
            i += Character.charCount(cp);
            char replacement = 0;
            if (cp == '\n' || cp == '\t') {
                replacement = (char) cp;
            } else if (cp < 0x20 || cp == 0x7f || (cp >= 0x80 && cp <= 0x9f)
                    || cp == 0x200b || cp == 0x200c || cp == 0x200d || cp == 0x200e || cp == 0x200f
                    || (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069)) {
                replacement = ' ';
            } else if (cp >= 0xd800 && cp <= 0xdfff) {
                replacement = '?';
            }
            int width = replacement != 0 ? 1 : Character.charCount(cp);
            if (out.length() + width > MAX_DESCRIPTION) break;
            if (replacement != 0) out.append(replacement);
            else out.appendCodePoint(cp);
        }
        return out.toString().trim();
    }

    /** Writes a queued bug report for `description`. Returns its report ID, or null when
     * the sanitized description is empty or writing fails. */
    static String write(Context context, String description) {
        final String text = sanitize(context, description);
        if (text.isEmpty()) return null;
        final Context app = context.getApplicationContext();
        final File reports = new File(PspcEnv.crashDir(app), "reports");
        if (!reports.isDirectory() && !reports.mkdirs()) return null;
        final Date now = new Date();
        final SimpleDateFormat idFormat = new SimpleDateFormat("yyyyMMdd'T'HHmmss'Z'", Locale.US);
        idFormat.setTimeZone(TimeZone.getTimeZone("UTC"));
        final SimpleDateFormat isoFormat = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss'Z'", Locale.US);
        isoFormat.setTimeZone(TimeZone.getTimeZone("UTC"));
        final String id = idFormat.format(now) + "-" + android.os.Process.myPid() + "-" + sSequence.getAndIncrement();
        String version = "0.0";
        long versionCode = 0;
        try {
            version = app.getPackageManager().getPackageInfo(app.getPackageName(), 0).versionName;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                versionCode = app.getPackageManager().getPackageInfo(app.getPackageName(), 0).getLongVersionCode();
            }
        } catch (PackageManager.NameNotFoundException ignored) {
        }
        try {
            JSONObject root = commonSections(id, "bug", "android", now, isoFormat,
                    version, versionCode, PspcEnv.crashEndpointNormalized(app));
            root.put("bug", new JSONObject().put("description", text));
            File temp = new File(reports, id + ".tmp");
            CrashUploader.deleteRecursively(temp);
            if (!temp.mkdirs()) return null;
            try (FileOutputStream out = new FileOutputStream(new File(temp, "report.json"))) {
                out.write(root.toString(2).getBytes(StandardCharsets.UTF_8));
            }
            File finalDir = new File(reports, id);
            CrashUploader.deleteRecursively(finalDir);
            if (!temp.renameTo(finalDir)) {
                CrashUploader.deleteRecursively(temp);
                return null;
            }
            CrashUploader.prune(app);
            return id;
        } catch (Exception ignored) {
            return null;
        }
    }

    /** Fills the report sections shared by crash and bug reports. */
    static JSONObject commonSections(String id, String kind, String process, Date now,
                                     SimpleDateFormat isoFormat, String version, long versionCode, String endpoint)
            throws JSONException {
        JSONObject root = new JSONObject();
        root.put("schema", 1);
        root.put("crash_id", id);
        root.put("kind", kind);
        root.put("process", process);
        root.put("time_utc", isoFormat.format(now));

        JSONObject build = new JSONObject();
        build.put("platform", "android");
        build.put("version", version);
        build.put("build_id", "");
        build.put("version_code", versionCode);
        root.put("build", build);

        JSONObject environment = new JSONObject();
        environment.put("os", "Android");
        environment.put("os_version", Build.VERSION.RELEASE + " (API " + Build.VERSION.SDK_INT + ")");
        environment.put("kernel", System.getProperty("os.version", ""));
        environment.put("cpu_model", Build.HARDWARE);
        environment.put("logical_cores", Runtime.getRuntime().availableProcessors());
        environment.put("physical_cores", Runtime.getRuntime().availableProcessors());
        environment.put("memory_mb", Runtime.getRuntime().maxMemory() / (1024 * 1024));
        environment.put("device", (Build.MANUFACTURER == null ? "" : Build.MANUFACTURER) + " " + Build.MODEL);
        environment.put("abi", Build.SUPPORTED_ABIS.length > 0 ? Build.SUPPORTED_ABIS[0] : "");
        root.put("environment", environment);
        root.put("runtime", new JSONObject());
        root.put("game", new JSONObject());
        root.put("upload", new JSONObject().put("endpoint", endpoint.isEmpty() ? JSONObject.NULL : endpoint));

        root.put("guest", new JSONObject().put("approximate", true).put("thread", JSONObject.NULL)
                .put("threads", new JSONArray()));
        JSONArray modules = new JSONArray();
        JSONObject module = new JSONObject();
        module.put("name", "app");
        module.put("role", "host");
        module.put("build_id", version);
        module.put("base", "0x0");
        module.put("size", 0);
        modules.put(module);
        root.put("modules", modules);
        root.put("log_tail", new JSONObject().put("truncated", false).put("lines", new JSONArray()));
        return root;
    }
}
