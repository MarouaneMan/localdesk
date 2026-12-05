// libcuda.so.1 loaded at runtime, so the binary starts on PCs without the NVIDIA driver.
//
// gpu.c and enc.c call the CUDA driver API as usual; the functions they use are defined here
// as forwarders to pointers looked up with dlsym. cuda.h maps some names to versioned symbols
// (cuCtxPushCurrent -> cuCtxPushCurrent_v2), so each symbol is looked up under the name the
// macro expands to, which is the one the headers' ABI expects.
#define _POSIX_C_SOURCE 200809L
#include <cuda.h>
#include <cudaGL.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>

#include "cuda_dl.h"

#define STR_(x) #x
#define STR(x) STR_(x)

// One pointer per function, typed from its declaration in cuda.h.
#define FUNCS(X)                                \
    X(cuInit)                                   \
    X(cuDeviceGet)                              \
    X(cuDeviceGetCount)                         \
    X(cuDeviceGetName)                          \
    X(cuDevicePrimaryCtxRetain)                 \
    X(cuDevicePrimaryCtxRelease)                \
    X(cuCtxSetCurrent)                          \
    X(cuCtxPushCurrent)                         \
    X(cuCtxPopCurrent)                          \
    X(cuGetErrorName)                           \
    X(cuGraphicsGLRegisterImage)                \
    X(cuGraphicsMapResources)                   \
    X(cuGraphicsUnmapResources)                 \
    X(cuGraphicsUnregisterResource)             \
    X(cuGraphicsSubResourceGetMappedArray)      \
    X(cuArrayGetDescriptor)                     \
    X(cuMemcpy2D)

#define DECLARE(fn) static __typeof__(&fn) p_##fn;
FUNCS(DECLARE)

static pthread_once_t once = PTHREAD_ONCE_INIT;
static char load_err[256] = "not loaded";

static void load(void) {
    void *lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        snprintf(load_err, sizeof load_err, "%s", dlerror());
        return;
    }
#define LOAD(fn)                                                                    \
    p_##fn = (__typeof__(p_##fn))dlsym(lib, STR(fn));                               \
    if (!p_##fn) {                                                                  \
        snprintf(load_err, sizeof load_err, "%s missing in libcuda.so.1", STR(fn)); \
        dlclose(lib);                                                               \
        return;                                                                     \
    }
    FUNCS(LOAD)
    load_err[0] = 0;
}

int ld_cuda_load(char *err, size_t errlen) {
    pthread_once(&once, load);
    if (load_err[0]) {
        if (err && errlen) snprintf(err, errlen, "%s", load_err);
        return -1;
    }
    return 0;
}

// The forwarders. Only reached after ld_cuda_load succeeded (gpu_open calls it first).
CUresult CUDAAPI cuInit(unsigned int flags) { return p_cuInit(flags); }
CUresult CUDAAPI cuDeviceGet(CUdevice *d, int ordinal) { return p_cuDeviceGet(d, ordinal); }
CUresult CUDAAPI cuDeviceGetCount(int *count) { return p_cuDeviceGetCount(count); }
CUresult CUDAAPI cuDeviceGetName(char *name, int len, CUdevice d) { return p_cuDeviceGetName(name, len, d); }
CUresult CUDAAPI cuDevicePrimaryCtxRetain(CUcontext *c, CUdevice d) { return p_cuDevicePrimaryCtxRetain(c, d); }
CUresult CUDAAPI cuDevicePrimaryCtxRelease(CUdevice d) { return p_cuDevicePrimaryCtxRelease(d); }
CUresult CUDAAPI cuCtxSetCurrent(CUcontext c) { return p_cuCtxSetCurrent(c); }
CUresult CUDAAPI cuCtxPushCurrent(CUcontext c) { return p_cuCtxPushCurrent(c); }
CUresult CUDAAPI cuCtxPopCurrent(CUcontext *c) { return p_cuCtxPopCurrent(c); }
CUresult CUDAAPI cuGetErrorName(CUresult r, const char **s) { return p_cuGetErrorName(r, s); }
CUresult CUDAAPI cuGraphicsGLRegisterImage(CUgraphicsResource *res, GLuint image, GLenum target, unsigned int flags) {
    return p_cuGraphicsGLRegisterImage(res, image, target, flags);
}
CUresult CUDAAPI cuGraphicsMapResources(unsigned int n, CUgraphicsResource *res, CUstream s) {
    return p_cuGraphicsMapResources(n, res, s);
}
CUresult CUDAAPI cuGraphicsUnmapResources(unsigned int n, CUgraphicsResource *res, CUstream s) {
    return p_cuGraphicsUnmapResources(n, res, s);
}
CUresult CUDAAPI cuGraphicsUnregisterResource(CUgraphicsResource res) { return p_cuGraphicsUnregisterResource(res); }
CUresult CUDAAPI cuGraphicsSubResourceGetMappedArray(CUarray *a, CUgraphicsResource res, unsigned int index,
                                                     unsigned int level) {
    return p_cuGraphicsSubResourceGetMappedArray(a, res, index, level);
}
CUresult CUDAAPI cuArrayGetDescriptor(CUDA_ARRAY_DESCRIPTOR *d, CUarray a) { return p_cuArrayGetDescriptor(d, a); }
CUresult CUDAAPI cuMemcpy2D(const CUDA_MEMCPY2D *m) { return p_cuMemcpy2D(m); }
