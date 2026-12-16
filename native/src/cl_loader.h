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
    decltype(&clBuildProgram) BuildProgram;
    decltype(&clGetProgramBuildInfo) GetProgramBuildInfo;
    decltype(&clReleaseProgram) ReleaseProgram;
    decltype(&clCreateKernel) CreateKernel;
    decltype(&clReleaseKernel) ReleaseKernel;
    decltype(&clSetKernelArg) SetKernelArg;
    decltype(&clCreateBuffer) CreateBuffer;
    decltype(&clReleaseMemObject) ReleaseMemObject;
    decltype(&clEnqueueWriteBuffer) EnqueueWriteBuffer;
    decltype(&clEnqueueReadBuffer) EnqueueReadBuffer;
    decltype(&clEnqueueMapBuffer) EnqueueMapBuffer;
    decltype(&clEnqueueUnmapMemObject) EnqueueUnmapMemObject;
    decltype(&clEnqueueNDRangeKernel) EnqueueNDRangeKernel;
    decltype(&clFinish) Finish;
    decltype(&clWaitForEvents) WaitForEvents;
    decltype(&clGetEventProfilingInfo) GetEventProfilingInfo;
    decltype(&clReleaseEvent) ReleaseEvent;
};

// The loaded API, or nullptr when no usable libOpenCL.so was found; *where receives the path
// that loaded or the last dlerror(). Thread-safe; loads once.
const ClApi* cl_api(const char** where);
