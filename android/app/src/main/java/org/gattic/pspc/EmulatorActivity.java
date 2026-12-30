package org.gattic.pspc;

import android.app.Activity;
import android.app.AlertDialog;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;
import java.util.HashSet;
import java.util.Set;

/** Full-screen emulation surface with touch controls and physical gamepad support. */
public class EmulatorActivity extends Activity implements SurfaceHolder.Callback {
    static final String EXTRA_PATH = "path";
    static final String EXTRA_URI = "uri";
    static final String EXTRA_NAME = "name";

    private static final int BTN_SELECT = 0x000001;
    private static final int BTN_START = 0x000008;
    private static final int BTN_UP = 0x000010;
    private static final int BTN_RIGHT = 0x000020;
    private static final int BTN_DOWN = 0x000040;
    private static final int BTN_LEFT = 0x000080;
    private static final int BTN_L = 0x000100;
    private static final int BTN_R = 0x000200;
    private static final int BTN_TRIANGLE = 0x001000;
    private static final int BTN_CIRCLE = 0x002000;
    private static final int BTN_CROSS = 0x004000;
    private static final int BTN_SQUARE = 0x008000;
    private static final int BTN_HOME = 0x010000;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Set<Integer> pressedKeys = new HashSet<>();
    private SurfaceView surfaceView;
    private TouchControlsView touch;
    private SafFile link;
    private boolean started;
    private boolean stopping;
    private boolean surfaceReady;

    private int touchButtons;
    private int touchLx = 128, touchLy = 128;
    private int padButtons;
    private int padLx = 128, padLy = 128;
    private float leftX, leftY, rightX, rightY, hatX, hatY, leftTrigger, rightTrigger;

