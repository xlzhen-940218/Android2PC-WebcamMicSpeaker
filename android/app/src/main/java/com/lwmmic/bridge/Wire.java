package com.lwmmic.bridge;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;

/** Binary framing: magic/version/type/flags/len/seq/pts + payload, all big-endian. */
final class Wire {

    static final class Msg {
        int type;
        int flags;
        int seq;
        long ptsUs;
        byte[] data;

        Msg(int type, int flags, int seq, long ptsUs, byte[] data) {
            this.type = type;
            this.flags = flags;
            this.seq = seq;
            this.ptsUs = ptsUs;
            this.data = data;
        }
    }

    static Msg read(DataInputStream in) throws IOException {
        int magic = in.readInt();
        if (magic != Protocol.MAGIC) {
            throw new IOException("bad magic 0x" + Integer.toHexString(magic));
        }
        int version = in.readUnsignedByte();
        if (version != Protocol.VERSION) {
            throw new IOException("unsupported protocol version " + version);
        }
        int type = in.readUnsignedByte();
        int flags = in.readUnsignedShort();
        int len = in.readInt();
        int seq = in.readInt();
        long ptsUs = in.readLong();
        if (len < 0 || len > Protocol.MAX_PAYLOAD) {
            throw new IOException("bad payload length " + len);
        }
        byte[] data = new byte[len];
        in.readFully(data);
        return new Msg(type, flags, seq, ptsUs, data);
    }

    static void write(DataOutputStream out, int type, int flags, int seq, long ptsUs, byte[] data)
            throws IOException {
        out.writeInt(Protocol.MAGIC);
        out.writeByte(Protocol.VERSION);
        out.writeByte(type);
        out.writeShort(flags);
        out.writeInt(data.length);
        out.writeInt(seq);
        out.writeLong(ptsUs);
        out.write(data);
    }

    private Wire() {
    }
}
