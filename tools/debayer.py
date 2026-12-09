#!/usr/bin/env python3
"""Develop raw photos from the camera into JPEGs.

Usage:
    python debayer.py IMG_0007.RAW                 # -> IMG_0007.jpg next to it
    python debayer.py /Volumes/LOG                 # every .RAW in a folder (e.g. the SD card)
    python debayer.py *.RAW --out ~/Pictures/log   # put the JPEGs somewhere else
    python debayer.py frame.raw 1280 960 10        # unknown size: width height bits

Options:
    --out DIR       where to write JPEGs (default: next to each raw file)
    --pattern P     Bayer order: GBRG (default, OV5647 as mounted), RGGB, BGGR, GRBG
    --compare       also write <name>_compare.png with all four Bayer orders
    --half          half-resolution develop (fast preview)
                    (full resolution uses Malvar-He-Cutler demosaicing)
    --black N       sensor black level in 10-bit units (default 16)
    --no-wb         skip automatic white balance (grey world)
    --flat          no auto levels or contrast curve: the sensor's exposure as shot
    --no-color      skip the colour matrix (sensor's own, washed-out colours)
    --quality Q     JPEG quality (default 92)
    --force         redo files that already have a JPEG

Needs: numpy, pillow   (pip install -r requirements.txt)
"""
import argparse
import glob
import os
import sys

import numpy as np
from PIL import Image, ImageDraw

# (row, col) of the R and B sites inside each 2x2 block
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
    6298560: (2592, 1944, 10),
}


# --------------------------------------------------------------------------
# Loading

