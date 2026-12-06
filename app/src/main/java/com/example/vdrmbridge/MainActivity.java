package com.example.vdrmbridge;

import android.app.Activity;
import android.content.Intent;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Bundle;
import android.widget.Button;
import android.widget.EditText;
import android.widget.TextView;
import android.widget.Toast;

public class MainActivity extends Activity {
    private static final int REQ_MEDIA_PROJECTION = 2001;
    private static final String DEFAULT_SOCK = "/data/data/com.termux/files/usr/tmp/vdrm.sock";

    private MediaProjectionManager mpm;
    private EditText sockInput;
    private TextView statusText;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        android.widget.LinearLayout layout = new android.widget.LinearLayout(this);
        layout.setOrientation(android.widget.LinearLayout.VERTICAL);
        int pad = 48;
        layout.setPadding(pad, pad, pad, pad);

        statusText = new TextView(this);
        statusText.setText("vDRM Screen Bridge (MediaProjection -> /dev/dri/card0)");
        statusText.setTextSize(16f);
        layout.addView(statusText);

        sockInput = new EditText(this);
        sockInput.setText(DEFAULT_SOCK);
        sockInput.setSingleLine(true);
        layout.addView(sockInput);

        Button startBtn = new Button(this);
        startBtn.setText("Start Screen Capture");
        layout.addView(startBtn);

        Button stopBtn = new Button(this);
        stopBtn.setText("Stop Capture");
        layout.addView(stopBtn);

        setContentView(layout);

        mpm = (MediaProjectionManager) getSystemService(MEDIA_PROJECTION_SERVICE);

        startBtn.setOnClickListener(v -> {
            if (mpm != null) {
                Intent captureIntent = mpm.createScreenCaptureIntent();
                startActivityForResult(captureIntent, REQ_MEDIA_PROJECTION);
            }
        });

        stopBtn.setOnClickListener(v -> {
            stopService(new Intent(this, ScreenCaptureService.class));
            statusText.setText("Status: Stopped");
        });
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_MEDIA_PROJECTION) {
            if (resultCode == RESULT_OK && data != null) {
                String sockPath = sockInput.getText().toString().trim();
                if (sockPath.isEmpty()) sockPath = DEFAULT_SOCK;

                Intent svcIntent = new Intent(this, ScreenCaptureService.class);
                svcIntent.putExtra(ScreenCaptureService.EXTRA_RESULT_CODE, resultCode);
                svcIntent.putExtra(ScreenCaptureService.EXTRA_RESULT_DATA, data);
                svcIntent.putExtra(ScreenCaptureService.EXTRA_SOCK_PATH, sockPath);

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                    startForegroundService(svcIntent);
                } else {
                    startService(svcIntent);
                }
                statusText.setText("Status: Streaming to " + sockPath);
                Toast.makeText(this, "Capture started", Toast.LENGTH_SHORT).show();
            } else {
                statusText.setText("Status: Permission denied");
                Toast.makeText(this, "Screen capture permission denied", Toast.LENGTH_SHORT).show();
            }
        }
    }
}
