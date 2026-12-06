package com.example.vdrmbridge;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.util.Log;

/** Termux app_process entry point. Runs under Termux UID, not the APK UID. */
public final class DaemonEntry {
    private static final String TAG = "vDRM-Daemon";
    private static final String ACTION_ACTIVITY =
            "com.example.vdrmbridge.MainActivity";
    private static volatile DaemonEntry instance;
    private static Handler handler;

    static {
        String nativePath = System.getenv("VDRM_NATIVE_LIB");

        if (nativePath != null && !nativePath.isEmpty()) {
            System.load(nativePath);
        } else {
            System.loadLibrary("screen_bridge");
        }
    }

    private final IBridgeBinder.Stub binder = new IBridgeBinder.Stub() {
        @Override public ParcelFileDescriptor socketPairFD() {
            int fd = nativeTakeSocket();
            if (fd < 0) {
                Log.e(TAG, "No pending socketpair endpoint");
                return null;
            }
            return ParcelFileDescriptor.adoptFd(fd);
        }
    };

    private DaemonEntry(String socketPath) {
        instance = this;
        if (!nativeStartBroker(socketPath)) {
            throw new IllegalStateException("native broker startup failed");
        }
        wakeApk();
    }

    public static void main(String[] args) {
        try {
            if (Looper.myLooper() == null) Looper.prepareMainLooper();
            handler = new Handler(Looper.getMainLooper());
            String path = args.length > 0 ? args[0] : null;
            if (path == null || path.isEmpty()) {
                throw new IllegalArgumentException("Pass VDRM_SOCK_PATH");
            }
            new DaemonEntry(path);
            Log.i(TAG, "Binder/socketpair broker ready at " + path);
            Looper.loop();
        } catch (Throwable t) {
            Log.e(TAG, "Daemon failed", t);
            t.printStackTrace();
        }
    }

    private void wakeApk() {
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object thread = at.getMethod("systemMain").invoke(null);
            Context context = (Context) at.getMethod("getSystemContext").invoke(thread);
            Bundle bundle = new Bundle();
            bundle.putBinder("vdrm_binder", binder);
            Intent intent = new Intent();
            intent.setClassName("com.example.vdrmbridge", ACTION_ACTIVITY);
            intent.putExtra("vdrm_ipc", bundle);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK |
                    Intent.FLAG_ACTIVITY_SINGLE_TOP |
                    Intent.FLAG_INCLUDE_STOPPED_PACKAGES);
            context.startActivity(intent);
        } catch (Throwable t) {
            Log.e(TAG, "Could not wake APK; open vDRM Bridge manually", t);
        }
    }

    private static native boolean nativeStartBroker(String socketPath);
    private static native int nativeTakeSocket();
}
