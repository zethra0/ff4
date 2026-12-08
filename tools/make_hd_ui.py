# Part of FF4 HD Mod, Copyright (C) 2026 zethra0, licensed under the GNU GPL v3.
"""Build HD replacements for the interface textures (window frames, buttons, cursor, scroll bars, portraits, battle numbers...).

The game uploads each of them as RGBA padded (top-left) to a power-of-two texture; the mod recognises the upload by CRC32 and swaps in an
upscaled version (texture coordinates are normalised, so a bigger texture simply looks sharper).  Start the game once with
DevTools=1 and DumpTextures=1 in hdmod.ini, open the menus, play a short battle, then run this tool on the folder the dumps went to.

Upscale = Lanczos on premultiplied RGBA + alpha-edge sharpening, the same recipe as make_hd_icons.py.
Output files go to <out_dir>/ui/<crc>.hdt (format: see make_hd_icons.py).
usage: python make_hd_ui.py <dump_dir> <out_dir>
"""
import sys, os, struct, zlib
import numpy as np
from PIL import Image, ImageFilter

dump_dir, out_dir = sys.argv[1], os.path.join(sys.argv[2], 'ui')
os.makedirs(out_dir, exist_ok=True)

# crc of the padded upload -> (scale, tiling).  Tiling textures are wrapped around before resampling so repeats stay seamless.
TEXTURES = {
    0x9d118dee: (4, False),   # window frames and row highlights
    0x34e48ab0: (4, False),   # scroll bar and its arrows
    0xa02b8594: (4, False),   # battle digits, hit / miss / critical captions, auto-battle label
    0x6a004d64: (4, False),   # ATB gauge
    0xe14e583b: (4, False),   # hand cursor
    0x949404b8: (3, False),   # speech bubble
    0xf8b68680: (4, False),   # exclamation bubble
    0xa4193ff3: (4, False),   # character portraits
    0xfaaa639c: (4, False),   # "more text" arrow
    0x17ec1f51: (4, False),   # round buttons
    0xcbc64573: (4, False),   # slider knob
    0x6b23dedb: (4, False),   # slider bar
    0x9a8add54: (2, True),    # menu background pattern
    0xbc63217d: (3, False),   # title menu captions
    0x5e7150d6: (2, False),   # publisher logo
    0xf03c6a44: (2, False),   # publisher logo
}
SHARP = 1.9


def upscale(img, s, tile):
    a = np.asarray(img, dtype=np.float32) / 255.0
    alpha = a[..., 3:4]
    pm = np.concatenate([a[..., :3] * alpha, alpha], axis=2)
    pad = 8 if tile else 0
    if pad:
        pm = np.pad(pm, ((pad, pad), (pad, pad), (0, 0)), mode='wrap')
    h, w = pm.shape[:2]
    chans = []
    for c in range(4):
        im = Image.fromarray(np.ascontiguousarray(pm[..., c]), 'F').resize((w * s, h * s), Image.LANCZOS)
        chans.append(np.asarray(im, dtype=np.float32))
    pm2 = np.stack(chans, axis=2).clip(0, 1)
    if pad:
        pm2 = pm2[pad * s:-pad * s, pad * s:-pad * s]
    al = pm2[..., 3]
    al2 = ((al - 0.5) * SHARP + 0.5).clip(0, 1)
    rgb = np.where(al[..., None] > 1e-4, pm2[..., :3] / np.maximum(al[..., None], 1e-4), 0).clip(0, 1)
    rgb_img = Image.fromarray((rgb * 255).astype(np.uint8), 'RGB').filter(ImageFilter.UnsharpMask(radius=1.2 * s / 2, percent=60, threshold=2))
    rgb = np.asarray(rgb_img, dtype=np.float32) / 255.0
    return (np.concatenate([rgb, al2[..., None]], axis=2) * 255 + 0.5).astype(np.uint8)


def read_tga(path):
    b = open(path, 'rb').read()
    w, h = struct.unpack('<HH', b[12:16])
    px = np.frombuffer(b, np.uint8, w * h * 4, 18).reshape(h, w, 4)
    return px[..., [2, 1, 0, 3]].copy()          # BGRA -> RGBA, the order the game uploads


done = set()
for name in sorted(os.listdir(dump_dir)):
    if not (name.startswith('tex_') and name.endswith('.tga')):
        continue
    up = read_tga(os.path.join(dump_dir, name))
    crc = zlib.crc32(up.tobytes()) & 0xffffffff
    if crc not in TEXTURES or crc in done:
        continue
    done.add(crc)
    s, tile = TEXTURES[crc]
    uh, uw = up.shape[:2]
    ys, xs = np.nonzero(up[..., 3])
    cw, ch = (uw, uh) if tile else (int(xs.max()) + 1, int(ys.max()) + 1)
    hd = upscale(Image.fromarray(up[:ch, :cw], 'RGBA'), s, tile)
    fn = os.path.join(out_dir, '%08x.hdt' % crc)
    with open(fn, 'wb') as f:
        f.write(b'HDT1' + struct.pack('<IIIIII', crc, uw, uh, s, cw, ch))
        f.write(hd.tobytes())
    print('%08x %dx%d -> x%d (%dx%d) %d KB' % (crc, uw, uh, s, hd.shape[1], hd.shape[0], os.path.getsize(fn) // 1024))
missing = [('%08x' % c) for c in TEXTURES if c not in done]
if missing:
    print('not found in the dumps:', ' '.join(missing))
