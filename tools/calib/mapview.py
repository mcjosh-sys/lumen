# usage: python -I mapview.py <map.json> <out.png> [table]
# Renders a flatmap.py map: one panel each for rg, bg, g (and the reference's own rg, bg), as a
# diverging false colour (blue below 1, red above; full scale ±span), plus a 12x9 text table.
import sys, json
from PIL import Image, ImageDraw

m = json.load(open(sys.argv[1])); cols, rows = m["cols"], m["rows"]
names = [("rg", 0.15), ("bg", 0.15), ("g", 0.35), ("ref_rg", 0.15), ("ref_bg", 0.15)]
S = max(1, 240 // cols)
W, H = cols * S, rows * S
sheet = Image.new('RGB', ((W + 10) * 3, (H + 24) * 2), 'white')
d = ImageDraw.Draw(sheet)
for k, (name, span) in enumerate(names):
    v = m[name]
    im = Image.new('RGB', (cols, rows))
    for y in range(rows):
        for x in range(cols):
            t = max(-1.0, min(1.0, (v[y * cols + x] - 1.0) / span))
            if t >= 0: c = (255, int(255 * (1 - t)), int(255 * (1 - t)))
            else: c = (int(255 * (1 + t)), int(255 * (1 + t)), 255)
            im.putpixel((x, y), c)
    im = im.resize((W, H), Image.NEAREST)
    ox, oy = (k % 3) * (W + 10), (k // 3) * (H + 24)
    sheet.paste(im, (ox, oy + 20))
    d.text((ox + 2, oy + 4), f"{name} ±{span:.2f}", fill='black')
sheet.save(sys.argv[2])
if len(sys.argv) > 3:
    for name, _ in names[:3]:
        v = m[name]
        print(f"{name} deviation % (12x9 blocks)")
        bx, by = cols // 12, rows // 9
        for j in range(9):
            row = []
            for i in range(12):
                c = [v[y * cols + x] for y in range(j * by, (j + 1) * by) for x in range(i * bx, (i + 1) * bx)]
                row.append(f"{(sum(c) / len(c) - 1) * 100:+5.1f}")
            print("  " + " ".join(row))
