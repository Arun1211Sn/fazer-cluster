#!/usr/bin/env python3
"""
Listen for Fazer cluster telemetry and print it.

Doubles as executable documentation of the wire format: if this and the VHAL
ever disagree about the layout, this file is the one to check against
firmware/main/fzc_protocol.h.

Usage:
    fzc_listen.py              # listen on the broadcast port
    fzc_listen.py --raw        # also show the hex of each frame
"""
import argparse
import binascii
import socket
import struct
import sys
import time

PORT = 7701
MAGIC = 0x31435A46
FMT = "<IHHIIHHHBBII"          # 32 bytes, little-endian, packed
SIZE = struct.calcsize(FMT)
assert SIZE == 32, SIZE

FLAGS = [
    (0x0001, "IGN"), (0x0002, "RUN"), (0x0004, "NEUTRAL"), (0x0008, "GEAR_OK"),
    (0x0010, "TURN_L"), (0x0020, "TURN_R"), (0x0040, "HEAD"), (0x0080, "HIGH"),
    (0x0100, "SPD_OK"), (0x0200, "TACH_OK"), (0x0400, "FUEL_OK"),
    (0x0800, "UNCALIBRATED"),
]


def decode_flags(f):
    return ",".join(name for bit, name in FLAGS if f & bit) or "-"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=PORT)
    ap.add_argument("--raw", action="store_true")
    args = ap.parse_args()

    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("", args.port))
    print(f"listening on udp/{args.port} — ctrl-c to stop", file=sys.stderr)

    last_seq = None
    dropped = 0
    count = 0
    t0 = time.time()

    while True:
        data, addr = s.recvfrom(256)
        if len(data) != SIZE:
            print(f"! {len(data)} bytes from {addr[0]}, expected {SIZE}")
            continue

        (magic, ver, flags, seq, uptime, speed_cms, rpm, fuel10,
         gear, _rsv, odo_m, crc) = struct.unpack(FMT, data)

        if magic != MAGIC:
            print(f"! bad magic {magic:#x} from {addr[0]}")
            continue

        want = binascii.crc32(data[:28]) & 0xFFFFFFFF
        if want != crc:
            print(f"! crc {crc:#010x} != {want:#010x} seq={seq}")
            continue

        # Out-of-order and loss accounting. UDP gives no ordering guarantee, so
        # an older seq is discarded rather than treated as an error.
        if last_seq is not None:
            if seq <= last_seq:
                continue
            gap = seq - last_seq - 1
            if gap > 0:
                dropped += gap
        last_seq = seq
        count += 1

        gear_s = "?" if gear == 0xFF else ("N" if gear == 0 else str(gear))
        rate = count / max(time.time() - t0, 1e-6)
        print(f"seq={seq:<7} {speed_cms/100*3.6:6.1f} km/h  {rpm:5d} rpm  "
              f"gear={gear_s:<2} fuel={fuel10*10/1000:5.2f} L  odo={odo_m/1000:8.3f} km  "
              f"up={uptime/1000:7.1f}s  [{decode_flags(flags)}]  "
              f"rx={rate:4.1f}/s lost={dropped}")
        if args.raw:
            print("   ", data.hex())


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
