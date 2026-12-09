package com.lwmmic.bridge;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

/** Minimal status UI; connection setup is driven from the Mac over adb. */
public class MainActivity extends Activity {

    private static final int REQUEST_PERMISSIONS = 42;
    private TextView status;
    private TextView hint;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Runnable refresh = new Runnable() {
        @Override
        public void run() {
            status.setText(BridgeService.getStatusLine());
            handler.postDelayed(this, 500);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(buildUi());
        if (!hasCapturePermissions()) {
            requestPermissions();
        } else {
            BridgeService.start(this);
        }
        handler.post(refresh);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (hasCapturePermissions()) {
            BridgeService.start(this);
        }
    }

    @Override
    protected void onDestroy() {
        handler.removeCallbacks(refresh);
        super.onDestroy();
    }

    private ScrollView buildUi() {
        ScrollView scroll = new ScrollView(this);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (20 * getResources().getDisplayMetrics().density);
        root.setPadding(pad, pad, pad, pad);
        scroll.addView(root);

        TextView title = new TextView(this);
        title.setText("LWMMIC Bridge");
        title.setTextSize(24);
        title.setGravity(Gravity.START);
        root.addView(title);

        TextView subtitle = new TextView(this);
        subtitle.setText("USB / ADB camera + microphone + speaker\nv" + BridgeService.VERSION_NAME);
        subtitle.setTextSize(14);
        subtitle.setPadding(0, pad / 2, 0, pad);
        root.addView(subtitle);

        status = new TextView(this);
        status.setTextSize(16);
        status.setText("starting...");
        status.setPadding(0, pad, 0, pad);
        status.setTextIsSelectable(true);
        root.addView(status);

        hint = new TextView(this);
        hint.setText("Keep this screen open if possible. The Mac host installs, grants "
                + "permissions and starts this app automatically over adb. No Wi-Fi, "
                + "Bluetooth or USB tethering is used.");
        hint.setTextSize(13);
        hint.setPadding(0, 0, 0, pad);
        root.addView(hint);

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        Button restart = new Button(this);
        restart.setText("Restart bridge");
        restart.setOnClickListener(v -> {
            BridgeService.start(MainActivity.this);
            status.setText("restarting...");
        });
        buttons.addView(restart, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        Button stop = new Button(this);
        stop.setText("Stop");
        stop.setOnClickListener(v -> stopService(new android.content.Intent(
                MainActivity.this, BridgeService.class)));
        buttons.addView(stop, new LinearLayout.LayoutParams(0,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        root.addView(buttons);
        return scroll;
    }

    private boolean hasCapturePermissions() {
        return checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
                && checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                == PackageManager.PERMISSION_GRANTED;
    }

    private void requestPermissions() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            requestPermissions(new String[]{
                    Manifest.permission.CAMERA,
                    Manifest.permission.RECORD_AUDIO,
                    Manifest.permission.POST_NOTIFICATIONS}, REQUEST_PERMISSIONS);
        } else {
            requestPermissions(new String[]{
                    Manifest.permission.CAMERA,
                    Manifest.permission.RECORD_AUDIO}, REQUEST_PERMISSIONS);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions,
                                           int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQUEST_PERMISSIONS) {
            return;
        }
        if (hasCapturePermissions()) {
            BridgeService.start(this);
        } else {
            status.setText("Camera/microphone permission denied.\n"
                    + "Run `lwmmic setup` from the Mac or grant them in Settings.");
        }
    }
}
