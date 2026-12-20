#include "hot.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <thread>

#include "lbf.h"
#include "merge.h"

namespace lumen {

namespace {

// Pixels found once and not listed are dropped, the oldest first, above this many entries.
constexpr size_t kStoreMax = 100000;

// The 8 same-colour neighbours of p (2 pixels away) in a frame of the given width.
inline void neighbours(const uint16_t* p, int width, int v[8]) {
    const int w2 = 2 * width;
    v[0] = p[-w2 - 2];
    v[1] = p[-w2];
    v[2] = p[-w2 + 2];
    v[3] = p[-2];
    v[4] = p[2];
    v[5] = p[w2 - 2];
    v[6] = p[w2];
    v[7] = p[w2 + 2];
}

bool interior(int32_t k, int width, int height) {
    const int x = k % width, y = k / width;
    return k >= 0 && x >= 2 && x < width - 2 && y >= 2 && y < height - 2;
}

}  // namespace

int hot_threshold(float white, float black) { return std::max(1, static_cast<int>(lroundf((white - black) / 80))); }

double burst_travel(const Burst& b, int first, int n) {
    if (n < 1 || first < 0 || first + n > b.count) return 0;
    const int64_t t0 = b.frames[first].timestamp;
    const int64_t t1 = b.frames[first + n - 1].timestamp + static_cast<int64_t>(b.frames[first + n - 1].frame_ns);
    double ax = 0, ay = 0, x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    int64_t prev = 0;
    for (const GyroSample& s : b.gyro) {
        if (s.t < t0 || s.t > t1) continue;
        if (prev) {
            const double dt = (s.t - prev) / 1e9;
            ax += s.x * dt;
            ay += s.y * dt;
            x0 = std::min(x0, ax);
            x1 = std::max(x1, ax);
            y0 = std::min(y0, ay);
            y1 = std::max(y1, ay);
        }
        prev = s.t;
    }
    const Json& k = b.manifest["characteristics"]["android.lens.intrinsicCalibration"];
    const double f = k.size() >= 2 && k[static_cast<size_t>(0)].num() > 0 ? k[static_cast<size_t>(0)].num() : 0.7 * b.width;
    return f * std::max(x1 - x0, y1 - y0);
}

std::vector<int32_t> hot_find(const uint16_t* const* frames, int count, int width, int height, int threshold,
                              int threads) {
    std::vector<int32_t> found;
    if (count < 1 || width < 5 || height < 5) return found;
    if (threads <= 0) threads = std::max(1u, std::thread::hardware_concurrency());
    const int rows = height - 4;
    threads = std::max(1, std::min(threads, rows));
    std::vector<std::vector<int32_t>> part(rows);
    std::atomic<int> next(0);
    auto work = [&] {
        for (int r; (r = next.fetch_add(1)) < rows;) {
            const int y = r + 2;
            for (int x = 2; x < width - 2; x++) {
                const size_t k = static_cast<size_t>(y) * width + x;
                int z = 0;
                for (; z < count; z++) {
                    int v[8];
                    neighbours(frames[z] + k, width, v);
                    const int m = std::max(std::max(std::max(v[0], v[1]), std::max(v[2], v[3])),
                                           std::max(std::max(v[4], v[5]), std::max(v[6], v[7])));
                    if (frames[z][k] - m <= threshold) break;
                }
                if (z == count) part[r].push_back(static_cast<int32_t>(k));
            }
        }
    };
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; t++) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
    for (auto& p : part) found.insert(found.end(), p.begin(), p.end());
    if (found.size() > static_cast<size_t>(kHotFindMax)) found.clear();
    return found;
}

void hot_fix(uint16_t* const* frames, int count, int width, int height, const int32_t* list, size_t n) {
    std::vector<uint16_t> vals(n * count);
    for (size_t i = 0; i < n; i++) {
        if (!interior(list[i], width, height)) continue;
        for (int z = 0; z < count; z++) {
            int v[8];
            neighbours(frames[z] + list[i], width, v);
            std::sort(v, v + 8);
            vals[i * count + z] = static_cast<uint16_t>((v[3] + v[4] + 1) >> 1);
        }
    }
    for (size_t i = 0; i < n; i++) {
        if (!interior(list[i], width, height)) continue;
        for (int z = 0; z < count; z++) frames[z][list[i]] = vals[i * count + z];
    }
}

