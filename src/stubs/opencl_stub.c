/* OpenCL stub for HarmonyOS on Exynos (Mali via panfrost, no vendor OpenCL).
 * libopencl_wrapper.so dlopen()s a vendor GPU library and calls clGetPlatformIDs through a pointer
 * without checking that the load worked: with Huawei's libhvgr unusable, the pointer is NULL and every
 * photo with HDR/AI processing (Gallery) crashed. This library exports every symbol the wrapper looks
 * up and reports "no OpenCL platform", so the image pipeline falls back to its CPU path. */
#include <stddef.h>
#define CL_INVALID_VALUE (-30)
#define CL_INVALID_PLATFORM (-32)
#define API __attribute__((visibility("default")))
#define ERR(n) API int n(void) { return CL_INVALID_PLATFORM; }
#define NUL(n) API void *n(void) { return NULL; }

API int clGetPlatformIDs(unsigned num_entries, void **platforms, unsigned *num_platforms)
{
    (void)num_entries;
    if (platforms && num_entries) platforms[0] = NULL;
    if (num_platforms) *num_platforms = 0;
    return -1001; /* CL_PLATFORM_NOT_FOUND_KHR */
}
API int clGetDeviceIDs(void *p, unsigned long t, unsigned n, void **d, unsigned *nd)
{
    (void)p; (void)t; (void)n; (void)d;
    if (nd) *nd = 0;
    return -1; /* CL_DEVICE_NOT_FOUND */
}
API void clSVMFree(void *c, void *p) { (void)c; (void)p; }

/* pointer-returning: errcode_ret is not set (callers check for NULL) */
NUL(clCreateBuffer) NUL(clCreateCommandQueue) NUL(clCreateCommandQueueWithProperties) NUL(clCreateContext)
NUL(clCreateContextFromType) NUL(clCreateImage) NUL(clCreateImage2D) NUL(clCreateImage3D) NUL(clCreateKernel)
NUL(clCreateProgramWithBinary) NUL(clCreateProgramWithIL) NUL(clCreateProgramWithSource) NUL(clEnqueueMapBuffer)
NUL(clEnqueueMapImage) NUL(clGetExtensionFunctionAddress) NUL(clSVMAlloc)

ERR(clBuildProgram) ERR(clEnqueueCopyBufferToImage) ERR(clEnqueueCopyImage) ERR(clEnqueueCopyImageToBuffer)
ERR(clEnqueueFillImage) ERR(clEnqueueNDRangeKernel) ERR(clEnqueueReadBuffer) ERR(clEnqueueReadBufferRect)
ERR(clEnqueueReadImage) ERR(clEnqueueSVMMap) ERR(clEnqueueSVMUnmap) ERR(clEnqueueUnmapMemObject)
ERR(clEnqueueWriteBuffer) ERR(clEnqueueWriteImage) ERR(clFinish) ERR(clFlush) ERR(clGetCommandQueueInfo)
ERR(clGetContextInfo) ERR(clGetDeviceInfo) ERR(clGetEventInfo) ERR(clGetEventProfilingInfo) ERR(clGetImageInfo)
ERR(clGetKernelWorkGroupInfo) ERR(clGetPlatformInfo) ERR(clGetProgramBuildInfo) ERR(clGetProgramInfo)
ERR(clReleaseCommandQueue) ERR(clReleaseContext) ERR(clReleaseDevice) ERR(clReleaseEvent) ERR(clReleaseKernel)
ERR(clReleaseMemObject) ERR(clReleaseProgram) ERR(clRetainCommandQueue) ERR(clRetainContext) ERR(clRetainDevice)
ERR(clRetainEvent) ERR(clRetainKernel) ERR(clRetainMemObject) ERR(clRetainProgram) ERR(clSetKernelArg)
ERR(clSetKernelArgSVMPointer) ERR(clWaitForEvents)

/* The rest of what Huawei's OpenCL loader (/vendor/lib64/libOpenCL.so) looks up in
 * /vendor/lib64/chipsetsdk/libOpenCL_impl.so, which patch 53 points at this library: with any symbol missing
 * the loader leaves its pointer NULL, and libextream_vision_engine (image detail enhancement, the Settings theme
 * page) crashed calling clGetPlatformIDs through it. */
