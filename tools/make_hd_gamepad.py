# Part of FF4 HD Mod, Copyright (C) 2026 zethra0, licensed under the GNU GPL v3.
"""Procedurally re-draw the gamepad button icons (icon_gamepad.NCGR, 32x32 cells) at 8x resolution.
Output: <out>/<crc>.hdt  for the padded 512x64 upload (same format as make_hd_icons.py), plus a preview PNG.
usage: python make_hd_gamepad.py <game_dir> <out_dir>
"""
import sys, os, struct, zlib
import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageFilter

game, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
S = 8                       # pixels per source pixel
N = 32 * S                  # cell size in output pixels
yy, xx = np.mgrid[0:N, 0:N]
X = (xx + 0.5) / S          # cell coordinates (0..32)
Y = (yy + 0.5) / S


def aa(d):                  # SDF (cell units, negative inside) -> coverage
    return np.clip(0.5 - d * S, 0, 1)


def sd_circle(cx, cy, r): return np.hypot(X - cx, Y - cy) - r
def sd_ellipse(cx, cy, rx, ry):
    k = np.hypot((X - cx) / rx, (Y - cy) / ry)
    return (k - 1) * min(rx, ry)
def sd_rrect(cx, cy, hw, hh, r):
    qx = np.abs(X - cx) - (hw - r); qy = np.abs(Y - cy) - (hh - r)
    return np.hypot(np.maximum(qx, 0), np.maximum(qy, 0)) + np.minimum(np.maximum(qx, qy), 0) - r
def sd_union(*ds): return np.minimum.reduce(ds)
def sd_tri(p0, p1, p2):
    pts = [p0, p1, p2]; d = np.full(X.shape, 1e9); sgn = np.ones(X.shape)
    for i in range(3):
        a = np.array(pts[i]); b = np.array(pts[(i + 1) % 3]); e = b - a
        w = np.stack([X - a[0], Y - a[1]], -1)
        t = np.clip((w @ e) / (e @ e), 0, 1)
        dist = np.hypot(X - (a[0] + t * e[0]), Y - (a[1] + t * e[1])); d = np.minimum(d, dist)
        cr = e[0] * (Y - a[1]) - e[1] * (X - a[0]); sgn = np.where(cr < 0, -1, sgn)
    inside = (sd_half(pts[0], pts[1], pts[2]))
    return np.where(inside, -d, d)
def sd_half(p0, p1, p2):
    def s(a, b): return (b[0] - a[0]) * (Y - a[1]) - (b[1] - a[1]) * (X - a[0])
    s0, s1, s2 = s(p0, p1), s(p1, p2), s(p2, p0)
    return ((s0 >= 0) & (s1 >= 0) & (s2 >= 0)) | ((s0 <= 0) & (s1 <= 0) & (s2 <= 0))


def new(): return np.zeros((N, N, 4), np.float32)
def paint(img, cov, rgb):
    """straight-alpha 'over' of a coverage mask with colour (3,) or (N,N,3)"""
    rgb = np.broadcast_to(np.asarray(rgb, np.float32) / 255.0, (N, N, 3))
    a0 = img[..., 3:4]; a1 = cov[..., None]
    ao = a1 + a0 * (1 - a1)
    col = np.where(ao > 1e-6, (rgb * a1 + img[..., :3] * a0 * (1 - a1)) / np.maximum(ao, 1e-6), 0)
    img[..., :3] = col; img[..., 3:4] = ao
    return img


def vgrad(c0, c1, y0, y1):
    t = np.clip((Y - y0) / (y1 - y0), 0, 1)[..., None]
    return np.asarray(c0, np.float32) * (1 - t) + np.asarray(c1, np.float32) * t


FONT = None
for f in ('C:/Windows/Fonts/arialbd.ttf', 'C:/Windows/Fonts/segoeuib.ttf', 'C:/Windows/Fonts/verdanab.ttf'):
    if os.path.exists(f): FONT = f; break


