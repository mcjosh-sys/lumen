// Hot pixels (roadmap 3.10). The HAL publishes no defect map and its RAW frames are not corrected,
// so a merged burst keeps every hot pixel of the reference frame and fainter copies of the others'.
// Lumen finds them in the bursts it merges: a pixel above all 8 same-colour neighbours by more than
// a threshold in every frame of a burst during which the image moved is fixed to the sensor, not
// the scene. Such pixels are replaced in every frame before the alignment and the merge, and a
// per-camera list (HotStore) keeps those found in more than one burst, for the bursts that can't
// show them (a still camera, or a short exposure where they are faint).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

namespace lumen {

struct Burst;
struct MergeParams;

// The finding threshold in raw units: 1/80 of the range above black (12 for 10-bit data). On the
// main camera at ISO 2000 and 20-30 ms, 95-98% of the pixels a burst found at it were found in at
// least 2 other bursts too (device-results "3.10: hot pixels").
int hot_threshold(float white, float black);

// How far the image moved during frames first .. first + n - 1, in pixels: the range of the gyro's
// integrated rotation about the device's x or y axis, whichever is larger, times the focal length
// (android.lens.intrinsicCalibration). 0 without gyro samples. From kHotMinTravel a point of the
// scene can't stay on one pixel through the burst, so the burst shows which pixels are fixed to the
// sensor. Handheld bursts moved 9-35 px, the phone lying still 0.2 px, and lying on a desk while
// the harness taps the screen 2.6-44 px (main camera). The mean gyro rate is no guide: the taps'
// vibration gave 0.012-0.019 rad/s with under 4 px of travel, handheld bursts 0.032-0.096.
constexpr double kHotMinTravel = 4;
double burst_travel(const Burst& b, int first, int n);

// Pixels of the interior (2 pixels from the edges) above all 8 same-colour neighbours (2 pixels
// away) by more than threshold in each of the count frames: indices y * width + x, ascending.
// Empty if there are more than kHotFindMax (a scene, not the sensor).
constexpr int kHotFindMax = 16384;
std::vector<int32_t> hot_find(const uint16_t* const* frames, int count, int width, int height, int threshold,
                              int threads);

// Replaces pixels list[0..n) of the interior in every frame with the median of their 8 same-colour
// neighbours (the mean of the middle two, rounded up), all computed from the frames as given, so
// the order of the list and repeats don't matter. merge_cl.cpp's hot_value does the same on the GPU.
void hot_fix(uint16_t* const* frames, int count, int width, int height, const int32_t* list, size_t n);

// Sets mp's hot-pixel fields for merging frames first .. first + n - 1 of b: the listed pixels, and
// finding when the image moved (kHotMinTravel) and there are at least 4 frames.
void hot_params(const Burst& b, int first, int n, const std::vector<int32_t>& listed, MergeParams* mp);

// One camera's hot pixels at one frame size, learned from merges: each pixel found in a burst that
// moved, with the number of such bursts; those found in kHotAdmit are listed. A text file,
// "lumen hot pixels 1 <width>x<height> <bursts>" and then one "x y hits last-burst" line per pixel.
constexpr int kHotAdmit = 2;
class HotStore {
public:
    // A missing file is an empty store. False with the reason if the file can't be read or is for
    // another frame size.
    bool load(const std::string& path, int width, int height, std::string* err);
    // Writes through a temporary file, making the directory if needed.
    bool save(const std::string& path, std::string* err) const;
    // Counts one burst's found pixels.
    void learn(const std::vector<int32_t>& found);
    std::vector<int32_t> listed() const;   // ascending
    size_t size() const { return entries_.size(); }
    int bursts() const { return bursts_; }

private:
    struct Entry {
        int32_t k;
        int hits;
        int last;
    };
    std::vector<Entry> entries_;   // by k
    int width_ = 0, height_ = 0, bursts_ = 0;
};

// The store of b's camera and frame size in dir: dir/hot-<camera id>-<width>x<height>.txt.
std::string hot_store_path(const std::string& dir, const Burst& b);

}  // namespace lumen
