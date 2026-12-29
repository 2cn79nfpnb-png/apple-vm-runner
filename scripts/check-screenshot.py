#!/usr/bin/env python3
"""Validate a reims-ctl PNG screenshot and reject black/blank frames.

Uses only the Python standard library so it works on minimal Linux hosts.
Supported PNG: 8-bit grayscale / RGB / RGBA / grayscale+alpha, palette,
non-interlaced (the formats Qt/reims-ctl produce).  Exit codes:
  0  valid image with non-black pixel ratio >= threshold
  2  unreadable/invalid/unsupported PNG
  3  valid image but blank/black (below threshold)
"""
import argparse
import struct
import sys
import zlib

SIG = b"\x89PNG\r\n\x1a\n"
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


class PngError(Exception):
    pass


def _paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png(path):
    data = open(path, "rb").read()
    if len(data) < 8 or data[:8] != SIG:
        raise PngError("not a PNG file")
    off = 8
    ihdr = None
    idat = bytearray()
    palette = None
    while off < len(data):
        if off + 8 > len(data):
            raise PngError("truncated chunk header")
        length, ctype = struct.unpack(">I4s", data[off:off + 8])
        off += 8
        if off + length + 4 > len(data):
            raise PngError("truncated chunk")
        chunk = data[off:off + length]
        off += length
        crc = struct.unpack(">I", data[off:off + 4])[0]
        off += 4
        if zlib.crc32(ctype + chunk) & 0xFFFFFFFF != crc:
            raise PngError(f"bad CRC in {ctype!r}")
        if ctype == b"IHDR":
            if length != 13:
                raise PngError("bad IHDR")
            ihdr = struct.unpack(">IIBBBBB", chunk)
        elif ctype == b"PLTE":
            if length % 3:
                raise PngError("bad PLTE")
            palette = chunk
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    if ihdr is None:
        raise PngError("missing IHDR")
    width, height, depth, color, comp, filt, interlace = ihdr
    if width <= 0 or height <= 0 or width > 20000 or height > 20000:
        raise PngError(f"bad dimensions {width}x{height}")
    if depth != 8 or comp != 0 or filt != 0 or interlace != 0:
        raise PngError(f"unsupported PNG (depth={depth} comp={comp} filter={filt} interlace={interlace})")
    if color not in CHANNELS:
        raise PngError(f"unsupported color type {color}")
    if color == 3 and palette is None:
        raise PngError("palette PNG without PLTE")
    channels = CHANNELS[color]
    stride = width * channels
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error as e:
        raise PngError(f"zlib error: {e}") from e
    if len(raw) < height * (stride + 1):
        raise PngError("truncated image data")
    rows = []
    prev = bytearray(stride)
    pos = 0
    for _ in range(height):
        ft = raw[pos]
        pos += 1
        row = bytearray(raw[pos:pos + stride])
        pos += stride
        if ft == 1:
            for i in range(channels, stride):
                row[i] = (row[i] + row[i - channels]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                left = row[i - channels] if i >= channels else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                left = row[i - channels] if i >= channels else 0
                up = prev[i]
                upleft = prev[i - channels] if i >= channels else 0
                row[i] = (row[i] + _paeth(left, up, upleft)) & 0xFF
        elif ft != 0:
            raise PngError(f"unknown filter type {ft}")
        rows.append(row)
        prev = row
    return width, height, color, channels, palette, rows


def nonblack_ratio(path, threshold=8, sample_step=1):
    width, height, color, channels, palette, rows = decode_png(path)
    total = 0
    lit = 0
    # Count every pixel when small; sample a regular grid for huge screenshots
    # to keep this helper fast enough for a 1920x1080/4K frame.
    if width * height > 1_000_000:
        sample_step = max(sample_step, 2)
    for y in range(0, height, sample_step):
        row = rows[y]
        for x in range(0, width, sample_step):
            if color == 3:
                idx = row[x] * 3
                r, g, b = palette[idx], palette[idx + 1], palette[idx + 2]
                v = max(r, g, b)
            elif channels == 1:
                v = row[x]
            elif channels == 2:
                v = row[x * 2]
            else:
                base = x * channels
                v = max(row[base], row[base + 1], row[base + 2])
            total += 1
            if v > threshold:
                lit += 1
    ratio = (lit / total) if total else 0.0
    return width, height, ratio


def main():
    ap = argparse.ArgumentParser(description="Reject black/blank reims-ctl screenshots")
    ap.add_argument("png")
    ap.add_argument("--min-ratio", type=float, default=0.001,
                    help="minimum fraction of non-black pixels (default 0.001 = 0.1%%)")
    ap.add_argument("--threshold", type=int, default=8,
                    help="channel value above which a pixel counts as lit (default 8)")
    args = ap.parse_args()
    if not (0.0 <= args.min_ratio <= 1.0):
        print("invalid --min-ratio", file=sys.stderr)
        return 2
    try:
        w, h, ratio = nonblack_ratio(args.png, args.threshold)
    except (OSError, PngError) as e:
        print(f"png_ok=0 reason={e}")
        return 2
    ok = ratio >= args.min_ratio
    print(f"png_ok={1 if ok else 0} width={w} height={h} "
          f"nonblack_ratio={ratio:.6f} min_ratio={args.min_ratio:.6f}")
    return 0 if ok else 3


if __name__ == "__main__":
    sys.exit(main())
