package dev.rinto02.dmc5recomp;

import android.app.ActivityManager;
import android.app.AlertDialog;
import android.app.ApplicationExitInfo;
import java.io.FileWriter;
import java.io.PrintWriter;
import java.io.StringWriter;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.os.Environment;
import android.provider.OpenableColumns;
import android.provider.Settings;
import android.widget.ScrollView;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import android.app.Activity;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.os.BatteryManager;
import android.database.Cursor;
import android.hardware.input.InputManager;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.content.res.Configuration;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.view.InputDevice;
import android.widget.Button;
import android.widget.LinearLayout;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.widget.FrameLayout;
import android.widget.TextView;

/**
 * Phase C shell: owns the Android lifecycle + surface and forwards events to
 * the native layer over JNI. Honest stub: this draws a Vulkan clear/present
 * diagnostic only. There is no game code, no launcher UI and no DMC5 boot
 * claim here; the on-screen status line says so.
 */
public class MainActivity extends Activity implements SurfaceHolder.Callback {
    private static final String TAG = "dmc5recomp-shell";
    private static boolean nativeLoaded = false;

    static {
        try {
            System.loadLibrary("dmc5recomp_shell");
            nativeLoaded = true;
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "[shell-v1] native library failed to load: " + e);
        }
    }

    // Native entry points (android/app/src/main/cpp/native_main.cpp).
    private native void nativeInit(String libDir, String filesDir, int dxvkMode);
    private native String nativeSetGpuDriver(String mode, String dir,
                                             String lib, String name);
    private native void nativeSurfaceCreated(Surface surface);
    private native void nativeSurfaceChanged(int width, int height);
    private native void nativeSurfaceDestroyed();
    private native void nativePause();
    private native void nativeResume();
    private native void nativeLifecycle(String event);
    private native void nativeOnTouch(int action, float x, float y, int pointerId);
    private native void nativeOnKey(int keyCode, boolean down, int repeatCount);
    private native void nativeOnPadState(int buttons, float lx, float ly, float rx, float ry);
    private native String nativeStatus();
    private native long nativePresentCount();
    private native int nativeGpuBusyPercent();
    private native void nativeSetPrivateDir(String dir);
    private native String nativePrepareEvaluate(String[] names, long[] sizes,
                                                String exeSha256);
    private native String nativeSaveExport(String path);
    private native String nativeSaveImport(String path);
    private native String nativeRunApp(String lib, String libcxx, String gameDir,
                                       String logPath);
    private native void nativeOnDevicePresent(int type, boolean present);
    private native void nativeOnTouchButton(int bit, boolean down);

    private static final int REQ_FOLDER = 41;
    private static final int REQ_EXPORT = 42;
    private static final int REQ_IMPORT = 43;
    private static final int REQ_LIBS = 44;
    private static final int REQ_EXPORT_LOG = 45;
    private static final int REQ_DRIVER = 46;
    // Libraries built in Termux by tools/build_app_lib.sh.
    private static final String GAME_LIB = "libdmc5game.so";
    private static final String GEN_LIB = "libdmc5gen.so"; // alias on import
    private static final String TEST_LIB = "libdmc5apptest.so";
    private static final String CXX_LIB = "libc++_shared.so";
    private static final String GAME_DIR = "/storage/emulated/0/Download/Maglev/DevilMayCry5";
    private InputManager inputManager;
    private boolean devKeyboard, devMouse, devGamepad;

    private TextView statusView;
    private TextView hudView;
    // Simple HUD sampling state (2027-01-02): FPS from presents
    // delta, process CPU from /proc/self/stat, GPU busy from
    // kgsl sysfs when readable, battery temp from BatteryManager.
    // Unreadable source shows "--", never a fake number.
    private long hudLastPresents = -1;
    private long hudLastPresentsAt = 0;
    private long hudLastCpuTicks = -1;
    private long hudLastCpuAt = 0;
    private volatile long hudPresents = -1;
    private LinearLayout actionBar, libBar;
    private Button logButton;
    private GamepadView gamepad;
    // True while Load libs is still copying (the game lib is
    // 900MB+, SAF copy takes a while). START during the copy ran
    // the OLD applib copy, so the log stamp stayed on the previous
    // commit even after a fresh build+load (2027-01-02).
    private volatile boolean libImportRunning = false;
    private boolean gameStarted = false;
    private boolean surfaceLostAfterStart = false;
    private boolean libStarted = false;
    private volatile long lastMirrorSize = -1;
    private volatile long lastMirrorAt = 0;
    private volatile boolean mirrorRunning = false;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private int padButtons = 0;
    private float padLx, padLy, padRx, padRy;

    private final Runnable statusTick = new Runnable() {
        @Override public void run() {
            if (statusView != null) {
                String nativeStatus = nativeLoaded ? nativeStatus() : "native library NOT loaded";
                String milestone = milestoneStatus();
                statusView.setText(libStarted
                        ? "DMC5  " + nativeStatus + "\n" + milestone
                        : getString(R.string.shell_status) + "\n" + nativeStatus
                                + (milestone.isEmpty() ? "" : "\n" + milestone));
            }
            if (hudView != null) { hudView.setText(hudText()); hudView.bringToFront(); }
            mirrorLogMaybe();
            handler.postDelayed(this, 1000);
        }
    };


    // ---- Crash logger (2026-12-29: app closed, exported log had
    // no fault line). Lifecycle/restart exits went only to logcat,
    // Java crashes had no handler, and a SIGKILL (low-memory) can
    // never write anything itself. So: append every lifecycle /
    // close / Java crash to crash.log (never truncated, fsynced),
    // keep a session marker, and on the next launch ask Android
    // why the previous process exited (getHistoricalProcessExit
    // Reasons: LOW_MEMORY / CRASH_NATIVE / SIGNALED / ...).
    private boolean prevSessionDied;
    private String lastExitText;
    private File crashLog() { return new File(getFilesDir(), "crash.log"); }
    private File sessionMarker() {
        return new File(getFilesDir(), "session.alive");
    }

    private synchronized void appendCrash(String line) {
        String stamped = "checkpoint " + line + " t="
                + System.currentTimeMillis() + " pid="
                + android.os.Process.myPid() + "\n";
        for (File f : new File[]{crashLog(), runLog()}) {
            try (FileOutputStream out = new FileOutputStream(f, true)) {
                out.write(stamped.getBytes(StandardCharsets.UTF_8));
                out.getFD().sync();
            } catch (IOException | RuntimeException ignored) { }
        }
        Log.i(TAG, "[crash-log] " + line);
    }

    private void installCrashLogger() {
        Thread.UncaughtExceptionHandler prev =
                Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, err) -> {
            StringWriter sw = new StringWriter();
            err.printStackTrace(new PrintWriter(sw));
            appendCrash("java_crash thread=" + thread.getName()
                    + " error=" + err + "\n" + sw);
            if (prev != null) prev.uncaughtException(thread, err);
            else { android.os.Process.killProcess(
                    android.os.Process.myPid()); System.exit(10); }
        });
        // Previous session: marker left behind = process died
        // without a clean finish (crash, SIGKILL, force-stop).
        File marker = sessionMarker();
        String prevSession = "";
        try (FileInputStream in = new FileInputStream(marker)) {
            byte[] buf = new byte[128];
            int n = in.read(buf);
            if (n > 0) prevSession = new String(buf, 0, n,
                    StandardCharsets.UTF_8).trim();
        } catch (IOException | RuntimeException ignored) { }
        boolean sameProcess = prevSession.startsWith(
                "pid=" + android.os.Process.myPid() + " ");
        if (!prevSession.isEmpty() && !sameProcess) {
            prevSessionDied = true;
            appendCrash("prev_session_died " + prevSession
                    + " (no clean close recorded)");
        }
        logExitReasons();
        try (FileWriter w = new FileWriter(marker)) {
            w.write("pid=" + android.os.Process.myPid()
                    + " started=" + System.currentTimeMillis() + "\n");
        } catch (IOException | RuntimeException ignored) { }
        appendCrash("session_start sdk=" + Build.VERSION.SDK_INT
                + " device=" + Build.MANUFACTURER + " " + Build.MODEL);
    }

    private void logExitReasons() {
        if (Build.VERSION.SDK_INT < 30) return;
        try {
            ActivityManager am = (ActivityManager)
                    getSystemService(ACTIVITY_SERVICE);
            if (am == null) return;
            long seen = getSharedPreferences("dmc5", MODE_PRIVATE)
                    .getLong("last_exit_ts", 0);
            long newest = seen;
            for (ApplicationExitInfo info :
                    am.getHistoricalProcessExitReasons(
                            getPackageName(), 0, 5)) {
                long ts = info.getTimestamp();
                if (lastExitText == null)
                    lastExitText = "reason=" + info.getReason()
                            + " status=" + info.getStatus()
                            + " importance=" + info.getImportance()
                            + "\nrss=" + info.getRss() / 1024 + "MB pss="
                            + info.getPss() / 1024 + "MB"
                            + "\ntime=" + new java.util.Date(ts)
                            + "\ndescription=" + info.getDescription();
                if (ts <= seen) continue;
                newest = Math.max(newest, ts);
                appendCrash("prev_exit reason=" + info.getReason()
                        + " status=" + info.getStatus()
                        + " pid=" + info.getPid()
                        + " importance=" + info.getImportance()
                        + " pss_kb=" + info.getPss()
                        + " rss_kb=" + info.getRss()
                        + " ts=" + ts
                        + " desc=" + info.getDescription());
            }
            getSharedPreferences("dmc5", MODE_PRIVATE).edit()
                    .putLong("last_exit_ts", newest).apply();
        } catch (RuntimeException e) {
            appendCrash("prev_exit query_failed " + e);
        }
    }

    // Why did the previous process die? Android records this even
    // for kills that never reach our signal handler (Android 11+).
    // Shown as a dialog on relaunch after an unclean close, so the
    // reason (LOW_MEMORY kill vs native crash vs user) is visible
    // on screen, not only in crash.log.
    private void showLastExit() {
        if (!prevSessionDied || lastExitText == null) return;
        Log.i(TAG, "[last-exit] " + lastExitText);
        appendCrash("last_exit_dialog " + lastExitText.replace('\n', ' '));
        try {
            new AlertDialog.Builder(this).setTitle("Last exit")
                    .setMessage(lastExitText)
                    .setPositiveButton("OK", null).show();
        } catch (Throwable t) {
            appendCrash("last_exit_dialog_failed " + t);
        }
    }

    private void markCleanClose(String reason) {
        appendCrash("app_close reason=" + reason);
        sessionMarker().delete();
    }

    private void lifecycle(String event) {
        Log.i(TAG, "[shell-v1] lifecycle " + event);
        appendCrash("lifecycle " + event);
        if (nativeLoaded) nativeLifecycle(event);
    }


    // Immersive fullscreen: hide status + navigation bars and lay the
    // surface out edge-to-edge into the display cutout (notch), so the
    // game fills the whole panel. Bars reappear transiently on swipe.
    // Called on create/resume/focus: dialogs, recents and surface
    // changes all make Android restore the bars.
    private void applyImmersiveFullscreen() {
        // Fullscreen is cosmetic: it must never take the app down at
        // launch. Any OEM/API surprise is logged and swallowed, and
        // the game still opens (bars may show, launch may not fail).
        try {
            applyImmersiveFullscreenInner();
        } catch (Throwable t) {
            Log.e(TAG, "[fullscreen] apply failed: " + t);
            try { appendCrash("fullscreen_apply_failed " + t); }
            catch (Throwable ignored) { }
        }
    }

    private void applyImmersiveFullscreenInner() {
        Window w = getWindow();
        if (w == null) return;
        w.addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN
                | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        w.setStatusBarColor(0x00000000);
        w.setNavigationBarColor(0x00000000);
        if (Build.VERSION.SDK_INT >= 28) {
            WindowManager.LayoutParams lp = w.getAttributes();
            lp.layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            w.setAttributes(lp);
        }
        if (Build.VERSION.SDK_INT >= 29) {
            w.setStatusBarContrastEnforced(false);
            w.setNavigationBarContrastEnforced(false);
        }
        if (Build.VERSION.SDK_INT >= 30) {
            w.setDecorFitsSystemWindows(false);
            WindowInsetsController c = w.getInsetsController();
            if (c != null) {
                c.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                c.hide(WindowInsets.Type.statusBars()
                        | WindowInsets.Type.navigationBars());
            }
        } else {
            w.getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        installCrashLogger();
        applyImmersiveFullscreen();
        lifecycle("onCreate sdk=" + Build.VERSION.SDK_INT
                + " device=" + Build.MANUFACTURER + " " + Build.MODEL
                + " abi=" + Build.SUPPORTED_ABIS[0]);

        // DXVK wiring: nativeLibraryDir holds bundled DXVK libs when
        // present (dxvk-test workflow APK); intent extra
        // dmc5rt_dxvk: -1 auto (default), 0 off, 1 force.
        // adb: am start -n dev.rinto02.dmc5recomp/.MainActivity --ei dmc5rt_dxvk 1
        int dxvkMode = getIntent() != null
                ? getIntent().getIntExtra("dmc5rt_dxvk", -1) : -1;
        Log.i(TAG, "[dxvk-shell-v1] mode=" + dxvkMode
                + " libDir=" + getApplicationInfo().nativeLibraryDir);
        if (nativeLoaded) {
            nativeInit(getApplicationInfo().nativeLibraryDir,
                    getFilesDir().getAbsolutePath(), dxvkMode);
            nativeSetPrivateDir(getFilesDir().getAbsolutePath());
            applySavedGpuDriver();
        }
        inputManager = (InputManager) getSystemService(INPUT_SERVICE);
        if (inputManager != null) {
            inputManager.registerInputDeviceListener(deviceListener, handler);
            refreshDevices("initial inventory");
        }

        PackageManager pm = getPackageManager();
        boolean vulkanLevel = pm.hasSystemFeature(PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL);
        boolean vulkanVersion = pm.hasSystemFeature(PackageManager.FEATURE_VULKAN_HARDWARE_VERSION);
        Log.i(TAG, "[shell-v1] vulkan feature level=" + vulkanLevel
                + " version=" + vulkanVersion
                + (vulkanLevel ? "" : " (native fallback log expected)"));

        FrameLayout root = new FrameLayout(this);
        root.setFitsSystemWindows(false);
        // WindowInsets.CONSUMED exists only on API 30+; on older
        // releases return the insets unchanged instead of touching it.
        if (Build.VERSION.SDK_INT >= 30) {
            root.setOnApplyWindowInsetsListener(
                    (v, insets) -> WindowInsets.CONSUMED);
        }
        SurfaceView surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        surfaceView.setFocusable(true);
        surfaceView.setFocusableInTouchMode(true);
        surfaceView.setOnTouchListener((v, event) -> {
            int idx = event.getActionIndex();
            if (nativeLoaded) {
                nativeOnTouch(event.getActionMasked(), event.getX(idx),
                        event.getY(idx), event.getPointerId(idx));
            }
            return true;
        });
        root.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        statusView = new TextView(this);
        statusView.setTextColor(0xFFFFFFFF);
        statusView.setTextSize(13);
        statusView.setPadding(24, 16, 24, 16);
        statusView.setBackgroundColor(0x66000000);
        FrameLayout.LayoutParams statusLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT);
        statusLp.setMargins(0, 0, 190, 0); // keep clear of the LOG button
        root.addView(statusView, statusLp);
        // Simple one-line HUD, top-right beside (left of) LOG button
        // (user request 2027-01-02): FPS / CPU / GPU / battery
        // temp only, screen stays clear. DXVK full HUD is off.
        hudView = new TextView(this);
        hudView.setTextColor(0xFFFFFFFF);
        hudView.setTextSize(12);
        hudView.setPadding(16, 8, 16, 8);
        hudView.setBackgroundColor(0x66000000);
        hudView.setSingleLine(true);
        FrameLayout.LayoutParams hudLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT);
        hudLp.gravity = Gravity.TOP | Gravity.END;
        hudLp.setMargins(0, 8, 190, 0); // beside LOG, clear of RB/RT
        root.addView(hudView, hudLp);
        // Below the bars so their buttons win where they overlap.
        gamepad = new GamepadView(this, new GamepadView.Listener() {
            @Override public void onButton(int bit, boolean down) {
                if (nativeLoaded) nativeOnTouchButton(bit, down);
            }
            @Override public void onSticks(float lx, float ly, float rx, float ry) {
                padLx = lx;
                padLy = ly;
                padRx = rx;
                padRy = ry;
                sendPadState();
            }
        });
        root.addView(gamepad, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        actionBar = buildActionBar(); root.addView(actionBar);
        libBar = buildLibBar(); root.addView(libBar);
        // Added last so it stays on top: START hides the bars, never this.
        logButton = buildLogButton(); root.addView(logButton);
        setContentView(root);
        applyImmersiveFullscreen();
        surfaceView.requestFocus();
        showLastExit();
    }

    @Override protected void onStart() { super.onStart(); lifecycle("onStart"); }

    @Override
    protected void onResume() {
        super.onResume();
        applyImmersiveFullscreen();
        lifecycle("onResume");
        if (nativeLoaded) nativeResume();
        handler.removeCallbacks(statusTick);
        handler.post(statusTick);
    }

    @Override
    protected void onPause() {
        lifecycle("onPause");
        if (nativeLoaded) nativePause();
        handler.removeCallbacks(statusTick);
        lastMirrorAt = 0; mirrorLogMaybe();
        super.onPause();
    }

    @Override protected void onStop() { lifecycle("onStop"); super.onStop(); }
    @Override protected void onDestroy() {
        lifecycle("onDestroy finishing=" + isFinishing());
        if (isFinishing()) markCleanClose("onDestroy_finishing");
        if (inputManager != null)
            inputManager.unregisterInputDeviceListener(deviceListener);
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        lifecycle("onWindowFocusChanged focus=" + hasFocus);
        if (hasFocus) applyImmersiveFullscreen();
        if (!hasFocus && gamepad != null) gamepad.releaseAll();
        if (!hasFocus && padButtons != 0) {
            // Focus loss while a button is held: clear pad state honestly.
            padButtons = 0;
            if (nativeLoaded) nativeOnPadState(0, 0, 0, 0, 0);
        }
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        lifecycle("onConfigurationChanged orientation=" + newConfig.orientation
                + " " + newConfig.screenWidthDp + "x" + newConfig.screenHeightDp + "dp");
    }

    @Override public void onLowMemory() { super.onLowMemory(); lifecycle("onLowMemory"); }

    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        lifecycle("onTrimMemory level=" + level);
    }

    // ---- SurfaceHolder.Callback: the native render thread owns the window
    // between surfaceCreated and surfaceDestroyed (joined before release).
    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        lifecycle("surfaceCreated");
        if (nativeLoaded) nativeSurfaceCreated(holder.getSurface());
        if (libStarted && surfaceLostAfterStart) {
            // Background survival: native hands the new surface to
            // the running game; no process restart, game resumes.
            Log.i(TAG, "[shell-v1] surface recreated after start:"
                    + " game resumes, no restart");
            surfaceLostAfterStart = false;
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        lifecycle("surfaceChanged " + width + "x" + height + " format=" + format);
        if (nativeLoaded) nativeSurfaceChanged(width, height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        lifecycle("surfaceDestroyed");
        if (libStarted) surfaceLostAfterStart = true;
        if (nativeLoaded) nativeSurfaceDestroyed();
    }

    // ---- Gamepad + keyboard. Button bits match the runtime PadState order
    // documented in runtime/include/dmc5rt/input.h (Y/X/B/A/RB/RT/LB/LT/dpad).
    private static int padBitForKey(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_Y: return 1;
            case KeyEvent.KEYCODE_BUTTON_X: return 1 << 1;
            case KeyEvent.KEYCODE_BUTTON_B: return 1 << 2;
            case KeyEvent.KEYCODE_BUTTON_A: return 1 << 3;
            case KeyEvent.KEYCODE_BUTTON_R1: return 1 << 4;
            case KeyEvent.KEYCODE_BUTTON_R2: return 1 << 5;
            case KeyEvent.KEYCODE_BUTTON_L1: return 1 << 6;
            case KeyEvent.KEYCODE_BUTTON_L2: return 1 << 7;
            case KeyEvent.KEYCODE_DPAD_UP: return 1 << 8;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 1 << 9;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 1 << 10;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 1 << 11;
            case KeyEvent.KEYCODE_BUTTON_START: return 1 << 12;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return 1 << 13;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return 1 << 14;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return 1 << 15;
            default: return 0;
        }
    }

    private static boolean isGamepadEvent(KeyEvent event) {
        return (event.getSource() & InputDevice.SOURCE_GAMEPAD)
                == InputDevice.SOURCE_GAMEPAD;
    }

    private void sendPadState() {
        if (nativeLoaded) nativeOnPadState(padButtons, padLx, padLy, padRx, padRy);
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        int bit = padBitForKey(keyCode);
        if (bit != 0 && isGamepadEvent(event)) {
            padButtons |= bit;
            sendPadState();
            return true;
        }
        if (nativeLoaded) nativeOnKey(keyCode, true, event.getRepeatCount());
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        int bit = padBitForKey(keyCode);
        if (bit != 0 && isGamepadEvent(event)) {
            padButtons &= ~bit;
            sendPadState();
            return true;
        }
        if (nativeLoaded) nativeOnKey(keyCode, false, 0);
        return super.onKeyUp(keyCode, event);
    }

    private static float axis(MotionEvent event, int axisId) {
        float v = event.getAxisValue(axisId);
        return Math.abs(v) < 0.12f ? 0.0f : v; // dead zone
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent event) {
        if ((event.getSource() & InputDevice.SOURCE_JOYSTICK)
                == InputDevice.SOURCE_JOYSTICK
                && event.getActionMasked() == MotionEvent.ACTION_MOVE) {
            padLx = axis(event, MotionEvent.AXIS_X);
            padLy = -axis(event, MotionEvent.AXIS_Y);
            padRx = axis(event, MotionEvent.AXIS_Z);
            padRy = -axis(event, MotionEvent.AXIS_RZ);
            float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
            float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
            padButtons &= ~((1 << 8) | (1 << 9) | (1 << 10) | (1 << 11));
            if (hatY < -0.5f) padButtons |= 1 << 8;
            if (hatY > 0.5f) padButtons |= 1 << 9;
            if (hatX < -0.5f) padButtons |= 1 << 10;
            if (hatX > 0.5f) padButtons |= 1 << 11;
            sendPadState();
            return true;
        }
        return super.onGenericMotionEvent(event);
    }

    // ---- Prepare / save actions (SAF: user's own folder/files only,
    // no storage permission, nothing uploaded).
    private Button actionButton(String label, Runnable action) {
        Button b = new Button(this);
        b.setText(label);
        b.setTextSize(12);
        b.setOnClickListener(v -> action.run());
        return b;
    }

    private LinearLayout buildActionBar() {
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.addView(actionButton("Game folder", () -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                    | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            startActivityForResult(i, REQ_FOLDER);
        }));
        bar.addView(actionButton("Export saves", () -> {
            Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
            i.setType("application/octet-stream");
            i.putExtra(Intent.EXTRA_TITLE, "dmc5-saves.bundle");
            startActivityForResult(i, REQ_EXPORT);
        }));
        bar.addView(actionButton("Import saves", () -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.setType("*/*");
            startActivityForResult(i, REQ_IMPORT);
        }));
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT);
        lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        bar.setLayoutParams(lp);
        return bar;
    }

    private LinearLayout buildLibBar() {
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.addView(actionButton("Load libs", () -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.setType("*/*");
            i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
            startActivityForResult(i, REQ_LIBS);
        }));
        bar.addView(actionButton("Run test", () -> runLib(TEST_LIB, false)));
        bar.addView(actionButton("Driver", this::showDriverDialog));
        bar.addView(actionButton("START", () -> runLib(GAME_LIB, true)));
        bar.addView(actionButton("Log", this::showRunLog));
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT);
        lp.gravity = Gravity.CENTER;
        bar.setLayoutParams(lp);
        return bar;
    }

    private File libDir() { return new File(getFilesDir(), "applib"); }
    private File runLog() { return new File(getFilesDir(), "run.log"); }

    private void runLib(String name, boolean needsGame) {
        if (!nativeLoaded) return;
        if (libImportRunning) {
            showStatus("[app-lib] Load libs still copying -- wait for "
                    + "\"loaded\" status, then START (old lib would run)");
            return;
        }
        File lib = new File(libDir(), name);
        if (!lib.isFile()) {
            showStatus("[app-lib] " + name + " not loaded yet: use Load libs");
            return;
        }
        if (needsGame && Build.VERSION.SDK_INT >= 30
                && !Environment.isExternalStorageManager()) {
            showStatus("[app-lib] allow \"All files access\", then press Run game again");
            startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.parse("package:" + getPackageName())));
            return;
        }
        String gameDir = getSharedPreferences("dmc5", MODE_PRIVATE)
                .getString("game_dir", GAME_DIR);
        File cxx = new File(libDir(), CXX_LIB);
        String result = nativeRunApp(lib.getAbsolutePath(),
                cxx.isFile() ? cxx.getAbsolutePath() : "",
                needsGame ? gameDir : "", runLog().getAbsolutePath());
        if ("started".equals(result)) {
            libStarted = true;
            if (needsGame) {
                gameStarted = true;
                if (actionBar != null) actionBar.setVisibility(android.view.View.GONE);
                if (libBar != null) libBar.setVisibility(android.view.View.GONE);
            }
            if (logButton != null) {
                logButton.setVisibility(android.view.View.VISIBLE);
                logButton.bringToFront();
            }
        }
        showStatus("[app-lib] " + name + ": " + result
                + " (LOG button top-right)");
    }

    // ---- Custom GPU driver (Turnip zip via libadrenotools).
    // Stock Adreno 825 black-screens DMC5 (17 pipeline -13 fails);
    // a user-picked Turnip A8xx zip is extracted to internal
    // gpu_drivers/custom (dlopen from shared storage is blocked),
    // meta.json libraryName names the .so, native probes it and
    // hands its vkGetInstanceProcAddr to DXVK. Fail = stock.
    private File driverDir() { return new File(getFilesDir(), "gpu_drivers/custom"); }

    private void applySavedGpuDriver() {
        if (!nativeLoaded) return;
        android.content.SharedPreferences prefs =
                getSharedPreferences("dmc5", MODE_PRIVATE);
        String mode = prefs.getString("gpu_driver_mode", "system");
        String result = nativeSetGpuDriver(mode,
                driverDir().getAbsolutePath(),
                prefs.getString("gpu_driver_lib", ""),
                prefs.getString("gpu_driver_name", "Custom"));
        appendCrash("gpu_driver_apply " + result);
        Log.i(TAG, "[gpu-driver] " + result);
    }

    private void showDriverDialog() {
        android.content.SharedPreferences prefs =
                getSharedPreferences("dmc5", MODE_PRIVATE);
        String current = "custom".equals(prefs.getString("gpu_driver_mode", "system"))
                ? prefs.getString("gpu_driver_name", "Custom") : "System (stock)";
        new AlertDialog.Builder(this)
                .setTitle("GPU driver: " + current)
                .setMessage("Stock Adreno black-screens this game. Pick a "
                        + "Turnip A8xx driver zip (meta.json + .so), then "
                        + "START. Changing driver after START needs an "
                        + "app restart.")
                .setPositiveButton("Custom zip...", (d, w) -> {
                    Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                    i.setType("*/*");
                    startActivityForResult(i, REQ_DRIVER);
                })
                .setNeutralButton("System", (d, w) -> {
                    prefs.edit().putString("gpu_driver_mode", "system").apply();
                    applySavedGpuDriver();
                    showStatus("[gpu-driver] System (stock) selected");
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void importDriverZip(Uri uri) {
        File dir = driverDir();
        try {
            deleteRecursively(dir);
            dir.mkdirs();
            String libraryName = null, driverName = null, firstSo = null;
            try (InputStream raw = getContentResolver().openInputStream(uri);
                 ZipInputStream zip = new ZipInputStream(raw)) {
                ZipEntry entry;
                byte[] buf = new byte[1 << 16];
                while ((entry = zip.getNextEntry()) != null) {
                    String name = new File(entry.getName()).getName();
                    if (entry.isDirectory() || name.isEmpty()) continue;
                    if (name.equals("meta.json")) {
                        java.io.ByteArrayOutputStream bos =
                                new java.io.ByteArrayOutputStream();
                        for (int n; (n = zip.read(buf)) > 0; ) bos.write(buf, 0, n);
                        String meta = bos.toString("UTF-8");
                        libraryName = jsonString(meta, "libraryName");
                        driverName = jsonString(meta, "name");
                        continue;
                    }
                    if (!name.endsWith(".so")) continue;
                    if (firstSo == null) firstSo = name;
                    File out = new File(dir, name);
                    try (OutputStream os = new FileOutputStream(out)) {
                        for (int n; (n = zip.read(buf)) > 0; ) os.write(buf, 0, n);
                    }
                    out.setReadable(true, false);
                }
            }
            String lib = libraryName != null ? libraryName : firstSo;
            if (lib == null || !new File(dir, lib).isFile())
                throw new IOException("zip has no driver .so (meta.json libraryName="
                        + libraryName + ")");
            String name = driverName != null ? driverName : lib;
            getSharedPreferences("dmc5", MODE_PRIVATE).edit()
                    .putString("gpu_driver_mode", "custom")
                    .putString("gpu_driver_lib", lib)
                    .putString("gpu_driver_name", name)
                    .apply();
            handler.post(() -> {
                applySavedGpuDriver();
                showStatus("[gpu-driver] " + name + " selected; press START");
            });
        } catch (Exception e) {
            appendCrash("gpu_driver_import FAIL " + e);
            showStatus("[gpu-driver] import FAIL: " + e
                    + " (stock driver still active)");
        }
    }

    private static String jsonString(String json, String key) {
        java.util.regex.Matcher m = java.util.regex.Pattern
                .compile("\"" + key + "\"\\s*:\\s*\"([^\"]+)\"").matcher(json);
        return m.find() ? m.group(1) : null;
    }

    private static void deleteRecursively(File f) {
        if (f.isDirectory()) {
            File[] kids = f.listFiles();
            if (kids != null) for (File k : kids) deleteRecursively(k);
        }
        f.delete();
    }

    private void importLibs(List<Uri> uris) {
        libImportRunning = true;
        try {
            importLibsInner(uris);
        } finally {
            libImportRunning = false;
        }
    }

    private void importLibsInner(List<Uri> uris) {
        StringBuilder done = new StringBuilder();
        File dir = libDir();
        dir.mkdirs();
        for (Uri uri : uris) {
            String name = null;
            long expectSize = -1;
            try (Cursor c = getContentResolver().query(uri,
                    new String[]{OpenableColumns.DISPLAY_NAME,
                            OpenableColumns.SIZE}, null, null, null)) {
                if (c != null && c.moveToFirst()) {
                    name = c.getString(0);
                    if (!c.isNull(1)) expectSize = c.getLong(1);
                }
            }
            if (GEN_LIB.equals(name)) name = GAME_LIB; // Termux alias
            if (!GAME_LIB.equals(name) && !TEST_LIB.equals(name) && !CXX_LIB.equals(name)) {
                done.append("skipped ").append(name).append("; ");
                continue;
            }
            // Write beside, then rename: a loaded library is never overwritten.
            File tmp = new File(dir, name + ".tmp");
            try (InputStream in = getContentResolver().openInputStream(uri);
                 OutputStream out = new FileOutputStream(tmp)) {
                byte[] buf = new byte[1 << 16];
                for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            } catch (IOException | RuntimeException e) {
                tmp.delete();
                done.append("FAIL ").append(name).append(": ").append(e).append("; ");
                continue;
            }
            if (expectSize >= 0 && tmp.length() != expectSize) {
                long got = tmp.length();
                tmp.delete();
                done.append("FAIL ").append(name).append(": copied ")
                        .append(got).append(" of ")
                        .append(expectSize).append(" bytes; ");
                continue;
            }
            tmp.setReadOnly();
            File dst = new File(dir, name);
            done.append(tmp.renameTo(dst) ? "loaded " : "FAIL rename ")
                    .append(name).append(" (").append(dst.length()).append(" bytes); ");
        }
        showStatus("[app-lib] " + done + "-- copy done, START now");
    }


    // Always visible, even after START hides the action/lib bars: the
    // run log must stay reachable while the screen is still black.
    private Button buildLogButton() {
        Button b = new Button(this);
        b.setText("LOG");
        b.setTextSize(12);
        b.setAlpha(0.85f);
        b.setOnClickListener(v -> showRunLog());
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT);
        lp.gravity = Gravity.TOP | Gravity.END;
        lp.setMargins(0, 8, 8, 0);
        b.setLayoutParams(lp);
        return b;
    }

    private static String readTail(File f, int maxBytes) {
        try (RandomAccessFile raf = new RandomAccessFile(f, "r")) {
            long start = Math.max(0, raf.length() - maxBytes);
            byte[] data = new byte[(int) (raf.length() - start)];
            raf.seek(start);
            raf.readFully(data);
            return new String(data, StandardCharsets.UTF_8);
        } catch (IOException e) {
            return "";
        }
    }

    private static long fieldValue(String line, String key) {
        int at = line.indexOf(" " + key + "=");
        if (at < 0) return -1;
        int i = at + key.length() + 2;
        long v = 0;
        boolean any = false;
        while (i < line.length() && Character.isDigit(line.charAt(i))) {
            v = v * 10 + (line.charAt(i) - '0');
            i++; any = true;
        }
        return any ? v : -1;
    }

    // Live milestone for the status line, parsed from the library's own
    // run.log (the game library has its own runtime copy, so the shell's
    // native counters cannot see it). Black screen + this line says how
    // far init actually got: presents/shader/draw, or the fault line.
    private String milestoneStatus() {
        File f = runLog();
        if (!f.isFile()) return libStarted ? "log: waiting for first write"
                : "";
        long size = f.length();
        String tail = readTail(f, 131072);
        String milestone = null, alert = null, lastCheckpoint = null;
        long bridgePresents = -1;
        for (String line : tail.split("\n")) {
            if (line.contains("milestone_summary")) milestone = line;
            if (line.contains("dxvk_bridge Present count="))
                bridgePresents = fieldValue(line, "count");
            if (line.contains("checkpoint")) lastCheckpoint = line;
            if (line.contains("app_fault") || line.contains("app_crash")
                    || line.contains("java_crash")
                    || line.contains("prev_session_died")
                    || line.contains("prev_exit")
                    || line.contains("guest_exit")
                    || line.contains("apptest RESULT")
                    || line.contains("unresolved")
                    || line.contains("FATAL"))
                alert = line;
        }
        StringBuilder out = new StringBuilder();
        if (milestone != null) {
            long presents = Math.max(fieldValue(milestone, "presents"),
                    bridgePresents);
            hudPresents = presents;
            out.append("presents=").append(presents)
               .append(" shader=").append(fieldValue(milestone, "shader"))
               .append(" draw=").append(fieldValue(milestone, "draw"))
               .append(" clear=").append(fieldValue(milestone, "clear"))
               .append(" om_rt=").append(fieldValue(milestone, "om_rt"))
               .append(" viewport=").append(fieldValue(milestone, "viewport"));
        } else if (bridgePresents >= 0) {
            hudPresents = bridgePresents;
            out.append("presents=").append(bridgePresents);
        } else {
            out.append("waiting for first milestone");
            if (lastCheckpoint != null)
                out.append("; last: ").append(truncate(lastCheckpoint, 110));
        }
        out.append("  log=").append(size / 1024).append("KB");
        if (alert != null) out.append("\n").append(truncate(alert, 140));
        return out.toString();
    }

    // One-line simple HUD: FPS (presents delta over the 1s tick),
    // process CPU % of one core (/proc/self/stat utime+stime,
    // USER_HZ=100 on Android; >100% = multi-thread), GPU busy %
    // from kgsl sysfs when readable, battery temperature from
    // BatteryManager. Any unreadable source shows "--".
    private String hudText() {
        long now = System.currentTimeMillis();
        String fps = "--";
        // Live native counter, NOT log-parsed milestone presents
        // (those print every 60 presents: 0,0,0,60 spike = fake).
        long p = nativeLoaded ? nativePresentCount() : -1;
        if (p >= 0 && hudLastPresents >= 0 && p >= hudLastPresents
                && now > hudLastPresentsAt) {
            double v = (p - hudLastPresents) * 1000.0
                    / (now - hudLastPresentsAt);
            fps = String.format(java.util.Locale.US, "%.1f", v);
        }
        if (p >= 0) { hudLastPresents = p; hudLastPresentsAt = now; }
        String cpu = "--";
        long ticks = procSelfCpuTicks();
        if (ticks >= 0 && hudLastCpuTicks >= 0 && ticks >= hudLastCpuTicks
                && now > hudLastCpuAt) {
            // % of ALL cores (0-100), not % of one core: 286%
            // read as fake to the user. ticks are 1/100s.
            int cores = Math.max(1,
                    Runtime.getRuntime().availableProcessors());
            double v = (ticks - hudLastCpuTicks) * 1000.0
                    / (now - hudLastCpuAt) / cores;
            if (v > 100) v = 100;
            cpu = String.format(java.util.Locale.US, "%.0f%%", v);
        }
        if (ticks >= 0) { hudLastCpuTicks = ticks; hudLastCpuAt = now; }
        int gpu = gpuBusyPercent();
        String gpuText = gpu >= 0 ? gpu + "%" : "--";
        String batt = "--";
        try {
            Intent bi = registerReceiver(null,
                    new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
            if (bi != null) {
                int t = bi.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1);
                if (t > 0) batt = String.format(java.util.Locale.US,
                        "%.1f°C", t / 10.0);
            }
        } catch (Exception ignored) { }
        return "FPS " + fps + "  CPU " + cpu + "  GPU " + gpuText
                + "  Batt " + batt;
    }

    private static long procSelfCpuTicks() {
        try {
            String s = new String(java.nio.file.Files.readAllBytes(
                    java.nio.file.Paths.get("/proc/self/stat")),
                    StandardCharsets.UTF_8);
            int close = s.lastIndexOf(')');
            if (close < 0) return -1;
            String[] f = s.substring(close + 2).split(" ");
            // f[0]=state(field3); utime=field14 -> f[11], stime -> f[12]
            return Long.parseLong(f[11]) + Long.parseLong(f[12]);
        } catch (Exception e) {
            return -1;
        }
    }

    private static boolean hudGpuLogged = false;
    private static long hudGpuBusyPrev = -1, hudGpuTotalPrev = -1;
    private int gpuBusyPercent() {
        // Primary: Rise/Shadow KGSL memstore sampler (native shell),
        // proven on this device; sysfs below is fallback only
        // (blocked for apps on Adreno 825 - that is why GPU read
        // failed before).
        try {
            int v = nativeGpuBusyPercent();
            if (v >= 0 && v <= 100) {
                if (!hudGpuLogged) { hudGpuLogged = true;
                    appendCrash("hud_gpu_source=kgsl_memstore_rise_shadow"); }
                return v;
            }
        } catch (Throwable ignored) { }
        // gpubusy = "<busy> <total>" cumulative; % from delta.
        try {
            String s = new String(java.nio.file.Files.readAllBytes(
                    java.nio.file.Paths.get(
                        "/sys/class/kgsl/kgsl-3d0/gpubusy")),
                    StandardCharsets.UTF_8).trim();
            String[] f = s.split("\\s+");
            long busy = Long.parseLong(f[0]);
            long total = Long.parseLong(f[1]);
            int v = -1;
            if (hudGpuTotalPrev >= 0 && total > hudGpuTotalPrev
                    && busy >= hudGpuBusyPrev)
                v = (int) Math.round(100.0 * (busy - hudGpuBusyPrev)
                        / (total - hudGpuTotalPrev));
            hudGpuBusyPrev = busy; hudGpuTotalPrev = total;
            if (!hudGpuLogged) { hudGpuLogged = true;
                appendCrash("hud_gpu_source=kgsl_gpubusy"); }
            if (v >= 0 && v <= 100) return v;
            if (v > 100) return 100;
        } catch (Exception ignored) { }
        String[] paths = {
            "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",
            "/sys/class/kgsl/kgsl-3d0/devfreq/gpu_load",
            "/sys/class/kgsl/kgsl-3d0/devfreq/load",
            "/sys/kernel/gpu/gpu_busy",
            "/sys/devices/platform/soc@0/3d00000.qcom,kgsl-3d0/kgsl/kgsl-3d0/gpu_busy_percentage",
        };
        for (String path : paths) {
            try {
                String s = new String(java.nio.file.Files.readAllBytes(
                        java.nio.file.Paths.get(path)),
                        StandardCharsets.UTF_8).trim();
                int v = Integer.parseInt(s.split("\\s+")[0].replace("%", ""));
                if (v >= 0 && v <= 100) {
                    if (!hudGpuLogged) { hudGpuLogged = true;
                        appendCrash("hud_gpu_source=" + path); }
                    return v;
                }
            } catch (Exception ignored) { }
        }
        if (!hudGpuLogged) { hudGpuLogged = true;
            appendCrash("hud_gpu_source=unreadable_all_kgsl_paths"); }
        return -1;  // HUD shows GPU --, never a fake number
    }

    private static String truncate(String text, int max) {
        String t = text.trim();
        return t.length() <= max ? t : t.substring(0, max) + "...";
    }

    private File mirrorLogFile() {
        return new File(Environment.getExternalStoragePublicDirectory(
                Environment.DIRECTORY_DOWNLOADS), "dmc5-app/run.log");
    }

    // Mirror run.log to Download/dmc5-app/run.log (same folder the
    // Termux-built libs come from) so it can be grepped in Termux
    // without opening the app. Needs the All-files access START asks
    // for; silently skipped until then. Throttled, off the UI thread.
    private void mirrorLogMaybe() {
        if (mirrorRunning) return;
        if (Build.VERSION.SDK_INT >= 30
                && !Environment.isExternalStorageManager()) return;
        File src = runLog();
        if (!src.isFile()) return;
        long size = src.length();
        long now = System.currentTimeMillis();
        if (size == lastMirrorSize || now - lastMirrorAt < 5000) return;
        mirrorRunning = true;
        lastMirrorAt = now;
        new Thread(() -> {
            try {
                File dst = mirrorLogFile();
                dst.getParentFile().mkdirs();
                File tmp = new File(dst.getParentFile(), "run.log.tmp");
                copyFile(src, tmp);
                if (tmp.renameTo(dst)) lastMirrorSize = size;
                else tmp.delete();
                File crash = crashLog();
                if (crash.isFile()) copyFile(crash, new File(
                        dst.getParentFile(), "crash.log"));
                File prevLog = new File(runLog().getAbsolutePath()
                        + ".prev");
                if (prevLog.isFile()) copyFile(prevLog, new File(
                        dst.getParentFile(), "run.log.prev"));
            } catch (IOException | RuntimeException e) {
                Log.i(TAG, "[app-lib] log mirror: " + e);
            } finally {
                mirrorRunning = false;
            }
        }, "log-mirror").start();
    }

    private static void copyFile(File src, File dst) throws IOException {
        try (InputStream in = new FileInputStream(src);
             OutputStream out = new FileOutputStream(dst)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        }
    }

    private void startExportLog() {
        if (!runLog().isFile()) {
            showStatus("[app-lib] no run log yet to export");
            return;
        }
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "dmc5-run.log");
        startActivityForResult(i, REQ_EXPORT_LOG);
    }

    private void exportRunLog(Uri uri) {
        try (InputStream in = new FileInputStream(runLog());
             OutputStream out = getContentResolver().openOutputStream(uri)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            showStatus("[app-lib] run log exported ("
                    + runLog().length() / 1024 + "KB)");
        } catch (Exception e) {
            showStatus("[app-lib] log export FAILED: " + e);
        }
    }

    // Last 64 KB of the library's output, selectable and copyable. It
    // survives a crash: reopen the app and press LOG (top-right, always
    // visible). Export writes the full log to a file you pick; a copy
    // is also mirrored to Download/dmc5-app/run.log once All-files
    // access is granted.
    private void showRunLog() {
        File f = runLog();
        String text = (f.isFile() ? readTail(f, 65536) : "")
                + "\n--- crash.log ---\n"
                + (crashLog().isFile() ? readTail(crashLog(), 16384) : "(none)");
        if (text.isEmpty()) text = "(run log is empty)";
        final String shown = text;
        TextView view = new TextView(this);
        view.setText(shown);
        view.setTextSize(11);
        view.setTextIsSelectable(true);
        view.setPadding(24, 16, 24, 16);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(view);
        scroll.post(() -> scroll.fullScroll(android.view.View.FOCUS_DOWN));
        new AlertDialog.Builder(this)
                .setTitle("Run log (" + (f.isFile() ? f.length() / 1024 : 0)
                        + "KB, tail shown)")
                .setView(scroll)
                .setPositiveButton("Copy all", (d, w) ->
                        ((ClipboardManager) getSystemService(CLIPBOARD_SERVICE))
                                .setPrimaryClip(ClipData.newPlainText("dmc5 log", shown)))
                .setNeutralButton("Export", (d, w) -> startExportLog())
                .setNegativeButton("Close", null)
                .show();
    }

    private void showStatus(String text) {
        handler.post(() -> { if (statusView != null) statusView.setText(text); });
        Log.i(TAG, text);
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request == REQ_LIBS) {
            if (result != RESULT_OK || data == null) return;
            List<Uri> uris = new ArrayList<>();
            ClipData clip = data.getClipData();
            if (clip != null) {
                for (int i = 0; i < clip.getItemCount(); i++) uris.add(clip.getItemAt(i).getUri());
            } else if (data.getData() != null) {
                uris.add(data.getData());
            }
            new Thread(() -> importLibs(uris), "lib-import").start();
            return;
        }
        if (request == REQ_DRIVER) {
            if (result == RESULT_OK && data != null && data.getData() != null)
                new Thread(() -> importDriverZip(data.getData()),
                        "driver-import").start();
            return;
        }
        if (request == REQ_EXPORT_LOG) {
            if (result == RESULT_OK && data != null && data.getData() != null)
                new Thread(() -> exportRunLog(data.getData()),
                        "log-export").start();
            return;
        }
        if (result != RESULT_OK || data == null || data.getData() == null) {
            if (request >= REQ_FOLDER && request <= REQ_IMPORT)
                showStatus("[prepare-v1] selection cancelled");
            return;
        }
        Uri uri = data.getData();
        if (request == REQ_FOLDER) {
            try {
                getContentResolver().takePersistableUriPermission(uri,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } catch (SecurityException e) {
                Log.w(TAG, "[prepare-v1] persistable permission denied: " + e);
            }
            String docId = DocumentsContract.getTreeDocumentId(uri);
            if (docId != null && docId.startsWith("primary:"))
                getSharedPreferences("dmc5", MODE_PRIVATE).edit()
                    .putString("game_dir", "/storage/emulated/0/"
                            + docId.substring(8)).apply();
            showStatus("[prepare-v1] scanning your game folder + hashing exe…");
            new Thread(() -> scanGameFolder(uri), "prepare-scan").start();
        } else if (request == REQ_EXPORT) {
            new Thread(() -> exportSaves(uri), "save-export").start();
        } else if (request == REQ_IMPORT) {
            new Thread(() -> importSaves(uri), "save-import").start();
        }
    }

    private void scanGameFolder(Uri treeUri) {
        List<String> names = new ArrayList<>();
        List<Long> sizes = new ArrayList<>();
        String exeDocId = null;
        try {
            String rootId = DocumentsContract.getTreeDocumentId(treeUri);
            List<String[]> stack = new ArrayList<>();
            stack.add(new String[]{rootId, "0"});
            while (!stack.isEmpty()) {
                String[] cur = stack.remove(stack.size() - 1);
                int depth = Integer.parseInt(cur[1]);
                Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(
                        treeUri, cur[0]);
                try (Cursor c = getContentResolver().query(children,
                        new String[]{DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                                DocumentsContract.Document.COLUMN_SIZE,
                                DocumentsContract.Document.COLUMN_MIME_TYPE},
                        null, null, null)) {
                    while (c != null && c.moveToNext()) {
                        String docId = c.getString(0);
                        String name = c.getString(1);
                        long size = c.isNull(2) ? 0 : c.getLong(2);
                        String mime = c.getString(3);
                        if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                            if (depth < 2)
                                stack.add(new String[]{docId,
                                        String.valueOf(depth + 1)});
                        } else if (name != null) {
                            names.add(name);
                            sizes.add(size);
                            if (name.equalsIgnoreCase("DevilMayCry5.exe"))
                                exeDocId = docId;
                        }
                    }
                }
            }
        } catch (Exception e) {
            showStatus("[prepare-v1] folder scan FAILED: " + e);
            return;
        }
        String sha = "";
        if (exeDocId != null) {
            try {
                Uri exeUri = DocumentsContract.buildDocumentUriUsingTree(
                        treeUri, exeDocId);
                MessageDigest md = MessageDigest.getInstance("SHA-256");
                try (InputStream in = getContentResolver().openInputStream(exeUri)) {
                    byte[] buf = new byte[1 << 16];
                    int n;
                    while (in != null && (n = in.read(buf)) > 0)
                        md.update(buf, 0, n);
                }
                StringBuilder sb = new StringBuilder();
                for (byte b : md.digest()) sb.append(String.format("%02x", b));
                sha = sb.toString();
            } catch (Exception e) {
                showStatus("[prepare-v1] exe hash FAILED: " + e);
                return;
            }
        }
        long[] sizeArr = new long[sizes.size()];
        for (int i = 0; i < sizes.size(); i++) sizeArr[i] = sizes.get(i);
        String verdict = nativeLoaded
                ? nativePrepareEvaluate(names.toArray(new String[0]), sizeArr, sha)
                : "[prepare-v1] native library NOT loaded";
        showStatus(verdict);
    }

    private void exportSaves(Uri uri) {
        try {
            File tmp = new File(getFilesDir(), "export.bundle");
            String status = nativeLoaded ? nativeSaveExport(tmp.getAbsolutePath())
                    : "[save-v1] native library NOT loaded";
            if (!status.contains("export ok")) { showStatus(status); return; }
            try (InputStream in = new FileInputStream(tmp);
                 OutputStream out = getContentResolver().openOutputStream(uri)) {
                byte[] buf = new byte[1 << 16];
                int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            }
            showStatus(status + " -> your chosen file");
        } catch (Exception e) {
            showStatus("[save-v1] export FAILED: " + e);
        }
    }

    private void importSaves(Uri uri) {
        try {
            File tmp = new File(getFilesDir(), "import.bundle");
            try (InputStream in = getContentResolver().openInputStream(uri);
                 OutputStream out = new FileOutputStream(tmp)) {
                byte[] buf = new byte[1 << 16];
                int n;
                while (in != null && (n = in.read(buf)) > 0) out.write(buf, 0, n);
            }
            showStatus(nativeLoaded ? nativeSaveImport(tmp.getAbsolutePath())
                    : "[save-v1] native library NOT loaded");
        } catch (Exception e) {
            showStatus("[save-v1] import FAILED: " + e);
        }
    }

    // ---- Raw Input device lifecycle (Phase C.8): notify the runtime
    // only on actual arrival/removal transitions, never per frame.
    private final InputManager.InputDeviceListener deviceListener =
            new InputManager.InputDeviceListener() {
        @Override public void onInputDeviceAdded(int id) {
            refreshDevices("added id=" + id);
        }
        @Override public void onInputDeviceRemoved(int id) {
            refreshDevices("removed id=" + id);
        }
        @Override public void onInputDeviceChanged(int id) {
            refreshDevices("changed id=" + id);
        }
    };

    private void refreshDevices(String why) {
        boolean kb = false, mouse = false, pad = false;
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual()) continue;
            int src = d.getSources();
            if ((src & InputDevice.SOURCE_KEYBOARD)
                    == InputDevice.SOURCE_KEYBOARD) kb = true;
            if ((src & InputDevice.SOURCE_MOUSE)
                    == InputDevice.SOURCE_MOUSE) mouse = true;
            if ((src & InputDevice.SOURCE_GAMEPAD)
                    == InputDevice.SOURCE_GAMEPAD
                    || (src & InputDevice.SOURCE_JOYSTICK)
                    == InputDevice.SOURCE_JOYSTICK) pad = true;
        }
        Log.i(TAG, "[input-v1] devices " + why + " keyboard=" + kb
                + " mouse=" + mouse + " gamepad=" + pad);
        if (!nativeLoaded) { devKeyboard = kb; devMouse = mouse; devGamepad = pad; return; }
        if (kb != devKeyboard) nativeOnDevicePresent(1, kb);    // RIM_TYPEKEYBOARD
        if (mouse != devMouse) nativeOnDevicePresent(0, mouse); // RIM_TYPEMOUSE
        if (pad != devGamepad) {
            nativeOnDevicePresent(2, pad);                      // RIM_TYPEHID
            if (!pad) { padButtons = 0; sendPadState(); }
        }
        devKeyboard = kb; devMouse = mouse; devGamepad = pad;
    }
}
