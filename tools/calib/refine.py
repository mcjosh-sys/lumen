# usage: [STRENGTH=0.3 MAXG=2] python -I refine.py <table.json> <residual-map.json> <out.json>
# One refinement step: <residual-map> is flatmap.py of a flat-field shot already corrected with
# <table> at full weight (applyfix.py with WEIGHT=1, or the app in the calibration's light) against
# the same 12MP references. STRENGTH and MAXG must be the brightness strength and cap that
# correction used (the app's and applyfix's defaults: 0.3 and 2). The smooth part of the residual
# is folded back into the full-strength gains:
#   applied brightness a = min(kG, MAXG)^STRENGTH, so the true gain is kG' = a / g;
#   colour is applied at full strength, so kR'/kG' = (kR/kG) / rg and kB'/kG' = (kB/kG) / bg.
# With STRENGTH < 1 the residual g keeps the brightness the fix leaves out on purpose; dividing by
# g alone would read that as error and push kG ever further over repeated passes.
import sys, json, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from maketable import fit   # noqa: E402

STRENGTH = float(os.environ.get("STRENGTH", "0.3"))
MAXG = float(os.environ.get("MAXG", "2"))

t = json.load(open(sys.argv[1]))
m = json.load(open(sys.argv[2]))
f = fit(m, t["gx"], t["gy"])
n = t["gx"] * t["gy"]
kG, kR, kB = [], [], []
for i in range(n):
    applied = min(t["kG"][i], MAXG) ** STRENGTH
    g = applied / f["g"][i]   # the residual includes exactly the (capped) gain applied
    kG.append(g)
    kR.append(g * (t["kR"][i] / t["kG"][i]) / f["rg"][i])
    kB.append(g * (t["kB"][i] / t["kG"][i]) / f["bg"][i])
t.update({"kR": kR, "kG": kG, "kB": kB, "refined": t.get("refined", 0) + 1})
json.dump(t, open(sys.argv[3], "w"))
print(f"kR {min(kR):.3f}..{max(kR):.3f}  kG {min(kG):.3f}..{max(kG):.3f}  kB {min(kB):.3f}..{max(kB):.3f}")
