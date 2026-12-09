package com.lwmmic.bridge;

import android.content.Context;
import android.os.SystemClock;
import android.util.Log;

import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Listens on 127.0.0.1:27183 (reachable only through `adb forward`), accepts one
 * host at a time, and multiplexes H.264 video, mic PCM and speaker PCM over a
 * single TCP connection with strict backpressure handling.
 */
public final class BridgeServer {

    public interface Listener {
        void onStatus(String status);
    }

    private static final String TAG = "LWMMIC";
    private static final int PORT = Protocol.PORT;

    private final Context context;
    private final Listener listener;
    private volatile boolean running;
    private volatile ServerSocket serverSocket;
    private Thread acceptThread;
    private volatile Client client;
    private volatile String status = "stopped";

    public BridgeServer(Context context, Listener listener) {
        this.context = context.getApplicationContext();
        this.listener = listener;
    }

    public void start() {
        if (running) {
            return;
        }
        running = true;
        acceptThread = new Thread(this::acceptLoop, "lwmmic-accept");
        acceptThread.setDaemon(true);
        acceptThread.start();
    }

    public void stop() {
        running = false;
        ServerSocket ss = serverSocket;
        serverSocket = null;
        if (ss != null) {
            try {
                ss.close();
            } catch (IOException ignored) {
            }
        }
        Client c = client;
        client = null;
        if (c != null) {
            c.close();
        }
        setStatus("stopped");
    }

    public String describe() {
        Client c = client;
        if (c != null && c.alive) {
            return c.describe();
        }
        return status;
    }