def text_mask(txt, cx, cy, height):
    """coverage mask of text whose cap-height ~ `height` cell units, centred at (cx,cy)"""
    px = int(height * S * 1.38)
    font = ImageFont.truetype(FONT, px)
    big = Image.new('L', (N, N), 0)
    d = ImageDraw.Draw(big)
    bb = d.textbbox((0, 0), txt, font=font)
    w, h = bb[2] - bb[0], bb[3] - bb[1]
    d.text((cx * S - w / 2 - bb[0], cy * S - h / 2 - bb[1]), txt, fill=255, font=font)
    return np.asarray(big, np.float32) / 255.0


def dpad(arm):
    img = new()
    cross = sd_union(sd_rrect(16, 16, 14.5, 5.2, 2.0), sd_rrect(16, 16, 5.2, 14.5, 2.0))
    paint(img, aa(cross), (22, 22, 20))                                   # outline
    inner = sd_union(sd_rrect(16, 16, 13.7, 4.4, 1.6), sd_rrect(16, 16, 4.4, 13.7, 1.6))
    paint(img, aa(inner), vgrad((92, 92, 86), (50, 50, 47), 2, 30))      # body
    paint(img, aa(inner + 0.6) * (Y < 15) * 0.0, (255, 255, 255))
    cx, cy = {'up': (16, 4.6), 'left': (4.6, 16), 'right': (27.4, 16), 'down': (16, 27.4)}[arm]
    glow = np.clip(1 - np.hypot(X - cx, Y - cy) / 6.5, 0, 1) ** 1.5 * 0.55
    paint(img, glow, (255, 240, 170))
    paint(img, aa(sd_circle(cx, cy, 3.1)), (255, 248, 205))
    return img


def button(letter, light, dark, glyph):
    img = new()
    paint(img, aa(sd_circle(16, 16, 13.2)), (24, 24, 24))
    r = np.hypot(X - 16, Y - 14)[..., None] / 14.0
    body = np.asarray(light, np.float32) * (1 - np.clip(r, 0, 1)) + np.asarray(dark, np.float32) * np.clip(r, 0, 1)
    paint(img, aa(sd_circle(16, 16, 12.0)), body)
    paint(img, aa(sd_circle(16, 16, 12.0 - 0.0)) * np.clip((np.hypot(X - 16, Y - 16) - 10.2) / 1.8, 0, 1) * 0.35, (0, 0, 0))
    paint(img, aa(sd_ellipse(16, 8.8, 8.2, 4.6)) * 0.22, (255, 255, 255))            # gloss
    m = text_mask(letter, 16, 16.3, 12.0)
    paint(img, m * 0.35, (0, 0, 0))                                                  # glyph shadow
    sh = np.roll(np.roll(m, 0, 0), 0, 1)
    paint(img, m, glyph)
    return img


def stick(letter):
    img = new()
    blob = sd_union(sd_ellipse(16, 13.5, 14.2, 10.6), sd_rrect(16, 22, 5.2, 8.4, 3.5))
    paint(img, aa(blob), (14, 14, 14))
    inner = sd_union(sd_ellipse(16, 13.5, 13.2, 9.6), sd_rrect(16, 22, 4.4, 7.6, 3.0))
    paint(img, aa(inner), vgrad((70, 70, 70), (26, 26, 26), 3, 30))
    paint(img, aa(sd_tri((10.5, 2.0), (21.5, 2.0), (16, 7.2))), (250, 250, 250))
    paint(img, text_mask(letter, 16, 14.2, 11.5), (245, 245, 245))
    return img


def pill(label, hw, hh, cx=16, cy=16.5, r=5.0, shape='rect'):
    img = new()
    paint(img, aa(sd_rrect(cx, cy, hw, hh, r)), (14, 14, 14))
    paint(img, aa(sd_rrect(cx, cy, hw - 0.9, hh - 0.9, r - 0.8)), vgrad((78, 78, 78), (30, 30, 30), cy - hh, cy + hh))
    paint(img, text_mask(label, cx, cy, 8.0), (236, 236, 236))
    return img


