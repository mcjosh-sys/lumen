#include "dng.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <vector>

namespace lumen {

namespace {

enum TiffType { BYTE = 1, ASCII = 2, SHORT = 3, LONG = 4, RATIONAL = 5, UNDEFINED = 7, SRATIONAL = 10, DOUBLE = 12 };

int type_size(int t) {
    switch (t) {
        case SHORT: return 2;
        case LONG: return 4;
        case RATIONAL: case SRATIONAL: case DOUBLE: return 8;
        default: return 1;
    }
}

struct Entry {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    std::vector<uint8_t> data;   // little-endian values
};

class Ifd {
public:
    void add(uint16_t tag, uint16_t type, uint32_t count, const void* p) {
        Entry e{tag, type, count, {}};
        e.data.resize(static_cast<size_t>(count) * type_size(type));
        memcpy(e.data.data(), p, e.data.size());
        entries_.push_back(std::move(e));
    }
    void shorts(uint16_t tag, std::initializer_list<uint16_t> v) {
        std::vector<uint16_t> a(v);
        add(tag, SHORT, static_cast<uint32_t>(a.size()), a.data());
    }
    void longs(uint16_t tag, std::initializer_list<uint32_t> v) {
        std::vector<uint32_t> a(v);
        add(tag, LONG, static_cast<uint32_t>(a.size()), a.data());
    }
    void bytes(uint16_t tag, std::initializer_list<uint8_t> v) {
        std::vector<uint8_t> a(v);
        add(tag, BYTE, static_cast<uint32_t>(a.size()), a.data());
    }
    void ascii(uint16_t tag, const std::string& s) { add(tag, ASCII, static_cast<uint32_t>(s.size() + 1), s.c_str()); }
    void rationals(uint16_t tag, bool is_signed, const std::vector<double>& v, int32_t den = 10000) {
        std::vector<int32_t> a;
        for (double d : v) {
            a.push_back(static_cast<int32_t>(lround(d * den)));
            a.push_back(den);
        }
        add(tag, is_signed ? SRATIONAL : RATIONAL, static_cast<uint32_t>(v.size()), a.data());
    }
    void doubles(uint16_t tag, const std::vector<double>& v) { add(tag, DOUBLE, static_cast<uint32_t>(v.size()), v.data()); }
    void undefined(uint16_t tag, const std::vector<uint8_t>& v) { add(tag, UNDEFINED, static_cast<uint32_t>(v.size()), v.data()); }

    // Lays out the IFD at offset `at`, its out-of-line values after it, then the strip (whose offset
    // is patched into StripOffsets). Returns the file bytes before the strip.
    std::vector<uint8_t> layout(uint32_t at, uint32_t* strip_offset) {
        std::sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) { return a.tag < b.tag; });
        uint32_t n = static_cast<uint32_t>(entries_.size());
        uint32_t data_at = at + 2 + 12 * n + 4;
        uint32_t cursor = data_at;
        std::vector<uint32_t> value_at(n);
        for (uint32_t i = 0; i < n; i++) {
            if (entries_[i].data.size() > 4) {
                cursor = (cursor + 1) & ~1u;
                value_at[i] = cursor;
                cursor += static_cast<uint32_t>(entries_[i].data.size());
            }
        }
        *strip_offset = (cursor + 15) & ~15u;
        for (Entry& e : entries_) {
            if (e.tag == 273) memcpy(e.data.data(), strip_offset, 4);
        }
        std::vector<uint8_t> out(*strip_offset - at, 0);
        auto put16 = [&](size_t o, uint16_t v) { memcpy(&out[o - at], &v, 2); };
        auto put32 = [&](size_t o, uint32_t v) { memcpy(&out[o - at], &v, 4); };
        put16(at, static_cast<uint16_t>(n));
        for (uint32_t i = 0; i < n; i++) {
            const Entry& e = entries_[i];
            size_t o = at + 2 + 12 * i;
            put16(o, e.tag);
            put16(o + 2, e.type);
            put32(o + 4, e.count);
            if (e.data.size() <= 4) {
                memcpy(&out[o + 8 - at], e.data.data(), e.data.size());
            } else {
                put32(o + 8, value_at[i]);
                memcpy(&out[value_at[i] - at], e.data.data(), e.data.size());
            }
        }
        put32(at + 2 + 12 * n, 0);   // no next IFD
        return out;
    }

private:
    std::vector<Entry> entries_;
};

