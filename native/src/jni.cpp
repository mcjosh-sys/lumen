// JNI glue for com.mcjosh.lumen.NativeCore.
#include <jni.h>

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
