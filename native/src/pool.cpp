// Frame pool on AHardwareBuffers (roadmap 3.6, experiment E23). Ring frames are copied out of the
// camera's buffers into the pool so the camera's Images can be released at once; the buffers can
// later be passed to the processing process and imported by OpenCL without another copy.
// libnativewindow is loaded with dlopen like the OpenCL driver, so liblumen.so links only libc,
// libdl and libc++.
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#include "lumen_core.h"
#include "pool.h"

namespace {

struct AhbApi {
    decltype(&AHardwareBuffer_allocate) allocate;
    decltype(&AHardwareBuffer_release) release;
    decltype(&AHardwareBuffer_lock) lock;
    decltype(&AHardwareBuffer_unlock) unlock;
    decltype(&AHardwareBuffer_describe) describe;
};

const AhbApi* ahb_api() {
    static AhbApi api;
    static bool ok = false;
    static std::once_flag once;
    std::call_once(once, [] {
        void* h = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
        if (!h) return;
        api.allocate = reinterpret_cast<decltype(api.allocate)>(dlsym(h, "AHardwareBuffer_allocate"));
        api.release = reinterpret_cast<decltype(api.release)>(dlsym(h, "AHardwareBuffer_release"));
        api.lock = reinterpret_cast<decltype(api.lock)>(dlsym(h, "AHardwareBuffer_lock"));
        api.unlock = reinterpret_cast<decltype(api.unlock)>(dlsym(h, "AHardwareBuffer_unlock"));
        api.describe = reinterpret_cast<decltype(api.describe)>(dlsym(h, "AHardwareBuffer_describe"));
        ok = api.allocate && api.release && api.lock && api.unlock && api.describe;
    });
    return ok ? &api : nullptr;
}

double now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

void appendf(std::string& s, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    s += buf;
}

char* to_c(const std::string& s) {
    char* p = static_cast<char*>(malloc(s.size() + 1));
    if (p) memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

}  // namespace

struct lumen_pool {
    const AhbApi* api;
    std::vector<AHardwareBuffer*> bufs;
    size_t bytes;
    bool gpu;
};

extern "C" {

LUMEN_API lumen_pool* lumen_pool_create(int count, size_t bytes, int gpu, char* err, size_t errlen) {
    if (err && errlen) err[0] = 0;
    const AhbApi* api = ahb_api();
    if (!api) {
        if (err) snprintf(err, errlen, "libnativewindow.so not loadable");
        return nullptr;
    }
    if (count <= 0 || bytes == 0 || bytes > 0xFFFFFFFFu) {
        if (err) snprintf(err, errlen, "bad pool size %d x %zu", count, bytes);
        return nullptr;
    }
    lumen_pool* p = new lumen_pool{api, {}, bytes, gpu != 0};
    // GPU_DATA_BUFFER lets OpenCL import the buffer later; drop it if the allocator refuses.
    const uint64_t cpu = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    for (int i = 0; i < count; i++) {
        AHardwareBuffer_Desc d{};
        d.width = static_cast<uint32_t>(bytes);
        d.height = 1;
        d.layers = 1;
        d.format = AHARDWAREBUFFER_FORMAT_BLOB;
        d.usage = cpu | (p->gpu ? AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER : 0);
        AHardwareBuffer* b = nullptr;
        int rc = api->allocate(&d, &b);
        if (rc != 0 && p->gpu && i == 0) {
            p->gpu = false;
            d.usage = cpu;
            rc = api->allocate(&d, &b);
        }
        if (rc != 0 || !b) {
            if (err) snprintf(err, errlen, "AHardwareBuffer_allocate %d of %d (%zu bytes) failed: %d", i + 1, count, bytes, rc);
            lumen_pool_free(p);
            return nullptr;
        }
        p->bufs.push_back(b);
    }
    return p;
}

}  // extern "C"

AHardwareBuffer* lumen::pool_buffer(const lumen_pool* p, int index) {
    return p && index >= 0 && index < static_cast<int>(p->bufs.size()) ? p->bufs[index] : nullptr;
}

extern "C" {

LUMEN_API int lumen_pool_count(const lumen_pool* p) { return p ? static_cast<int>(p->bufs.size()) : 0; }
LUMEN_API size_t lumen_pool_bytes(const lumen_pool* p) { return p ? p->bytes : 0; }
LUMEN_API int lumen_pool_gpu(const lumen_pool* p) { return p && p->gpu ? 1 : 0; }

LUMEN_API int lumen_pool_copy_in(lumen_pool* p, int index, const void* src, size_t bytes) {
    if (!p || index < 0 || index >= static_cast<int>(p->bufs.size()) || !src) return -EINVAL;
    void* dst = nullptr;
    int rc = p->api->lock(p->bufs[index], AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst);
    if (rc != 0 || !dst) return rc ? rc : -EIO;
    memcpy(dst, src, std::min(bytes, p->bytes));
    return p->api->unlock(p->bufs[index], nullptr);
}

LUMEN_API int lumen_pool_write(lumen_pool* p, int index, const char* path, size_t bytes) {
    if (!p || index < 0 || index >= static_cast<int>(p->bufs.size()) || !path) return -EINVAL;
    void* src = nullptr;
    int rc = p->api->lock(p->bufs[index], AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &src);
    if (rc != 0 || !src) return rc ? rc : -EIO;
    int result = 0;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        result = -errno;
    } else {
        const char* c = static_cast<const char*>(src);
        size_t left = std::min(bytes, p->bytes);
        while (left > 0) {
            ssize_t n = write(fd, c, left);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { result = n < 0 ? -errno : -EIO; break; }
            c += n;
            left -= static_cast<size_t>(n);
        }
        if (result == 0 && fsync(fd) != 0) result = -errno;
        if (close(fd) != 0 && result == 0) result = -errno;
    }
    p->api->unlock(p->bufs[index], nullptr);
    return result;
}

namespace {

int write_all(int fd, const void* data, size_t len) {
    const char* c = static_cast<const char*>(data);
    while (len > 0) {
        ssize_t n = write(fd, c, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? -errno : -EIO;
        c += n;
        len -= static_cast<size_t>(n);
    }
    return 0;
}

int write_zeros(int fd, size_t len) {
    static const char zeros[4096] = {};
    while (len > 0) {
        size_t n = std::min(len, sizeof zeros);
        int rc = write_all(fd, zeros, n);
        if (rc != 0) return rc;
        len -= n;
    }
    return 0;
}

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

void put32(unsigned char* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = static_cast<unsigned char>(v >> (8 * i)); }
void put64(unsigned char* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = static_cast<unsigned char>(v >> (8 * i)); }

}  // namespace

LUMEN_API int lumen_pool_write_lbf(lumen_pool* p, int count, const char* path, const char* manifest,
                                   size_t manifest_len, size_t frame_bytes) {
    if (!p || count <= 0 || count > static_cast<int>(p->bufs.size()) || !path || !manifest
            || frame_bytes == 0 || frame_bytes > p->bytes) {
        return -EINVAL;
    }
    const uint64_t kAlign = 4096, kHeader = 64;
    uint64_t frames_offset = align_up(kHeader + manifest_len, kAlign);
    uint64_t slot = align_up(frame_bytes, kAlign);
    unsigned char h[64] = {};
    memcpy(h, "LUMENBF1", 8);
    put32(h + 8, 1);
    put32(h + 12, static_cast<uint32_t>(kHeader));
    put64(h + 16, kHeader);
    put64(h + 24, manifest_len);
    put64(h + 32, frames_offset);
    put64(h + 40, slot);
    put64(h + 48, frame_bytes);
    put32(h + 56, static_cast<uint32_t>(count));
    put32(h + 60, 0);

    std::string tmp = std::string(path) + ".tmp";
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -errno;
    int rc = write_all(fd, h, sizeof h);
    if (rc == 0) rc = write_all(fd, manifest, manifest_len);
    if (rc == 0) rc = write_zeros(fd, frames_offset - kHeader - manifest_len);
    for (int i = 0; rc == 0 && i < count; i++) {
        void* src = nullptr;
        rc = p->api->lock(p->bufs[i], AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &src);
        if (rc != 0 || !src) { rc = rc ? rc : -EIO; break; }
        rc = write_all(fd, src, frame_bytes);
        p->api->unlock(p->bufs[i], nullptr);
        if (rc == 0 && i + 1 < count) rc = write_zeros(fd, slot - frame_bytes);
    }
    if (rc == 0 && fsync(fd) != 0) rc = -errno;
    if (close(fd) != 0 && rc == 0) rc = -errno;
    if (rc == 0 && rename(tmp.c_str(), path) != 0) rc = -errno;
    if (rc != 0) unlink(tmp.c_str());
    return rc;
}

LUMEN_API const void* lumen_pool_lock(lumen_pool* p, int index) {
    if (!p || index < 0 || index >= static_cast<int>(p->bufs.size())) return nullptr;
    void* a = nullptr;
    if (p->api->lock(p->bufs[index], AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &a) != 0) return nullptr;
    return a;
}

LUMEN_API void lumen_pool_unlock(lumen_pool* p, int index) {
    if (!p || index < 0 || index >= static_cast<int>(p->bufs.size())) return;
    p->api->unlock(p->bufs[index], nullptr);
}

LUMEN_API void lumen_pool_free(lumen_pool* p) {
    if (!p) return;
    for (AHardwareBuffer* b : p->bufs) p->api->release(b);
    delete p;
}

static void bench_pool(std::string& s, int count, size_t bytes, int gpu, const char* dir) {
    char err[160];
    double t0 = now_ms();
    lumen_pool* p = lumen_pool_create(count, bytes, gpu, err, sizeof err);
    double alloc = now_ms() - t0;
    if (!p) {
        appendf(s, "pool: %s\n", err);
        return;
    }
    appendf(s, "pool: %d x %.1f MB AHardwareBuffers (BLOB, CPU%s) allocated in %.1f ms\n", count,
            bytes / 1e6, p->gpu ? " + GPU data" : " only", alloc);
    std::vector<unsigned char> src(bytes);
    for (size_t i = 0; i < bytes; i++) src[i] = static_cast<unsigned char>(i * 2654435761u >> 24);
    std::vector<double> copy;
    double c0 = now_ms();
    for (int i = 0; i < count; i++) {
        double a = now_ms();
        int rc = lumen_pool_copy_in(p, i, src.data(), bytes);
        copy.push_back(now_ms() - a);
        if (rc != 0) appendf(s, "pool: copy %d failed: %d\n", i, rc);
    }
    double ctotal = now_ms() - c0;
    appendf(s, "pool: copy in %.1f ms (%.2f ms per frame, %.1f GB/s)\n", ctotal, median(copy),
            count * bytes / 1e6 / ctotal);
    {
        // Reading back (what unpacking for the merge does).
        std::vector<unsigned char> dst(bytes);
        double r0 = now_ms();
        for (int i = 0; i < count; i++) {
            const void* a = lumen_pool_lock(p, i);
            if (!a) continue;
            memcpy(dst.data(), a, bytes);
            lumen_pool_unlock(p, i);
        }
        double rtotal = now_ms() - r0;
        appendf(s, "pool: read back %.1f ms (%.1f GB/s)\n", rtotal, count * bytes / 1e6 / rtotal);
    }
    if (dir) {
        double w0 = now_ms();
        for (int i = 0; i < count; i++) {
            char path[512];
            snprintf(path, sizeof path, "%s/lumen-pool-%d.raw", dir, i);
            int rc = lumen_pool_write(p, i, path, bytes);
            if (rc != 0) appendf(s, "pool: write %s failed: %d\n", path, rc);
        }
        double wtotal = now_ms() - w0;
        appendf(s, "pool: wrote %.0f MB to %s in %.0f ms (%.0f MB/s, fsync per file)\n",
                count * bytes / 1e6, dir, wtotal, count * bytes / 1e6 / (wtotal / 1e3));
        for (int i = 0; i < count; i++) {
            char path[512];
            snprintf(path, sizeof path, "%s/lumen-pool-%d.raw", dir, i);
            unlink(path);
        }
    }
    lumen_pool_free(p);
}

LUMEN_API char* lumen_pool_bench(int count, size_t bytes, const char* dir) {
    std::string s;
    bench_pool(s, count, bytes, 1, dir);
    bench_pool(s, count, bytes, 0, dir);
    return to_c(s);
}

}  // extern "C"