NUL(clCreateBufferWithProperties) NUL(clCreateEventFromEGLSyncKHR) NUL(clCreateEventFromGLsyncKHR)
NUL(clCreateFromEGLImageKHR) NUL(clCreateFromGLBuffer) NUL(clCreateFromGLRenderbuffer) NUL(clCreateFromGLTexture)
NUL(clCreateFromGLTexture2D) NUL(clCreateFromGLTexture3D) NUL(clCreateImageWithProperties) NUL(clCreatePipe)
NUL(clCreateProgramWithBuiltInKernels) NUL(clCreateProgramWithILKHR) NUL(clCreateSampler)
NUL(clCreateSamplerWithProperties) NUL(clCreateSubBuffer) NUL(clCreateUserEvent)
NUL(clGetExtensionFunctionAddressForPlatform) NUL(clImportMemoryARM) NUL(clSVMAllocARM)
ERR(clCloneKernel) ERR(clCompileProgram) ERR(clCreateKernelsInProgram) ERR(clCreateSubDevices)
ERR(clCreateSubDevicesEXT) ERR(clEnqueueAcquireEGLObjectsKHR) ERR(clEnqueueAcquireGLObjects) ERR(clEnqueueBarrier)
ERR(clEnqueueBarrierWithWaitList) ERR(clEnqueueCopyBuffer) ERR(clEnqueueCopyBufferRect) ERR(clEnqueueFillBuffer)
ERR(clEnqueueMarker) ERR(clEnqueueMarkerWithWaitList) ERR(clEnqueueMigrateMemObjects) ERR(clEnqueueNativeKernel)
ERR(clEnqueueReleaseEGLObjectsKHR) ERR(clEnqueueReleaseGLObjects) ERR(clEnqueueSVMFree) ERR(clEnqueueSVMFreeARM)
ERR(clEnqueueSVMMapARM) ERR(clEnqueueSVMMemcpy) ERR(clEnqueueSVMMemcpyARM) ERR(clEnqueueSVMMemFill)
ERR(clEnqueueSVMMemFillARM) ERR(clEnqueueSVMMigrateMem) ERR(clEnqueueSVMUnmapARM) ERR(clEnqueueTask)
ERR(clEnqueueWaitForEvents) ERR(clEnqueueWriteBufferRect) ERR(clGetDeviceAndHostTimer)
ERR(clGetDeviceImageInfoQCOM) ERR(clGetGLContextInfoKHR) ERR(clGetGLObjectInfo) ERR(clGetGLTextureInfo)
ERR(clGetHostTimer) ERR(clGetKernelArgInfo) ERR(clGetKernelInfo) ERR(clGetKernelSubGroupInfo)
ERR(clGetKernelSubGroupInfoKHR) ERR(clGetMemObjectInfo) ERR(clGetPipeInfo) ERR(clGetSamplerInfo)
ERR(clGetSupportedImageFormats) ERR(clLinkProgram) ERR(clReleaseDeviceEXT)
ERR(clReleaseSampler) ERR(clRetainDeviceEXT) ERR(clRetainSampler) ERR(clSetContextDestructorCallback)
ERR(clSetDefaultDeviceCommandQueue) ERR(clSetEventCallback) ERR(clSetKernelArgSVMPointerARM)
ERR(clSetKernelExecInfo) ERR(clSetKernelExecInfoARM) ERR(clSetMemObjectDestructorCallback)
ERR(clSetProgramReleaseCallback) ERR(clSetProgramSpecializationConstant) ERR(clSetUserEventStatus)
ERR(clSVMFreeARM) ERR(clTerminateContextKHR) ERR(clUnloadCompiler) ERR(clUnloadPlatformCompiler)
API int clIcdGetPlatformIDsKHR(unsigned num_entries, void **platforms, unsigned *num_platforms)
{
    return clGetPlatformIDs(num_entries, platforms, num_platforms);
}
