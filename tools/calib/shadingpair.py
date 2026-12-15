# usage: [LO=20] python -I shadingpair.py <test.jpg> <ref.jpg> [cols rows] [out.json]
# (LO: cells with any 8-bit channel below it are skipped; 50 drops dark, noisy cells)
# Colour-shading error of <test> relative to <ref>, two shots of the same static scene from the same
# sensor (108MP remosaic vs the shading-corrected 12MP path). Both are box-averaged to a cols x rows
# grid, linearised (sRGB), and per cell the ratios (R/G)test/(R/G)ref and (B/G)test/(B/G)ref are
# taken, normalised to the centre median. Cells that are dark, clipped, or on strong edges are masked.
import sys, json, os
LO = int(os.environ.get("LO", "20"))
from PIL import Image

def lin(v):
    v /= 255.0
    return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4

def grid(path, cols, rows):
    im = Image.open(path)
    im.draft('RGB', (cols * 16, rows * 16))   # DCT-domain downscale for the 108MP decode
    im = im.convert('RGB').resize((cols, rows), Image.BOX)
    return [[im.getpixel((x, y)) for x in range(cols)] for y in range(rows)], im

def main():
    test, ref = sys.argv[1], sys.argv[2]
    cols = int(sys.argv[3]) if len(sys.argv) > 3 else 96
    rows = int(sys.argv[4]) if len(sys.argv) > 4 else 72
    out = sys.argv[5] if len(sys.argv) > 5 else None
    t, _ = grid(test, cols, rows)
    r, _ = grid(ref, cols, rows)
    rr = [[None] * cols for _ in range(rows)]
    bb = [[None] * cols for _ in range(rows)]
    yr = [[None] * cols for _ in range(rows)]
    for y in range(rows):
        for x in range(cols):
            tp, rp = t[y][x], r[y][x]
            if min(tp) < LO or max(tp) > 235 or min(rp) < LO or max(rp) > 235:
                continue
            # Edge mask: big luma change to the right/below in the reference.
            ly = sum(rp)
            edge = False
            for dx, dy in ((1, 0), (0, 1), (-1, 0), (0, -1)):
                nx, ny = x + dx, y + dy
                if 0 <= nx < cols and 0 <= ny < rows and abs(sum(r[ny][nx]) - ly) > 0.25 * ly:
                    edge = True
            if edge:
                continue
            tl = [lin(float(c)) for c in tp]
            rl = [lin(float(c)) for c in rp]
            rr[y][x] = (tl[0] / tl[1]) / (rl[0] / rl[1])
            bb[y][x] = (tl[2] / tl[1]) / (rl[2] / rl[1])
            yr[y][x] = (tl[1]) / (rl[1])
    def centre_median(m):
        v = sorted(m[y][x] for y in range(rows * 3 // 8, rows * 5 // 8) for x in range(cols * 3 // 8, cols * 5 // 8)
                   if m[y][x] is not None)
        return v[len(v) // 2] if v else 1.0
    for m in (rr, bb, yr):
        c = centre_median(m)
        for y in range(rows):
            for x in range(cols):
                if m[y][x] is not None:
                    m[y][x] /= c
    valid = sum(1 for y in range(rows) for x in range(cols) if rr[y][x] is not None)
    print(f"{test.split('/')[-1]} vs {ref.split('/')[-1]}: grid {cols}x{rows}, {valid} valid cells")
    # Ring statistics: distance from centre in 5 bands.
    import math
    bands = [[] for _ in range(5)]
    for y in range(rows):
        for x in range(cols):
            if rr[y][x] is None: continue
            d = math.hypot((x + 0.5) / cols - 0.5, (y + 0.5) / rows - 0.5) / math.hypot(0.5, 0.5)
            bands[min(4, int(d * 5))].append((rr[y][x], bb[y][x], yr[y][x]))
    for i, b in enumerate(bands):
        if not b: continue
        n = len(b)
        print(f"  r {i*0.2:.1f}-{i*0.2+0.2:.1f}: n={n:4d}  R/G {sum(v[0] for v in b)/n:.3f}  B/G {sum(v[1] for v in b)/n:.3f}  G {sum(v[2] for v in b)/n:.3f}")
    # Coarse table (8x6 blocks of the grid): R/G and B/G ratios in percent deviation.
    bx, by = cols // 12, rows // 9
    for name, m in (("R/G", rr), ("B/G", bb), ("G", yr)):
        print(f"  {name} deviation % (12x9 blocks, '.' = no data)")
        for j in range(9):
            row = []
            for i in range(12):
                v = [m[y][x] for y in range(j * by, (j + 1) * by) for x in range(i * bx, (i + 1) * bx) if m[y][x] is not None]
                row.append(f"{(sorted(v)[len(v)//2] - 1) * 100:+5.1f}" if len(v) >= 3 else "    .")
            print("   " + " ".join(row))
    if out:
        json.dump({"cols": cols, "rows": rows, "rg": rr, "bg": bb, "g": yr}, open(out, "w"))

main()
