#!/usr/bin/env python3
"""Debayer a raw camera frame with each Bayer pattern, so you can compare them.

Usage:
    python debayer.py frame.raw                 # size/bit depth guessed from file size
    python debayer.py frame.raw 1280 960 10     # width height bits (8 or 10)

Options:
    --no-wb     skip the automatic white balance (grey-world)
    --full      full-resolution bilinear debayer (slower; default is half-res)
    --gamma G   gamma (default 2.2, use 1 for none)

Writes, next to the raw file:
    <name>_RGGB.png, <name>_BGGR.png, <name>_GRBG.png, <name>_GBRG.png
    <name>_compare.png   (all four side by side, labelled)
Needs: numpy, pillow   (pip install numpy pillow)
"""
import sys
import numpy as np
from PIL import Image, ImageDraw

# (rows, cols) offsets of R, G1, G2, B inside each 2x2 block
PATTERNS = {
    "RGGB": {"R": (0, 0), "B": (1, 1)},
    "BGGR": {"R": (1, 1), "B": (0, 0)},
    "GRBG": {"R": (0, 1), "B": (1, 0)},
    "GBRG": {"R": (1, 0), "B": (0, 1)},
}

KNOWN_SIZES = {          # file bytes -> (w, h, bits)
    512000: (800, 640, 8),
    1024000: (800, 1280, 8),
    1536000: (1280, 960, 10),
    2592000: (1920, 1080, 10),
}


def load_raw(path, w, h, bits):
    data = np.fromfile(path, dtype=np.uint8)
    if bits == 8:
        img = data[: w * h].astype(np.float32).reshape(h, w)
        return img / 255.0
    # MIPI RAW10: every 5 bytes hold 4 pixels. Bytes 0-3 = top 8 bits of each
    # pixel, byte 4 = the four 2-bit low parts.
    g = data[: w * h * 5 // 4].reshape(-1, 5).astype(np.uint16)
    px = np.empty((g.shape[0], 4), dtype=np.uint16)
    for k in range(4):
        px[:, k] = (g[:, k] << 2) | ((g[:, 4] >> (2 * k)) & 3)
    return px.reshape(h, w).astype(np.float32) / 1023.0


def demosaic_half(raw, pat):
    r0, c0 = PATTERNS[pat]["R"]
    b0, d0 = PATTERNS[pat]["B"]
    h, w = raw.shape
    h -= h % 2
    w -= w % 2
    blk = raw[:h, :w].reshape(h // 2, 2, w // 2, 2)
    R = blk[:, r0, :, c0]
    B = blk[:, b0, :, d0]
    # the two green sites are the other two positions
    greens = [blk[:, i, :, j] for i in (0, 1) for j in (0, 1)
              if (i, j) not in ((r0, c0), (b0, d0))]
    G = (greens[0] + greens[1]) / 2
    return np.dstack([R, G, B])


def demosaic_full(raw, pat):
    h, w = raw.shape
    r0, c0 = PATTERNS[pat]["R"]
    b0, d0 = PATTERNS[pat]["B"]
    yy, xx = np.mgrid[0:h, 0:w]
    ry, rx = yy % 2, xx % 2
    mR = (ry == r0) & (rx == c0)
    mB = (ry == b0) & (rx == d0)
    mG = ~(mR | mB)

    def interp(mask, kernel):
        v = np.pad(raw * mask, 1, mode="reflect")
        m = np.pad(mask.astype(np.float32), 1, mode="reflect")
        num = np.zeros_like(raw)
        den = np.zeros_like(raw)
        for dy in range(3):
            for dx in range(3):
                k = kernel[dy][dx]
                if k:
                    num += k * v[dy:dy + h, dx:dx + w]
                    den += k * m[dy:dy + h, dx:dx + w]
        return num / np.maximum(den, 1e-6)

    ones = [[1, 1, 1], [1, 1, 1], [1, 1, 1]]
    return np.dstack([interp(mR, ones), interp(mG, ones), interp(mB, ones)])


def finish(rgb, wb=True, gamma=2.2):
    rgb = rgb.copy()
    if wb:  # grey-world white balance: scale R and B so their means match G
        mg = rgb[..., 1].mean() or 1.0
        for c in (0, 2):
            m = rgb[..., c].mean()
            if m > 0:
                rgb[..., c] *= mg / m
    hi = np.percentile(rgb[..., 1], 99.5) or 1.0
    rgb = np.clip(rgb / hi, 0, 1)
    if gamma != 1:
        rgb = rgb ** (1 / gamma)
    return (rgb * 255 + 0.5).astype(np.uint8)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    flags = [a for a in sys.argv[1:] if a.startswith("--")]
    if not args:
        raise SystemExit(__doc__)
    path = args[0]
    if len(args) >= 4:
        w, h, bits = int(args[1]), int(args[2]), int(args[3])
    else:
        import os
        size = os.path.getsize(path)
        if size not in KNOWN_SIZES:
            raise SystemExit(f"Unknown file size {size}. Give width height bits.")
        w, h, bits = KNOWN_SIZES[size]
        print(f"Guessed {w}x{h}, {bits} bits per pixel from the file size.")
    gamma = 2.2
    if "--gamma" in sys.argv:
        gamma = float(sys.argv[sys.argv.index("--gamma") + 1])
    wb = "--no-wb" not in flags
    full = "--full" in flags

    raw = load_raw(path, w, h, bits)
    base = path.rsplit(".", 1)[0]
    tiles = []
    for pat in PATTERNS:
        rgb = demosaic_full(raw, pat) if full else demosaic_half(raw, pat)
        out = Image.fromarray(finish(rgb, wb, gamma))
        out.save(f"{base}_{pat}.png")
        tiles.append((pat, out))
        print(f"Saved {base}_{pat}.png")

    tw, th = tiles[0][1].size
    scale = min(1.0, 900 / tw)
    tw, th = int(tw * scale), int(th * scale)
    sheet = Image.new("RGB", (tw * 2, th * 2), "black")
    for i, (pat, im) in enumerate(tiles):
        im = im.resize((tw, th))
        ImageDraw.Draw(im).text((10, 10), pat, fill=(255, 255, 0))
        sheet.paste(im, ((i % 2) * tw, (i // 2) * th))
    sheet.save(f"{base}_compare.png")
    print(f"Saved {base}_compare.png  (open this one first)")


if __name__ == "__main__":
    main()
