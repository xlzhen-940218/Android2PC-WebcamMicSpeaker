package com.lwmmic.bridge;

import android.content.Context;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Camera2 -> MediaCodec(H.264) pipeline writing Annex-B access units to a sink.
 * Fixed 30 fps, VBR, 2 second keyframe interval; parameter sets are prepended to
 * every keyframe so the host decoder can (re)start at any IDR.
 */
final class CameraStream {

    interface Sink {
        void onVideo(byte[] data, int len, long ptsUs, boolean keyframe);

        void onError(String message);
    }

    static final class Config {
        int width;
        int height;
        int fps;
        String cameraId;
    }

    private static final String TAG = "LWMMIC";
    private static final String MIME = "video/avc";

    private final Context context;
    private final Object stateLock = new Object();

    private HandlerThread handlerThread;
    private Handler handler;
    private CameraDevice device;
    private CameraCaptureSession session;
    private MediaCodec codec;
    private Surface inputSurface;

    private volatile boolean running;
    private Sink sink;
    private byte[] parameterSets;
    private int width;
    private int height;
    private int fps;
    private String cameraId;

    CameraStream(Context context) {
        this.context = context.getApplicationContext();
    }

    Config start(int reqWidth, int reqHeight, int reqFps, int bitrate, String facing, Sink sink)
            throws Exception {
        this.sink = sink;
        this.running = true;
        handlerThread = new HandlerThread("lwmmic-camera");
        handlerThread.start();
        handler = new Handler(handlerThread.getLooper());

        try {
            CameraManager manager = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
            if (manager == null) {
                throw new IOException("no camera service");
            }
            cameraId = chooseCamera(manager, facing);
            if (cameraId == null) {
                throw new IOException("no camera available");
            }
            CameraCharacteristics chars = manager.getCameraCharacteristics(cameraId);
            StreamConfigurationMap map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            if (map == null) {
                throw new IOException("camera has no stream configuration");
            }
            Size[] sizes = map.getOutputSizes(MediaCodec.class);
            if (sizes == null || sizes.length == 0) {
                sizes = map.getOutputSizes(android.graphics.SurfaceTexture.class);
            }
            Size size = chooseSize(sizes, reqWidth, reqHeight);
            width = size.getWidth();
            height = size.getHeight();
            fps = clamp(reqFps, 10, 60);
            Range<Integer> fpsRange = chooseFpsRange(
                    chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES), fps);

            MediaFormat format = MediaFormat.createVideoFormat(MIME, width, height);
            format.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                    MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            format.setInteger(MediaFormat.KEY_BIT_RATE, clamp(bitrate, 500_000, 20_000_000));
            format.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
            format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2);

            codec = MediaCodec.createEncoderByType(MIME);
            codec.setCallback(codecCallback, handler);
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            inputSurface = codec.createInputSurface();
            codec.start();

            openCameraBlocking(manager, cameraId);
            createSessionBlocking(chars, fpsRange);

