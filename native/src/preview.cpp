#include "preview.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>

#include <algorithm>

namespace lumen {

namespace {

uint8_t srgb8(float v) {
    v = std::min(1.f, std::max(0.f, v));
    float s = v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1 / 2.4f) - 0.055f;
    return static_cast<uint8_t>(s * 255.f + 0.5f);
}

Rgb8 rotate(const Rgb8& in, int degrees) {
    degrees = ((degrees % 360) + 360) % 360;
    if (degrees == 0) return in;
    Rgb8 out;
    bool swap = degrees == 90 || degrees == 270;
    out.w = swap ? in.h : in.w;
    out.h = swap ? in.w : in.h;
    out.px.resize(in.px.size());
    for (int y = 0; y < in.h; y++) {
        for (int x = 0; x < in.w; x++) {
            int ox, oy;
            if (degrees == 90) { ox = in.h - 1 - y; oy = x; }
            else if (degrees == 180) { ox = in.w - 1 - x; oy = in.h - 1 - y; }
            else { ox = y; oy = in.w - 1 - x; }
            memcpy(&out.px[(static_cast<size_t>(oy) * out.w + ox) * 3], &in.px[(static_cast<size_t>(y) * in.w + x) * 3], 3);
        }
    }
    return out;
}

}  // namespace

Rgb8 render(const Burst& b, const float* bayer, const FrameMeta& m, const RenderOptions& o) {
    int x0 = 0, y0 = 0, cw = b.width, ch = b.height;
    if (o.crop_w > 0 && o.crop_h > 0) {
        x0 = std::max(0, std::min(o.crop_x & ~1, b.width - 2));
        y0 = std::max(0, std::min(o.crop_y & ~1, b.height - 2));
        cw = std::min(o.crop_w & ~1, b.width - x0);
        ch = std::min(o.crop_h & ~1, b.height - y0);
    }
    float range[4], scale[4];
    double gain = pow(2.0, o.ev) * (o.apply_boost ? m.boost / 100.0 : 1.0);
    for (int k = 0; k < 4; k++) {
        range[k] = std::max(1.f, m.white - m.black[k]);
        scale[k] = static_cast<float>(m.wb[k] * gain / range[k]);
    }
    const float* M = m.ccm;
    auto at = [&](int x, int y) {
        x = std::min(std::max(x, 0), b.width - 1);
        y = std::min(std::max(y, 0), b.height - 1);
        float v = bayer[static_cast<size_t>(y) * b.width + x] * scale[(x & 1) + 2 * (y & 1)];
        return o.shading ? v * lsc_gain(b, m, x, y) : v;
    };
    Rgb8 img;
    if (o.half) {
        img.w = cw / 2;
        img.h = ch / 2;
    } else {
        img.w = cw;
        img.h = ch;
    }
    img.px.resize(static_cast<size_t>(img.w) * img.h * 3);
    for (int oy = 0; oy < img.h; oy++) {
        for (int ox = 0; ox < img.w; ox++) {
            float rgb[3] = {0, 0, 0};
            if (o.half) {
                int x = x0 + 2 * ox, y = y0 + 2 * oy;
                float cnt[3] = {0, 0, 0};
                for (int k = 0; k < 4; k++) {
                    int px = x + (k & 1), py = y + (k >> 1);
                    int c = b.colour(px, py);
                    rgb[c] += at(px, py);
                    cnt[c] += 1;
                }
                for (int c = 0; c < 3; c++) rgb[c] /= std::max(1.f, cnt[c]);
            } else {
                int x = x0 + ox, y = y0 + oy;
                float cnt[3] = {0, 0, 0};
                int own = b.colour(x, y);
                rgb[own] = at(x, y);
                cnt[own] = 1;
                for (int dy = -1; dy <= 1; dy++) {
                    for (int dx = -1; dx <= 1; dx++) {
                        if (!dx && !dy) continue;
                        int c = b.colour(x + dx, y + dy);
                        if (c == own) continue;
                        rgb[c] += at(x + dx, y + dy);
                        cnt[c] += 1;
                    }
                }
                for (int c = 0; c < 3; c++) {
                    if (c != own) rgb[c] /= std::max(1.f, cnt[c]);
                }
            }
            uint8_t* d = &img.px[(static_cast<size_t>(oy) * img.w + ox) * 3];
            for (int c = 0; c < 3; c++) {
                d[c] = srgb8(M[3 * c] * rgb[0] + M[3 * c + 1] * rgb[1] + M[3 * c + 2] * rgb[2]);
            }
        }
    }
    return o.rotate ? rotate(img, b.orientation) : img;
}

bool write_png(const char* path, const Rgb8& img, std::string* err) {
    std::vector<uint8_t> raw(static_cast<size_t>(img.h) * (img.w * 3 + 1));
    for (int y = 0; y < img.h; y++) {
        raw[static_cast<size_t>(y) * (img.w * 3 + 1)] = 0;
        memcpy(&raw[static_cast<size_t>(y) * (img.w * 3 + 1) + 1], &img.px[static_cast<size_t>(y) * img.w * 3],
               static_cast<size_t>(img.w) * 3);
    }
    uLongf zlen = compressBound(raw.size());
    std::vector<uint8_t> z(zlen);
    if (compress2(z.data(), &zlen, raw.data(), raw.size(), 6) != Z_OK) {
        if (err) *err = "zlib compress failed";
        return false;
    }
    FILE* f = fopen(path, "wb");
    if (!f) {
        if (err) *err = strerror(errno);
        return false;
    }
    auto be32 = [](uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; };
    auto chunk = [&](const char* type, const uint8_t* data, size_t len) {
        uint8_t h[8];
        be32(h, static_cast<uint32_t>(len));
        memcpy(h + 4, type, 4);
        fwrite(h, 1, 8, f);
        if (len) fwrite(data, 1, len, f);
        uLong crc = crc32(0, reinterpret_cast<const Bytef*>(type), 4);
        if (len) crc = crc32(crc, data, static_cast<uInt>(len));
        uint8_t c[4];
        be32(c, static_cast<uint32_t>(crc));
        fwrite(c, 1, 4, f);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13];
    be32(ihdr, static_cast<uint32_t>(img.w));
    be32(ihdr + 4, static_cast<uint32_t>(img.h));
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    chunk("IHDR", ihdr, 13);
    chunk("IDAT", z.data(), zlen);
    chunk("IEND", nullptr, 0);
    bool ok = ferror(f) == 0;
    if (fclose(f) != 0) ok = false;
    if (!ok && err) *err = "write failed";
    return ok;
}

}  // namespace lumen
