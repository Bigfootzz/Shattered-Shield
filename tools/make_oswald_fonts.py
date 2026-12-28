#!/usr/bin/env python3
"""Generate Cube-engine bitmap font atlases from Oswald TTFs (SIL OFL 1.1).
Usage: make_oswald_fonts.py <ttf> <outname>   e.g. Oswald-SemiBold.ttf oswald
Writes data/fonts/<outname>.png and .cfg matching cinzel/digital format:
chars '!'..'~' plus DEL, defaulth 64, white glyphs with alpha."""
import sys
from PIL import Image, ImageDraw, ImageFont

ttf, name = sys.argv[1], sys.argv[2]
SIZE = 54          # glyph render size; cap height ~38px in 64px cell
CELL_H = 64
ROW_H = 68
PAD = 2
font = ImageFont.truetype(ttf, SIZE)
ascent, descent = font.getmetrics()
chars = [chr(c) for c in range(33, 127)]  # ! .. ~
# measure advances
items = []
for ch in chars:
    adv = font.getlength(ch)
    bbox = font.getbbox(ch)  # (l, t, r, b) relative to anchor origin
    items.append((ch, adv, bbox))
space_adv = font.getlength(' ')
defaultw = int(round(space_adv))
# pack rows in 512 width
rows, row, x = [], [], PAD
for ch, adv, bbox in items:
    w = max(1, int(round(adv)))
    if x + w + PAD > 512:
        rows.append(row); row, x = [], PAD
    row.append((ch, x, w, bbox)); x += w + PAD
rows.append(row)
H = ROW_H * len(rows)
img = Image.new('RGBA', (512, H), (0, 0, 0, 0))
draw = ImageDraw.Draw(img)
lines = [f'font {name} "data/fonts/{name}.png" 1 {defaultw} {CELL_H}', '']
min_top = min(bbox[1] for _, _, bbox in items)
top_off = 2 - min_top  # tallest glyph sits 2px below cell top; span fits 64px
for ri, row in enumerate(rows):
    y = ri * ROW_H + PAD
    for ch, cx, w, bbox in row:
        # draw with left bearing preserved: anchor at cx - bbox[0]... use draw.text xy as origin
        draw.text((cx, y + top_off), ch, font=font, fill=(255, 255, 255, 255), anchor='la')
        lines.append(f'fontchar\t{cx}\t{y}\t{w}\t\t\t// {ch if ch != chr(92) else "backslash"}')
lines.append('fontchar\t0\t0\t0\t\t\t// DEL')
img.save(f'data/fonts/{name}.png')
open(f'data/fonts/{name}.cfg', 'w').write('\n'.join(lines) + '\n')
print(name, img.size, 'rows', len(rows), 'defaultw', defaultw, 'ascent', ascent, 'descent', descent)
