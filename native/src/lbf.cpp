#include "lbf.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

namespace lumen {

// Every result key read below and in write_dng(): add new ones here, or the app leaves them out.
const char kMergeResultKeys[] =
    "android.sensor.timestamp\n"
    "android.sensor.exposureTime\n"
    "android.sensor.frameDuration\n"
    "android.sensor.sensitivity\n"
    "android.control.postRawSensitivityBoost\n"
    "android.sensor.rollingShutterSkew\n"
    "android.sensor.dynamicBlackLevel\n"
    "android.sensor.dynamicWhiteLevel\n"
    "android.sensor.noiseProfile\n"
    "android.colorCorrection.transform\n"
    "android.colorCorrection.gains\n"
    "android.statistics.lensShadingCorrectionMap\n"
    "android.lens.aperture\n"
    "android.lens.focalLength";

namespace {

uint32_t get32(const uint8_t* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t get64(const uint8_t* p) {
    return get32(p) | (static_cast<uint64_t>(get32(p + 4)) << 32);
}

bool failf(std::string* err, const char* what) {
    if (err) *err = what;
    return false;
}

void read_frame_meta(const Json& r, FrameMeta* m) {
    m->timestamp = r["android.sensor.timestamp"].integer();
    m->exposure_ns = r["android.sensor.exposureTime"].num();
    m->frame_ns = r["android.sensor.frameDuration"].num();
    m->iso = static_cast<int>(r["android.sensor.sensitivity"].integer());
    m->boost = static_cast<int>(r["android.control.postRawSensitivityBoost"].integer(100));
    m->skew_ns = r["android.sensor.rollingShutterSkew"].num();
    const Json& black = r["android.sensor.dynamicBlackLevel"];
    for (int i = 0; i < 4; i++) m->black[i] = static_cast<float>(black[i].num(m->black[i]));
    m->white = static_cast<float>(r["android.sensor.dynamicWhiteLevel"].num(m->white));
    const Json& noise = r["android.sensor.noiseProfile"];
    for (int i = 0; i < 4; i++) {
        m->noise_s[i] = static_cast<float>(noise[i][static_cast<size_t>(0)].num());
        m->noise_o[i] = static_cast<float>(noise[i][1].num());
    }
    // vili reports an identity transform in results; keep the calibration default then.
    const Json& ccm = r["android.colorCorrection.transform"];
    if (ccm.size() == 9) {
        float t[9];
        bool identity = true;
        for (int i = 0; i < 9; i++) {
            t[i] = static_cast<float>(ccm[i].rational(i % 4 == 0 ? 1 : 0));
            if (fabsf(t[i] - (i % 4 == 0 ? 1.f : 0.f)) > 1e-4f) identity = false;
        }
        if (!identity) memcpy(m->ccm, t, sizeof t);
    }
}

// Camera RGB (white balanced) -> linear sRGB from the characteristics: XYZ(D50) -> sRGB (Bradford
// adapted to D65) times android.sensor.forwardMatrix1 (camera -> XYZ D50, neutral -> D50 white).
bool calibration_ccm(const Json& chars, float* out) {
    const Json& fm = chars["android.sensor.forwardMatrix1"];
    if (fm.size() != 9) return false;
    static const double kXyzD50ToSrgb[9] = {3.1338561, -1.6168667, -0.4906146,
                                            -0.9787684, 1.9161415, 0.0334540,
                                            0.0719453, -0.2289914, 1.4052427};
    double f[9], sum = 0;
    for (int i = 0; i < 9; i++) {
        f[i] = fm[i].rational();
        sum += fabs(f[i]);
    }
    if (!(sum > 0.5)) return false;   // missing or malformed (LBF files before the Rational fix)
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            double v = 0;
            for (int k = 0; k < 3; k++) v += kXyzD50ToSrgb[3 * r + k] * f[3 * k + c];
            out[3 * r + c] = static_cast<float>(v);
        }
    }
    return true;
}

}  // namespace