// DNG opcode lists are big-endian.
void be32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 3; i >= 0; i--) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
void be_double(std::vector<uint8_t>& v, double d) {
    uint64_t x;
    memcpy(&x, &d, 8);
    for (int i = 7; i >= 0; i--) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
void be_float(std::vector<uint8_t>& v, float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    be32(v, x);
}

// OpcodeList2 with one GainMap (opcode 9) per Bayer phase, like Android's DngCreator.
std::vector<uint8_t> gain_maps(const Burst& b, const FrameMeta& m) {
    std::vector<uint8_t> v;
    be32(v, 4);
    for (int phase = 0; phase < 4; phase++) {
        int px = phase & 1, py = phase >> 1;
        int c = b.colour(px, py);
        int ch = c == 0 ? 0 : c == 2 ? 3 : (py == 0 ? 1 : 2);
        std::vector<uint8_t> p;
        be32(p, static_cast<uint32_t>(py));          // Top
        be32(p, static_cast<uint32_t>(px));          // Left
        be32(p, static_cast<uint32_t>(b.height));    // Bottom
        be32(p, static_cast<uint32_t>(b.width));     // Right
        be32(p, 0);                                  // Plane
        be32(p, 1);                                  // Planes
        be32(p, 2);                                  // RowPitch
        be32(p, 2);                                  // ColPitch
        be32(p, static_cast<uint32_t>(m.lsc_rows));  // MapPointsV
        be32(p, static_cast<uint32_t>(m.lsc_cols));  // MapPointsH
        be_double(p, 1.0 / (m.lsc_rows - 1));        // MapSpacingV
        be_double(p, 1.0 / (m.lsc_cols - 1));        // MapSpacingH
        be_double(p, 0);                             // MapOriginV
        be_double(p, 0);                             // MapOriginH
        be32(p, 1);                                  // MapPlanes
        for (int y = 0; y < m.lsc_rows; y++) {
            for (int x = 0; x < m.lsc_cols; x++) {
                be_float(p, m.lsc[(static_cast<size_t>(y) * m.lsc_cols + x) * 4 + ch]);
            }
        }
        be32(v, 9);            // GainMap
        be32(v, 0x01030000);   // DNG 1.3
        be32(v, 0);            // flags: required
        be32(v, static_cast<uint32_t>(p.size()));
        v.insert(v.end(), p.begin(), p.end());
    }
    return v;
}

// A 3x3 matrix from the characteristics as 9 doubles, or empty.
std::vector<double> matrix(const Json& chars, const char* key) {
    const Json& m = chars[key];
    std::vector<double> v;
    if (m.size() != 9) return v;
    double sum = 0;
    for (size_t i = 0; i < 9; i++) {
        v.push_back(m[i].rational());
        sum += fabs(v.back());
    }
    if (!(sum > 0)) v.clear();
    return v;
}

}  // namespace

