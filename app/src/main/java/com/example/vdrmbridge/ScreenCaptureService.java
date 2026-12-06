
package com.example.vdrmbridge;

import android.os.ParcelFileDescriptor;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.graphics.PixelFormat;
import android.media.ImageReader;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.WindowManager;

import java.nio.ByteBuffer;
import java.util.concurrent.atomic.AtomicBoolean;

public final class ScreenCaptureService extends Service {

    private static final String TAG = "vDRM-Capture";

    private static final String CHANNEL_ID = "vdrm_capture";
    private static final int NOTIFICATION_ID = 7401;

    private static final String EXTRA_RESULT_CODE = "result_code";
    private static final String EXTRA_RESULT_DATA = "result_data";

    private static final String EXTRA_PRODUCER_FD = "vdrm_producer_fd";

    private static final int IMAGE_FORMAT = PixelFormat.RGBA_8888;
    private static final int MAX_IMAGES = 3;

    private static final int MAX_DIMENSION = 8192;

    static {
        System.loadLibrary("screen_bridge");
    }

    private static ParcelFileDescriptor pendingProducerFd;

    public static synchronized void setPendingProducerFd(
            ParcelFileDescriptor fd) {

        if (pendingProducerFd != null) {
            try {
                pendingProducerFd.close();
            } catch (Exception ignored) {}
        }

        pendingProducerFd = fd;
    }

    private static synchronized ParcelFileDescriptor
    takePendingProducerFd() {

        ParcelFileDescriptor fd = pendingProducerFd;
        pendingProducerFd = null;
        return fd;
    }

    public static synchronized void clearPendingProducerFd() {

        if (pendingProducerFd != null) {
            try {
                pendingProducerFd.close();
            } catch (Exception ignored) {}

            pendingProducerFd = null;
        }
    }

    private MediaProjection mediaProjection;
    private VirtualDisplay virtualDisplay;
    private ImageReader imageReader;

    private HandlerThread captureThread;
    private Handler captureHandler;
    private final Handler mainHandler =
            new Handler(Looper.getMainLooper());

    private final AtomicBoolean running =
            new AtomicBoolean(false);

    private final AtomicBoolean producerConnected =
            new AtomicBoolean(false);

    private final Object frameLock = new Object();

    private int displayWidth;
    private int displayHeight;
    private int densityDpi;

    private long frameCount;
    private long droppedFrames;

    private boolean serviceStarted;

    private static native int nativeSetProducerFd(int fd);

    private static native void nativeDisconnectProducer();

    private static native boolean nativeSendRgbaFrame(
            ByteBuffer buffer,
            int width,
            int height,
            int rowStride,
            int pixelStride
    );

    private ParcelFileDescriptor getProducerFd(Intent intent) {
        if (Build.VERSION.SDK_INT >= 33) {
            return intent.getParcelableExtra(
                    EXTRA_PRODUCER_FD,
                    ParcelFileDescriptor.class
            );
        }

        return intent.getParcelableExtra(EXTRA_PRODUCER_FD);
    }

    public static Intent createStartIntent(
            Context context,
            int resultCode,
            Intent resultData
    ) {
        Intent intent = new Intent(
                context,
                ScreenCaptureService.class
        );

        intent.putExtra(EXTRA_RESULT_CODE, resultCode);
        intent.putExtra(EXTRA_RESULT_DATA, resultData);

        return intent;
    }

    @Override
    public void onCreate() {
        super.onCreate();

        createNotificationChannel();

        captureThread = new HandlerThread(
                "vdrm-capture-thread"
        );

        captureThread.start();

        captureHandler = new Handler(
                captureThread.getLooper()
        );

        Log.i(TAG, "Service created");
    }

    @Override
    public int onStartCommand(
            Intent intent,
            int flags,
            int startId
    ) {
        if (serviceStarted) {
            Log.w(TAG, "Capture service already initialized");
            return START_NOT_STICKY;
        }

        if (intent == null) {
            Log.e(TAG, "Missing start intent");
            stopSelf(startId);
            return START_NOT_STICKY;
        }

        int resultCode = intent.getIntExtra(
                EXTRA_RESULT_CODE,
                0
        );

        Intent resultData = getResultData(intent);

        if (resultData == null) {
            Log.e(TAG, "Missing MediaProjection result data");
            stopSelf(startId);
            return START_NOT_STICKY;
        }

        //ParcelFileDescriptor producerPfd = getProducerFd(intent);
        ParcelFileDescriptor producerPfd = takePendingProducerFd();

        if (producerPfd == null) {
            Log.e(TAG, "Missing vDRM producer file descriptor");
            stopSelf(startId);
            return START_NOT_STICKY;
        }

        try {
            startForegroundCompat();

            startCapture(resultCode, resultData, producerPfd);

            serviceStarted = true;

            Log.i(TAG, "Capture service started");

        } catch (Throwable e) {

            Log.e(TAG, "Capture startup failed", e);

            try {
                producerPfd.close();
            } catch (Throwable ignored) {}

            stopCapture();
            stopSelf(startId);
        }

        return START_NOT_STICKY;
    }

