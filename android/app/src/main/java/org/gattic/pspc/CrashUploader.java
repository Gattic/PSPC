package org.gattic.pspc;

import android.content.Context;
import android.content.pm.PackageManager;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.concurrent.ExecutorService;

/** Background upload of queued crash reports over HTTPS/HTTP (same protocol as the desktop client). */
final class CrashUploader {
    private static final int MAX_ATTEMPTS = 7;
    private static final int MAX_REPORTS = 20;
    private static final long MAX_REPORT_BYTES = 2L * 1024L * 1024L;
    private static final long MAX_TOTAL_BYTES = 64L * 1024L * 1024L;
    private static final long MAX_AGE_MS = 30L * 24L * 60L * 60L * 1000L;
    private static final long STALE_CLAIM_MS = 60L * 60L * 1000L;
    private static final Object LOCK = new Object();

    private CrashUploader() {}

    static void clearQueue(Context context) {
        deleteRecursively(PspcEnv.crashDir(context));
    }

    static void uploadAsync(Context context, ExecutorService executor) {
        if (!PspcEnv.crashReports(context)) return;
        final Context app = context.getApplicationContext();
        executor.execute(() -> uploadPending(app));
    }

    private static void uploadPending(Context context) {
        synchronized (LOCK) {
            final File crashes = PspcEnv.crashDir(context);
            final File reports = new File(crashes, "reports");
            final File claims = new File(crashes, "claim");
            final String endpoint = trimEndpoint(PspcEnv.crashEndpoint(context));
            prune(context);
            if (!PspcEnv.crashReports(context)) {
                clearQueue(context);
                return;
            }
            if (endpoint.isEmpty()) return;
            if (!reports.isDirectory() && !reports.mkdirs()) return;
            if (!claims.isDirectory() && !claims.mkdirs()) return;
            File[] entries = reports.listFiles();
            if (entries == null) return;
            List<File> ordered = new ArrayList<>();
            for (File entry : entries) {
                if (entry.isDirectory() && !entry.getName().contains(".tmp")) ordered.add(entry);
            }
            ordered.sort(Comparator.comparing(File::getName));
            for (File source : ordered) {
                if (!PspcEnv.crashReports(context)) {
                    clearQueue(context);
                    return;
                }
                final String id = source.getName();
                final File claim = new File(claims, id);
                if (claim.exists()) {
                    if (System.currentTimeMillis() - claim.lastModified() <= STALE_CLAIM_MS) continue;
                    deleteRecursively(claim);
                }
                if (!source.renameTo(claim)) continue;
                int attempts = readAttempts(claim);
                final long now = System.currentTimeMillis();
                final byte[] body = readLimited(new File(claim, "report.json"), MAX_REPORT_BYTES);
                if (body == null || body.length == 0 || attempts >= MAX_ATTEMPTS
                        || now - claim.lastModified() > MAX_AGE_MS) {
                    deleteRecursively(claim);
                    continue;
                }
                int code = -1;
                try {
                    code = post(endpoint, body, context);
                } catch (IOException ignored) {
                    // Retryable network failure.
                }
                if (code >= 200 && code < 300) {
                    deleteRecursively(claim);
                } else if (code >= 400 && code < 500 && code != 429) {
                    // Invalid report; do not retry.
                    deleteRecursively(claim);
                } else {
                    attempts++;
                    if (attempts >= MAX_ATTEMPTS) {
                        deleteRecursively(claim);
                    } else {
                        writeAttempts(claim, attempts);
                        File restored = new File(reports, id);
                        if (restored.exists()) deleteRecursively(restored);
                        if (!claim.renameTo(restored)) {
                            // A later run cleans stale claims.
                        }
                    }
                }
            }
            prune(context);
        }
    }

    private static int post(String endpoint, byte[] body, Context context) throws IOException {
        HttpURLConnection connection = (HttpURLConnection) new URL(endpoint + "/v1/crashes").openConnection();
        connection.setConnectTimeout(10000);
        connection.setReadTimeout(10000);
        connection.setInstanceFollowRedirects(false);
        connection.setRequestMethod("POST");
        connection.setDoOutput(true);
        connection.setRequestProperty("Content-Type", "application/json");
        connection.setRequestProperty("Accept", "application/json");
        connection.setRequestProperty("User-Agent", userAgent(context));
        connection.setFixedLengthStreamingMode(body.length);
        try {
            try (OutputStream out = connection.getOutputStream()) {
                out.write(body);
            }
            int code = connection.getResponseCode();
            InputStream in = code >= 400 ? connection.getErrorStream() : connection.getInputStream();
            if (in != null) {
                try (InputStream stream = in) {
                    byte[] buffer = new byte[4096];
                    while (stream.read(buffer) >= 0) {
                        // Drain so the connection can be reused/closed cleanly.
                    }
                }
            }
            return code;
        } finally {
            connection.disconnect();
        }
    }

