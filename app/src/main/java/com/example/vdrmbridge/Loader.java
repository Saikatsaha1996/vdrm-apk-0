
package com.example.vdrmbridge;

import android.util.Log;

public final class Loader {
    private static final String TAG = "vDRM-Loader";

    private static native int nativeStartBroker(String socketName);
    private static native void nativeStopBroker();

    public static void main(String[] args) {
        String lib = System.getenv("VDRM_NATIVE_LIB");
        String socket = "vdrm_bridge_v1";

        if (args.length > 0 && !args[0].isEmpty()) {
            socket = args[0];
        }

        try {
            if (lib == null || lib.isEmpty()) {
                throw new IllegalStateException(
                    "VDRM_NATIVE_LIB is not set"
                );
            }

            System.load(lib);
            Log.i(TAG, "Native library loaded: " + lib);

            int result = nativeStartBroker(socket);

            if (result != 0) {
                throw new IllegalStateException(
                    "Broker startup failed: " + result
                );
            }

            Log.i(TAG, "Broker started: " + socket);

            Runtime.getRuntime().addShutdownHook(
                new Thread(() -> {
                    try {
                        nativeStopBroker();
                    } catch (Throwable ignored) {
                    }
                })
            );

            synchronized (Loader.class) {
                Loader.class.wait();
            }

        } catch (Throwable e) {
            Log.e(TAG, "Loader failed", e);
            e.printStackTrace();
        }
    }
}
