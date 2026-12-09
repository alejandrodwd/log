#!/usr/bin/env python3
"""Copy photos off the camera over the USB serial cable (the U5 / console port).

This is the slow fallback. The fast ways are pulling the SD card, or the second
USB-C port (U8), which shows the card as a normal drive.

Usage:
    python pull.py /dev/cu.usbmodemXXXX            # copy every photo not already here
    python pull.py /dev/cu.usbmodemXXXX IMG_0007.RAW
    python pull.py /dev/cu.usbmodemXXXX --ls       # just list what's on the card

Files land in ./photos/ (or --out DIR) and are checked against the camera's
CRC32 before being kept.
"""
import argparse
import base64
import os
import sys
import time
import zlib

import serial  # pip install pyserial (comes with the ESP-IDF python env)


def command(ser, text):
    ser.reset_input_buffer()
    ser.write((text + "\n").encode())


def read_line(ser, deadline):
    while time.time() < deadline:
        line = ser.readline()
        if line:
            return line.decode(errors="replace").rstrip("\r\n")
    raise TimeoutError("camera stopped answering")


def list_files(ser):
    command(ser, "ls")
    files = []
    deadline = time.time() + 10
    while True:
        line = read_line(ser, deadline)
        if line == "END_LS":
            return files
        parts = line.split()
        if len(parts) == 3 and parts[0] == "FILE":
            files.append((parts[1], int(parts[2])))


def get_file(ser, name, out_dir):
    command(ser, "get " + name)
    deadline = time.time() + 15
    while True:
        line = read_line(ser, deadline)
        if line.startswith("ERROR"):
            raise RuntimeError(line)
        if line.startswith("BEGIN_FILE "):
            size = int(line.split()[2])
            break
    t0 = time.time()
    data = bytearray()
    shown = -1
    while True:
        line = read_line(ser, time.time() + 10)
        if line.startswith("END_FILE "):
            crc = int(line.split()[1], 16)
            break
        if line and not line.startswith(("I (", "W (", "E (")):
            data += base64.b64decode(line)
            pct = len(data) * 100 // max(size, 1)
            if pct // 10 != shown // 10:
                shown = pct
                print(f"\r  {name}: {pct:3d}%", end="", flush=True)
    secs = time.time() - t0
    if len(data) != size or (zlib.crc32(data) & 0xFFFFFFFF) != crc:
        raise RuntimeError(f"{name}: transfer corrupted (got {len(data)} of {size} bytes)")
    path = os.path.join(out_dir, name)
    with open(path, "wb") as f:
        f.write(data)
    print(f"\r  {name}: {size} bytes in {secs:.1f} s ({size / secs / 1e3:.0f} kB/s), checksum OK")
    return path


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port")
    ap.add_argument("names", nargs="*", help="files to copy (default: all new ones)")
    ap.add_argument("--ls", action="store_true", help="only list the card")
    ap.add_argument("--out", default="photos", help="folder to save into (default ./photos)")
    args = ap.parse_args()

    ser = serial.Serial(args.port, 115200, timeout=1)
    time.sleep(0.2)
    files = list_files(ser)
    if args.ls:
        for name, size in files:
            print(f"{name}  {size} bytes")
        return
    os.makedirs(args.out, exist_ok=True)
    wanted = args.names or [n for n, _ in files if not os.path.exists(os.path.join(args.out, n))]
    if not wanted:
        print("Nothing new on the camera.")
    for name in wanted:
        get_file(ser, name, args.out)


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, TimeoutError) as e:
        sys.exit(f"error: {e}")