def load_raw(path, w, h, bits):
    """Return the sensor values as float32 in 0..1 (shape h x w)."""
    data = np.fromfile(path, dtype=np.uint8)
    if bits == 8:
        return data[: w * h].astype(np.float32).reshape(h, w) / 255.0
    # MIPI RAW10: every 5 bytes hold 4 pixels. Bytes 0-3 = top 8 bits of each
    # pixel, byte 4 = the four 2-bit low parts.
    g = data[: w * h * 5 // 4].reshape(-1, 5).astype(np.uint16)
    px = np.empty((g.shape[0], 4), dtype=np.uint16)
    for k in range(4):
        px[:, k] = (g[:, k] << 2) | ((g[:, 4] >> (2 * k)) & 3)
    return px.reshape(h, w).astype(np.float32) / 1023.0


def guess_size(path):
    size = os.path.getsize(path)
    if size not in KNOWN_SIZES:
        raise ValueError(f"unknown file size {size}; give width height bits")
    return KNOWN_SIZES[size]


# --------------------------------------------------------------------------
# Raw clean-up

def fix_bad_pixels(raw):
    """Replace stuck-dark / stuck-bright pixels with the median of their four
    same-colour neighbours (two pixels away in each direction)."""
    p = np.pad(raw, 2, mode="reflect")
    h, w = raw.shape
    nb = np.stack([p[0:h, 2:w + 2], p[4:h + 4, 2:w + 2], p[2:h + 2, 0:w], p[2:h + 2, 4:w + 4]])
    med = np.median(nb, axis=0)
    lo, hi = nb.min(axis=0), nb.max(axis=0)
    bad = ((raw <= 0) & (med > 0.02)) | (raw < lo - 0.25) | (raw > hi + 0.25)
    out = raw.copy()
    out[bad] = med[bad]
    return out, int(bad.sum())


# --------------------------------------------------------------------------
# Demosaic

def _conv5(img, k):
    p = np.pad(img, 2, mode="reflect")
    h, w = img.shape
    out = np.zeros_like(img)
    for dy in range(5):
        for dx in range(5):
            if k[dy][dx]:
                out += k[dy][dx] * p[dy:dy + h, dx:dx + w]
    return out


# Malvar-He-Cutler (2004) 5x5 kernels, all /8. Each uses the gradient of the
# colour that was measured at a pixel to sharpen the colours that weren't.
_MHC_G_AT_RB = [[0, 0, -1, 0, 0], [0, 0, 2, 0, 0], [-1, 2, 4, 2, -1], [0, 0, 2, 0, 0], [0, 0, -1, 0, 0]]
_MHC_ROWNB = [[0, 0, .5, 0, 0], [0, -1, 0, -1, 0], [-1, 4, 5, 4, -1], [0, -1, 0, -1, 0], [0, 0, .5, 0, 0]]
_MHC_COLNB = [list(r) for r in zip(*_MHC_ROWNB)]
_MHC_DIAG = [[0, 0, -1.5, 0, 0], [0, 2, 0, 2, 0], [-1.5, 0, 6, 0, -1.5], [0, 2, 0, 2, 0], [0, 0, -1.5, 0, 0]]


def demosaic_mhc(raw, pat):
    """Malvar-He-Cutler demosaic: noticeably sharper than bilinear, with
    fewer colour fringes on edges."""
    h, w = raw.shape
    r0, c0 = PATTERNS[pat]["R"]
    b0, d0 = PATTERNS[pat]["B"]
    yy, xx = np.mgrid[0:h, 0:w]
    ry, rx = yy % 2, xx % 2
    mR = (ry == r0) & (rx == c0)
    mB = (ry == b0) & (rx == d0)
    g_in_r_row = ~(mR | mB) & (ry == r0)        # green with red left/right
    g_in_b_row = ~(mR | mB) & (ry == b0)        # green with blue left/right

    g_est = _conv5(raw, _MHC_G_AT_RB) / 8
    row_est = _conv5(raw, _MHC_ROWNB) / 8       # colour found left/right
    col_est = _conv5(raw, _MHC_COLNB) / 8       # colour found above/below
    diag_est = _conv5(raw, _MHC_DIAG) / 8       # colour found on the diagonals

    R = np.where(mR, raw, np.where(g_in_r_row, row_est, np.where(g_in_b_row, col_est, diag_est)))
    B = np.where(mB, raw, np.where(g_in_b_row, row_est, np.where(g_in_r_row, col_est, diag_est)))
    G = np.where(mR | mB, g_est, raw)
    return np.clip(np.dstack([R, G, B]), 0, None)


def demosaic_half(raw, pat):
    """One RGB pixel per 2x2 block: fast and clean, half the resolution."""
    r0, c0 = PATTERNS[pat]["R"]
    b0, d0 = PATTERNS[pat]["B"]
    h, w = raw.shape
    h -= h % 2
    w -= w % 2
    blk = raw[:h, :w].reshape(h // 2, 2, w // 2, 2)
    greens = [blk[:, i, :, j] for i in (0, 1) for j in (0, 1)
              if (i, j) not in ((r0, c0), (b0, d0))]
    return np.dstack([blk[:, r0, :, c0], (greens[0] + greens[1]) / 2, blk[:, b0, :, d0]])


# --------------------------------------------------------------------------
# Tone and colour

def srgb_encode(x):
    return np.where(x <= 0.0031308, 12.92 * x, 1.055 * np.power(x, 1 / 2.4) - 0.055)


# Approximate colour matrix (camera RGB -> sRGB) for the OV5647. The sensor's
# colour filters overlap a lot, so straight out of the sensor everything is
# washed out; this pulls the colours apart again. Rows sum to 1 so whites
# stay white. Hand-tuned, not measured against a colour chart.
CCM = np.array([[1.55, -0.40, -0.15],
                [-0.25, 1.45, -0.20],
                [-0.05, -0.45, 1.50]], dtype=np.float32)
LUMA = np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)


def white_balance_gains(rgb, ok):
    """Grey world over the brighter part of the image (75th-98th percentile of
    brightness, nothing clipped). Bright surfaces are usually lit by the main
    light, so this is fooled less by a big coloured object than plain grey world."""
    lum = rgb @ LUMA
    lo, hi = np.percentile(lum[ok], [75, 98])
    sel = ok & (lum > lo) & (lum < hi)
    if sel.sum() < 1000:
        sel = ok
    m = rgb[sel].mean(axis=0)
    return m[1] / np.maximum(m, 1e-6)


def develop(raw, pat, black=16 / 1023, wb=True, auto=True, half=False, color=True):
    """raw (0..1, black not removed) -> 8-bit sRGB image array."""
    raw = np.clip((raw - black) / (1.0 - black), 0, None)
    clipped_raw = raw >= 0.995                        # sensor saturated here
    rgb = demosaic_half(raw, pat) if half else demosaic_mhc(raw, pat)
    if half:
        h, w = clipped_raw.shape
        clipped = clipped_raw[: h - h % 2, : w - w % 2].reshape(h // 2, 2, w // 2, 2).any(axis=(1, 3))
    else:
        clipped = clipped_raw | np.roll(clipped_raw, 1, 0) | np.roll(clipped_raw, 1, 1)

    gains = np.ones(3, dtype=np.float32)
    if wb:
        ok = ~clipped & (rgb.min(axis=2) > 0.02)
        if ok.sum() > 1000:
            gains = white_balance_gains(rgb, ok)
    rgb = rgb * gains
    # Anything the sensor clipped is pure white light; without this the
    # boosted red/blue channels turn blown highlights pink or cyan.
    sat = gains.min()
    rgb[clipped] = np.maximum(rgb[clipped], sat)
    rgb = np.minimum(rgb / sat, 1.0)
    if color:
        rgb = np.clip(rgb @ CCM.T, 0, 1)

    if auto:  # stretch so the darkest ~0.5% is black and the image fills the range
        lum = rgb @ LUMA
        lo = np.percentile(lum, 0.5)
        hi = max(np.percentile(lum, 99.5), lo + 0.05)
        rgb = np.clip((rgb - lo) / (hi - lo), 0, 1)
    out = srgb_encode(rgb)
    if auto:  # gentle S-curve: cuts through the lens haze
        out = 0.5 * out + 0.5 * out * out * (3 - 2 * out)
    return (out * 255 + 0.5).astype(np.uint8)


# --------------------------------------------------------------------------

def compare_sheet(raw, base, args):
    tiles = []
    for pat in PATTERNS:
        im = Image.fromarray(develop(raw, pat, args.black / 1023, not args.no_wb, not args.flat, half=True,
                                     color=not args.no_color))
        tiles.append((pat, im))
    tw, th = tiles[0][1].size
    scale = min(1.0, 900 / tw)
    tw, th = int(tw * scale), int(th * scale)
    sheet = Image.new("RGB", (tw * 2, th * 2), "black")
    for i, (pat, im) in enumerate(tiles):
        im = im.resize((tw, th))
        ImageDraw.Draw(im).text((10, 10), pat, fill=(255, 255, 0))
        sheet.paste(im, ((i % 2) * tw, (i // 2) * th))
    sheet.save(base + "_compare.png")
    print(f"  wrote {base}_compare.png")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inputs", nargs="+", help="raw files or folders (optionally followed by width height bits)")
    ap.add_argument("--out")
    ap.add_argument("--pattern", default="GBRG", choices=list(PATTERNS))
    ap.add_argument("--compare", action="store_true")
    ap.add_argument("--half", action="store_true")
    ap.add_argument("--black", type=float, default=16)
    ap.add_argument("--no-wb", action="store_true")
    ap.add_argument("--flat", action="store_true")
    ap.add_argument("--no-color", action="store_true")
    ap.add_argument("--quality", type=int, default=92)
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()

    dims = None
    inputs = args.inputs
    if len(inputs) >= 4 and all(a.isdigit() for a in inputs[-3:]):
        dims = tuple(int(a) for a in inputs[-3:])
        inputs = inputs[:-3]

    files = []
    for item in inputs:
        if os.path.isdir(item):
            files += sorted(f for f in glob.glob(os.path.join(item, "*"))
                            if f.lower().endswith(".raw") and not os.path.basename(f).startswith("._"))
        else:
            files.append(item)
    if not files:
        sys.exit("No .RAW files found.")
    if args.out:
        os.makedirs(args.out, exist_ok=True)

    for path in files:
        name = os.path.splitext(os.path.basename(path))[0]
        base = os.path.join(args.out or os.path.dirname(path), name)
        jpg = base + ".jpg"
        if os.path.exists(jpg) and not args.force and not args.compare:
            print(f"{os.path.basename(path)}: already developed, skipping (--force to redo)")
            continue
        try:
            w, h, bits = dims or guess_size(path)
        except ValueError as e:
            print(f"{os.path.basename(path)}: {e}")
            continue
        raw = load_raw(path, w, h, bits)
        black = args.black / 1023          # same fraction of full scale for 8-bit files
        raw, nbad = fix_bad_pixels(raw)
        img = develop(raw, args.pattern, black, not args.no_wb, not args.flat, args.half, not args.no_color)
        Image.fromarray(img).save(jpg, quality=args.quality, subsampling=0)
        print(f"{os.path.basename(path)}: {w}x{h} RAW{bits} -> {jpg}  ({nbad} bad pixels fixed)")
        if args.compare:
            compare_sheet(raw, base, args)


if __name__ == "__main__":
    main()
