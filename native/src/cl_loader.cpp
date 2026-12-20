#include "cl_loader.h"

#include <dlfcn.h>

#include <mutex>
#include <vector>

namespace {

ClApi g_api;
const ClApi* g_loaded = nullptr;
const char* g_where = "not loaded";
std::once_flag g_once;

template <typename T>
bool sym(void* lib, const char* name, T* out) {
    *out = reinterpret_cast<T>(dlsym(lib, name));
    return *out != nullptr;
}

void load() {
    // The vendor path first: lumen-cli under Termux reaches it with LD_LIBRARY_PATH including
    // /vendor/lib64, where the soname would find Termux's ICD loader (no drivers registered;
    // once loaded, the linker hands it back for the path too). In an app the path is refused
    // and the soname works, because libOpenCL.so is a public vendor library. A library counts
    // only if it reports a platform.
    static const char* kPaths[] = {"/vendor/lib64/libOpenCL.so", "libOpenCL.so"};
    void* lib = nullptr;
    for (const char* p : kPaths) {
        lib = dlopen(p, RTLD_NOW | RTLD_LOCAL);
        if (!lib) { g_where = dlerror(); continue; }
        auto get = reinterpret_cast<decltype(&clGetPlatformIDs)>(dlsym(lib, "clGetPlatformIDs"));
        cl_uint n = 0;
        if (get && get(0, nullptr, &n) == CL_SUCCESS && n > 0) { g_where = p; break; }
        g_where = "libOpenCL.so reports no platform";
        dlclose(lib);
        lib = nullptr;
    }
    if (!lib) return;
    ClApi& a = g_api;
    bool ok = sym(lib, "clGetPlatformIDs", &a.GetPlatformIDs)
            && sym(lib, "clGetPlatformInfo", &a.GetPlatformInfo)
            && sym(lib, "clGetDeviceIDs", &a.GetDeviceIDs)
            && sym(lib, "clGetDeviceInfo", &a.GetDeviceInfo)
            && sym(lib, "clCreateContext", &a.CreateContext)
            && sym(lib, "clReleaseContext", &a.ReleaseContext)
            && sym(lib, "clCreateCommandQueueWithProperties", &a.CreateCommandQueueWithProperties)
            && sym(lib, "clReleaseCommandQueue", &a.ReleaseCommandQueue)
            && sym(lib, "clCreateProgramWithSource", &a.CreateProgramWithSource)
            && sym(lib, "clCreateProgramWithBinary", &a.CreateProgramWithBinary)
            && sym(lib, "clGetProgramInfo", &a.GetProgramInfo)
            && sym(lib, "clBuildProgram", &a.BuildProgram)
            && sym(lib, "clGetProgramBuildInfo", &a.GetProgramBuildInfo)
            && sym(lib, "clReleaseProgram", &a.ReleaseProgram)
            && sym(lib, "clCreateKernel", &a.CreateKernel)
            && sym(lib, "clReleaseKernel", &a.ReleaseKernel)
            && sym(lib, "clSetKernelArg", &a.SetKernelArg)
            && sym(lib, "clCreateBuffer", &a.CreateBuffer)
            && sym(lib, "clCreateImage", &a.CreateImage)
            && sym(lib, "clCreateSubBuffer", &a.CreateSubBuffer)
            && sym(lib, "clReleaseMemObject", &a.ReleaseMemObject)
            && sym(lib, "clEnqueueWriteBuffer", &a.EnqueueWriteBuffer)
            && sym(lib, "clEnqueueReadBuffer", &a.EnqueueReadBuffer)
            && sym(lib, "clEnqueueMapBuffer", &a.EnqueueMapBuffer)
            && sym(lib, "clEnqueueUnmapMemObject", &a.EnqueueUnmapMemObject)
            && sym(lib, "clEnqueueNDRangeKernel", &a.EnqueueNDRangeKernel)
            && sym(lib, "clEnqueueFillBuffer", &a.EnqueueFillBuffer)
            && sym(lib, "clGetKernelWorkGroupInfo", &a.GetKernelWorkGroupInfo)
            && sym(lib, "clFinish", &a.Finish)
            && sym(lib, "clWaitForEvents", &a.WaitForEvents)
            && sym(lib, "clGetEventProfilingInfo", &a.GetEventProfilingInfo)
            && sym(lib, "clReleaseEvent", &a.ReleaseEvent);
    if (!ok) {
        g_where = "libOpenCL.so lacks an OpenCL 2.0 entry point";
        dlclose(lib);
        return;
    }
    g_loaded = &g_api;   // the library stays loaded for the life of the process
}

}  // namespace

const ClApi* cl_api(const char** where) {
    std::call_once(g_once, load);
    if (where) *where = g_where;
    return g_loaded;
}

bool cl_first_gpu(const ClApi* cl, cl_platform_id* plat, cl_device_id* dev) {
    cl_uint np = 0;
    if (cl->GetPlatformIDs(0, nullptr, &np) != CL_SUCCESS || np == 0) return false;
    std::vector<cl_platform_id> ps(np);
    cl->GetPlatformIDs(np, ps.data(), nullptr);
    for (cl_platform_id p : ps) {
        cl_uint nd = 0;
        if (cl->GetDeviceIDs(p, CL_DEVICE_TYPE_GPU, 1, dev, &nd) == CL_SUCCESS && nd > 0) {
            *plat = p;
            return true;
        }
    }
    return false;
}

cl_context cl_make_context(const ClApi* cl, cl_platform_id plat, cl_device_id dev, bool low_priority,
                           cl_int* err) {
    cl_context_properties props[] = {
        CL_CONTEXT_PLATFORM, (cl_context_properties)plat,
        CL_CONTEXT_PRIORITY_HINT_QCOM, CL_PRIORITY_HINT_LOW_QCOM,
        0};
    if (!low_priority) props[2] = 0;
    return cl->CreateContext(props, 1, &dev, nullptr, nullptr, err);
}