    private static String userAgent(Context context) {
        String version = "0.0";
        try {
            version = context.getPackageManager().getPackageInfo(context.getPackageName(), 0).versionName;
        } catch (PackageManager.NameNotFoundException ignored) {
        }
        return "PSPC/" + version + " (Android)";
    }

    private static String trimEndpoint(String endpoint) {
        String value = endpoint == null ? "" : endpoint.trim();
        while (value.endsWith("/")) value = value.substring(0, value.length() - 1);
        return value.startsWith("https://") && value.length() > 8 ? value : "";
    }

    static void prune(Context context) {
        final File crashes = PspcEnv.crashDir(context);
        final File reports = new File(crashes, "reports");
        final File claims = new File(crashes, "claim");
        final long now = System.currentTimeMillis();
        if (claims.isDirectory()) {
            File[] stale = claims.listFiles();
            if (stale != null) {
                for (File claim : stale) {
                    if (claim.isDirectory() && now - claim.lastModified() > STALE_CLAIM_MS) deleteRecursively(claim);
                }
            }
        }
        if (!reports.isDirectory()) return;
        File[] entries = reports.listFiles();
        if (entries == null) return;
        List<File> dirs = new ArrayList<>();
        for (File entry : entries) {
            if (!entry.isDirectory()) continue;
            if (entry.getName().contains(".tmp") && now - entry.lastModified() > STALE_CLAIM_MS) {
                deleteRecursively(entry);
            } else if (!entry.getName().contains(".tmp")) {
                dirs.add(entry);
            }
        }
        dirs.sort(Comparator.comparingLong(File::lastModified));
        long total = 0;
        for (File dir : dirs) total += directorySize(dir);
        int index = 0;
        while (index < dirs.size() && dirs.size() - index > MAX_REPORTS) {
            total -= directorySize(dirs.get(index));
            deleteRecursively(dirs.get(index));
            index++;
        }
        while (index < dirs.size() && total > MAX_TOTAL_BYTES) {
            total -= directorySize(dirs.get(index));
            deleteRecursively(dirs.get(index));
            index++;
        }
        for (File dir : dirs) {
            if (now - dir.lastModified() > MAX_AGE_MS) deleteRecursively(dir);
        }
    }

    private static int readAttempts(File claim) {
        byte[] data = readLimited(new File(claim, "attempts"), 64);
        if (data == null) return 0;
        try {
            return Integer.parseInt(new String(data, StandardCharsets.UTF_8).trim());
        } catch (NumberFormatException ignored) {
            return 0;
        }
    }

    private static void writeAttempts(File claim, int attempts) {
        try (FileOutputStream out = new FileOutputStream(new File(claim, "attempts"))) {
            out.write((Integer.toString(attempts) + "\n").getBytes(StandardCharsets.UTF_8));
        } catch (IOException ignored) {
        }
    }

    private static byte[] readLimited(File file, long limit) {
        if (!file.isFile() || file.length() <= 0 || file.length() > limit) return null;
        try (FileInputStream in = new FileInputStream(file)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buffer = new byte[8192];
            int n;
            long total = 0;
            while ((n = in.read(buffer)) > 0) {
                total += n;
                if (total > limit) return null;
                out.write(buffer, 0, n);
            }
            return out.toByteArray();
        } catch (IOException ignored) {
            return null;
        }
    }

    static long directorySize(File dir) {
        if (dir.isFile()) return dir.length();
        long total = 0;
        File[] children = dir.listFiles();
        if (children != null) {
            for (File child : children) total += directorySize(child);
        }
        return total;
    }

    static void deleteRecursively(File file) {
        if (file == null) return;
        if (file.isDirectory()) {
            File[] children = file.listFiles();
            if (children != null) {
                for (File child : children) deleteRecursively(child);
            }
        }
        file.delete();
    }
}