    private void acceptLoop() {
        while (running) {
            try {
                ServerSocket ss = new ServerSocket();
                ss.setReuseAddress(true);
                ss.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), PORT), 1);
                serverSocket = ss;
                setStatus("ready on adb port " + PORT + " (USB only), waiting for host");
                while (running) {
                    Socket socket = ss.accept();
                    socket.setTcpNoDelay(true);
                    socket.setKeepAlive(true);
                    Client old = client;
                    if (old != null) {
                        old.close();
                    }
                    Client fresh = new Client(socket);
                    client = fresh;
                    fresh.start();
                }
            } catch (Throwable t) {
                if (running) {
                    Log.w(TAG, "accept loop error", t);
                    setStatus("socket error: " + t.getMessage());
                    sleep(500);
                }
            } finally {
                ServerSocket ss = serverSocket;
                serverSocket = null;
                if (ss != null) {
                    try {
                        ss.close();
                    } catch (IOException ignored) {
                    }
                }
            }
        }
    }

    private void setStatus(String s) {
        status = s;
        Log.i(TAG, s);
        try {
            listener.onStatus(s);
        } catch (Throwable ignored) {
        }
    }

    private static void sleep(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private final class Client {
        private final Socket socket;
        private DataInputStream in;
        private DataOutputStream out;
        private final Object outLock = new Object();
        private final AtomicInteger seq = new AtomicInteger(1);
        private final AtomicBoolean closed = new AtomicBoolean();
        private final OutQueue queue = new OutQueue();
        private volatile boolean alive;
        private Thread readerThread;
        private Thread senderThread;
        private CameraStream camera;
        private AudioCapture mic;
        private AudioPlayback speaker;
        private int width = 1280;
        private int height = 720;
        private int fps = 30;
        private volatile long videoSent;
        private volatile long micSent;

        Client(Socket socket) {
            this.socket = socket;
        }

        void start() {
            readerThread = new Thread(this::run, "lwmmic-client");
            readerThread.setDaemon(true);
            readerThread.start();
        }

        private void run() {
            try {
                socket.setSoTimeout(7000);
                in = new DataInputStream(new BufferedInputStream(socket.getInputStream(), 128 * 1024));
                out = new DataOutputStream(new BufferedOutputStream(socket.getOutputStream(), 128 * 1024));

                Wire.Msg hello = Wire.read(in);
                if (hello.type != Protocol.HELLO) {
                    throw new IOException("expected HELLO, got " + hello.type);
                }
                JSONObject cfg = new JSONObject(new String(hello.data, StandardCharsets.UTF_8));
                int reqW = align(cfg.optInt("width", 1280));
                int reqH = align(cfg.optInt("height", 720));
                int reqFps = clamp(cfg.optInt("fps", 30), 10, 60);
                int bitrate = clamp(cfg.optInt("bitrate", 6_000_000), 500_000, 20_000_000);
                String facing = cfg.optString("camera", "back");
                int micRate = cfg.optInt("mic_rate", 48000);
                int micCh = cfg.optInt("mic_channels", 1);
                int spkRate = cfg.optInt("speaker_rate", 48000);
                int spkCh = cfg.optInt("speaker_channels", 2);
                if (micRate != 48000) {
                    micRate = 48000;
                }
                if (micCh != 1 && micCh != 2) {
                    micCh = 1;
                }
                if (spkRate != 48000) {
                    spkRate = 48000;
                }
                if (spkCh != 1 && spkCh != 2) {
                    spkCh = 2;
                }

                setStatus("host connected, starting camera/mic...");
                speaker = new AudioPlayback();
                speaker.start(spkRate, spkCh);

                camera = new CameraStream(context);
                CameraStream.Config actual = camera.start(reqW, reqH, reqFps, bitrate, facing,
                        new CameraStream.Sink() {
                            @Override
                            public void onVideo(byte[] data, int len, long ptsUs, boolean keyframe) {
                                queue.offerVideo(new OutFrame(Protocol.VIDEO,
                                        keyframe ? Protocol.FLAG_KEYFRAME : 0, ptsUs, data));
                            }

                            @Override
                            public void onError(String message) {
                                Log.e(TAG, "camera sink error: " + message);
                                new Thread(() -> fail("camera: " + message, null),
                                        "lwmmic-fail").start();
                            }
                        });
                width = actual.width;
                height = actual.height;
                fps = actual.fps;

                mic = new AudioCapture();
                mic.start(micRate, micCh, (data, len, ptsUs) -> {
                    queue.offerMic(new OutFrame(Protocol.AUDIO_MIC, 0, ptsUs, data));
                });

                JSONObject ack = new JSONObject();
                ack.put("app", BridgeService.VERSION_NAME);
                ack.put("sdk", android.os.Build.VERSION.SDK_INT);
                ack.put("width", width);
                ack.put("height", height);
                ack.put("fps", fps);
                ack.put("camera", facing);
                ack.put("camera_id", actual.cameraId);
                ack.put("mic_rate", micRate);
                ack.put("mic_channels", micCh);
                ack.put("speaker_rate", spkRate);
                ack.put("speaker_channels", spkCh);
                ack.put("rotate", cfg.optInt("rotate", 0));
                send(Protocol.HELLO_ACK, 0, 0, ack.toString().getBytes(StandardCharsets.UTF_8));

                socket.setSoTimeout(12000);
                alive = true;
                senderThread = new Thread(this::sendLoop, "lwmmic-sender");
                senderThread.setDaemon(true);
                senderThread.start();
                setStatus(describe());
                readLoop();
            } catch (SocketTimeoutException e) {
                fail("handshake or heartbeat timeout", e);
            } catch (Throwable t) {
                fail(t.getMessage() == null ? t.toString() : t.getMessage(), t);
            }
        }

        private void readLoop() throws IOException {
            while (alive && !closed.get()) {
                Wire.Msg msg;
                try {
                    msg = Wire.read(in);
                } catch (SocketTimeoutException e) {
                    fail("heartbeat timeout (host sent no PING for 12s)", e);
                    return;
                }
                switch (msg.type) {
                    case Protocol.PING:
                        queue.offerControl(new OutFrame(Protocol.PONG, 0, 0, EMPTY));
                        break;
                    case Protocol.PONG:
                        break;
                    case Protocol.AUDIO_SPEAKER:
                        AudioPlayback p = speaker;
                        if (p != null) {
                            p.write(msg.data);
                        }
                        break;
                    case Protocol.KEYFRAME_REQUEST:
                        CameraStream c = camera;
                        if (c != null) {
                            c.requestKeyframe();
                        }
                        break;
                    case Protocol.BYE:
                        close();
                        return;
                    default:
                        Log.w(TAG, "ignoring message type " + msg.type);
                        break;
                }
            }
        }

        private void sendLoop() {
            long lastStats = SystemClock.elapsedRealtime();
            long lastVideo = 0;
            long lastMic = 0;
            while (alive && !closed.get()) {
                OutFrame frame;
                try {
                    frame = queue.take(200);
                } catch (InterruptedException e) {
                    return;
                }
                if (frame != null) {
                    try {
                        send(frame.type, frame.flags, frame.ptsUs, frame.data);
                        if (frame.type == Protocol.VIDEO) {
                            videoSent++;
                        } else if (frame.type == Protocol.AUDIO_MIC) {
                            micSent++;
                        }
                    } catch (IOException e) {
                        fail("send failed: " + e.getMessage(), e);
                        return;
                    }
                }
                long now = SystemClock.elapsedRealtime();
                if (now - lastStats >= 2000) {
                    long dt = Math.max(1, now - lastStats);
                    int outFps = (int) (((videoSent - lastVideo) * 1000L) / dt);
                    int outMic = (int) (((micSent - lastMic) * 1000L) / dt);
                    lastVideo = videoSent;
                    lastMic = micSent;
                    lastStats = now;
                    try {
                        JSONObject stats = new JSONObject();
                        stats.put("video_sent", videoSent);
                        stats.put("video_dropped", queue.videoDroppedTotal());
                        stats.put("mic_sent", micSent);
                        stats.put("mic_dropped", queue.micDroppedTotal());
                        stats.put("out_fps", outFps);
                        stats.put("out_mic_hz", outMic);
                        send(Protocol.STATS, 0, 0,
                                stats.toString().getBytes(StandardCharsets.UTF_8));
                    } catch (Throwable ignored) {
                    }
                    setStatus(describe());
                }
            }
        }

        private void send(int type, int flags, long ptsUs, byte[] data) throws IOException {
            synchronized (outLock) {
                if (out == null) {
                    throw new IOException("closed");
                }
                Wire.write(out, type, flags, seq.getAndIncrement(), ptsUs, data);
                out.flush();
            }
        }

        private void fail(String why, Throwable t) {
            if (closed.get()) {
                return;
            }
            Log.w(TAG, "connection failed: " + why, t);
            try {
                JSONObject err = new JSONObject();
                err.put("message", why);
                if (out != null) {
                    send(Protocol.ERROR, 0, 0,
                            err.toString().getBytes(StandardCharsets.UTF_8));
                }
            } catch (Throwable ignored) {
            }
            close();
        }

        void close() {
            if (!closed.compareAndSet(false, true)) {
                return;
            }
            alive = false;
            queue.wake();
            try {
                socket.close();
            } catch (IOException ignored) {
            }
            CameraStream c = camera;
            camera = null;
            if (c != null) {
                c.stop();
            }
            AudioCapture m = mic;
            mic = null;
            if (m != null) {
                m.stop();
            }
            AudioPlayback p = speaker;
            speaker = null;
            if (p != null) {
                p.stop();
            }
            if (BridgeServer.this.client == this) {
                BridgeServer.this.client = null;
                setStatus("host disconnected; ready on adb port " + PORT);
            }
        }

        String describe() {
            if (!alive) {
                return "connecting...";
            }
            return "streaming " + width + "x" + height + "@" + fps
                    + " | video " + videoSent + " mic " + micSent
                    + " drops " + (queue.videoDroppedTotal() + queue.micDroppedTotal());
        }
    }

    private static final byte[] EMPTY = new byte[0];

    private static final class OutFrame {
        final int type;
        final int flags;
        final long ptsUs;
        final byte[] data;

        OutFrame(int type, int flags, long ptsUs, byte[] data) {
            this.type = type;
            this.flags = flags;
            this.ptsUs = ptsUs;
            this.data = data;
        }
    }

    /** Priority queue: control > mic > video. Video/mic are bounded and drop oldest. */
    private static final class OutQueue {
        private final ArrayDeque<OutFrame> control = new ArrayDeque<>();
        private final ArrayDeque<OutFrame> mic = new ArrayDeque<>();
        private final ArrayDeque<OutFrame> video = new ArrayDeque<>();
        private long videoDroppedTotal;
        private long micDroppedTotal;

        synchronized void offerControl(OutFrame f) {
            if (control.size() >= 16) {
                control.poll();
            }
            control.add(f);
            notifyAll();
        }

        synchronized void offerMic(OutFrame f) {
            while (mic.size() >= 50) {
                mic.poll();
                micDroppedTotal++;
            }
            mic.add(f);
            notifyAll();
        }

        synchronized void offerVideo(OutFrame f) {
            while (video.size() >= 3) {
                video.poll();
                videoDroppedTotal++;
            }
            video.add(f);
            notifyAll();
        }

        synchronized OutFrame take(long timeoutMs) throws InterruptedException {
            long deadline = SystemClock.elapsedRealtime() + timeoutMs;
            while (true) {
                OutFrame f = control.poll();
                if (f == null) {
                    f = mic.poll();
                }
                if (f == null) {
                    f = video.poll();
                }
                if (f != null) {
                    return f;
                }
                long left = deadline - SystemClock.elapsedRealtime();
                if (left <= 0) {
                    return null;
                }
                wait(left);
            }
        }

        synchronized void clear() {
            control.clear();
            mic.clear();
            video.clear();
        }

        synchronized void wake() {
            notifyAll();
        }

        synchronized long videoDroppedTotal() {
            return videoDroppedTotal;
        }

        synchronized long micDroppedTotal() {
            return micDroppedTotal;
        }
    }

    private static int align(int v) {
        v = clamp(v, 320, 1920);
        return v & ~1;
    }

    private static int clamp(int v, int lo, int hi) {
        return Math.max(lo, Math.min(hi, v));
    }
}
