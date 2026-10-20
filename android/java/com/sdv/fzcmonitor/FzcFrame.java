package com.sdv.fzcmonitor;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.zip.CRC32;

/**
 * One telemetry frame from the Fazer's ESP32.
 *
 * Mirrors firmware/main/fzc_protocol.h byte for byte. If the two ever diverge
 * this is the file to check against - a mismatched layout shows up as plausible
 * but wrong numbers on a cluster rather than as a parse error, which is much
 * harder to notice.
 */
final class FzcFrame {
    static final int SIZE = 32;
    static final int MAGIC = 0x31435A46;      // 'F','Z','C','1'

    static final int F_IGNITION     = 0x0001;
    static final int F_RUNNING      = 0x0002;
    static final int F_NEUTRAL      = 0x0004;
    static final int F_GEAR_OK      = 0x0008;
    static final int F_TURN_LEFT    = 0x0010;
    static final int F_TURN_RIGHT   = 0x0020;
    static final int F_HEADLIGHT    = 0x0040;
    static final int F_HIGH_BEAM    = 0x0080;
    static final int F_SPEED_VALID  = 0x0100;
    static final int F_TACHO_VALID  = 0x0200;
    static final int F_FUEL_VALID   = 0x0400;
    static final int F_UNCALIBRATED = 0x0800;

    static final int GEAR_UNKNOWN = 0xFF;

    int version, flags, rpm, gear;
    long seq, uptimeMs, odoM;
    float speedMps;
    int fuelMl;

    /** @return decoded frame, or null if it is not one of ours or is corrupt. */
    static FzcFrame parse(byte[] b, int len) {
        if (len != SIZE) return null;
        ByteBuffer bb = ByteBuffer.wrap(b, 0, len).order(ByteOrder.LITTLE_ENDIAN);
        FzcFrame f = new FzcFrame();
        if (bb.getInt() != MAGIC) return null;
        f.version  = bb.getShort() & 0xFFFF;
        f.flags    = bb.getShort() & 0xFFFF;
        f.seq      = bb.getInt() & 0xFFFFFFFFL;
        f.uptimeMs = bb.getInt() & 0xFFFFFFFFL;
        f.speedMps = (bb.getShort() & 0xFFFF) / 100.0f;
        f.rpm      = bb.getShort() & 0xFFFF;
        f.fuelMl   = (bb.getShort() & 0xFFFF) * 10;
        f.gear     = bb.get() & 0xFF;
        bb.get();                                  // reserved
        f.odoM     = bb.getInt() & 0xFFFFFFFFL;
        long want  = bb.getInt() & 0xFFFFFFFFL;

        CRC32 crc = new CRC32();
        crc.update(b, 0, SIZE - 4);
        if (crc.getValue() != want) return null;
        return f;
    }

    String gearText() {
        if (gear == GEAR_UNKNOWN) return "-";
        if (gear == 0) return "N";
        return Integer.toString(gear);
    }

    String flagsText() {
        StringBuilder s = new StringBuilder();
        if ((flags & F_IGNITION)   != 0) s.append("IGN ");
        if ((flags & F_RUNNING)    != 0) s.append("RUN ");
        if ((flags & F_NEUTRAL)    != 0) s.append("N ");
        if ((flags & F_TURN_LEFT)  != 0) s.append("<L ");
        if ((flags & F_TURN_RIGHT) != 0) s.append("R> ");
        if ((flags & F_HEADLIGHT)  != 0) s.append("HEAD ");
        if ((flags & F_HIGH_BEAM)  != 0) s.append("HIGH ");
        if ((flags & F_UNCALIBRATED) != 0) s.append("UNCAL ");
        return s.toString().trim();
    }

    /** A clear validity bit means the sensor is silent - which is not the same
     *  as a reading of zero, and must never be shown as one. */
    boolean speedValid() { return (flags & F_SPEED_VALID) != 0; }
    boolean tachoValid() { return (flags & F_TACHO_VALID) != 0; }
    boolean fuelValid()  { return (flags & F_FUEL_VALID)  != 0; }

    String csv() {
        return seq + "," + uptimeMs + "," + String.format("%.2f", speedMps) + "," + rpm
             + "," + fuelMl + "," + gearText() + "," + odoM + ",0x"
             + String.format("%04x", flags);
    }
}
