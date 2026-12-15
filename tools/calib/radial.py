# usage: python -I radial.py <map.json> — median radial profiles of a shadingpair map
import sys, json, math
m = json.load(open(sys.argv[1])); cols, rows = m["cols"], m["rows"]
bins = 12
acc = {k: [[] for _ in range(bins)] for k in ("rg", "bg", "g")}
for y in range(rows):
    for x in range(cols):
        if m["rg"][y][x] is None: continue
        rho = math.hypot((x + 0.5) / cols - 0.5, ((y + 0.5) / rows - 0.5) * rows / cols) / math.hypot(0.5, 0.5 * rows / cols)
        b = min(bins - 1, int(rho * bins))
        for k in acc: acc[k][b].append(m[k][y][x])
med = lambda v: sorted(v)[len(v) // 2] if v else float('nan')
for b in range(bins):
    print(f"rho {b/bins:.2f}-{(b+1)/bins:.2f} n={len(acc['rg'][b]):4d}  R/G {med(acc['rg'][b]):.3f}  B/G {med(acc['bg'][b]):.3f}  G {med(acc['g'][b]):.3f}")
