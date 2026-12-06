# Part of FF4 HD Mod, Copyright (C) 2026 zethra0, licensed under the GNU GPL v3.
"""Build HD replacements for the keyboard / gamepad button-icon atlases.

The game uploads the PNGs `icon_keyboard_64.NCGR` (640x960) and `icon_gamepad.NCGR` (320x64) padded (top-left)
to power-of-two textures (1024x1024 / 512x64).  The mod recognises the uploaded pixel data by CRC32 and swaps in
an upscaled version (UVs are normalised, so a bigger texture just looks sharper).

Upscale = Lanczos on premultiplied RGBA + alpha-edge sharpening (keeps frames/text crisp instead of blurry).
Output file format (little endian):  u32 magic 'HDT1', u32 crc_of_original_upload, u32 orig_w, u32 orig_h (uploaded size),
  u32 scale, u32 content_w, u32 content_h  (in original pixels, i.e. PNG size), then RGBA bytes of
  (content_w*scale) x (content_h*scale).
usage: python make_hd_icons.py <game_dir> <out_dir>
"""
import sys, os, struct, zlib
import numpy as np
from PIL import Image, ImageFilter

game = sys.argv[1]
out = sys.argv[2]
os.makedirs(out, exist_ok=True)
files = [('icon_keyboard_64.NCGR', 1024, 1024, 3), ('icon_gamepad.NCGR', 512, 64, 4)]
SHARP = 1.9   # alpha contrast around 0.5 (edge sharpening)


def upscale(img, s):
    a = np.asarray(img.convert('RGBA'), dtype=np.float32) / 255.0
    alpha = a[..., 3:4]
    pm = np.concatenate([a[..., :3] * alpha, alpha], axis=2)       # premultiplied
    chans = []
    for c in range(4):
        im = Image.fromarray(np.ascontiguousarray(pm[..., c]), 'F')
        im = im.resize((img.width * s, img.height * s), Image.LANCZOS)
        chans.append(np.asarray(im, dtype=np.float32))
    pm2 = np.stack(chans, axis=2).clip(0, 1)
    al = pm2[..., 3]
    # alpha sharpening
    al2 = ((al - 0.5) * SHARP + 0.5).clip(0, 1)
    rgb = np.where(al[..., None] > 1e-4, pm2[..., :3] / np.maximum(al[..., None], 1e-4), 0).clip(0, 1)
    # mild unsharp on colour
    rgb_img = Image.fromarray((rgb * 255).astype(np.uint8), 'RGB').filter(ImageFilter.UnsharpMask(radius=1.2 * s / 2, percent=60, threshold=2))
    rgb = np.asarray(rgb_img, dtype=np.float32) / 255.0
    res = np.concatenate([rgb, al2[..., None]], axis=2)
    return (res * 255 + 0.5).astype(np.uint8)


for name, uw, uh, s in files:
    png = Image.open(os.path.join(game, 'EXTRACTED_DATA', 'files', name)).convert('RGBA')
    up = np.zeros((uh, uw, 4), np.uint8)
    up[:png.height, :png.width] = np.asarray(png)
    crc = zlib.crc32(up.tobytes()) & 0xffffffff
    hd = upscale(png, s)
    fn = os.path.join(out, '%08x.hdt' % crc)
    with open(fn, 'wb') as f:
        f.write(b'HDT1' + struct.pack('<IIIIII', crc, uw, uh, s, png.width, png.height))
        f.write(hd.tobytes())
    Image.fromarray(hd, 'RGBA').save(os.path.join(out, name + '.preview.png'))
    print(name, 'crc %08x' % crc, 'scale', s, '->', hd.shape[1], 'x', hd.shape[0], os.path.getsize(fn) // 1024, 'KB')
