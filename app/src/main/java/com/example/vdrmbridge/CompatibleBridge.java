
package com.example.vdrmbridge;

import android.content.Context;
import android.content.Intent;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Bundle;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.Handler;
import android.os.RemoteException;
import android.util.Log;

import java.io.IOException;

public final class CompatibleBridge {

    private static final String TAG = "vDRM-Compatible";

    private static final String PACKAGE =
            "com.example.vdrmbridge";

    private static final String ACTION =
            "com.example.vdrmbridge.COMPATIBLE_BRIDGE";

    private static final String BINDER_KEY =
            "vdrm_compatible_binder";

    private static final String BUNDLE_KEY =
            "vdrm_ipc";

    private static volatile boolean running = true;

    private static volatile boolean connectionIssued = false;

    private static Handler handler;
    private static Runnable publisher;

    private static String socketName;

    public static void main(String[] args) {

        try {
            socketName = args.length > 0
                    ? args[0]
                    : "vdrm_bridge_v1";

            Looper.prepareMainLooper();

            handler = new Handler(Looper.getMainLooper());

            ICompatibleBridge.Stub binder =
                    new ICompatibleBridge.Stub() {

                @Override
                public synchronized ParcelFileDescriptor getConnection()
                        throws RemoteException {

                    if (connectionIssued) {
                        throw new RemoteException(
                                "Producer connection already issued"
                        );
                    }

                    LocalSocket candidate = null;

                    try {
                        /*
                         * Create a NEW connection for this request.
                         */
                        candidate = new LocalSocket(
                                LocalSocket.SOCKET_SEQPACKET
                        );

                        candidate.connect(
                                new LocalSocketAddress(
                                        socketName,
                                        LocalSocketAddress.Namespace.ABSTRACT
                                )
                        );

                        Log.i(
                                TAG,
                                "Connected to daemon: " + socketName
                        );

                        /*
                         * Duplicate the connected socket FD.
                         * The returned PFD owns the duplicate.
                         */
                        ParcelFileDescriptor result =
                                ParcelFileDescriptor.dup(
                                        candidate.getFileDescriptor()
                                );

                        /*
                         * Stop publishing after successful handoff.
                         */
                        connectionIssued = true;

                        if (handler != null && publisher != null) {
                            handler.removeCallbacks(publisher);
                        }

                        Log.i(
                                TAG,
                                "Producer FD handed to APK"
                        );

                        return result;

                    } catch (IOException e) {

                        Log.e(
                                TAG,
                                "Producer connection failed",
                                e
                        );

                        throw new RemoteException(e.toString());

                    } finally {

                        /*
                         * Closing original LocalSocket does not close
                         * the duplicated FD returned through Binder.
                         */
                        if (candidate != null) {
                            try {
                                candidate.close();
                            } catch (IOException ignored) {}
                        }
                    }
                }
            };

            /*
             * Obtain Android system context.
             */
            Class<?> activityThread =
                    Class.forName("android.app.ActivityThread");

            Object thread = activityThread
                    .getMethod("systemMain")
                    .invoke(null);

            Context context = (Context) activityThread
                    .getMethod("getSystemContext")
                    .invoke(thread);

            /*
             * Publish Binder until APK obtains its connection.
             */
            publisher = new Runnable() {

                @Override
                public void run() {

                    if (!running || connectionIssued) {
                        return;
                    }

                    try {
                        Bundle bundle = new Bundle();

                        bundle.putBinder(
                                BINDER_KEY,
                                binder
                        );

                        Intent intent = new Intent(ACTION);

                        intent.setPackage(PACKAGE);

                        intent.putExtra(
                                BUNDLE_KEY,
                                bundle
                        );

                        context.sendBroadcast(intent);

                        Log.i(
                                TAG,
                                "Binder broadcast published"
                        );

                    } catch (Throwable t) {

                        Log.e(
                                TAG,
                                "Broadcast failed",
                                t
                        );
                    }

                    if (running && !connectionIssued) {
                        handler.postDelayed(this, 2000);
                    }
                }
            };

            Runtime.getRuntime().addShutdownHook(
                    new Thread(() -> {
                        running = false;

                        if (handler != null && publisher != null) {
                            handler.removeCallbacks(publisher);
                        }
                    })
            );

            handler.post(publisher);

            Log.i(TAG, "Compatible bridge ready");
            Log.i(TAG, "Socket: " + socketName);

            Looper.loop();

        } catch (Throwable t) {

            Log.e(
                    TAG,
                    "Bridge startup failed",
                    t
            );

            t.printStackTrace();
        }
    }
}
