// JNI glue for com.mcjosh.lumen.NativeCore.
#include <errno.h>
#include <jni.h>
#include <stdio.h>

#include "lumen_core.h"

namespace {

jstring take(JNIEnv* env, char* s) {
    jstring j = env->NewStringUTF(s ? s : "out of memory");
    lumen_free(s);
    return j;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_mcjosh_lumen_NativeCore_probe(JNIEnv* env, jclass) {
    return take(env, lumen_cl_probe());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_mcjosh_lumen_NativeCore_bench(JNIEnv* env, jclass, jint w, jint h, jint iters) {
    return take(env, lumen_bin_bench(w, h, iters));
}

// Frame pool (E23, roadmap 3.6). Handles are lumen_pool pointers; poolCreate returns 0 on failure
// and poolDesc(0) then gives the reason (per thread).
namespace {
thread_local char pool_err[160];
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_mcjosh_lumen_NativeCore_poolCreate(JNIEnv*, jclass, jint count, jint bytes, jboolean gpu) {
    if (bytes <= 0) return 0;
    return reinterpret_cast<jlong>(
        lumen_pool_create(count, static_cast<size_t>(bytes), gpu ? 1 : 0, pool_err, sizeof pool_err));
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_mcjosh_lumen_NativeCore_poolDesc(JNIEnv* env, jclass, jlong pool) {
    const lumen_pool* p = reinterpret_cast<const lumen_pool*>(pool);
    if (!p) return env->NewStringUTF(pool_err[0] ? pool_err : "no pool");
    char d[160];
    snprintf(d, sizeof d, "%d x %.1f MB AHardwareBuffers (BLOB, CPU%s)", lumen_pool_count(p),
             lumen_pool_bytes(p) / 1e6, lumen_pool_gpu(p) ? " + GPU data" : " only");
    return env->NewStringUTF(d);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_mcjosh_lumen_NativeCore_poolCopy(JNIEnv* env, jclass, jlong pool, jint index, jobject src, jint bytes) {
    void* a = src ? env->GetDirectBufferAddress(src) : nullptr;
    if (!a || bytes < 0 || env->GetDirectBufferCapacity(src) < bytes) return -EINVAL;
    return lumen_pool_copy_in(reinterpret_cast<lumen_pool*>(pool), index, a, static_cast<size_t>(bytes));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_mcjosh_lumen_NativeCore_poolWrite(JNIEnv* env, jclass, jlong pool, jint index, jstring path, jint bytes) {
    if (!path || bytes < 0) return -EINVAL;
    const char* p = env->GetStringUTFChars(path, nullptr);
    if (!p) return -ENOMEM;
    int rc = lumen_pool_write(reinterpret_cast<lumen_pool*>(pool), index, p, static_cast<size_t>(bytes));
    env->ReleaseStringUTFChars(path, p);
    return rc;
}

extern "C" JNIEXPORT void JNICALL
Java_com_mcjosh_lumen_NativeCore_poolFree(JNIEnv*, jclass, jlong pool) {
    lumen_pool_free(reinterpret_cast<lumen_pool*>(pool));
}

extern "C" JNIEXPORT jint JNICALL
Java_com_mcjosh_lumen_NativeCore_poolWriteLbf(JNIEnv* env, jclass, jlong pool, jint count, jstring path,
                                              jbyteArray manifest, jint frameBytes) {
    if (!path || !manifest || frameBytes <= 0) return -EINVAL;
    const char* p = env->GetStringUTFChars(path, nullptr);
    if (!p) return -ENOMEM;
    jsize n = env->GetArrayLength(manifest);
    jbyte* m = env->GetByteArrayElements(manifest, nullptr);
    int rc = m ? lumen_pool_write_lbf(reinterpret_cast<lumen_pool*>(pool), count, p,
                                      reinterpret_cast<const char*>(m), static_cast<size_t>(n),
                                      static_cast<size_t>(frameBytes))
               : -ENOMEM;
    if (m) env->ReleaseByteArrayElements(manifest, m, JNI_ABORT);
    env->ReleaseStringUTFChars(path, p);
    return rc;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_mcjosh_lumen_NativeCore_mergeDng(JNIEnv* env, jclass, jlong pool, jint count, jbyteArray manifest,
                                          jstring path, jstring software, jint threads, jboolean gpu,
                                          jstring hot_dir) {
    if (!manifest || !path) return env->NewStringUTF("error: bad arguments");
    const char* p = env->GetStringUTFChars(path, nullptr);
    const char* sw = software ? env->GetStringUTFChars(software, nullptr) : nullptr;
    const char* hd = hot_dir ? env->GetStringUTFChars(hot_dir, nullptr) : nullptr;
    jsize n = env->GetArrayLength(manifest);
    jbyte* m = env->GetByteArrayElements(manifest, nullptr);
    char* report = p && m ? lumen_merge_dng(reinterpret_cast<lumen_pool*>(pool), count, reinterpret_cast<const char*>(m),
                                            static_cast<size_t>(n), p, sw, threads, gpu ? 0 : LUMEN_MERGE_CPU, hd)
                          : nullptr;
    if (m) env->ReleaseByteArrayElements(manifest, m, JNI_ABORT);
    if (hd) env->ReleaseStringUTFChars(hot_dir, hd);
    if (sw) env->ReleaseStringUTFChars(software, sw);
    if (p) env->ReleaseStringUTFChars(path, p);
    return take(env, report);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_mcjosh_lumen_NativeCore_mergeWarmup(JNIEnv* env, jclass, jint width, jint height, jint count,
                                             jstring cache_dir) {
    const char* dir = cache_dir ? env->GetStringUTFChars(cache_dir, nullptr) : nullptr;
    jstring r = take(env, lumen_merge_warmup(width, height, count, dir));
    if (dir) env->ReleaseStringUTFChars(cache_dir, dir);
    return r;
}

extern "C" JNIEXPORT void JNICALL
Java_com_mcjosh_lumen_NativeCore_mergeRelease(JNIEnv*, jclass) {
    lumen_merge_release();
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_mcjosh_lumen_NativeCore_mergeResultKeys(JNIEnv* env, jclass) {
    return env->NewStringUTF(lumen_merge_result_keys());
}