Burst::~Burst() {
    if (data) munmap(const_cast<uint8_t*>(data), size);
}

int Burst::colour(int x, int y) const {
    // Colours of positions (0,0) (1,0) (0,1) (1,1) for each arrangement.
    static const int kColours[4][4] = {
        {0, 1, 1, 2},   // RGGB
        {1, 0, 2, 1},   // GRBG
        {1, 2, 0, 1},   // GBRG
        {2, 1, 1, 0},   // BGGR
    };
    return kColours[cfa & 3][(x & 1) + 2 * (y & 1)];
}

bool open_burst(const char* path, Burst* b, std::string* err) {
    b->path = path;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return failf(err, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 64) {
        close(fd);
        return failf(err, "not an LBF file (too short)");
    }
    void* m = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return failf(err, strerror(errno));
    b->data = static_cast<const uint8_t*>(m);
    b->size = static_cast<size_t>(st.st_size);
    const uint8_t* h = b->data;
    if (memcmp(h, "LUMENBF1", 8) != 0) return failf(err, "not an LBF file (bad magic)");
    if (get32(h + 8) != 1) return failf(err, "unsupported LBF version");
    uint64_t man_off = get64(h + 16), man_len = get64(h + 24);
    b->frames_offset = get64(h + 32);
    b->slot = get64(h + 40);
    b->frame_bytes = get64(h + 48);
    b->count = static_cast<int>(get32(h + 56));
    if (man_off + man_len > b->size || b->count <= 0 || b->frame_bytes > b->slot
            || b->frames_offset + (b->count - 1) * b->slot + b->frame_bytes > b->size) {
        return failf(err, "LBF header does not match the file size (truncated?)");
    }
    return parse_manifest(reinterpret_cast<const char*>(b->data + man_off), man_len, b->count, b, err);
}

bool parse_manifest(const char* text, size_t len, int count, Burst* b, std::string* err) {
    std::string jerr;
    if (!parse_json(text, len, &b->manifest, &jerr)) {
        if (err) *err = "manifest: " + jerr;
        return false;
    }
    b->count = count;
    const Json& j = b->manifest;
    b->width = static_cast<int>(j["width"].integer());
    b->height = static_cast<int>(j["height"].integer());
    b->row_stride = static_cast<int>(j["row_stride"].integer());
    b->orientation = static_cast<int>(j["orientation"].integer());
    b->shutter_ns = j["shutter_ns"].integer();
    const std::string& fmt = j["raw_format"].str();
    if (fmt == "RAW10") b->raw10 = true;
    else if (fmt == "RAW16") b->raw10 = false;
    else return failf(err, "unknown raw_format");
    if (b->width <= 0 || b->height <= 0 || (b->width & 3) || (b->height & 1)
            || (b->frame_bytes && static_cast<uint64_t>(b->row_stride) * b->height > b->frame_bytes)
            || b->row_stride < (b->raw10 ? b->width * 5 / 4 : b->width * 2)) {
        return failf(err, "frame geometry does not fit the frame size");
    }
    const Json& chars = j["characteristics"];
    b->cfa = static_cast<int>(chars["android.sensor.info.colorFilterArrangement"].integer());
    if (b->cfa < 0 || b->cfa > 3) return failf(err, "unsupported CFA arrangement (not Bayer)");
    float white = static_cast<float>(chars["android.sensor.info.whiteLevel"].num(1023));
    const Json& pattern = chars["android.sensor.blackLevelPattern"];
    float cal[9];
    bool have_cal = calibration_ccm(chars, cal);
    const Json& frames = j["frames"];
    if (static_cast<int>(frames.size()) != b->count || b->count <= 0) {
        return failf(err, "manifest frame count differs from the frames given");
    }
    b->frames.resize(b->count);
    for (int i = 0; i < b->count; i++) {
        FrameMeta& m = b->frames[i];
        m.white = white;
        for (int k = 0; k < 4; k++) m.black[k] = static_cast<float>(pattern[k].num(64));
        if (have_cal) memcpy(m.ccm, cal, sizeof cal);
        const Json& r = frames[i]["result"];
        read_frame_meta(r, &m);
        if (m.timestamp == 0) m.timestamp = frames[i]["timestamp"].integer();
        const Json& lsc = r["android.statistics.lensShadingCorrectionMap"];
        const Json& gains = lsc["gains"];
        int cols = static_cast<int>(lsc["columns"].integer()), rows = static_cast<int>(lsc["rows"].integer());
        if (cols >= 2 && rows >= 2 && gains.size() == static_cast<size_t>(cols) * rows * 4) {
            m.lsc_cols = cols;
            m.lsc_rows = rows;
            m.lsc.resize(gains.size());
            for (size_t k = 0; k < gains.size(); k++) m.lsc[k] = static_cast<float>(gains[k].num(1));
        }
        // RggbChannelVector [r, g_even, g_odd, b] onto the 2x2 positions.
        const Json& g = r["android.colorCorrection.gains"];
        if (g.size() == 4) {
            for (int y = 0; y < 2; y++) {
                for (int x = 0; x < 2; x++) {
                    int c = b->colour(x, y);
                    size_t idx = c == 0 ? 0 : c == 2 ? 3 : (y == 0 ? 1 : 2);
                    m.wb[x + 2 * y] = static_cast<float>(g[idx].num(1));
                }
            }
        }
    }
    const Json& samples = j["gyro"]["samples"];
    b->gyro.reserve(samples.size());
    for (size_t i = 0; i < samples.size(); i++) {
        const Json& s = samples[i];
        b->gyro.push_back({s[static_cast<size_t>(0)].integer(), static_cast<float>(s[1].num()),
                           static_cast<float>(s[2].num()), static_cast<float>(s[3].num())});
    }
    return true;
}

