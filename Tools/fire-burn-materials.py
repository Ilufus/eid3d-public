"""Build fire-burn semantic labels authored from the shipped atlases.

Labels only, no game art: 0 inert, 1 plant wood (char, no cut), 2 foliage
(burn away), 3 wood/straw structures (char, separate option). Coordinates
are pixels of a 512-square atlas, independent of the installed resolution.
Unlisted textures are inert unless scenery.json supplies reviewed wood
regions. Run from any directory; outputs go to Data/eid3d_materials/maps.
"""
from pathlib import Path
from PIL import Image, ImageDraw

# Wood includes bare branch cards: alpha-test alone is not leaf evidence.
LEAVES = [(0, 132, 137, 269), (0, 269, 140, 405),
          (112, 207, 168, 270), (371, 114, 433, 190),
          (160, 168, 318, 276), (174, 163, 310, 168), (165, 275, 257, 365),
          (318, 195, 434, 243), (0, 405, 193, 512),
          (193, 366, 307, 512)]
MAPS = {
    'tree02': (1, [(2, b) for b in LEAVES]),
    'tree03': (1, [(2, b) for b in LEAVES]),
    # nafltr73 crown1 UVs: u .331689..483397, v .033261..539398;
    # its solid palm part starts at u .488586. Cover the entire leaf chart,
    # including its fringe, and stop before the trunk's first texel (250).
    'tree04': (1, [(2, (164, 0, 250, 281)), (2, (469, 160, 512, 280))]),
    'tree28': (1, [(2, (96, 0, 512, 512))]),
    'tree29': (1, [(2, (96, 0, 512, 512))]),
    'deathtree': (1, []),
    'bush03': (2, []), 'bushset01': (2, []), 'bushset02': (2, []),
    # Mixed orc atlases: stone, plaster, hide and bone remain inert.
    'gporcatlas69': (0, [(3, (256, 0, 512, 170)), (3, (0, 170, 256, 340))]),
    'gporcbark78': (3, []),
    'samorcut01': (0, [(3, (0, 0, 170, 170)), (3, (0, 170, 170, 340)),
                         (3, (340, 170, 512, 340))]),
    'orcbridge00': (0, [(3, (0, 0, 512, 175)), (3, (170, 175, 512, 512))]),
}
# The narrow fronds share rows with solid bark. Rectangular masks here
# would cut the bark's edge: trace the frond's envelope instead.
NEEDLE = [(217, 183), (216, 153), (225, 129), (231, 105), (239, 87),
          (247, 120), (252, 159), (247, 184), (238, 194), (226, 187)]

def labels(name):
    base, boxes = MAPS[name]
    im = Image.new('P', (512, 512), base)
    im.putpalette([70, 80, 90, 85, 40, 15, 60, 210, 60, 220, 150, 50] + [0] * (768 - 12))
    draw = ImageDraw.Draw(im)
    for kind, (x0, y0, x1, y1) in boxes:
        draw.rectangle((x0, y0, x1 - 1, y1 - 1), fill=kind)
    if name in ('tree02', 'tree03'):
        draw.polygon(NEEDLE, fill=2)
    return im

if __name__ == '__main__':
    out = Path(__file__).resolve().parents[1] / 'Data/eid3d_materials/maps'
    for name in MAPS:
        labels(name).save(out / ('burn_' + name + '.png'), optimize=True)
    print(f'{len(MAPS)} burn label maps')
