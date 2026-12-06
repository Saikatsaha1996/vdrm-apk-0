
package com.example.vdrmbridge;

import android.app.Activity;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Bundle;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.util.Log;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

public class MainActivity extends Activity {

    private static final String TAG = "vDRM-Main";
    private static final int REQ_CAPTURE = 2001;

    private static final String ACTION =
            "com.example.vdrmbridge.COMPATIBLE_BRIDGE";

    private static final String EXTRA_BINDER =
            "vdrm_compatible_binder";

    private static final String EXTRA_PFD =
            "vdrm_producer_fd";

    private TextView status;
    private MediaProjectionManager projectionManager;

    private ICompatibleBridge compatibleBridge;
    private ParcelFileDescriptor producerFd;

    private boolean receiverRegistered = false;
    private boolean captureStarted = false;

    private final BroadcastReceiver bridgeReceiver =
            new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {

            if (!ACTION.equals(intent.getAction()))
                return;

            try {
                Bundle bundle = intent.getBundleExtra("vdrm_ipc");

                if (bundle == null) {
                    Log.e(TAG, "Binder bundle missing");
                    return;
                }

                bundle.setClassLoader(
                        ICompatibleBridge.class.getClassLoader());

                IBinder binder = bundle.getBinder(EXTRA_BINDER);

                if (binder == null) {
                    Log.e(TAG, "Compatible Binder missing");
                    return;
                }

                compatibleBridge =
                        ICompatibleBridge.Stub.asInterface(binder);

                Log.i(TAG, "Compatible Binder received");

                if (producerFd == null) {
                    acquireProducerConnection();
                }

            } catch (Throwable e) {
                Log.e(TAG, "Binder receive failed", e);
            }
        }
    };

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);

        Log.i(TAG, "MainActivity onCreate");

        projectionManager = (MediaProjectionManager)
                getSystemService(MEDIA_PROJECTION_SERVICE);

        buildUi();
        registerBridgeReceiver();
    }

    private void registerBridgeReceiver() {

        if (receiverRegistered)
            return;

        IntentFilter filter = new IntentFilter(ACTION);

        if (Build.VERSION.SDK_INT >= 33) {
            registerReceiver(
                    bridgeReceiver,
                    filter,
                    Context.RECEIVER_EXPORTED
            );
        } else {
            registerReceiver(bridgeReceiver, filter);
        }

        receiverRegistered = true;

        Log.i(TAG, "Compatible broadcast receiver registered");

        status.setText(
                "Waiting for vdrm-compatible Binder..."
        );
    }

    private void acquireProducerConnection() {

        if (compatibleBridge == null) {
            Log.w(TAG, "Compatible Binder not available");
            return;
        }

        try {
            ParcelFileDescriptor fd =
                    compatibleBridge.getConnection();

            if (fd == null) {
                Log.e(TAG, "getConnection returned null");
                return;
            }

            producerFd = fd;

            Log.i(TAG, "Producer socket FD acquired: "
                    + fd.getFd());

            status.setText(
                    "Compatible bridge connected.\n"
                    + "Producer socket ready."
            );

        } catch (Throwable e) {
            Log.e(TAG, "Cannot acquire producer FD", e);
            status.setText("Socket FD acquisition failed:\n" + e);
        }
    }

    private void buildUi() {

        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);

        int pad = (int) (20 * getResources()
                .getDisplayMetrics().density);

        layout.setPadding(pad, pad, pad, pad);

        status = new TextView(this);
        status.setText("vDRM Bridge\nWaiting for compatible bridge.");

        layout.addView(status);

        Button start = new Button(this);
        start.setText("Start Screen Capture");
        layout.addView(start);

        Button stop = new Button(this);
        stop.setText("Stop Capture");
        layout.addView(stop);

        setContentView(layout);

        start.setOnClickListener(v -> {
            Log.i(TAG, "Start button clicked");

            if (producerFd == null) {
                status.setText(
                        "Waiting for vdrm-compatible connection..."
                );
                Toast.makeText(
                        this,
                        "Start vdrm-compatible in Termux first",
                        Toast.LENGTH_LONG
                ).show();
                return;
            }

            startCapturePermission();
        });

        stop.setOnClickListener(v -> stopCapture());
    }

    private void startCapturePermission() {

        if (captureStarted) {
            status.setText("Capture already started");
            return;
        }

        if (projectionManager == null) {
            status.setText("MediaProjection unavailable");
            return;
        }

        try {
            status.setText("Requesting screen capture permission...");

            Intent intent =
                    projectionManager.createScreenCaptureIntent();

            startActivityForResult(intent, REQ_CAPTURE);

        } catch (Throwable e) {
            Log.e(TAG, "Cannot launch consent screen", e);
            status.setText("Permission request failed:\n" + e);
        }
    }

    @Override
    protected void onActivityResult(
            int requestCode,
            int resultCode,
            Intent data) {

        super.onActivityResult(requestCode, resultCode, data);

        if (requestCode != REQ_CAPTURE)
            return;

        if (resultCode != RESULT_OK || data == null) {
            status.setText("Screen capture permission denied");
            captureStarted = false;
            return;
        }

        if (producerFd == null) {
            status.setText("Producer socket FD unavailable");
            Log.e(TAG, "Cannot start capture without producer FD");
            return;
        }

        try {

            ParcelFileDescriptor serviceFd =
                    ParcelFileDescriptor.dup(
                            producerFd.getFileDescriptor()
                    );

            ScreenCaptureService.setPendingProducerFd(serviceFd);

            Intent serviceIntent =
                    ScreenCaptureService.createStartIntent(
                            this, resultCode, data
                    );

            try {
                if (Build.VERSION.SDK_INT >= 26) {
                    startForegroundService(serviceIntent);
                } else {
                    startService(serviceIntent);
                }

                producerFd.close();
                producerFd = null;

                captureStarted = true;

                status.setText(
                        "Permission granted.\nStarting capture service..."
                );

                Log.i(TAG, "Capture service started; FD handed off in-process");

            } catch (Throwable e) {
                ScreenCaptureService.clearPendingProducerFd();
                throw e;
            }

            captureStarted = true;

            status.setText(
                    "Permission granted.\n"
                    + "Starting capture service..."
            );

            Log.i(TAG, "Capture service started with producer FD");

        } catch (Throwable e) {
            captureStarted = false;
            Log.e(TAG, "Service launch failed", e);
            status.setText("Service launch failed:\n" + e);
        }
    }

    private void stopCapture() {

        stopService(new Intent(
                this, ScreenCaptureService.class));

        captureStarted = false;

        status.setText("Capture stopped");
    }

    @Override
    protected void onDestroy() {

        if (receiverRegistered) {
            unregisterReceiver(bridgeReceiver);
            receiverRegistered = false;
        }

        if (producerFd != null) {
            try {
                producerFd.close();
            } catch (Exception ignored) {}
            producerFd = null;
        }

        Log.i(TAG, "MainActivity onDestroy");
        super.onDestroy();
    }
}
