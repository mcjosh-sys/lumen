# Reference implementation of Lumen's 108MP shading fix (src/.../HiresShading.java), same maths:
#   [WEIGHT=1] python -I applyfix.py <table.json> <in.jpg> <out.png> [width]     decode (downscaled
#       to width, default 1500), convert to NV21 (4:2:0, chroma = 2x2 mean), fix, convert back, save
#   [WEIGHT=1] python -I applyfix.py <table.json> --nv21 <in.nv21> <w> <h> <out.nv21>
# <table.json> is maketable.py output (linear node gains kR, kG, kB on a gx x gy grid whose nodes
# sit on the image edges). Per node, gamma domain, with WEIGHT = HiresShading.weight (1 = the
# calibration's light): sG = min(kG, MAXG)^(STRENGTH*WEIGHT/2.2), cR = (kR/kG)^(WEIGHT/2.2),
# cB = (kB/kG)^(WEIGHT/2.2); bilinear at each 2x2 block's centre (vertical, then horizontal). Per
# pixel: JFIF R'G'B' from Y and the block's chroma; all three scaled by sG, R' and B' also by the
# colour gains, faded out as max(R',G',B') goes FADE_LO -> FADE_HI; then back to Y (per pixel) and
# Cb/Cr (block mean). Env: WEIGHT (default 1), STRENGTH (default 0.3), MAXG (default 2).
import sys, json, os

GAMMA = 2.2
WEIGHT = float(os.environ.get("WEIGHT", "1"))
STRENGTH = float(os.environ.get("STRENGTH", "0.3"))
MAXG = float(os.environ.get("MAXG", "2"))
FADE_LO, FADE_HI = 215.0, 250.0

def nodes(t):
    sg, cr, cb = [], [], []
    for kr, kg, kb in zip(t["kR"], t["kG"], t["kB"]):
        sg.append(min(kg, MAXG) ** (STRENGTH * WEIGHT / GAMMA))
        cr.append((kr / kg) ** (WEIGHT / GAMMA))
        cb.append((kb / kg) ** (WEIGHT / GAMMA))
    return sg, cr, cb

def clamp(v):
    i = int(v + 0.5)   # truncation toward zero, as Java's (int) cast
    return 0 if i < 0 else min(255, i)

def fix_nv21(buf, w, h, t):
    gx, gy = t["gx"], t["gy"]
    SG, CR, CB = nodes(t)
    cw, ch = w // 2, h // 2
    x0s, txs = [], []
    for bx in range(cw):
        fx = (2 * bx + 1) / w * (gx - 1)
        i = min(gx - 2, int(fx)); x0s.append(i); txs.append(fx - i)
    span = FADE_HI - FADE_LO
    for by in range(ch):
        fy = (2 * by + 1) / h * (gy - 1)
        y0 = min(gy - 2, int(fy)); ty = fy - y0
        sg = [SG[y0 * gx + i] + ty * (SG[(y0 + 1) * gx + i] - SG[y0 * gx + i]) for i in range(gx)]
        cr = [CR[y0 * gx + i] + ty * (CR[(y0 + 1) * gx + i] - CR[y0 * gx + i]) for i in range(gx)]
        cb = [CB[y0 * gx + i] + ty * (CB[(y0 + 1) * gx + i] - CB[y0 * gx + i]) for i in range(gx)]
        row0, row1, uv = 2 * by * w, (2 * by + 1) * w, w * h + by * w
        for bx in range(cw):
            i, tt = x0s[bx], txs[bx]
            sG = sg[i] + tt * (sg[i + 1] - sg[i])
            cR = cr[i] + tt * (cr[i + 1] - cr[i])
            cB = cb[i] + tt * (cb[i + 1] - cb[i])
            vi = uv + 2 * bx
            crv, cbv = buf[vi] - 128.0, buf[vi + 1] - 128.0
            dR, dG, dB = 1.402 * crv, -0.344136 * cbv - 0.714136 * crv, 1.772 * cbv
            rs = gs = bs = 0.0
            for k in range(4):
                p = (row0 if k < 2 else row1) + 2 * bx + (k & 1)
                y = buf[p]
                r, g, b = y + dR, y + dG, y + dB
                m = max(r, g, b)
                f = min(1.0, max(0.0, (FADE_HI - m) / span))
                r *= sG * (1 + f * (cR - 1)); g *= sG; b *= sG * (1 + f * (cB - 1))
                buf[p] = clamp(0.299 * r + 0.587 * g + 0.114 * b)
                rs += r; gs += g; bs += b
            buf[vi] = clamp((0.5 * rs - 0.418688 * gs - 0.081312 * bs) * 0.25 + 128)
            buf[vi + 1] = clamp((-0.168736 * rs - 0.331264 * gs + 0.5 * bs) * 0.25 + 128)

def image_to_nv21(im):
    w, h = im.size
    ycc = im.convert('YCbCr')
    Y, Cb, Cr = [list(b.getdata()) for b in ycc.split()]
    buf = bytearray(Y)
    for by in range(h // 2):
        for bx in range(w // 2):
            idx = [(2 * by + dy) * w + 2 * bx + dx for dy in (0, 1) for dx in (0, 1)]
            buf.append(clamp(sum(Cr[i] for i in idx) / 4))
            buf.append(clamp(sum(Cb[i] for i in idx) / 4))
    return buf

def nv21_to_image(buf, w, h):
    from PIL import Image
    Y = bytes(buf[:w * h])
    cr = bytearray(w * h); cb = bytearray(w * h)
    uv = w * h
    for y in range(h):
        for x in range(w):
            j = uv + (y // 2) * w + (x // 2) * 2
            cr[y * w + x] = buf[j]; cb[y * w + x] = buf[j + 1]
    return Image.merge('YCbCr', [Image.frombytes('L', (w, h), Y), Image.frombytes('L', (w, h), bytes(cb)),
                                 Image.frombytes('L', (w, h), bytes(cr))]).convert('RGB')

def main():
    t = json.load(open(sys.argv[1]))
    if sys.argv[2] == '--nv21':
        w, h = int(sys.argv[4]), int(sys.argv[5])
        buf = bytearray(open(sys.argv[3], 'rb').read())
        fix_nv21(buf, w, h, t)
        open(sys.argv[6], 'wb').write(buf)
        return
    from PIL import Image
    width = int(sys.argv[4]) if len(sys.argv) > 4 else 1500
    im = Image.open(sys.argv[2]); im.draft('RGB', (width, width))
    im = im.convert('RGB')
    if im.width != width:
        im = im.resize((width, round(im.height * width / im.width) // 2 * 2), Image.BOX)
    w, h = im.size
    buf = image_to_nv21(im)
    fix_nv21(buf, w, h, t)
    nv21_to_image(buf, w, h).save(sys.argv[3])

if __name__ == "__main__":
    main()
