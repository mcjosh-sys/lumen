# usage: python -I flatmap.py <cols> <rows> <out.json> <test.jpg>... -- <ref.jpg>...
# Flat-field colour-shading map of <test> (the 108MP path) against <ref> (the shading-corrected 12MP
# path), both shot of the same flat, evenly lit target. Several shots per side are averaged.
# Per cell: channel means in float (gamma-encoded box average, then sRGB-linearised), and the ratios
#   rg = (R/G)test / (R/G)ref,  bg = (B/G)test / (B/G)ref,  g = Gtest / Gref
# normalised to the centre cell average. A cell's rg is the factor by which the 108MP path has too
# much red relative to green there, so the correction gain for R is 1/rg (likewise B; G for luma).
import sys, json
from PIL import Image

def lin(v):
    v /= 255.0
    return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4

def cells(path, cols, rows):
    im = Image.open(path)
    im.draft('RGB', (cols * 8, rows * 8))
    im = im.convert('RGB')
    out = []
    for band in im.split():
        f = band.convert('F').resize((cols, rows), Image.BOX)
        out.append(list(f.getdata()))
    return out   # [R[], G[], B[]], gamma-encoded floats 0..255

def mean_of(paths, cols, rows):
    acc = None
    for p in paths:
        c = cells(p, cols, rows)
        acc = c if acc is None else [[a + b for a, b in zip(x, y)] for x, y in zip(acc, c)]
    return [[lin(v / len(paths)) for v in ch] for ch in acc]

def main():
    cols, rows, out = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
    rest = sys.argv[4:]
    k = rest.index('--')
    test, ref = rest[:k], rest[k + 1:]
    T = mean_of(test, cols, rows)
    R = mean_of(ref, cols, rows)
    n = cols * rows
    rg = [(T[0][i] / T[1][i]) / (R[0][i] / R[1][i]) for i in range(n)]
    bg = [(T[2][i] / T[1][i]) / (R[2][i] / R[1][i]) for i in range(n)]
    g = [T[1][i] / R[1][i] for i in range(n)]
    # Also the reference's own chroma field (how flat the target and its light are).
    ref_rg = [R[0][i] / R[1][i] for i in range(n)]
    ref_bg = [R[2][i] / R[1][i] for i in range(n)]
    def centre(m):
        # Normalise to the central fifth of the frame in each direction (a few dozen cells): a
        # handful of centre cells is noisy enough to shift the white balance of the correction.
        x0, x1 = cols * 2 // 5, cols - cols * 2 // 5
        y0, y1 = rows * 2 // 5, rows - rows * 2 // 5
        idx = [y * cols + x for y in range(y0, y1) for x in range(x0, x1)]
        c = sum(m[i] for i in idx) / len(idx)
        return [v / c for v in m]
    res = {"cols": cols, "rows": rows, "test": test, "ref": ref,
           "rg": centre(rg), "bg": centre(bg), "g": centre(g),
           "ref_rg": centre(ref_rg), "ref_bg": centre(ref_bg),
           "ref_level": [R[1][i] for i in range(n)], "test_level": [T[1][i] for i in range(n)]}
    json.dump(res, open(out, 'w'))
    for name in ("rg", "bg", "g", "ref_rg", "ref_bg"):
        m = res[name]
        print(f"{name:7s} min {min(m):.3f} max {max(m):.3f}")

main()
