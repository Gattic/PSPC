package org.gattic.pspc;

import android.app.Application;
import android.content.pm.PackageManager;
import android.os.Build;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.TimeZone;
import java.util.concurrent.atomic.AtomicInteger;

/** Installs the Java uncaught-exception handler; it only writes a report when crash reporting is enabled. */
public class PspcApplication extends Application {
    private static final AtomicInteger sSequence = new AtomicInteger();

    @Override
    public void onCreate() {
        super.onCreate();
        final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, throwable) -> {
            try {
                if (PspcEnv.crashReports(this)) writeJavaException(this, thread, throwable);
            } catch (Throwable ignored) {
                // Never mask the original crash.
            }
            if (previous != null) previous.uncaughtException(thread, throwable);
            else android.os.Process.killProcess(android.os.Process.myPid());
        });
    }

    private static void writeJavaException(Application app, Thread thread, Throwable throwable) {
        final File crashes = PspcEnv.crashDir(app);
        final File reports = new File(crashes, "reports");
        if (!reports.isDirectory() && !reports.mkdirs()) return;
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
        final String endpoint = PspcEnv.crashEndpointNormalized(app);
        StringWriter stackWriter = new StringWriter();
        throwable.printStackTrace(new PrintWriter(stackWriter));
        String fullStack = stackWriter.toString();
        if (fullStack.length() > 64 * 1024) fullStack = fullStack.substring(0, 64 * 1024) + "\n... (truncated)\n";
        String message = throwable.toString();
        if (message.length() > 2048) message = message.substring(0, 2048);

        try {
            JSONObject root = BugReporter.commonSections(
                    id, "java_exception", "android-java", now, isoFormat, version, versionCode, endpoint);
            JSONObject crash = new JSONObject();
            crash.put("signal", JSONObject.NULL);
            crash.put("signal_number", JSONObject.NULL);
            crash.put("exception_code", throwable.getClass().getName());
            crash.put("fault_address", "0x0");
            crash.put("fault_in_guest_memory", false);
            crash.put("message", message);
            crash.put("thread_id", thread.getId());
            crash.put("registers", new JSONObject());
            root.put("crash", crash);

            JSONArray stack = new JSONArray();
            StackTraceElement[] trace = throwable.getStackTrace();
            int frameCount = Math.min(trace.length, 64);
            for (int i = 0; i < frameCount; i++) {
                StackTraceElement element = trace[i];
                JSONObject frame = new JSONObject();
                frame.put("frame", i);
                frame.put("module", "java");
                frame.put("module_offset", String.format(Locale.US, "0x%x", i));
                frame.put("symbol", element.toString());
                frame.put("file", element.getFileName() == null ? JSONObject.NULL : element.getFileName());
                frame.put("line", element.getLineNumber() > 0 ? element.getLineNumber() : JSONObject.NULL);
                frame.put("guest_module", JSONObject.NULL);
                frame.put("guest_function", JSONObject.NULL);
                frame.put("guest_offset", JSONObject.NULL);
                stack.put(frame);
            }
            root.put("stack", stack);

            File temp = new File(reports, id + ".tmp");
            CrashUploader.deleteRecursively(temp);
            if (!temp.mkdirs()) return;
            try (FileOutputStream out = new FileOutputStream(new File(temp, "report.json"))) {
                out.write(root.toString(2).getBytes(StandardCharsets.UTF_8));
            }
            try (FileOutputStream out = new FileOutputStream(new File(temp, "stack.txt"))) {
                out.write(("PSPC crash report " + id + "\nkind: java_exception\nmessage: " + message + "\n"
                        + fullStack).getBytes(StandardCharsets.UTF_8));
            }
            File finalDir = new File(reports, id);
            CrashUploader.deleteRecursively(finalDir);
            if (!temp.renameTo(finalDir)) CrashUploader.deleteRecursively(temp);
            CrashUploader.prune(app);
        } catch (Throwable ignored) {
            // Disk full, invalid JSON, etc.: the process is already crashing.
        }
    }
}
