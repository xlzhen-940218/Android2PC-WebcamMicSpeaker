package com.lwmmic.bridge;

import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.MediaRecorder;
import android.util.Log;

/** 48 kHz PCM capture from the phone microphone. Frames are 20 ms. */
final class AudioCapture {

    interface Sink {
        void onAudio(byte[] data, int len, long ptsUs);
    }

    private static final String TAG = "LWMMIC";

    private AudioRecord record;
    private Thread thread;
    private volatile boolean running;
    private int sampleRate;
    private int channels;

    void start(int sampleRate, int channels, Sink sink) throws Exception {
        if (channels != 1 && channels != 2) {
            throw new IllegalArgumentException("channels");
        }
        if (sampleRate < 8000 || sampleRate > 96000) {
            throw new IllegalArgumentException("sampleRate");
        }
        this.sampleRate = sampleRate;
        this.channels = channels;
        int channelMask = channels == 2
                ? AudioFormat.CHANNEL_IN_STEREO
                : AudioFormat.CHANNEL_IN_MONO;
        int min = AudioRecord.getMinBufferSize(sampleRate, channelMask,
                AudioFormat.ENCODING_PCM_16BIT);
        if (min <= 0) {
            throw new IllegalStateException("AudioRecord unsupported format: " + sampleRate);
        }
        int frameBytes = (sampleRate / 50) * channels * 2; // 20 ms
        int bufferSize = Math.max(min * 2, frameBytes * 4);

        @SuppressWarnings("deprecation")
        AudioRecord r = new AudioRecord(MediaRecorder.AudioSource.MIC, sampleRate, channelMask,
                AudioFormat.ENCODING_PCM_16BIT, bufferSize);
        if (r.getState() != AudioRecord.STATE_INITIALIZED) {
            r.release();
            throw new IllegalStateException("AudioRecord init failed");
        }
        record = r;
        try {
            r.startRecording();
        } catch (Throwable t) {
            r.release();
            record = null;
            throw t;
        }
        if (r.getRecordingState() != AudioRecord.RECORDSTATE_RECORDING) {
            r.release();
            record = null;
            throw new IllegalStateException("AudioRecord did not start");
        }
        running = true;
        thread = new Thread(() -> readLoop(sink, frameBytes), "lwmmic-mic");
        thread.setPriority(Thread.MAX_PRIORITY);
        thread.start();
        Log.i(TAG, "mic started " + sampleRate + "Hz " + channels + "ch");
    }

    private void readLoop(Sink sink, int frameBytes) {
        AudioRecord r = record;
        byte[] buffer = new byte[frameBytes];
        long t0 = System.nanoTime();
        long samples = 0;
        while (running && r != null) {
            int n;
            try {
                n = r.read(buffer, 0, buffer.length);
            } catch (Throwable t) {
                if (running) {
                    Log.w(TAG, "mic read failed", t);
                }
                break;
            }
            if (n <= 0) {
                if (n == AudioRecord.ERROR_INVALID_OPERATION || n == AudioRecord.ERROR_BAD_VALUE) {
                    break;
                }
                continue;
            }
            byte[] copy = new byte[n];
            System.arraycopy(buffer, 0, copy, 0, n);
            long pts = t0 + (long) (samples * 1_000_000_000L / (sampleRate * channels));
            samples += n / 2;
            sink.onAudio(copy, n, pts);
        }
        Log.i(TAG, "mic stopped");
    }

    void stop() {
        running = false;
        AudioRecord r = record;
        record = null;
        if (r != null) {
            try {
                r.stop();
            } catch (Throwable ignored) {
            }
            r.release();
        }
        Thread t = thread;
        thread = null;
        if (t != null) {
            try {
                t.join(500);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
    }
}
