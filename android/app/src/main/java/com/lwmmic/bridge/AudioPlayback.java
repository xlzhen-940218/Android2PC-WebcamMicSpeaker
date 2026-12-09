package com.lwmmic.bridge;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.util.Log;

import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.TimeUnit;

/** Plays PC audio sent by the host on the phone speaker. */
final class AudioPlayback {

    private static final String TAG = "LWMMIC";

    private AudioTrack track;
    private Thread thread;
    private volatile boolean running;
    private final ArrayBlockingQueue<byte[]> queue = new ArrayBlockingQueue<>(40);

    void start(int sampleRate, int channels) throws Exception {
        if (channels != 1 && channels != 2) {
            throw new IllegalArgumentException("channels");
        }
        int channelMask = channels == 2
                ? AudioFormat.CHANNEL_OUT_STEREO
                : AudioFormat.CHANNEL_OUT_MONO;
        int min = AudioTrack.getMinBufferSize(sampleRate, channelMask,
                AudioFormat.ENCODING_PCM_16BIT);
        if (min <= 0) {
            throw new IllegalStateException("AudioTrack unsupported format: " + sampleRate);
        }
        int bufferSize = Math.max(min * 2, (sampleRate / 10) * channels * 2 * 2);
        AudioAttributes attrs = new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                .build();
        AudioFormat format = new AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(sampleRate)
                .setChannelMask(channelMask)
                .build();
        AudioTrack t = new AudioTrack.Builder()
                .setAudioAttributes(attrs)
                .setAudioFormat(format)
                .setBufferSizeInBytes(bufferSize)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                .build();
        if (t.getState() != AudioTrack.STATE_INITIALIZED) {
            t.release();
            throw new IllegalStateException("AudioTrack init failed");
        }
        track = t;
        running = true;
        t.play();
        thread = new Thread(this::writeLoop, "lwmmic-speaker");
        thread.setPriority(Thread.MAX_PRIORITY);
        thread.start();
        Log.i(TAG, "speaker started " + sampleRate + "Hz " + channels + "ch");
    }

    private void writeLoop() {
        AudioTrack t = track;
        while (running && t != null) {
            byte[] data;
            try {
                data = queue.poll(200, TimeUnit.MILLISECONDS);
            } catch (InterruptedException e) {
                break;
            }
            if (data == null || data.length == 0) {
                continue;
            }
            try {
                int off = 0;
                while (running && off < data.length) {
                    int wrote = t.write(data, off, data.length - off);
                    if (wrote <= 0) {
                        break;
                    }
                    off += wrote;
                }
            } catch (Throwable e) {
                if (running) {
                    Log.w(TAG, "speaker write failed", e);
                }
                break;
            }
        }
        Log.i(TAG, "speaker stopped");
    }

    void write(byte[] data) {
        if (!running || data.length == 0) {
            return;
        }
        byte[] copy = new byte[data.length];
        System.arraycopy(data, 0, copy, 0, data.length);
        if (!queue.offer(copy)) {
            queue.poll();
            queue.offer(copy);
        }
    }

    void stop() {
        running = false;
        AudioTrack t = track;
        track = null;
        if (t != null) {
            try {
                t.pause();
                t.flush();
                t.stop();
            } catch (Throwable ignored) {
            }
            t.release();
        }
        Thread th = thread;
        thread = null;
        if (th != null) {
            try {
                th.join(500);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
        queue.clear();
    }
}
