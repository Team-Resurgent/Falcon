#!/usr/bin/env python3
"""Minimal baseline JPEG encoder producing H4V1 (4:1:1: Y sampled 4x1, Cb/Cr 1x1).

Pillow cannot emit true 4x1 luma sampling, but the Xbox Video Chat app programs
OV519 reg 0x25 (Format) = 0x01 = YUV411 (datasheet: 11=422, 10=420, 01=411,
00=400), so the OV519's on-chip JPEG engine must emit H4V1 frames.

Quant/Huffman tables are the standard JPEG ones; they are harvested from a
Pillow-encoded JPEG of the same quality so they match libjpeg exactly.
"""
import io
import numpy as np
from PIL import Image

ZZ = np.array([0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
               35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63])
_C = np.array([[(0.5 * (1 / np.sqrt(2) if u == 0 else 1.0)) * np.cos((2 * x + 1) * u * np.pi / 16) for x in range(8)] for u in range(8)])


def _segments(jpg):
    """Return {marker: [payload,...]} for header segments up to SOS."""
    segs, i = {}, 2
    while i < len(jpg):
        m, L = jpg[i + 1], jpg[i + 2] * 256 + jpg[i + 3]
        segs.setdefault(m, []).append(jpg[i + 4:i + 2 + L])
        if m == 0xDA:
            break
        i += 2 + L
    return segs


def _huff(dht):
    """dht payload (Tc/Th + 16 counts + symbols) -> (id, {symbol: (code, len)})"""
    counts, syms = dht[1:17], dht[17:]
    code, k, tab = 0, 0, {}
    for ln in range(1, 17):
        for _ in range(counts[ln - 1]):
            tab[syms[k]] = (code, ln)
            code += 1
            k += 1
        code <<= 1
    return dht[0], tab


class _Bits:
    def __init__(self):
        self.out, self.acc, self.n = bytearray(), 0, 0

    def put(self, val, ln):
        self.acc = (self.acc << ln) | (val & ((1 << ln) - 1))
        self.n += ln
        while self.n >= 8:
            b = (self.acc >> (self.n - 8)) & 0xFF
            self.out.append(b)
            if b == 0xFF:
                self.out.append(0)
            self.n -= 8
        self.acc &= (1 << self.n) - 1

    def flush(self):
        if self.n:
            self.put((1 << (8 - self.n)) - 1, 8 - self.n)


def encode_h4v1(img, quality=72):
    w, h = img.size
    assert w % 32 == 0 and h % 8 == 0
    ref = io.BytesIO()
    Image.new("RGB", (16, 16)).save(ref, "JPEG", quality=quality, subsampling=0, optimize=False)
    segs = _segments(ref.getvalue())
    q = {d[0]: np.array(list(d[1:65]), dtype=np.float64) for d in segs[0xDB]}      # zigzag order
    hf = {tc: t for tc, t in (_huff(d) for d in segs[0xC4])}                          # 0x00 DC0, 0x10 AC0, 0x01 DC1, 0x11 AC1
    ycc = np.asarray(img.convert("YCbCr"), dtype=np.float64)
    Y = ycc[:, :, 0] - 128.0
    cb = ycc[:, :, 1].reshape(h, w // 4, 4).mean(axis=2) - 128.0
    cr = ycc[:, :, 2].reshape(h, w // 4, 4).mean(axis=2) - 128.0
    bw = _Bits()
    pred = [0, 0, 0]

    def block(plane, bx, by, comp, qt, dc, ac):
        b = plane[by:by + 8, bx:bx + 8]
        f = (_C @ b @ _C.T).reshape(64)[ZZ]
        v = np.rint(f / qt).astype(int)
        diff = int(v[0]) - pred[comp]
        pred[comp] = int(v[0])
        s = abs(diff).bit_length()
        bw.put(*dc[s])
        if s:
            bw.put(diff if diff >= 0 else diff - 1, s)
        run = 0
        for k in range(1, 64):
            c = int(v[k])
            if c == 0:
                run += 1
                continue
            while run > 15:
                bw.put(*ac[0xF0])
                run -= 16
            s = abs(c).bit_length()
            bw.put(*ac[(run << 4) | s])
            bw.put(c if c >= 0 else c - 1, s)
            run = 0
        if run:
            bw.put(*ac[0x00])

    for my in range(h // 8):
        for mx in range(w // 32):
            for k in range(4):
                block(Y, mx * 32 + k * 8, my * 8, 0, q[0], hf[0x00], hf[0x10])
            block(cb, mx * 8, my * 8, 1, q[1], hf[0x01], hf[0x11])
            block(cr, mx * 8, my * 8, 2, q[1], hf[0x01], hf[0x11])
    bw.flush()

    def seg(m, payload):
        return bytes([0xFF, m, (len(payload) + 2) >> 8, (len(payload) + 2) & 0xFF]) + bytes(payload)
    out = b"\xff\xd8" + seg(0xE0, segs[0xE0][0])
    for d in segs[0xDB]:
        out += seg(0xDB, d)
    # The Xbox Video Chat minidriver (0xdbab0) requires SOF0 at exactly byte 0x24e:
    # SOI, APP0, DQT x2, DHT x4, SOF0, SOS (= 2+18+138+432). Any other order is rejected.
    for d in segs[0xC4]:
        out += seg(0xC4, d)
    out += seg(0xC0, bytes([8, h >> 8, h & 255, w >> 8, w & 255, 3, 1, 0x41, 0, 2, 0x11, 1, 3, 0x11, 1]))
    assert out[0x24e:0x250] == b"\xff\xc0", hex(len(out))
    out += seg(0xDA, bytes([3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0]))
    return out + bytes(bw.out) + b"\xff\xd9"


if __name__ == "__main__":
    import sys
    im = Image.open(sys.argv[1]).convert("RGB").resize((320, 240))
    d = encode_h4v1(im)
    open(sys.argv[2], "wb").write(d)
    print(len(d), "bytes")


def encode_xbox420(img, quality=72):
    """Baseline 4:2:0 (H2V2) JPEG in the segment order the Xbox Video Chat
    minidriver requires: SOI, APP0, DQT x2, DHT x4, SOF0 (at byte 0x24e), SOS.
    The app's decoder turns H2V2 into the I420 planes (160x120 chroma) that its
    320x240 I420 stream mode expects (4:1:1 would give mis-registered chroma)."""
    import io
    b = io.BytesIO()
    img.save(b, "JPEG", quality=quality, subsampling=2, optimize=False)
    j = b.getvalue()
    segs, i = [], 2
    while True:
        mk = j[i + 1]
        ln = (j[i + 2] << 8) | j[i + 3]
        if mk == 0xDA:
            scan = j[i:]
            break
        segs.append((mk, j[i:i + 2 + ln]))
        i += 2 + ln
    out = b"\xff\xd8"
    for m in (0xE0, 0xDB, 0xC4, 0xC0):
        out += b"".join(s for mk, s in segs if mk == m)
    out += scan
    assert out[0x24E:0x250] == b"\xff\xc0", hex(out.find(b"\xff\xc0"))
    return out
