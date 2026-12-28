package dev.rinto02.dxvktest;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.os.Bundle;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.widget.FrameLayout;
import android.widget.TextView;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;

/** Runs the DXVK triangle and shows the result; tap the text to copy it. */
public class MainActivity extends Activity implements SurfaceHolder.Callback {
    static {
        System.loadLibrary("SDL3");
        System.loadLibrary("dxvk_dxgi");
        System.loadLibrary("dxvk_d3d11");
        System.loadLibrary("dxvktest");
    }
    private native String run(Surface surface, String logDir);
    private TextView text;
    private String previous;
    private boolean started;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        previous = read(new File(getFilesDir(), "steps.txt"), 30);
        new File(getFilesDir(), "steps.txt").delete();
        FrameLayout root = new FrameLayout(this);
        SurfaceView view = new SurfaceView(this);
        view.getHolder().addCallback(this);
        root.addView(view);
        text = new TextView(this);
        text.setTextSize(11);
        text.setTextColor(0xffffffff);
        text.setBackgroundColor(0x99000000);
        text.setPadding(24, 48, 24, 24);
        text.setText("running...\n\nlast run:\n" + previous);
        text.setOnClickListener(v -> ((ClipboardManager) getSystemService(CLIPBOARD_SERVICE))
                .setPrimaryClip(ClipData.newPlainText("dxvk", text.getText())));
        root.addView(text, new FrameLayout.LayoutParams(-1, -2));
        setContentView(root);
    }

    @Override public void surfaceCreated(SurfaceHolder h) {
        if (started) return;
        started = true;
        Surface s = h.getSurface();
        new Thread(() -> {
            String result = run(s, getFilesDir().getAbsolutePath());
            StringBuilder dxvk = new StringBuilder();
            File[] logs = getFilesDir().listFiles((d, n) -> n.endsWith(".log"));
            if (logs != null) for (File f : logs) dxvk.append(read(f, 25));
            runOnUiThread(() -> text.setText(result + "\n--- dxvk log ---\n" + dxvk));
        }).start();
    }
    @Override public void surfaceChanged(SurfaceHolder h, int f, int w, int he) {}
    @Override public void surfaceDestroyed(SurfaceHolder h) {}

    /** Errors, warnings and device lines, at most the last {@code max}. */
    private static String read(File f, int max) {
        java.util.ArrayDeque<String> q = new java.util.ArrayDeque<>();
        try (BufferedReader r = new BufferedReader(new FileReader(f))) {
            String line;
            while ((line = r.readLine()) != null) {
                if (f.getName().endsWith(".log") && !line.startsWith("err") && !line.startsWith("warn")
                        && !line.contains("Driver") && !line.contains("Adreno")) continue;
                q.add(line);
                if (q.size() > max) q.remove();
            }
        } catch (java.io.IOException e) { return ""; }
        return String.join("\n", q) + "\n";
    }
}