    private final Runnable poll = new Runnable() {
        @Override
        public void run() {
            if (NativeBridge.nativeIsRunning()) {
                handler.postDelayed(this, 100);
                return;
            }
            int code = NativeBridge.nativeExitCode();
            cleanupAfterStop();
            if (!isFinishing()) {
                if (code != 0 && !stopping) {
                    Toast.makeText(EmulatorActivity.this, "Game exited (code " + code + ")", Toast.LENGTH_LONG).show();
                }
                finish();
            }
            // The runtime keeps global emulation state for one boot. The emulator activity owns a
            // private process, so retiring it after a game guarantees a clean runtime next launch.
            handler.postDelayed(() -> android.os.Process.killProcess(android.os.Process.myPid()), 200);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        NativeBridge.ensureInit(this);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(R.layout.activity_emulator);
        hideSystemBars();

        FrameLayout root = findViewById(R.id.emulatorRoot);
        surfaceView = findViewById(R.id.surface);
        surfaceView.getHolder().addCallback(this);
        if (PspcEnv.touchControls(this)) {
            touch = new TouchControlsView(this);
            touch.setListener((buttons, lx, ly) -> {
                touchButtons = buttons;
                touchLx = lx;
                touchLy = ly;
                sendInput();
            });
            root.addView(touch, new FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        }
    }

    private void hideSystemBars() {
        if (getWindow().getDecorView() == null) return;
        getWindow().setDecorFitsSystemWindows(false);
        WindowInsetsController controller = getWindow().getInsetsController();
        if (controller != null) {
            controller.hide(WindowInsets.Type.systemBars());
            controller.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        hideSystemBars();
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        surfaceReady = true;
        NativeBridge.nativeSetSurface(holder.getSurface());
        startGameIfNeeded();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        NativeBridge.nativeSetSurface(null);
    }

    private void startGameIfNeeded() {
        if (started || !surfaceReady) return;
        started = true;
        String filePath;
        String name;
        int fileFd = -1;
        try {
            String direct = getIntent().getStringExtra(EXTRA_PATH);
            if (direct != null && !direct.isEmpty()) {
                filePath = direct;
                name = new File(direct).getName();
            } else {
                String uriText = getIntent().getStringExtra(EXTRA_URI);
                name = getIntent().getStringExtra(EXTRA_NAME);
                if (uriText == null || uriText.isEmpty()) throw new IOException("No game selected");
                if (name == null || name.isEmpty()) name = "game.iso";
                link = SafFile.open(this, Uri.parse(uriText), name);
                filePath = link.path;
                fileFd = link.fd;
            }
        } catch (Exception e) {
            Toast.makeText(this, "Cannot open game: " + e.getMessage(), Toast.LENGTH_LONG).show();
            cleanupAfterStop();
            finish();
            handler.postDelayed(() -> android.os.Process.killProcess(android.os.Process.myPid()), 200);
            return;
        }
        File parent = new File(filePath).getParentFile();
        String host0 = parent == null ? PspcEnv.dataDir(this).getAbsolutePath() : parent.getAbsolutePath();
        File root = PspcEnv.root(this);
        String flash0 = new File(root, "data/flash0").getAbsolutePath();
        String flash1 = new File(root, "data/flash1").getAbsolutePath();
        String memstick = new File(root, "data/ms0").getAbsolutePath();
        String dataDir = PspcEnv.dataDir(this).getAbsolutePath();
        String cacheDir = PspcEnv.cacheDir(this).getAbsolutePath();
        File decrypt = new File(getApplicationInfo().nativeLibraryDir, "libpspc_decrypt.so");
        String decryptTool = decrypt.isFile() ? decrypt.getAbsolutePath() : "";
        int volume = PspcEnv.volume(this);
        int firmware = PspcEnv.firmwareVersion(this);
        boolean network = PspcEnv.network(this);
        String adhoc = PspcEnv.adhocServer(this);
        String npServer = PspcEnv.npServer(this);
        String npId = PspcEnv.npOnlineId(this);
        String npToken = PspcEnv.prefs(this).getString("np_token", "");
        int rc = NativeBridge.nativeStart(filePath, memstick, flash0, flash1, host0, dataDir, cacheDir,
                decryptTool, adhoc, npServer, npId, npToken, volume, network, firmware, fileFd,
                PspcEnv.crashReports(this));
        if (rc != 0) {
            Toast.makeText(this, rc == -1 ? "A game is already running" : "Cannot start PSPC runtime ("
                    + rc + ")", Toast.LENGTH_LONG).show();
            cleanupAfterStop();
            finish();
            handler.postDelayed(() -> android.os.Process.killProcess(android.os.Process.myPid()), 200);
            return;
        }
        touchButtons = 0;
        padButtons = 0;
        touchLx = touchLy = padLx = padLy = 128;
        sendInput();
        handler.postDelayed(poll, 100);
    }

    private void cleanupAfterStop() {
        handler.removeCallbacks(poll);
        if (link != null) {
            link.close();
            link = null;
        }
    }

    private void sendInput() {
        int buttons = touchButtons | padButtons;
        int lx = padLx, ly = padLy;
        if (touch != null && touch.isAnalogActive()) {
            lx = touchLx;
            ly = touchLy;
        }
        NativeBridge.nativeSetInput(buttons, lx, ly);
    }

    private static int buttonForKeyCode(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_DPAD_UP: return BTN_UP;
            case KeyEvent.KEYCODE_DPAD_DOWN: return BTN_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return BTN_LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return BTN_RIGHT;
            case KeyEvent.KEYCODE_BUTTON_A: return BTN_CROSS;
            case KeyEvent.KEYCODE_BUTTON_B: return BTN_CIRCLE;
            case KeyEvent.KEYCODE_BUTTON_X: return BTN_SQUARE;
            case KeyEvent.KEYCODE_BUTTON_Y: return BTN_TRIANGLE;
            case KeyEvent.KEYCODE_BUTTON_L1:
            case KeyEvent.KEYCODE_BUTTON_L2: return BTN_L;
            case KeyEvent.KEYCODE_BUTTON_R1:
            case KeyEvent.KEYCODE_BUTTON_R2: return BTN_R;
            case KeyEvent.KEYCODE_BUTTON_START: return BTN_START;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return BTN_SELECT;
            case KeyEvent.KEYCODE_BUTTON_MODE: return BTN_HOME;
            default: return 0;
        }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (event.getKeyCode() == KeyEvent.KEYCODE_F12 && event.getAction() == KeyEvent.ACTION_DOWN) {
            NativeBridge.nativeRequestScreenshot();
            return true;
        }
        int mapped = buttonForKeyCode(event.getKeyCode());
        if (mapped != 0) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) pressedKeys.add(event.getKeyCode());
            else if (event.getAction() == KeyEvent.ACTION_UP) pressedKeys.remove(event.getKeyCode());
            recomputePad();
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if ((event.getSource() & InputDevice.SOURCE_JOYSTICK) != 0) {
            leftX = event.getAxisValue(MotionEvent.AXIS_X);
            leftY = event.getAxisValue(MotionEvent.AXIS_Y);
            rightX = event.getAxisValue(MotionEvent.AXIS_RX);
            rightY = event.getAxisValue(MotionEvent.AXIS_RY);
            hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
            hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
            leftTrigger = event.getAxisValue(MotionEvent.AXIS_LTRIGGER);
            rightTrigger = event.getAxisValue(MotionEvent.AXIS_RTRIGGER);
            recomputePad();
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }

    private void recomputePad() {
        int mask = 0;
        for (int key : pressedKeys) mask |= buttonForKeyCode(key);
        if (hatX < -0.5f) mask |= BTN_LEFT;
        if (hatX > 0.5f) mask |= BTN_RIGHT;
        if (hatY < -0.5f) mask |= BTN_UP;
        if (hatY > 0.5f) mask |= BTN_DOWN;
        if (leftTrigger > 0.5f) mask |= BTN_L;
        if (rightTrigger > 0.5f) mask |= BTN_R;
        padButtons = mask;
        float ax = Math.abs(leftX) >= Math.abs(rightX) ? leftX : rightX;
        float ay = Math.abs(leftY) >= Math.abs(rightY) ? leftY : rightY;
        if (Math.abs(ax) < 0.15f) ax = 0;
        if (Math.abs(ay) < 0.15f) ay = 0;
        padLx = 128 + Math.round(ax * 127);
        padLy = 128 + Math.round(ay * 127);
        sendInput();
    }

    @Override
    public void onBackPressed() {
        if (stopping) return;
        new AlertDialog.Builder(this)
                .setTitle("Quit game?")
                .setMessage("Unsaved progress will be lost.")
                .setPositiveButton("Quit", (d, w) -> {
                    stopping = true;
                    NativeBridge.nativeStop();
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    @Override
    protected void onStop() {
        super.onStop();
        if (NativeBridge.nativeIsRunning()) {
            stopping = true;
            NativeBridge.nativeStop();
        }
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        handler.removeCallbacks(poll);
        if (link != null && !NativeBridge.nativeIsRunning()) cleanupAfterStop();
    }
}