void hot_params(const Burst& b, int first, int n, const std::vector<int32_t>& listed, MergeParams* mp) {
    mp->hot_list = listed.empty() ? nullptr : listed.data();
    mp->hot_count = static_cast<int>(listed.size());
    mp->hot_find = n >= 4 && burst_travel(b, first, n) >= kHotMinTravel;
    const FrameMeta& m = b.frames[first + n - 1];
    mp->hot_threshold = hot_threshold(m.white, (m.black[0] + m.black[1] + m.black[2] + m.black[3]) / 4);
}

bool HotStore::load(const std::string& path, int width, int height, std::string* err) {
    entries_.clear();
    width_ = width;
    height_ = height;
    bursts_ = 0;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) {
        if (errno == ENOENT) return true;
        *err = path + ": " + strerror(errno);
        return false;
    }
    int version = 0, w = 0, h = 0;
    bool ok = fscanf(f, "lumen hot pixels %d %dx%d %d", &version, &w, &h, &bursts_) == 4 && version == 1;
    if (ok && (w != width || h != height)) {
        *err = path + ": for " + std::to_string(w) + "x" + std::to_string(h) + " frames";
        ok = false;
    } else if (!ok) {
        *err = path + ": not a hot-pixel list";
    }
    for (int x, y, hits, last; ok && fscanf(f, "%d %d %d %d", &x, &y, &hits, &last) == 4;) {
        if (x >= 0 && x < width && y >= 0 && y < height && hits > 0)
            entries_.push_back({static_cast<int32_t>(y) * width + x, hits, last});
    }
    fclose(f);
    if (!ok) {
        entries_.clear();
        bursts_ = 0;
        return false;
    }
    std::sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) { return a.k < b.k; });
    return true;
}

bool HotStore::save(const std::string& path, std::string* err) const {
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdir(path.substr(0, slash).c_str(), 0700);
    const std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) {
        *err = tmp + ": " + strerror(errno);
        return false;
    }
    fprintf(f, "lumen hot pixels 1 %dx%d %d\n", width_, height_, bursts_);
    for (const Entry& e : entries_) fprintf(f, "%d %d %d %d\n", e.k % width_, e.k / width_, e.hits, e.last);
    const bool written = !ferror(f);
    if (fclose(f) != 0 || !written || rename(tmp.c_str(), path.c_str()) != 0) {
        *err = path + ": " + strerror(errno);
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

void HotStore::learn(const std::vector<int32_t>& found) {
    bursts_++;
    std::vector<Entry> merged;
    merged.reserve(entries_.size() + found.size());
    size_t i = 0, j = 0;
    while (i < entries_.size() || j < found.size()) {
        if (j == found.size() || (i < entries_.size() && entries_[i].k < found[j])) {
            merged.push_back(entries_[i++]);
        } else if (i == entries_.size() || found[j] < entries_[i].k) {
            merged.push_back({found[j++], 1, bursts_});
        } else {
            merged.push_back({entries_[i].k, entries_[i].hits + 1, bursts_});
            i++;
            j++;
        }
    }
    entries_ = std::move(merged);
    if (entries_.size() > kStoreMax) {
        // Drop unlisted pixels last found longest ago.
        std::vector<int> lasts;
        for (const Entry& e : entries_)
            if (e.hits < kHotAdmit) lasts.push_back(e.last);
        const size_t drop = std::min(lasts.size(), entries_.size() - kStoreMax);
        if (drop > 0) {
            std::nth_element(lasts.begin(), lasts.begin() + (drop - 1), lasts.end());
            const int cut = lasts[drop - 1];
            entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                          [&](const Entry& e) { return e.hits < kHotAdmit && e.last <= cut; }),
                           entries_.end());
        }
    }
}

std::vector<int32_t> HotStore::listed() const {
    std::vector<int32_t> v;
    for (const Entry& e : entries_)
        if (e.hits >= kHotAdmit) v.push_back(e.k);
    return v;
}

std::string hot_store_path(const std::string& dir, const Burst& b) {
    std::string cam;
    for (char c : b.manifest["camera_id"].str()) cam += isalnum(static_cast<unsigned char>(c)) ? c : '-';
    return dir + "/hot-" + (cam.empty() ? "unknown" : cam) + "-" + std::to_string(b.width) + "x" +
           std::to_string(b.height) + ".txt";
}

}  // namespace lumen