            Config config = new Config();
            config.width = width;
            config.height = height;
            config.fps = fps;
            config.cameraId = cameraId;
            Log.i(TAG, "camera " + cameraId + " " + width + "x" + height + "@" + fps
                    + " fpsRange=" + fpsRange);
            return config;
        } catch (Throwable t) {
            Log.e(TAG, "camera start failed", t);
            stop();
            throw t;
        }
    }

    private void openCameraBlocking(CameraManager manager, String id) throws Exception {
        String last = "timeout";
        for (int attempt = 0; attempt < 3 && running; attempt++) {
            final CountDownLatch latch = new CountDownLatch(1);
            final AtomicReference<String> error = new AtomicReference<>();
            manager.openCamera(id, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    synchronized (stateLock) {
                        if (!running) {
                            camera.close();
                        } else {
                            device = camera;
                        }
                    }
                    latch.countDown();
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                    camera.close();
                    error.compareAndSet(null, "camera disconnected");
                    latch.countDown();
                }

                @Override
                public void onError(CameraDevice camera, int code) {
                    camera.close();
                    error.compareAndSet(null, "camera error " + code);
                    latch.countDown();
                }
            }, handler);
            boolean done = latch.await(7, TimeUnit.SECONDS);
            if (!done) {
                error.compareAndSet(null, "camera open timeout");
            }
            if (error.get() == null && device != null) {
                return;
            }
            last = error.get() == null ? "timeout" : error.get();
            synchronized (stateLock) {
                if (device != null) {
                    device.close();
                    device = null;
                }
            }
            Log.w(TAG, "camera open attempt " + (attempt + 1) + " failed: " + last);
            Thread.sleep(500);
        }
        throw new IOException("cannot open camera: " + last);
    }

    private void createSessionBlocking(CameraCharacteristics chars, Range<Integer> fpsRange)
            throws Exception {
        final CountDownLatch latch = new CountDownLatch(1);
        final AtomicReference<Throwable> error = new AtomicReference<>();
        final int afMode = chooseAfMode(chars);
        final boolean stabilization = supportsVideoStabilization(chars);

        device.createCaptureSession(Collections.singletonList(inputSurface),
                new CameraCaptureSession.StateCallback() {
                    @Override
                    public void onConfigured(CameraCaptureSession newSession) {
                        synchronized (stateLock) {
                            if (!running) {
                                newSession.close();
                                latch.countDown();
                                return;
                            }
                            session = newSession;
                        }
                        try {
                            CaptureRequest.Builder builder =
                                    device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                            builder.addTarget(inputSurface);
                            builder.set(CaptureRequest.CONTROL_AE_MODE,
                                    CaptureRequest.CONTROL_AE_MODE_ON);
                            builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fpsRange);
                            if (afMode >= 0) {
                                builder.set(CaptureRequest.CONTROL_AF_MODE, afMode);
                            }
                            builder.set(CaptureRequest.CONTROL_AWB_MODE,
                                    CaptureRequest.CONTROL_AWB_MODE_AUTO);
                            if (stabilization) {
                                builder.set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE,
                                        CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_ON);
                            }
                            newSession.setRepeatingRequest(builder.build(), null, handler);
                        } catch (Throwable t) {
                            error.compareAndSet(null, t);
                        }
                        latch.countDown();
                    }

                    @Override
                    public void onConfigureFailed(CameraCaptureSession newSession) {
                        error.compareAndSet(null, new IOException("capture session configure failed"));
                        latch.countDown();
                    }
                }, handler);

        if (!latch.await(7, TimeUnit.SECONDS)) {
            error.compareAndSet(null, new IOException("capture session timeout"));
        }
        Throwable t = error.get();
        if (t != null) {
            throw new IOException("capture session failed: " + t, t);
        }
    }

    private final MediaCodec.Callback codecCallback = new MediaCodec.Callback() {
        @Override
        public void onInputBufferAvailable(MediaCodec codec, int index) {
            // Surface input, no software input buffers.
        }

        @Override
        public void onOutputBufferAvailable(MediaCodec codec, int index,
                                            MediaCodec.BufferInfo info) {
            try {
                ByteBuffer buffer = codec.getOutputBuffer(index);
                if (buffer == null) {
                    return;
                }
                if (info.size > 0) {
                    byte[] data = new byte[info.size];
                    buffer.position(info.offset);
                    buffer.limit(info.offset + info.size);
                    buffer.get(data);
                    handleEncoded(data, info.flags, info.presentationTimeUs);
                }
            } catch (Throwable t) {
                if (running) {
                    Log.w(TAG, "codec output failed", t);
                }
            } finally {
                try {
                    codec.releaseOutputBuffer(index, false);
                } catch (Throwable ignored) {
                }
            }
        }

        @Override
        public void onError(MediaCodec codec, MediaCodec.CodecException e) {
            if (running) {
                Log.e(TAG, "codec error", e);
                Sink s = sink;
                if (s != null) {
                    s.onError("encoder: " + e.getMessage());
                }
            }
        }

        @Override
        public void onOutputFormatChanged(MediaCodec codec, MediaFormat format) {
            try {
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                appendBuffer(out, format.getByteBuffer("csd-0"));
                appendBuffer(out, format.getByteBuffer("csd-1"));
                if (out.size() > 0) {
                    parameterSets = out.toByteArray();
                    Log.i(TAG, "encoder parameter sets " + parameterSets.length + " bytes");
                }
            } catch (Throwable ignored) {
            }
        }
    };

    private void handleEncoded(byte[] data, int flags, long ptsUs) {
        boolean config = (flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
        boolean keyframe = (flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
        if (config) {
            byte[] ps = extractParameterSets(data);
            if (ps != null) {
                parameterSets = ps;
            }
            if (!keyframe) {
                return;
            }
        }
        byte[] payload = data;
        if (keyframe && parameterSets != null && parameterSets.length > 0) {
            payload = new byte[parameterSets.length + data.length];
            System.arraycopy(parameterSets, 0, payload, 0, parameterSets.length);
            System.arraycopy(data, 0, payload, parameterSets.length, data.length);
        }
        Sink s = sink;
        if (s != null && running) {
            s.onVideo(payload, payload.length, ptsUs, keyframe);
        }
    }

    private static void appendBuffer(ByteArrayOutputStream out, ByteBuffer buffer) {
        if (buffer == null) {
            return;
        }
        ByteBuffer copy = buffer.duplicate();
        byte[] tmp = new byte[copy.remaining()];
        copy.get(tmp);
        out.write(tmp, 0, tmp.length);
    }

    /** Keeps only SPS(7)/PPS(8) NAL units, each with a 3-byte start code. */
    private static byte[] extractParameterSets(byte[] data) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        int i = 0;
        while (i + 3 < data.length) {
            int startCodeLen = 0;
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                startCodeLen = 3;
            } else if (i + 4 < data.length && data[i] == 0 && data[i + 1] == 0
                    && data[i + 2] == 0 && data[i + 3] == 1) {
                startCodeLen = 4;
            }
            if (startCodeLen == 0) {
                i++;
                continue;
            }
            int nalStart = i + startCodeLen;
            int next = findStartCode(data, nalStart + 1);
            if (nalStart < data.length) {
                int type = data[nalStart] & 0x1F;
                if (type == 7 || type == 8) {
                    out.write(0);
                    out.write(0);
                    out.write(1);
                    out.write(data, nalStart, next - nalStart);
                }
            }
            i = next;
        }
        return out.size() == 0 ? null : out.toByteArray();
    }

    private static int findStartCode(byte[] data, int from) {
        for (int i = from; i + 2 < data.length; i++) {
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                return i;
            }
        }
        return data.length;
    }

    void requestKeyframe() {
        MediaCodec c = codec;
        if (c == null) {
            return;
        }
        try {
            Bundle params = new Bundle();
            params.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
            c.setParameters(params);
        } catch (Throwable t) {
            Log.w(TAG, "keyframe request failed", t);
        }
    }

    void stop() {
        running = false;
        synchronized (stateLock) {
            if (session != null) {
                try {
                    session.close();
                } catch (Throwable ignored) {
                }
                session = null;
            }
            if (device != null) {
                device.close();
                device = null;
            }
        }
        if (codec != null) {
            try {
                codec.stop();
            } catch (Throwable ignored) {
            }
            codec.release();
            codec = null;
        }
        if (inputSurface != null) {
            inputSurface.release();
            inputSurface = null;
        }
        if (handlerThread != null) {
            handlerThread.quitSafely();
            handlerThread = null;
        }
        handler = null;
        Log.i(TAG, "camera stopped");
    }

    private static String chooseCamera(CameraManager manager, String facing) throws CameraAccessException {
        String fallback = null;
        for (String id : manager.getCameraIdList()) {
            CameraCharacteristics c = manager.getCameraCharacteristics(id);
            Integer lens = c.get(CameraCharacteristics.LENS_FACING);
            if (fallback == null) {
                fallback = id;
            }
            if (lens == null) {
                continue;
            }
            if ("front".equals(facing) && lens == CameraCharacteristics.LENS_FACING_FRONT) {
                return id;
            }
            if ("back".equals(facing) && lens == CameraCharacteristics.LENS_FACING_BACK) {
                return id;
            }
        }
        return fallback;
    }

    private static Size chooseSize(Size[] sizes, int reqW, int reqH) {
        if (sizes == null || sizes.length == 0) {
            return new Size(reqW, reqH);
        }
        Size best = null;
        long bestCost = Long.MAX_VALUE;
        long reqArea = (long) reqW * reqH;
        for (Size s : sizes) {
            if (s.getWidth() < 320 || s.getHeight() < 240) {
                continue;
            }
            if (s.getWidth() > 1920 || s.getHeight() > 1080) {
                continue;
            }
            long aspect = Math.abs((long) s.getWidth() * reqH - (long) reqW * s.getHeight());
            long area = Math.abs((long) s.getWidth() * s.getHeight() - reqArea);
            long cost = aspect * 1000 + area / 1000;
            if (cost < bestCost) {
                bestCost = cost;
                best = s;
            }
        }
        if (best == null) {
            best = sizes[0];
        }
        return best;
    }

    private static Range<Integer> chooseFpsRange(Range<Integer>[] ranges, int fps) {
        if (ranges == null || ranges.length == 0) {
            return new Range<>(fps, fps);
        }
        Range<Integer> best = null;
        int bestScore = Integer.MAX_VALUE;
        for (Range<Integer> r : ranges) {
            int upper = r.getUpper();
            int lower = r.getLower();
            int score;
            if (upper == fps && lower == fps) {
                score = 0;
            } else if (lower <= fps && upper >= fps) {
                score = 1000 + (upper - lower);
            } else {
                score = 10000 + Math.abs(upper - fps);
            }
            if (score < bestScore) {
                bestScore = score;
                best = r;
            }
        }
        return best;
    }

    private static int chooseAfMode(CameraCharacteristics chars) {
        int[] modes = chars.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
        if (modes == null) {
            return -1;
        }
        for (int m : modes) {
            if (m == CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO) {
                return m;
            }
        }
        for (int m : modes) {
            if (m == CaptureRequest.CONTROL_AF_MODE_AUTO) {
                return m;
            }
        }
        return -1;
    }

    private static boolean supportsVideoStabilization(CameraCharacteristics chars) {
        int[] modes = chars.get(CameraCharacteristics.CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES);
        if (modes == null) {
            return false;
        }
        for (int m : modes) {
            if (m == CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_ON) {
                return true;
            }
        }
        return false;
    }

    private static int clamp(int v, int lo, int hi) {
        return Math.max(lo, Math.min(hi, v));
    }
}
