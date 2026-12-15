# usage: python -I shading.py <jpeg>... — colour-shading score for 108MP stills.
# Downscale to 48x36 cells (250 px at 12000x9000), YCbCr; report Cb/Cr spread in the outer ring
# versus the centre, and the mean |step| between neighbouring cells (blockiness), for cells
# that are not too dark or clipped.
import sys
from PIL import Image
for f in sys.argv[1:]:
    im = Image.open(f); w, h = im.size
    s = im.convert('YCbCr').resize((48, 36), Image.BOX)
    px = s.load()
    ring, centre, steps = [], [], []
    for y in range(36):
        for x in range(48):
            Y, cb, cr = px[x, y]
            if Y < 40 or Y > 235: continue
            d = ((cb - 128) ** 2 + (cr - 128) ** 2) ** 0.5
            edge = min(x, y, 47 - x, 35 - y)
            (ring if edge < 5 else centre if edge > 10 else []).append(d)
            if x < 47:
                Y2, cb2, cr2 = px[x + 1, y]
                if 40 <= Y2 <= 235: steps.append(abs(cb - cb2) + abs(cr - cr2))
    m = lambda a: sum(a) / len(a) if a else float('nan')
    print(f"{f.split('/')[-1]} {w}x{h} ringChroma {m(ring):.1f} centreChroma {m(centre):.1f} cellStep {m(steps):.2f} n={len(ring)}/{len(centre)}")