bool write_dng(const char* path, const Burst& b, const FrameMeta& m, const float* bayer, const DngOptions& o,
               std::string* err) {
    const Json& j = b.manifest;
    const Json& chars = j["characteristics"];
    const float kScale = 16, kBlack = 1024;
    float black_mean = (m.black[0] + m.black[1] + m.black[2] + m.black[3]) / 4;
    uint32_t white = static_cast<uint32_t>(lroundf(kBlack + (m.white - black_mean) * kScale));
    uint32_t w = static_cast<uint32_t>(b.width), h = static_cast<uint32_t>(b.height);

    Ifd ifd;
    ifd.longs(254, {0});                   // NewSubFileType: main image
    ifd.longs(256, {w});
    ifd.longs(257, {h});
    ifd.shorts(258, {16});
    ifd.shorts(259, {1});                  // uncompressed
    ifd.shorts(262, {32803});              // CFA
    std::string make = j["device"]["manufacturer"].str(), model = j["device"]["model"].str();
    ifd.ascii(271, make.empty() ? "Unknown" : make);
    ifd.ascii(272, model.empty() ? "Unknown" : model);
    ifd.longs(273, {0});                   // StripOffsets, patched by layout()
    int orient = ((b.orientation % 360) + 360) % 360;
    ifd.shorts(274, {static_cast<uint16_t>(orient == 90 ? 6 : orient == 180 ? 3 : orient == 270 ? 8 : 1)});
    ifd.shorts(277, {1});
    ifd.longs(278, {h});
    ifd.longs(279, {w * h * 2});
    ifd.shorts(284, {1});
    ifd.ascii(305, o.software);
    time_t secs = static_cast<time_t>(j["created_ms"].integer() / 1000);
    struct tm tmv;
    localtime_r(&secs, &tmv);
    char when[24];
    strftime(when, sizeof when, "%Y:%m:%d %H:%M:%S", &tmv);
    ifd.ascii(306, when);
    ifd.shorts(33421, {2, 2});             // CFARepeatPatternDim
    uint8_t cfa[4];
    for (int k = 0; k < 4; k++) cfa[k] = static_cast<uint8_t>(b.colour(k & 1, k >> 1));
    ifd.add(33422, BYTE, 4, cfa);          // CFAPattern
    if (m.exposure_ns > 0) {
        // Denominator 1e9 overflows int32 above ~2.1 s.
        ifd.rationals(33434, false, {m.exposure_ns / 1e9}, m.exposure_ns < 2e9 ? 1000000000 : 1000);
    }
    const Json& r = j["frames"][static_cast<size_t>(0)]["result"];   // aperture and focal length do not change
    double fnum = r["android.lens.aperture"].num(chars["android.lens.info.availableApertures"][static_cast<size_t>(0)].num());
    double focal = r["android.lens.focalLength"].num(chars["android.lens.info.availableFocalLengths"][static_cast<size_t>(0)].num());
    if (fnum > 0) ifd.rationals(33437, false, {fnum}, 100);
    int iso = static_cast<int>(lround(m.iso * m.boost / 100.0));
    if (iso > 0) ifd.shorts(34855, {static_cast<uint16_t>(std::min(iso, 65535))});
    ifd.ascii(36867, when);
    if (focal > 0) ifd.rationals(37386, false, {focal}, 1000);
    ifd.bytes(50706, {1, 4, 0, 0});        // DNGVersion
    ifd.bytes(50707, {1, 3, 0, 0});        // DNGBackwardVersion (GainMap needs 1.3)
    ifd.ascii(50708, make + " " + model + " camera " + j["camera_id"].str());
    ifd.bytes(50710, {0, 1, 2});           // CFAPlaneColor
    ifd.shorts(50711, {1});                // CFALayout: rectangular
    ifd.longs(50714, {static_cast<uint32_t>(kBlack)});
    ifd.longs(50717, {white});
    static const struct { uint16_t tag; const char* key; } kMatrices[] = {
        {50721, "android.sensor.colorTransform1"}, {50722, "android.sensor.colorTransform2"},
        {50723, "android.sensor.calibrationTransform1"}, {50724, "android.sensor.calibrationTransform2"},
        {50964, "android.sensor.forwardMatrix1"}, {50965, "android.sensor.forwardMatrix2"},
    };
    bool have_cm = false;
    for (const auto& mx : kMatrices) {
        std::vector<double> v = matrix(chars, mx.key);
        if (v.empty()) continue;
        if (mx.tag == 50721) have_cm = true;
        ifd.rationals(mx.tag, true, v);
    }
    if (!have_cm) {
        if (err) *err = "no colour matrix in the characteristics";
        return false;
    }
    // AsShotNeutral: the raw response to white is the inverse of the white balance gains.
    float gr = 0, gg = 0, gb = 0;
    int ng = 0;
    for (int k = 0; k < 4; k++) {
        int c = b.colour(k & 1, k >> 1);
        if (c == 0) gr = m.wb[k];
        else if (c == 2) gb = m.wb[k];
        else { gg += m.wb[k]; ng++; }
    }
    gg = ng ? gg / ng : 1;
    if (gr > 0 && gb > 0 && gg > 0) ifd.rationals(50728, false, {gg / gr, 1.0, gg / gb}, 1000000);
    ifd.rationals(50730, true, {m.boost > 0 ? log2(m.boost / 100.0) : 0.0}, 1000);   // BaselineExposure
    int ill1 = static_cast<int>(chars["android.sensor.referenceIlluminant1"].integer(21));
    int ill2 = static_cast<int>(chars["android.sensor.referenceIlluminant2"].integer(ill1));
    ifd.shorts(50778, {static_cast<uint16_t>(ill1)});
    ifd.shorts(50779, {static_cast<uint16_t>(ill2)});
    if (!m.lsc.empty()) ifd.undefined(51009, gain_maps(b, m));   // OpcodeList2
    // NoiseProfile in normalised units, which the scaling leaves unchanged; merging divides the
    // variance by up to the number of frames.
    double n = std::max(1, o.frames_merged);
    const double ns = o.noise_s >= 0 ? o.noise_s : m.noise_s[0], no = o.noise_o >= 0 ? o.noise_o : m.noise_o[0];
    ifd.doubles(51041, {ns / n, no / n});

    uint32_t strip_at = 0;
    std::vector<uint8_t> head = {'I', 'I', 42, 0, 8, 0, 0, 0};
    std::vector<uint8_t> ifd_bytes = ifd.layout(8, &strip_at);
    head.insert(head.end(), ifd_bytes.begin(), ifd_bytes.end());

    std::vector<uint16_t> px(static_cast<size_t>(w) * h);
    for (size_t k = 0; k < px.size(); k++) {
        float v = bayer[k] * kScale + kBlack;
        px[k] = static_cast<uint16_t>(std::min(65535.f, std::max(0.f, v + 0.5f)));
    }
    std::string tmp = std::string(path) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) {
        if (err) *err = strerror(errno);
        return false;
    }
    bool ok = fwrite(head.data(), 1, head.size(), f) == head.size()
              && fwrite(px.data(), 2, px.size(), f) == px.size();
    if (fclose(f) != 0) ok = false;
    if (ok && rename(tmp.c_str(), path) != 0) ok = false;
    if (!ok) {
        if (err) *err = "write failed";
        remove(tmp.c_str());
    }
    return ok;
}

}  // namespace lumen
