package dev.rinto02.dmc5recomp;

import android.app.Activity;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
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

    private TextView statusView;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private int padButtons = 0;
    private float padLx, padLy, padRx, padRy;

    private final Runnable statusTick = new Runnable() {
        @Override public void run() {
            if (statusView != null) {
                String nativeStatus = nativeLoaded ? nativeStatus() : "native library NOT loaded";
                statusView.setText(getString(R.string.shell_status) + "\n" + nativeStatus);
            }
            handler.postDelayed(this, 1000);
        }
    };

    private void lifecycle(String event) {
        Log.i(TAG, "[shell-v1] lifecycle " + event);
        if (nativeLoaded) nativeLifecycle(event);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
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
        }

        PackageManager pm = getPackageManager();
        boolean vulkanLevel = pm.hasSystemFeature(PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL);
        boolean vulkanVersion = pm.hasSystemFeature(PackageManager.FEATURE_VULKAN_HARDWARE_VERSION);
        Log.i(TAG, "[shell-v1] vulkan feature level=" + vulkanLevel
                + " version=" + vulkanVersion
                + (vulkanLevel ? "" : " (native fallback log expected)"));

        FrameLayout root = new FrameLayout(this);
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
        root.addView(statusView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT));
        setContentView(root);
        surfaceView.requestFocus();
    }

    @Override protected void onStart() { super.onStart(); lifecycle("onStart"); }

    @Override
    protected void onResume() {
        super.onResume();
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
        super.onPause();
    }

    @Override protected void onStop() { lifecycle("onStop"); super.onStop(); }
    @Override protected void onDestroy() { lifecycle("onDestroy"); super.onDestroy(); }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        lifecycle("onWindowFocusChanged focus=" + hasFocus);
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
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        lifecycle("surfaceChanged " + width + "x" + height + " format=" + format);
        if (nativeLoaded) nativeSurfaceChanged(width, height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        lifecycle("surfaceDestroyed");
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
            padLy = axis(event, MotionEvent.AXIS_Y);
            padRx = axis(event, MotionEvent.AXIS_Z);
            padRy = axis(event, MotionEvent.AXIS_RZ);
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
}
