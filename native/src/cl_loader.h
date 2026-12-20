// OpenCL entry points resolved at run time from the vendor libOpenCL.so (dlopen), so neither
// liblumen.so nor lumen-cli links against OpenCL. On vili the library is listed in
// /vendor/etc/public.libraries.txt; apps also declare it with <uses-native-library>.
#pragma once

#define CL_TARGET_OPENCL_VERSION 200
#include <CL/cl.h>
#include <CL/cl_ext.h>

// cl_qcom_priority_hint (Qualcomm Adreno OpenCL SDK, cl_ext_qcom.h; not in the Khronos headers).
#ifndef CL_CONTEXT_PRIORITY_HINT_QCOM
#define CL_CONTEXT_PRIORITY_HINT_QCOM 0x40C9
#define CL_PRIORITY_HINT_HIGH_QCOM 0x40CA
#define CL_PRIORITY_HINT_NORMAL_QCOM 0x40CB
#define CL_PRIORITY_HINT_LOW_QCOM 0x40CC
#endif

// cl_qcom_ext_host_ptr and _iocoherent (in the Khronos cl_ext.h) and
// cl_qcom_android_ahardwarebuffer_host_ptr (Qualcomm's cl_ext_qcom.h):
// clCreateBuffer(CL_MEM_USE_HOST_PTR | CL_MEM_EXT_HOST_PTR_QCOM) on a ClAhbHostPtr imports an
// AHardwareBuffer without a copy. A host cache policy is required (0 gives CL_INVALID_VALUE).
#ifndef CL_MEM_EXT_HOST_PTR_QCOM
#define CL_MEM_EXT_HOST_PTR_QCOM (1 << 29)
#endif
#ifndef CL_MEM_HOST_IOCOHERENT_QCOM
#define CL_MEM_HOST_IOCOHERENT_QCOM 0x40A9
#endif
#ifndef CL_MEM_ANDROID_AHARDWAREBUFFER_HOST_PTR_QCOM
#define CL_MEM_ANDROID_AHARDWAREBUFFER_HOST_PTR_QCOM 0x4119
#endif
struct ClAhbHostPtr {
    cl_uint allocation_type;     // CL_MEM_ANDROID_AHARDWAREBUFFER_HOST_PTR_QCOM
    cl_uint host_cache_policy;   // CL_MEM_HOST_*_QCOM
    void* ahb;                   // AHardwareBuffer*
};

struct ClApi {
    decltype(&clGetPlatformIDs) GetPlatformIDs;
    decltype(&clGetPlatformInfo) GetPlatformInfo;
    decltype(&clGetDeviceIDs) GetDeviceIDs;
    decltype(&clGetDeviceInfo) GetDeviceInfo;
    decltype(&clCreateContext) CreateContext;
    decltype(&clReleaseContext) ReleaseContext;
    decltype(&clCreateCommandQueueWithProperties) CreateCommandQueueWithProperties;
    decltype(&clReleaseCommandQueue) ReleaseCommandQueue;
    decltype(&clCreateProgramWithSource) CreateProgramWithSource;
    decltype(&clCreateProgramWithBinary) CreateProgramWithBinary;
    decltype(&clGetProgramInfo) GetProgramInfo;
    decltype(&clBuildProgram) BuildProgram;
    decltype(&clGetProgramBuildInfo) GetProgramBuildInfo;
    decltype(&clReleaseProgram) ReleaseProgram;
    decltype(&clCreateKernel) CreateKernel;
    decltype(&clReleaseKernel) ReleaseKernel;
    decltype(&clSetKernelArg) SetKernelArg;
    decltype(&clCreateBuffer) CreateBuffer;
    decltype(&clCreateImage) CreateImage;
    decltype(&clCreateSubBuffer) CreateSubBuffer;
    decltype(&clReleaseMemObject) ReleaseMemObject;
    decltype(&clEnqueueWriteBuffer) EnqueueWriteBuffer;
    decltype(&clEnqueueReadBuffer) EnqueueReadBuffer;
    decltype(&clEnqueueMapBuffer) EnqueueMapBuffer;
    decltype(&clEnqueueUnmapMemObject) EnqueueUnmapMemObject;
    decltype(&clEnqueueNDRangeKernel) EnqueueNDRangeKernel;
    decltype(&clEnqueueFillBuffer) EnqueueFillBuffer;
    decltype(&clGetKernelWorkGroupInfo) GetKernelWorkGroupInfo;
    decltype(&clFinish) Finish;
    decltype(&clWaitForEvents) WaitForEvents;
    decltype(&clGetEventProfilingInfo) GetEventProfilingInfo;
    decltype(&clReleaseEvent) ReleaseEvent;
};

// The loaded API, or nullptr when no usable libOpenCL.so was found; *where receives the path
// that loaded or the last dlerror(). Thread-safe; loads once.
const ClApi* cl_api(const char** where);

// The first GPU device of the first platform that has one.
bool cl_first_gpu(const ClApi* cl, cl_platform_id* plat, cl_device_id* dev);

// A context, optionally with the Qualcomm low-priority hint (null and *err set if refused).
cl_context cl_make_context(const ClApi* cl, cl_platform_id plat, cl_device_id dev, bool low_priority,
                           cl_int* err);
