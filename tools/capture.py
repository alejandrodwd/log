#!/usr/bin/env python3
"""Receive a camera frame that the ESP32 prints over serial and save it as images.

Usage (in the terminal where you ran the ESP-IDF activate script):
    python capture.py /dev/cu.usbmodemXXXX

Then press RESET on the board. Output files (in the current folder):
    frame.raw             the exact bytes from the camera
    frame_gray.png        the raw sensor data as a grey image (Bayer pattern visible)
    frame_RGGB.png ...    colour previews, one per possible Bayer order;
                          open all four and keep the one with natural colours
"""
import base64
import re
import struct
import sys
import time
import zlib

B64 = re.compile(r"^[A-Za-z0-9+/=]+$")


def capture(port, baud=115200):
    import serial  # comes with the ESP-IDF python environment

    print(f"Waiting for a frame on {port} ... press RESET on the board now.")
    ser = None
    receiving = False
    meta = None
    chunks = []
    while True:
        try:
            if ser is None:
                ser = serial.Serial(port, baud, timeout=1)
            line = ser.readline().decode(errors="ignore").strip()
        except (serial.SerialException, OSError):
            # The USB port disappears briefly while the board resets.
            if ser is not None:
                try:
                    ser.close()
                except Exception:
                    pass
            ser = None
            time.sleep(0.3)
            continue

        if not line:
            continue
        if line.startswith("BEGIN_FRAME"):
            parts = line.split()
            try:
                meta = tuple(int(x) for x in parts[1:5])
            except ValueError:
                continue
            chunks = []
            receiving = True
            print(f"Receiving frame {meta[0]}x{meta[1]}, {meta[2]} bits per pixel ...")
        elif line.startswith("END_FRAME") and receiving:
            try:
                data = base64.b64decode("".join(chunks))
            except Exception as exc:  # corrupted transfer
                print("Transfer was corrupted:", exc, "- press RESET to try again.")
                receiving = False
                continue
            if len(data) != meta[3]:
                print(f"Warning: got {len(data)} bytes, expected {meta[3]}.")
                data = data[: meta[3]].ljust(meta[3], b"\0")
            return meta, data
        elif receiving and B64.match(line):
            chunks.append(line)
        elif not receiving:
            print("  board:", line)


def to_raw8(data, w, h, bits):
    """Return w*h bytes, one 8-bit value per Bayer pixel."""
    if bits == 8:
        return bytes(data[: w * h])
    if bits == 10:
        # MIPI RAW10: 4 pixels in 5 bytes; the first 4 bytes are the top 8 bits.
        data = data[: w * h * 5 // 4]
        out = bytearray(w * h)
        for k in range(4):
            out[k::4] = data[k::5]
        return bytes(out)
    raise SystemExit(f"Unsupported bit depth: {bits}")


def demosaic_half(raw, w, h, pattern):
    """Quick half-resolution demosaic: every 2x2 Bayer block becomes one pixel."""
    W, H = w // 2, h // 2
    R, G, B = [], [], []
    for y in range(H):
        r0 = raw[2 * y * w: 2 * y * w + w]
        r1 = raw[(2 * y + 1) * w: (2 * y + 1) * w + w]
        a, b = r0[0::2], r0[1::2]
        c, d = r1[0::2], r1[1::2]
        if pattern == "RGGB":
            R += a; B += d; G += [(p + q) // 2 for p, q in zip(b, c)]
        elif pattern == "BGGR":
            B += a; R += d; G += [(p + q) // 2 for p, q in zip(b, c)]
        elif pattern == "GRBG":
            R += b; B += c; G += [(p + q) // 2 for p, q in zip(a, d)]
        else:  # GBRG
            B += b; R += c; G += [(p + q) // 2 for p, q in zip(a, d)]
    return W, H, R, G, B


def finish(R, G, B):
    """Grey-world white balance, brightness stretch and gamma. Returns RGB bytes."""
    n = len(G)
    mr, mg, mb = sum(R) / n, sum(G) / n, sum(B) / n
    gr = mg / mr if mr else 1.0
    gb = mg / mb if mb else 1.0
    R = [x * gr for x in R]
    B = [x * gb for x in B]
    G = [float(x) for x in G]
    sample = sorted(G[::7])
    hi = sample[int(len(sample) * 0.995)] or 1.0
    scale = 255.0 / hi
    lut = [int(255.0 * (i / 255.0) ** (1 / 2.2) + 0.5) for i in range(256)]
    out = bytearray()
    for r, g, b in zip(R, G, B):
        out += bytes((lut[min(255, int(r * scale))],
                      lut[min(255, int(g * scale))],
                      lut[min(255, int(b * scale))]))
    return bytes(out)


def write_png(path, w, h, pixels, color_type):
    """color_type 2 = RGB, 0 = grey (8 bits per channel)."""
    ch = 3 if color_type == 2 else 1

    def chunk(tag, body):
        c = struct.pack(">I", len(body)) + tag + body
        return c + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    rows = b"".join(b"\x00" + pixels[y * w * ch:(y + 1) * w * ch] for y in range(h))
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, color_type, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(rows, 6))
           + chunk(b"IEND", b""))
    with open(path, "wb") as f:
        f.write(png)


def save_all(meta, data):
    w, h, bits, _ = meta
    open("frame.raw", "wb").write(data)
    raw = to_raw8(data, w, h, bits)
    W, H, R, G, B = demosaic_half(raw, w, h, "BGGR")
    write_png("frame_BGGR.png", W, H, finish(R, G, B), 2)
    print("Saved frame.raw and frame_BGGR.png")

if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("Usage: python capture.py /dev/cu.usbmodemXXXX [baud]")
    meta, data = capture(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 115200)
    save_all(meta, data)
