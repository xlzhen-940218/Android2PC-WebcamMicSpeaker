package com.lwmmic.bridge;

/** Wire protocol constants shared by the Android app and the macOS host. */
final class Protocol {
    static final int PORT = 27183;
    static final int MAGIC = 0x4C574D4D; // "LWMM"
    static final int VERSION = 1;

    static final int HELLO = 1;
    static final int HELLO_ACK = 2;
    static final int VIDEO = 3;
    static final int AUDIO_MIC = 4;
    static final int AUDIO_SPEAKER = 5;
    static final int PING = 6;
    static final int PONG = 7;
    static final int KEYFRAME_REQUEST = 8;
    static final int STATS = 9;
    static final int BYE = 10;
    static final int ERROR = 11;

    static final int FLAG_KEYFRAME = 1;

    static final int MAX_PAYLOAD = 8 * 1024 * 1024;

    private Protocol() {
    }
}
