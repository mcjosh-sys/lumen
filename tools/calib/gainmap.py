# usage: python -I gainmap.py <file.dng> — decode the OpcodeList2 GainMaps (one per Bayer phase)
# and print the R/G, B/G gain ratios (centre-normalised) by radius, plus the G gain falloff.
import sys, struct, math
d = open(sys.argv[1], 'rb').read()
le = d[:2] == b'II'
E = '<' if le else '>'
off = struct.unpack(E + 'I', d[4:8])[0]
n = struct.unpack(E + 'H', d[off:off + 2])[0]
cfa = None; ol2 = None
for i in range(n):
    tag, typ, cnt, val = struct.unpack(E + 'HHII', d[off + 2 + 12 * i: off + 14 + 12 * i])
    if tag == 51009: ol2 = d[val:val + cnt]
    if tag == 33422: cfa = list(d[off + 2 + 12 * i + 8: off + 2 + 12 * i + 12][:4])
# Opcode lists are always big-endian.
cnt = struct.unpack('>I', ol2[:4])[0]; p = 4; maps = []
for k in range(cnt):
    oid, ver, flags, size = struct.unpack('>IIII', ol2[p:p + 16]); p += 16
    body = ol2[p:p + size]; p += size
    if oid != 9: continue
    top, left, bottom, right, plane, planes, rp, cp, mpv, mph = struct.unpack('>10I', body[:40])
    spv, sph, orv, orh = struct.unpack('>4d', body[40:72]); mpl = struct.unpack('>I', body[72:76])[0]
    g = struct.unpack('>%df' % (mpv * mph * mpl), body[76:76 + 4 * mpv * mph * mpl])
    maps.append(((top, left), mpv, mph, g))
print("CFA", cfa, "maps", [(m[0], m[1], m[2]) for m in maps])
# Bayer phase (top,left) -> colour via the CFA pattern (0=R,1=G,2=B).
col = {}
for (tl, mpv, mph, g) in maps:
    c = cfa[tl[0] * 2 + tl[1]]
    col.setdefault(c, []).append(g)
mpv, mph = maps[0][1], maps[0][2]
G = [sum(v) / len(col[1]) for v in zip(*col[1])]
R, B = col[0][0], col[2][0]
ci = (mpv // 2) * mph + mph // 2
bins = {}
for y in range(mpv):
    for x in range(mph):
        i = y * mph + x
        rho = math.hypot(x / (mph - 1) - 0.5, (y / (mpv - 1) - 0.5) * 3 / 4) / math.hypot(0.5, 0.375)
        b = min(5, int(rho * 6))
        bins.setdefault(b, []).append(((R[i] / G[i]) / (R[ci] / G[ci]), (B[i] / G[i]) / (B[ci] / G[ci]), G[i] / G[ci]))
for b in sorted(bins):
    v = bins[b]; m = lambda k: sum(t[k] for t in v) / len(v)
    print(f"rho {b/6:.2f}-{(b+1)/6:.2f} n={len(v):3d}  gainR/gainG {m(0):.3f}  gainB/gainG {m(1):.3f}  gainG {m(2):.3f}")
print("corner gains R G B:", round(R[0], 3), round(G[0], 3), round(B[0], 3), " centre:", round(R[ci], 3), round(G[ci], 3), round(B[ci], 3))
