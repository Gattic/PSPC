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
        final String endpoint = crashEndpoint(app);
        StringWriter stackWriter = new StringWriter();
        throwable.printStackTrace(new PrintWriter(stackWriter));
        String fullStack = stackWriter.toString();
        if (fullStack.length() > 64 * 1024) fullStack = fullStack.substring(0, 64 * 1024) + "\n... (truncated)\n";
        String message = throwable.toString();
        if (message.length() > 2048) message = message.substring(0, 2048);

        try {
            JSONObject root = new JSONObject();
            root.put("schema", 1);
            root.put("crash_id", id);
            root.put("kind", "java_exception");
            root.put("process", "android-java");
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

    private static String crashEndpoint(Application app) {
        String endpoint = PspcEnv.crashEndpoint(app);
        while (endpoint.endsWith("/")) endpoint = endpoint.substring(0, endpoint.length() - 1);
        return endpoint;
    }
}