    private Intent getResultData(Intent intent) {

        if (Build.VERSION.SDK_INT >= 33) {
            return intent.getParcelableExtra(
                    EXTRA_RESULT_DATA,
                    Intent.class
            );
        }

        return intent.getParcelableExtra(
                EXTRA_RESULT_DATA
        );
    }

    private void startForegroundCompat() {

        Notification notification = buildNotification();

        if (Build.VERSION.SDK_INT >= 29) {

            startForeground(
                    NOTIFICATION_ID,
                    notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
            );

        } else {

            startForeground(
                    NOTIFICATION_ID,
                    notification
            );
        }
    }

    private Notification buildNotification() {

        Notification.Builder builder;

        if (Build.VERSION.SDK_INT >= 26) {

            builder = new Notification.Builder(
                    this,
                    CHANNEL_ID
            );

        } else {

            builder = new Notification.Builder(this);
        }

        builder.setContentTitle("vDRM Display Bridge")
                .setContentText("Android screen capture is active")
                .setSmallIcon(android.R.drawable.ic_menu_view)
                .setOngoing(true)
                .setCategory(Notification.CATEGORY_SERVICE);

        return builder.build();
    }

    private void createNotificationChannel() {

        if (Build.VERSION.SDK_INT < 26) {
            return;
        }

        NotificationManager manager =
                getSystemService(NotificationManager.class);

        if (manager == null) {
            return;
        }

        NotificationChannel channel =
                new NotificationChannel(
                        CHANNEL_ID,
                        "vDRM Screen Capture",
                        NotificationManager.IMPORTANCE_LOW
                );

        channel.setDescription(
                "Screen capture for the vDRM display bridge"
        );

        manager.createNotificationChannel(channel);
    }

    private void detectDisplaySize() {

        WindowManager windowManager =
                (WindowManager) getSystemService(
                        Context.WINDOW_SERVICE
                );

        if (windowManager == null) {
            throw new IllegalStateException(
                    "WindowManager unavailable"
            );
        }

        DisplayMetrics metrics = new DisplayMetrics();

        windowManager
                .getDefaultDisplay()
                .getRealMetrics(metrics);

        displayWidth = metrics.widthPixels;
        displayHeight = metrics.heightPixels;
        densityDpi = metrics.densityDpi;

        if (displayWidth <= 0
                || displayHeight <= 0
                || displayWidth > MAX_DIMENSION
                || displayHeight > MAX_DIMENSION) {

            throw new IllegalStateException(
                    "Invalid display dimensions: "
                            + displayWidth + "x" + displayHeight
            );
        }

        Log.i(
                TAG,
                "Display: "
                        + displayWidth + "x" + displayHeight
                        + " density=" + densityDpi
        );
    }

    private void startCapture(
            int resultCode,
            Intent resultData,
            ParcelFileDescriptor producerPfd
    ) {

        detectDisplaySize();

        MediaProjectionManager manager =
                (MediaProjectionManager) getSystemService(
                        Context.MEDIA_PROJECTION_SERVICE
                );

        if (manager == null) {
            throw new IllegalStateException(
                    "MediaProjectionManager unavailable"
            );
        }

        mediaProjection = manager.getMediaProjection(
                resultCode,
                resultData
        );

        if (mediaProjection == null) {
            throw new IllegalStateException(
                    "MediaProjection permission unavailable"
            );
        }

        mediaProjection.registerCallback(
                new MediaProjection.Callback() {

                    @Override
                    public void onStop() {

                        Log.w(
                                TAG,
                                "MediaProjection stopped by system"
                        );

                        mainHandler.post(() -> {
                            stopCapture();
                            stopSelf();
                        });
                    }

                },
                captureHandler
        );

/*
 * Adopt Binder-transferred producer socket.
 *
 * detachFd() transfers ownership of the descriptor.
 * nativeSetProducerFd() takes ownership of the raw FD.
 */
        int producerFd = producerPfd.detachFd();

        int connectResult = nativeSetProducerFd(producerFd);

        if (connectResult != 0) {
            throw new IllegalStateException(
                    "Producer FD adoption failed: " + connectResult
            );
        }

        producerConnected.set(true);

        Log.i(
                TAG,
                "Binder producer FD adopted successfully: " + producerFd
        );

        /*
         * Create ImageReader.
         */
        imageReader = ImageReader.newInstance(
                displayWidth,
                displayHeight,
                IMAGE_FORMAT,
                MAX_IMAGES
        );

        imageReader.setOnImageAvailableListener(
                this::onImageAvailable,
                captureHandler
        );

        /*
         * Enable callback processing before creating VirtualDisplay.
         */
        running.set(true);

        /*
         * Create Android virtual display.
         */
        virtualDisplay = mediaProjection.createVirtualDisplay(
                "vDRM-VirtualDisplay",
                displayWidth,
                displayHeight,
                densityDpi,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                imageReader.getSurface(),
                null,
                captureHandler
        );

        if (virtualDisplay == null) {

            running.set(false);

            throw new IllegalStateException(
                    "VirtualDisplay creation failed"
            );
        }

        Log.i(
                TAG,
                "Capture started: "
                        + displayWidth + "x" + displayHeight
        );
    }

