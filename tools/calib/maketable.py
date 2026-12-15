# usage: python -I maketable.py <map.json> <gx> <gy> <out.json> [--java]
# Fits a gx x gy bilinear grid (nodes on the image edges, least squares) to a flatmap.py map and
# turns it into per-node linear gains that make the 108MP path match the 12MP path:
#   kG = 1/g,  kR = kG/rg,  kB = kG/bg      (unity at the image centre by construction of the map)
# --java prints the table as Java array literals for HiresShading.
import sys, json, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fitgrid import solve, bilinear_rows   # noqa: E402

def fit(m, gx, gy):
    A = bilinear_rows(m["cols"], m["rows"], gx, gy)
    return {ch: solve(A, m[ch]) for ch in ("rg", "bg", "g")}

def main():
    m = json.load(open(sys.argv[1]))
    gx, gy, out = int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
    f = fit(m, gx, gy)
    kG = [1 / g for g in f["g"]]
    kR = [k / r for k, r in zip(kG, f["rg"])]
    kB = [k / b for k, b in zip(kG, f["bg"])]
    t = {"gx": gx, "gy": gy, "kR": kR, "kG": kG, "kB": kB, "source": m.get("test"), "ref": m.get("ref")}
    json.dump(t, open(out, "w"))
    print(f"kR {min(kR):.3f}..{max(kR):.3f}  kG {min(kG):.3f}..{max(kG):.3f}  kB {min(kB):.3f}..{max(kB):.3f}")
    if "--java" in sys.argv:
        for name, v in (("R", kR), ("G", kG), ("B", kB)):
            print(f"    private static final float[] K_{name} = {{")
            for y in range(gy):
                print("            " + ", ".join(f"{x:.4f}f" for x in v[y * gx:(y + 1) * gx]) + ",")
            print("    };")

if __name__ == "__main__":
    main()
