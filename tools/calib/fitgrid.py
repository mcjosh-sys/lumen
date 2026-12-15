# usage: python -I fitgrid.py <map.json> [<mapA.json> <mapB.json>]
# How coarse can the correction grid be? For each map channel (rg, bg, g), fits bilinear grids of
# several sizes (node values by least squares over the cells) and reports the RMS residual in %.
# With two maps of the same quantity from independent shots (A, B), also reports the per-cell
# noise floor: RMS of (A - B) / sqrt(2).
import sys, json, math

def solve(A, b):
    """Dense least squares via normal equations + Gauss-Jordan (small systems only)."""
    n = len(A[0])
    M = [[0.0] * (n + 1) for _ in range(n)]
    for row, y in zip(A, b):
        nz = [(j, v) for j, v in enumerate(row) if v]
        for j, vj in nz:
            Mj = M[j]
            for k, vk in nz:
                Mj[k] += vj * vk
            Mj[n] += vj * y
    for i in range(n):
        M[i][i] += 1e-9
    for c in range(n):
        p = max(range(c, n), key=lambda r: abs(M[r][c]))
        M[c], M[p] = M[p], M[c]
        pv = M[c][c]
        for k in range(c, n + 1):
            M[c][k] /= pv
        for r in range(n):
            if r != c and M[r][c]:
                f = M[r][c]
                for k in range(c, n + 1):
                    M[r][k] -= f * M[c][k]
    return [M[i][n] for i in range(n)]

def bilinear_rows(cols, rows, gx, gy):
    """Design matrix: cell centre -> weights of the gx x gy grid nodes (nodes span the image edges)."""
    A = []
    for y in range(rows):
        fy = (y + 0.5) / rows * (gy - 1)
        y0 = min(gy - 2, int(fy)); ty = fy - y0
        for x in range(cols):
            fx = (x + 0.5) / cols * (gx - 1)
            x0 = min(gx - 2, int(fx)); tx = fx - x0
            r = [0.0] * (gx * gy)
            r[y0 * gx + x0] += (1 - tx) * (1 - ty)
            r[y0 * gx + x0 + 1] += tx * (1 - ty)
            r[(y0 + 1) * gx + x0] += (1 - tx) * ty
            r[(y0 + 1) * gx + x0 + 1] += tx * ty
            A.append(r)
    return A

def rms(v):
    return math.sqrt(sum(x * x for x in v) / len(v)) * 100

def main():
    m = json.load(open(sys.argv[1])); cols, rows = m["cols"], m["rows"]
    if len(sys.argv) > 3:
        a = json.load(open(sys.argv[2])); b = json.load(open(sys.argv[3]))
        for ch in ("rg", "bg", "g"):
            d = [(x - y) / math.sqrt(2) for x, y in zip(a[ch], b[ch])]
            print(f"noise floor {ch}: {rms(d):.2f}% per cell")
    for gx, gy in [tuple(map(int, s.split("x"))) for s in __import__("os").environ.get("GRIDS", "5x4 9x7 13x10 17x13").split()]:
        A = bilinear_rows(cols, rows, gx, gy)
        line = []
        for ch in ("rg", "bg", "g"):
            v = m[ch]
            sol = solve(A, v)
            res = [sum(w * s for w, s in zip(r, sol) if w) - y for r, y in zip(A, v)]
            line.append(f"{ch} {rms(res):.2f}%")
        print(f"grid {gx:2d}x{gy:2d}: " + "  ".join(line))

if __name__ == "__main__":
    main()
