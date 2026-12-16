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

LUMEN_API lumen_pool* lumen_pool_create(int count, size_t bytes, char* err, size_t errlen) {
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
    lumen_pool* p = new lumen_pool{api, {}, bytes, true};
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

LUMEN_API void lumen_pool_free(lumen_pool* p) {
    if (!p) return;
    for (AHardwareBuffer* b : p->bufs) p->api->release(b);
    delete p;
}

LUMEN_API char* lumen_pool_bench(int count, size_t bytes, const char* dir) {
    std::string s;
    char err[160];
    double t0 = now_ms();
    lumen_pool* p = lumen_pool_create(count, bytes, err, sizeof err);
    double alloc = now_ms() - t0;
    if (!p) {
        appendf(s, "pool: %s\n", err);
        return to_c(s);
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
    return to_c(s);
}

}  // extern "C"
