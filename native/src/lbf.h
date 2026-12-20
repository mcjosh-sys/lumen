// LBF burst reader (docs/lbf.md): maps the file, parses the manifest and pulls out what processing
// needs per frame.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "json.h"

namespace lumen {

// CFA arrangement (android.sensor.info.colorFilterArrangement): colour of each 2x2 position.
enum Cfa { CFA_RGGB = 0, CFA_GRBG = 1, CFA_GBRG = 2, CFA_BGGR = 3 };

struct FrameMeta {
    int64_t timestamp = 0;      // sensor timestamp, ns
    double exposure_ns = 0;
    double frame_ns = 0;
    int iso = 0;                // android.sensor.sensitivity (analog + ISP digital before RAW)
    int boost = 100;            // android.control.postRawSensitivityBoost (applied after RAW)
    float black[4] = {};        // per 2x2 position, row-major: (0,0) (1,0) (0,1) (1,1)
    float white = 1023;
    float noise_s[4] = {}, noise_o[4] = {};   // per 2x2 position, Android's normalised model
    float wb[4] = {1, 1, 1, 1}; // colour correction gains per 2x2 position
    float ccm[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};   // camera RGB (after wb) -> linear sRGB, row-major
    double skew_ns = 0;
    // android.statistics.lensShadingCorrectionMap: gains [r, g_even, g_odd, b] on a cols x rows
    // grid spanning the frame, row-major; empty when the result has none.
    std::vector<float> lsc;
    int lsc_cols = 0, lsc_rows = 0;
};

struct GyroSample {
    int64_t t;
    float x, y, z;
};

struct Burst {
    std::string path;
    Json manifest;
    int width = 0, height = 0, row_stride = 0;
    bool raw10 = true;
    int count = 0;
    int cfa = CFA_RGGB;
    int orientation = 0;
    int64_t shutter_ns = 0;
    std::vector<FrameMeta> frames;
    std::vector<GyroSample> gyro;

    // Mapped file.
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint64_t frames_offset = 0, slot = 0, frame_bytes = 0;

    Burst() = default;
    Burst(const Burst&) = delete;
    Burst& operator=(const Burst&) = delete;
    ~Burst();

    const uint8_t* frame(int i) const { return data + frames_offset + static_cast<uint64_t>(i) * slot; }
    // Colour index (0 R, 1 G, 2 B) of the pixel at 2x2 position (x & 1, y & 1).
    int colour(int x, int y) const;
};

bool open_burst(const char* path, Burst* b, std::string* err);

// Fills b's metadata from a manifest for count frames (no file mapping: frame() is not usable).
// The app uses it for bursts held in memory.
bool parse_manifest(const char* text, size_t len, int count, Burst* b, std::string* err);

// The capture result keys that parse_manifest() and the DNG writer read, one per line. A manifest
// made only for merging needs no others.
extern const char kMergeResultKeys[];

// Lens shading gain of frame m at sensor pixel (x, y), bilinear on the map; 1 without a map.
float lsc_gain(const Burst& b, const FrameMeta& m, int x, int y);

// Frame i as one u16 per pixel (width x height, tightly packed), black level not subtracted.
void unpack_frame(const Burst& b, int i, uint16_t* out);
void unpack_raw(const uint8_t* src, int width, int height, int row_stride, bool raw10, uint16_t* out);

}  // namespace lumen
