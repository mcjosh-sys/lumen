// Lumen's own auto exposure for the RAW ring (roadmap 3.4, architecture decision 2).
//
// The HAL's AE exposes for its single-frame preview and JPEG. Merge mode wants RAW frames exposed
// for the merge: highlights kept below white, and the brightness the picture needs supplied by the
// post-RAW boost (CONTROL_POST_RAW_SENSITIVITY_BOOST), which the HAL applies to the preview and the
// JPEG and records in the DNG as BaselineExposure. Analog ISO stops at the sensor's analog maximum.
//
// ae_meter_raw10 meters a packed RAW10 frame from 4x2-pixel blocks every 16 pixels (~47k for 12MP):
// a centre-weighted log-mean of green (the key) and the brightest channel's percentiles. The blocks
// lie on 2 rows in every 16, which ae_stage_raw10 copies out (1.9 MB of a 15 MB frame, ~0.5 ms), so
// the app returns the frame to the camera at once and meters the copy on another thread.
// AutoExposure turns a metered frame and what the camera did for it (exposure time, ISO, boost)
// into what to request next. The key per unit of RAW exposure (ISO x seconds) is a property of the
// scene, so each frame gives an estimate however it was exposed, and the controller has no
// feedback loop to oscillate:
//   output exposure E_out = target key / scene, the target falling in dark scenes as the HAL's does;
//   RAW exposure E_raw = min(E_out, the exposure that puts the p99.9 highlight at 85% of white),
//                        halved at once while frames clip, at most max_under below E_out;
//   split: exposure time up to 10 ms at the lowest ISO, then ISO up to 800, then time up to 33 ms
//          (whole flicker half-periods once it reaches one, 10 ms at 50 Hz), then ISO up to the
//          analog maximum, and boost = E_out / (time x ISO) for the rest.
// Changes are smoothed in EV with hysteresis: a target must move by dead_band before the exposure
// follows, and then the exposure follows it to within settle.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace lumen {

struct AeSensor {
    int width = 0, height = 0;
    int cfa = 0;                 // android.sensor.info.colorFilterArrangement (lbf.h Cfa)
    float black[4] = {};         // per 2x2 position, row-major
    float white = 1023;
    int iso_min = 50, iso_max = 2000;   // sensitivity range lower end, maximum analog sensitivity
    double exposure_min_s = 0.0001;
};

struct AeStats {
    double key = 0;              // weighted log-mean green, 0 = black, 1 = white
    double p99 = 0, p999 = 0;    // percentiles of the blocks' brightest channel (same scale)
    double clipped = 0;          // fraction of blocks whose brightest channel is at >= clip_level
    int blocks = 0;
};

// Meters a packed RAW10 frame (row_stride bytes per row). The key weights blocks by a Gaussian
// around (cx, cy), in fractions of the frame, with sigma a fraction of the frame's width and height:
// 0.5, 0.5, 0.2 for the whole frame, smaller around a tapped point.
void ae_meter_raw10(const uint8_t* data, int row_stride, const AeSensor& s, double cx, double cy,
                    double sigma, AeStats* out);

constexpr int kAeStep = 16;   // block spacing in pixels (a multiple of 4: whole RAW10 groups)

// The rows the meter reads, copied into staged (ae_stage_bytes long), and the meter on that copy
// (the same statistics as ae_meter_raw10 on the frame).
size_t ae_stage_bytes(const AeSensor& s);
void ae_stage_raw10(const uint8_t* data, int row_stride, const AeSensor& s, uint8_t* staged);
void ae_meter_staged(const uint8_t* staged, const AeSensor& s, double cx, double cy, double sigma,
                     AeStats* out);

struct AeParams {
    // The HAL's AE on recorded bursts: output key 0.053-0.081 for scenes of 1.9e-4 to 6.2e-4,
    // 0.044 at 1.0e-4 (lumen-cli ae).
    double key = 0.062;          // output key (RAW key x boost) in normal scenes
    double dark_scene = 2.5e-4;  // below this scene brightness (key per ISO x second) ...
    double dark_slope = 0.5;     // ... the target falls this many EV per EV of scene
    double key_min = 0.02;
    double highlight = 0.85;     // p99.9 of the brightest channel kept at or below this
    double clip_level = 0.97;    // a p99.9 at or above this is clipped: E_raw halves at once
    double max_under = 8;        // E_raw at most this far below E_out for highlights
    double max_boost = 8;
    double knee_exposure_s = 0.010;   // exposure time held here while ISO rises to knee_iso
    int knee_iso = 800;
    double max_exposure_s = 0.033;
    double smooth = 0.3;         // fraction of the EV error taken per update
    double dead_band = 0.2;      // EV error that starts a change
    double settle = 0.04;        // EV error that ends it
};

// What the camera did for a metered frame (its capture result).
struct AeFrame {
    double exposure_s = 0;
    int iso = 0;
    int boost = 100;             // x100
    int flicker_hz = 0;          // android.statistics.sceneFlicker as Hz: 50, 60, 0 none, -1 unknown
};

struct AeDecision {
    int64_t exposure_ns = 0;
    int iso = 0;
    int boost = 100;             // x100
    // Diagnostics: scene key per ISO x second, target output key, output and RAW exposure
    // targets (ISO x seconds, before smoothing), whether highlights limited E_raw and whether the
    // frame clipped.
    double scene = 0, target_key = 0, e_out = 0, e_raw = 0;
    bool highlights = false, clipped = false;
};

// The targets for one metered frame, without smoothing.
bool ae_target(const AeParams& p, const AeSensor& s, const AeStats& st, const AeFrame& f, double ev,
               AeDecision* d);

// Exposure time, ISO and boost for output and RAW exposures (ISO x seconds).
void ae_split(const AeParams& p, const AeSensor& s, double e_out, double e_raw, int flicker_hz,
              AeDecision* d);

class AutoExposure {
public:
    explicit AutoExposure(const AeSensor& s, const AeParams& p = AeParams()) : s_(s), p_(p) {}

    // One metered frame and what the camera did for it; ev is the exposure compensation in EV.
    // True when the request should change (d then holds the new values).
    bool update(const AeStats& st, const AeFrame& f, double ev, AeDecision* d);

    const AeSensor& sensor() const { return s_; }
    const AeParams& params() const { return p_; }

private:
    struct Channel {
        double ev = 0;
        bool moving = false;
        void step(double target, const AeParams& p, bool now);
    };
    AeSensor s_;
    AeParams p_;
    bool init_ = false;
    Channel out_, raw_;
    int flicker_hz_ = 0;
    AeDecision last_;
};

}  // namespace lumen
