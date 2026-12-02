"""Region maps (label masks: classes.json palette indices only, no image
content) for the Dejavu final-fight golem (model djwarden): its body texture
djwbody, the damage stages djwcrack and djwbreak that replace it, and its
blade djwblade. The art is a tile atlas of pale carved stone, blue crystal
facets, brass trim and (blade) blood:
  crystal (37): blue facets (hue 180-250, s > .62, or s > .4 and v > .62);
  trim (13 bronze): brass inlay lines (hue 25-55, s > .45, v > .35);
  blood (68 flesh_wet): dark red on the blade (hue < 15 or > 340, s > .5).
Everything else keeps the texture's class in units.json (stone; the blade is
crystal, so its pale stone chips, s < .3 and v > .45, take stone 36). The
dark blue-grey stone tile (s median .39, v median .36) stays stone.
usage: py -3 -I Tools/material-golem-maps.py <game root> <maps folder> <review.png>"""
import json, os, struct, sys
import numpy as np
from PIL import Image, ImageFilter

CRYSTAL, TRIM, BLOOD, STONE = 37, 13, 68, 36
SIDE = 256
TOOL = 'Tools/material-golem-maps.py'
NAMES = ('djwbody', 'djwcrack', 'djwbreak', 'djwblade')


def members(path):
    f = open(path, 'rb').read()
    magic, count, table, names_size = struct.unpack_from('<4I', f, 0)
    if magic != 0x019CE23C:
        raise ValueError(path)
    names = f[table + count * 22:table + count * 22 + names_size]
    out = {}
    for i in range(count):
        e = table + i * 22
        size, offset = struct.unpack_from('<2I', f, e + 4)
        length, name = struct.unpack_from('<HI', f, e + 16)
        out[names[name:name + length].decode('latin1').lower()] = f[offset:offset + size]
    return out


def mmp_8888(data):
    w, h = struct.unpack_from('<2I', data, 4)
    if data[16:18] != b'\x88\x88':
        raise ValueError('not an 8888 MMP')
    return Image.frombytes('RGBA', (w, h), data[76:76 + w * h * 4], 'raw', 'BGRA')


def hsv(rgb):
    m = rgb / 255.0
    mx = m.max(-1); mn = m.min(-1); rng = mx - mn; d = np.maximum(rng, 1e-6)
    r, g, b = m[..., 0], m[..., 1], m[..., 2]
    h = np.where(mx == r, ((g - b) / d) % 6, np.where(mx == g, (b - r) / d + 2, (r - g) / d + 4)) * 60
    return h, np.where(mx > 0, rng / np.maximum(mx, 1e-6), 0), mx


def majority(mask):
    """Share of the 1024 texels under each map texel, as a mask at SIDE."""
    return np.asarray(Image.fromarray((mask * 255).astype(np.uint8)).resize((SIDE, SIDE), Image.BOX)) >= 128


game, maps, review = sys.argv[1:4]
archive = members(os.path.join(game, 'MODS', 'Dejavu', 'res', 'bahtexture.res'))
tiles = []
for n in NAMES:
    art = np.asarray(mmp_8888(archive[n + '.mmp']).convert('RGB')).astype(np.float32)
    h, s, v = hsv(art)
    blue = (h >= 180) & (h <= 250)
    crystal = majority(blue & ((s > .62) | ((s > .4) & (v > .62))))
    pale = majority((s < .3) & (v > .45))
    trim = majority((h >= 25) & (h <= 55) & (s > .45) & (v > .35))
    blood = majority(((h < 15) | (h > 340)) & (s > .5) & (v > .15))
    labels = np.zeros((SIDE, SIDE), np.uint8)
    if n == 'djwblade':
        labels[pale] = STONE
    else:
        labels[crystal] = CRYSTAL
    labels[trim] = TRIM
    labels[blood] = BLOOD
    labels = np.asarray(Image.fromarray(labels).filter(ImageFilter.ModeFilter(3)))
    image = Image.fromarray(labels, 'P')
    palette = [0] * 768
    for index, colour in ((CRYSTAL, (80, 200, 255)), (TRIM, (200, 150, 60)), (BLOOD, (200, 40, 40)), (STONE, (140, 130, 120))):
        palette[index * 3:index * 3 + 3] = colour
    image.putpalette(palette)
    image.save(os.path.join(maps, n + '.png'), optimize=True)
    with open(os.path.join(maps, n + '.json'), 'w') as sidecar:
        json.dump({"status": "generated", "by": TOOL + " (labels only; 0 = the texture's class from units.json)",
                   "source": n + '.mmp'}, sidecar, separators=(', ', ': '))
    small = np.asarray(Image.fromarray(art.astype(np.uint8)).resize((SIDE, SIDE), Image.BOX))
    lab = np.asarray(image.convert('RGB')).copy()
    lab[labels == 0] = (small[labels == 0] * .35).astype(np.uint8)
    view = Image.new('RGB', (SIDE * 2, SIDE)); view.paste(Image.fromarray(small), (0, 0)); view.paste(Image.fromarray(lab), (SIDE, 0))
    tiles.append(view.resize((SIDE * 4, SIDE * 2), Image.NEAREST))
    print(n, {int(k): int(c) for k, c in zip(*np.unique(labels, return_counts=True))})
sheet = Image.new('RGB', (SIDE * 4, SIDE * 2 * len(tiles)))
for i, tile in enumerate(tiles):
    sheet.paste(tile, (0, i * SIDE * 2))
sheet.save(review)