    private void onImageAvailable(ImageReader reader) {

        if (!running.get()) {
            return;
        }

        synchronized (frameLock) {

            if (!running.get()) {
                return;
            }

            Image image = null;

            try {

                image = reader.acquireLatestImage();

                if (image == null) {
                    return;
                }

                Image.Plane[] planes = image.getPlanes();

                if (planes == null || planes.length == 0) {
                    droppedFrames++;
                    return;
                }

                Image.Plane plane = planes[0];

                ByteBuffer buffer = plane.getBuffer();

                if (buffer == null || !buffer.isDirect()) {
                    droppedFrames++;
                    return;
                }

                int width = image.getWidth();
                int height = image.getHeight();

                int rowStride = plane.getRowStride();
                int pixelStride = plane.getPixelStride();

                if (width <= 0
                        || height <= 0
                        || rowStride <= 0
                        || pixelStride <= 0) {

                    droppedFrames++;
                    return;
                }

                if (width > MAX_DIMENSION
                        || height > MAX_DIMENSION) {

                    droppedFrames++;
                    return;
                }

                long minimumRowBytes =
                        (long) width * pixelStride;

                long requiredBytes =
                        (long) rowStride * height;

                if (rowStride < minimumRowBytes
                        || requiredBytes > buffer.capacity()) {

                    droppedFrames++;

                    Log.w(
                            TAG,
                            "Invalid frame buffer: capacity="
                                    + buffer.capacity()
                                    + " required=" + requiredBytes
                    );

                    return;
                }

                /*
                 * Pass a direct duplicate to JNI.
                 * Native code must respect rowStride and pixelStride.
                 */
                ByteBuffer frameBuffer = buffer.duplicate();

                frameBuffer.clear();

                boolean sent = nativeSendRgbaFrame(
                        frameBuffer,
                        width,
                        height,
                        rowStride,
                        pixelStride
                );

                if (sent) {

                    frameCount++;

                    if ((frameCount % 120) == 0) {

                        Log.i(
                                TAG,
                                "Frames sent=" + frameCount
                                        + " dropped=" + droppedFrames
                        );
                    }

                } else {

                    droppedFrames++;
                }

            } catch (Throwable e) {

                droppedFrames++;

                Log.e(
                        TAG,
                        "Frame processing failed",
                        e
                );

            } finally {

                if (image != null) {
                    image.close();
                }
            }
        }
    }

    private void stopCapture() {

        synchronized (frameLock) {

            boolean wasRunning =
                    running.getAndSet(false);

            if (!wasRunning
                    && !producerConnected.get()
                    && mediaProjection == null
                    && virtualDisplay == null
                    && imageReader == null) {

                return;
            }

            Log.i(
                    TAG,
                    "Stopping capture. Frames="
                            + frameCount
                            + " dropped=" + droppedFrames
            );

            /*
             * Release VirtualDisplay.
             */
            if (virtualDisplay != null) {

                try {
                    virtualDisplay.release();
                } catch (Throwable e) {
                    Log.w(TAG, "VirtualDisplay release failed", e);
                }

                virtualDisplay = null;
            }

            /*
             * Stop ImageReader callbacks and release its surface.
             */
            if (imageReader != null) {

                try {
                    imageReader.setOnImageAvailableListener(
                            null,
                            null
                    );

                    imageReader.close();

                } catch (Throwable e) {

                    Log.w(TAG, "ImageReader close failed", e);
                }

                imageReader = null;
            }

            /*
             * Stop MediaProjection.
             */
            if (mediaProjection != null) {

                MediaProjection projection = mediaProjection;
                mediaProjection = null;

                try {
                    projection.stop();
                } catch (Throwable e) {
                    Log.w(TAG, "MediaProjection stop failed", e);
                }
            }

            /*
             * Disconnect native producer.
             */
            if (producerConnected.getAndSet(false)) {

                try {
                    nativeDisconnectProducer();

                } catch (Throwable e) {

                    Log.e(
                            TAG,
                            "Native producer disconnect failed",
                            e
                    );
                }
            }
        }
    }

    @Override
    public void onDestroy() {

        Log.i(TAG, "Destroying capture service");

        stopCapture();

        if (captureThread != null) {

            captureThread.quitSafely();

            try {

                captureThread.join(1500);

            } catch (InterruptedException e) {

                Thread.currentThread().interrupt();
            }

            captureThread = null;
            captureHandler = null;
        }

        stopForeground(true);

        serviceStarted = false;

        Log.i(TAG, "Capture service destroyed");

        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