float lsc_gain(const Burst& b, const FrameMeta& m, int x, int y) {
    if (m.lsc.empty()) return 1;
    int c = b.colour(x, y);
    int ch = c == 0 ? 0 : c == 2 ? 3 : ((y & 1) == 0 ? 1 : 2);
    float fx = static_cast<float>(x) * (m.lsc_cols - 1) / (b.width - 1);
    float fy = static_cast<float>(y) * (m.lsc_rows - 1) / (b.height - 1);
    int ix = std::min(static_cast<int>(fx), m.lsc_cols - 2), iy = std::min(static_cast<int>(fy), m.lsc_rows - 2);
    float ax = fx - ix, ay = fy - iy;
    auto g = [&](int gx, int gy) { return m.lsc[(static_cast<size_t>(gy) * m.lsc_cols + gx) * 4 + ch]; };
    return (g(ix, iy) * (1 - ax) + g(ix + 1, iy) * ax) * (1 - ay) + (g(ix, iy + 1) * (1 - ax) + g(ix + 1, iy + 1) * ax) * ay;
}

void unpack_frame(const Burst& b, int i, uint16_t* out) {
    unpack_raw(b.frame(i), b.width, b.height, b.row_stride, b.raw10, out);
}

void unpack_raw(const uint8_t* src, int width, int height, int row_stride, bool raw10, uint16_t* out) {
    for (int y = 0; y < height; y++) {
        const uint8_t* row = src + static_cast<size_t>(y) * row_stride;
        uint16_t* o = out + static_cast<size_t>(y) * width;
        if (raw10) {
            for (int x = 0; x < width; x += 4, row += 5) {
                uint8_t lo = row[4];
                o[x] = static_cast<uint16_t>((row[0] << 2) | (lo & 3));
                o[x + 1] = static_cast<uint16_t>((row[1] << 2) | ((lo >> 2) & 3));
                o[x + 2] = static_cast<uint16_t>((row[2] << 2) | ((lo >> 4) & 3));
                o[x + 3] = static_cast<uint16_t>((row[3] << 2) | ((lo >> 6) & 3));
            }
        } else {
            memcpy(o, row, static_cast<size_t>(width) * 2);
        }
    }
}

}  // namespace lumen
