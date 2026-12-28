#ifndef CUDA_LOADER_H
#define CUDA_LOADER_H

#include "config.h"
#include CUDA_PATH

#include "cuda_validation.h"

#ifdef __cplusplus
extern "C" {
#endif


#define CUDA_VER_2_0   2000 /* CUDA 2.0  */
#define CUDA_VER_2_2   2020 /* CUDA 2.2  */
#define CUDA_VER_3_2   3020 /* CUDA 3.2  */
#define CUDA_VER_4_0   4000 /* CUDA 4.0  */
#define CUDA_VER_7_0   7000 /* CUDA 7.0  */
#define CUDA_VER_11_0  11000 /* CUDA 11.0 */
#define CUDA_VER_11_3  11030 /* CUDA 11.3 */
#define CUDA_VER_11_7  11070 /* CUDA 11.7 */


typedef struct {
    void **func_ptr;
    const char *name;
    int  min_version;
} CudaSymbol;

/* Function pointers for CUDA Driver API */
extern CUresult (*p_cuInit)(unsigned int);
extern CUresult (*p_cuDeviceGetCount)(int *);
extern CUresult (*p_cuDeviceGet)(CUdevice *, int);
extern CUresult (*p_cuDeviceGetAttribute)(int *, CUdevice_attribute, CUdevice);
extern CUresult (*p_cuDeviceGetName)(char *, int, CUdevice);
extern CUresult (*p_cuCtxCreate_v2)(CUcontext *, unsigned int, CUdevice);
extern CUresult (*p_cuDevicePrimaryCtxRetain)(CUcontext *, CUdevice);
extern CUresult (*p_cuCtxSetCurrent)(CUcontext);
extern CUresult (*p_cuCtxDestroy)(CUcontext);
extern CUresult (*p_cuDeviceGetByPCIBusId)(int *, const char *);
extern CUresult (*p_cuMemAllocHost)(void **, size_t);
extern CUresult (*p_cuMemAlloc)(CUdeviceptr *, size_t);
extern CUresult (*p_cuMemFreeHost)(void *);
extern CUresult (*p_cuMemFree)(CUdeviceptr);
extern CUresult (*p_cuMemcpy)(CUdeviceptr, CUdeviceptr, size_t);
extern CUresult (*p_cuMemcpyDtoD)(CUdeviceptr, CUdeviceptr, size_t);
#ifdef HAVE_CUDA_DMABUF
extern CUresult (*p_cuMemGetHandleForAddressRange)(void *, void *, size_t, CUmemRangeHandleType, unsigned int);
#endif
extern CUresult (*p_cuDriverGetVersion)(int* driverVersion);
extern CUresult (*p_cuCtxSynchronize) (void);
extern CUresult (*p_cuMemAllocManaged)(CUdeviceptr* dptr, size_t bytesize, unsigned int  flags);
/* CUDA VMM (Virtual Memory Management) driver API */
#if CUDA_VERSION >= 11000
extern CUresult (*p_cuMemGetAllocationGranularity)(size_t *granularity, const CUmemAllocationProp *prop, CUmemAllocationGranularity_flags option);
extern CUresult (*p_cuMemCreate)(CUmemGenericAllocationHandle *handle, size_t size, const CUmemAllocationProp *prop, unsigned long long flags);
extern CUresult (*p_cuMemAddressReserve)(CUdeviceptr *ptr, size_t size, size_t alignment, CUdeviceptr addr, unsigned long long flags);
extern CUresult (*p_cuMemMap)(CUdeviceptr ptr, size_t size, size_t offset, CUmemGenericAllocationHandle handle, unsigned long long flags);
extern CUresult (*p_cuMemSetAccess)(CUdeviceptr ptr, size_t size, const CUmemAccessDesc *desc, size_t count);
extern CUresult (*p_cuMemUnmap)(CUdeviceptr ptr, size_t size);
extern CUresult (*p_cuMemRelease)(CUmemGenericAllocationHandle handle);
extern CUresult (*p_cuMemAddressFree)(CUdeviceptr ptr, size_t size);
#endif

#if CUDA_VERSION >= 12000
extern CUresult (*p_cuGetProcAddress)(const char* symbol, void** pfn, int  cudaVersion, uint64_t flags, CUdriverProcAddressQueryResult* symbolStatus);
#else
extern CUresult (*p_cuGetProcAddress)(const char* symbol, void** pfn, int  cudaVersion, uint64_t flags);
#endif

/* Loader functions for Driver API */
int load_cuda_library(void);
void unload_cuda_library(void);

/* CUDA Runtime API function pointers (loaded from libcudart.so) */
typedef int cudaError_t_dyn;
typedef int cudaMemcpyKind_dyn;

extern cudaError_t_dyn (*p_cudaSetDevice)(int);
extern cudaError_t_dyn (*p_cudaMalloc)(void**, size_t);
extern cudaError_t_dyn (*p_cudaMallocManaged)(void**, size_t, unsigned int);
extern cudaError_t_dyn (*p_cudaFree)(void*);
extern cudaError_t_dyn (*p_cudaMemset)(void*, int, size_t);
extern cudaError_t_dyn (*p_cudaMemcpy)(void*, const void*, size_t, int);
extern cudaError_t_dyn (*p_cudaDeviceSynchronize)(void);
extern cudaError_t_dyn (*p_cudaGetLastError)(void);
extern const char* (*p_cudaGetErrorString)(int);

/* Loader functions for Runtime API */
int load_cudart_library(void);
void unload_cudart_library(void);

/* Kernel Plugin function pointers (loaded from libperftest_kernels.so).
 *
 * Every one of these takes the instance it operates on, and the structures
 * they pass are fixed width, so the only thing the loader has to agree with
 * the plugin about is the ABI record below. */
typedef const struct perftest_kernel_abi *(*perftest_kernel_abi_fn)(void);

typedef struct validation_instance *(*validation_create_fn)(
    const struct validation_config *cfg,
    int cuda_device_id
);

typedef int (*validation_start_fn)(struct validation_instance *instance);
typedef int (*validation_stop_fn)(struct validation_instance *instance);
typedef void (*validation_destroy_fn)(struct validation_instance *instance);

typedef int (*validation_get_stats_fn)(struct validation_instance *instance,
                                       struct ValidationStats *out);
typedef int (*validation_get_error_fn)(struct validation_instance *instance,
                                       struct validation_error_info *out);

typedef int (*validation_is_running_fn)(struct validation_instance *instance);

/* GPU touch function pointer types */
typedef int (*touch_gpu_pages_fn)(
    uint8_t *addr,
    int buf_size,
    int is_infinite,
    volatile int **stop_flag
);

typedef int (*init_gpu_stop_flag_fn)(
    volatile int **stop_flag
);

/* Kernel plugin function pointers */
extern perftest_kernel_abi_fn p_kernel_abi;
extern validation_create_fn p_validation_create;
extern validation_start_fn p_validation_start;
extern validation_stop_fn p_validation_stop;
extern validation_destroy_fn p_validation_destroy;
extern validation_get_stats_fn p_validation_get_stats;
extern validation_get_error_fn p_validation_get_error;

/* GPU touch function pointers */
extern touch_gpu_pages_fn p_touch_gpu_pages;
extern init_gpu_stop_flag_fn p_init_gpu_stop_flag;

/* Additional plugin functions */
extern validation_is_running_fn p_validation_is_running;

/* Loader functions for kernel plugin */
int load_kernel_plugin(void);
void unload_kernel_plugin(void);

#ifdef __cplusplus
}
#endif

#endif /* CUDA_LOADER_H */