def trigger(label):
    img = new()
    d = sd_rrect(16, 16.5, 10.2, 14.3, 6.0)
    paint(img, aa(d), (14, 14, 14))
    paint(img, aa(d + 0.9), vgrad((78, 78, 78), (28, 28, 28), 2, 31))
    paint(img, text_mask(label, 16, 15.0, 8.0), (236, 236, 236))
    return img


def startback(label, left):
    img = new()
    paint(img, text_mask(label, 16, 7.6, 5.6), (190, 190, 188))
    d = sd_rrect(16, 20.5, 14.0, 6.2, 5.6)
    paint(img, aa(d), (14, 14, 14))
    paint(img, aa(d + 0.9), vgrad((84, 84, 84), (24, 24, 24), 14.5, 27))
    tri = sd_tri((19.5, 20.5), (12.5, 16.2), (12.5, 24.8)) if left is False else sd_tri((12.5, 20.5), (19.5, 16.2), (19.5, 24.8))
    # START has a right-pointing triangle, BACK a left-pointing one
    if label == 'START': tri = sd_tri((12.5, 16.2), (12.5, 24.8), (20.0, 20.5))
    else: tri = sd_tri((20.0, 16.2), (20.0, 24.8), (12.5, 20.5))
    paint(img, aa(tri), (248, 248, 248))
    return img


cells = {}
cells[(0, 0)] = dpad('up'); cells[(1, 0)] = dpad('left'); cells[(2, 0)] = dpad('right'); cells[(3, 0)] = dpad('down')
cells[(4, 0)] = button('Y', (252, 178, 46), (150, 82, 4), (255, 236, 60))
cells[(5, 0)] = button('X', (52, 150, 222), (6, 44, 100), (70, 212, 250))
cells[(6, 0)] = button('B', (232, 66, 52), (112, 12, 8), (255, 120, 132))
cells[(7, 0)] = button('A', (70, 196, 48), (8, 78, 8), (70, 240, 70))
cells[(8, 0)] = stick('L'); cells[(9, 0)] = stick('R')
cells[(0, 1)] = pill('LB', 14.6, 9.6); cells[(1, 1)] = trigger('LT')
cells[(2, 1)] = pill('RB', 14.6, 9.6); cells[(3, 1)] = trigger('RT')
cells[(4, 1)] = startback('START', False); cells[(5, 1)] = startback('BACK', True)

W, H = 320 * S, 64 * S
atlas = np.zeros((H, W, 4), np.float32)
for (cx, cy), im in cells.items():
    atlas[cy * N:(cy + 1) * N, cx * N:(cx + 1) * N] = im
res = (atlas * 255 + 0.5).astype(np.uint8)
res[..., :3] = np.where(res[..., 3:4] > 0, res[..., :3], 0)

# CRC of the original padded 512x64 upload
png = Image.open(os.path.join(game, 'EXTRACTED_DATA', 'files', 'icon_gamepad.NCGR')).convert('RGBA')
up = np.zeros((64, 512, 4), np.uint8)
up[:png.height, :png.width] = np.asarray(png)
crc = zlib.crc32(up.tobytes()) & 0xffffffff
fn = os.path.join(out, '%08x.hdt' % crc)
with open(fn, 'wb') as f:
    f.write(b'HDT1' + struct.pack('<IIIIII', crc, 512, 64, S, 320, 64))
    f.write(res.tobytes())
bg = Image.new('RGBA', (W, H), (90, 90, 90, 255))
bg.alpha_composite(Image.fromarray(res, 'RGBA'))
bg.convert('RGB').save(os.path.join(out, 'icon_gamepad.preview.png'))
print('written', fn, W, 'x', H, os.path.getsize(fn) // 1024, 'KB')
