package org.gattic.pspc;

import android.content.Context;
import android.view.Surface;

/** Thin JNI surface for the native PSPC runtime. */
public final class NativeBridge {
    static {
        System.loadLibrary("pspc");
    }

    private static boolean sInitialized;

    private NativeBridge() {}

    public static synchronized void ensureInit(Context context) {
        if (sInitialized) return;
        PspcEnv.ensureRoots(context);
        nativeInit(PspcEnv.root(context).getAbsolutePath());
        sInitialized = true;
    }

    public static native void nativeInit(String rootDir);

    public static native GameEntry[] nativeScanGames(String directory);

    public static native GameEntry nativeDescribeGame(String path);

    public static native GameEntry nativeDescribeGameFd(int fd, String displayName);

    public static native byte[] nativeReadIcon(String path);

    public static native byte[] nativeReadIconFd(int fd, String displayName);

    /** Returns {ok, message, normalized server, online ID, token}. */
    public static native String[] nativeNpAccount(String server, String onlineId, String password, boolean create);

    public static native void nativeNpSignOut(String server, String token);

    public static native int nativeStart(
            String file, String memstick, String flash0, String flash1, String host0,
            String dataDir, String cacheDir, String decryptTool, String adhocServer,
            String npServer, String npOnlineId, String npToken, int volume, boolean network,
            int firmwareVersion, int fileFd, boolean crashReports);

    public static native void nativeStop();

    public static native boolean nativeIsRunning();

    public static native int nativeExitCode();

    public static native void nativeSetSurface(Surface surface);

    public static native void nativeSetInput(int buttons, int lx, int ly);

    public static native void nativeSetVolume(int volume);

    public static native void nativeRequestScreenshot();
}
