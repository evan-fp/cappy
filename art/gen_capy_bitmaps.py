"""Regenerates firmware/capture/capy_bitmaps.h (six 88x88 1-bit capybara bitmaps).

Usage:  python3 gen_capy_bitmaps.py reference_capybara.png capy_bitmaps.h
Needs:  pillow, numpy, scipy

Method: trace the dark outlines of the reference art down to 88x88, remove the two
traced eye blobs (they come out as chunky blocks), then draw clean eyes and a small
state badge per state. Output format is Adafruit GFX drawBitmap: MSB first, rows
padded to a byte (88 px = 11 bytes per row).
"""
import sys
import numpy as np
from PIL import Image, ImageDraw
from scipy import ndimage

W = H = 88
THR = 130  # grey threshold after LANCZOS downscale; 130 keeps clean line art

def load_base(path):
    im = Image.open(path).convert("RGBA")
    bg = Image.new("RGBA", im.size, (255, 255, 255, 255))
    im = Image.alpha_composite(bg, im).convert("L")
    return np.array(im.resize((W, H), Image.LANCZOS)) < THR

def strip_eyes(base):
    """Find the two small isolated eye components and erase them (plus a 1px halo)."""
    lab, n = ndimage.label(base)
    masks = []
    for i in range(1, n + 1):
        ys, xs = np.where(lab == i)
        if ys.max() <= 22 and 28 < xs.mean() < 60 and len(xs) <= 30 \
           and (xs.max() - xs.min()) <= 8 and (ys.max() - ys.min()) <= 8:
            masks.append((xs.mean(), lab == i))
    masks.sort(key=lambda m: m[0])
    centers, out = [], base.copy()
    for _, m in masks:
        ys, xs = np.where(m)
        centers.append((int(round(xs.mean())), int(round(ys.mean()))))
        out[ndimage.binary_dilation(m, iterations=1)] = False
    return out, centers          # centers come out as [(33, 18), (54, 18)]

def draw_eyes(d, centers, kind):
    for cx, cy in centers:
        if kind == "dot":
            d.ellipse([cx-1, cy-1, cx+1, cy+1], fill=0)
        elif kind == "happy":
            d.line([cx-3, cy+1, cx, cy-2], fill=0, width=2); d.line([cx, cy-2, cx+3, cy+1], fill=0, width=2)
        elif kind == "x":
            d.line([cx-3, cy-3, cx+3, cy+3], fill=0, width=2); d.line([cx-3, cy+3, cx+3, cy-3], fill=0, width=2)
        elif kind == "closed":
            d.arc([cx-4, cy-3, cx+4, cy+4], 200, 340, fill=0, width=2)

def draw_badge(d, kind):
    cx, cy = 76, 12              # top-right of the 88x88 canvas, clear of the head
    if kind == "rec":
        d.ellipse([cx-6, cy-6, cx+6, cy+6], fill=0)
    elif kind == "send":
        for i in range(3):
            bx = cx - 9 + i * 6
            d.line([bx, cy-6, bx+5, cy], fill=0, width=2); d.line([bx+5, cy, bx, cy+6], fill=0, width=2)
    elif kind == "ok":
        d.line([cx-7, cy, cx-2, cy+6], fill=0, width=3); d.line([cx-2, cy+6, cx+8, cy-7], fill=0, width=3)
    elif kind == "fail":
        d.line([cx-6, cy-6, cx+6, cy+6], fill=0, width=3); d.line([cx-6, cy+6, cx+6, cy-6], fill=0, width=3)
    elif kind == "zzz":
        for x, y, s in [(64, 22, 5), (72, 14, 6), (80, 5, 7)]:   # keep every Z inside x <= 87
            d.line([x, y, x+s, y], fill=0, width=2); d.line([x+s, y, x, y+s], fill=0, width=2); d.line([x, y+s, x+s, y+s], fill=0, width=2)

STATES = [  # name, eyes, badge
    ("ready", "dot", None), ("recording", "dot", "rec"), ("sending", "dot", "send"),
    ("sent", "happy", "ok"), ("failed", "x", "fail"), ("sleep", "closed", "zzz"),
]

def render(noeyes, centers, eyes, badge):
    img = Image.new("1", (W, H), 1); px = img.load()
    for y in range(H):
        for x in range(W):
            if noeyes[y, x]: px[x, y] = 0
    d = ImageDraw.Draw(img)
    draw_eyes(d, centers, eyes)
    if badge: draw_badge(d, badge)
    return img

def to_c(name, im):
    px = im.load(); rb = (W + 7) // 8; out = []
    for y in range(H):
        for b in range(rb):
            v = 0
            for bit in range(8):
                x = b * 8 + bit
                if x < W and px[x, y] == 0: v |= 1 << (7 - bit)
            out.append(v)
    return "static const unsigned char capy_%s[] PROGMEM = {%s};\n" % (name, ",".join("0x%02X" % v for v in out))

def main(ref, out):
    noeyes, centers = strip_eyes(load_base(ref))
    with open(out, "w") as f:
        f.write("// Cappy the capybara - pixel art per state. 88x88, 1bpp, Adafruit drawBitmap format.\n")
        f.write("#define CAPY_W %d\n#define CAPY_H %d\n" % (W, H))
        for name, eyes, badge in STATES:
            f.write(to_c(name, render(noeyes, centers, eyes, badge)))

if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
