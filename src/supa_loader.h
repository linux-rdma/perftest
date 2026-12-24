/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright (c) 2026 Shanghai Biren Technology Co., Ltd. All rights reserved.
 */

#ifndef SUPA_LOADER_H
#define SUPA_LOADER_H

#include <stddef.h>
#include "config.h"
#include SUPA_PATH

#ifdef __cplusplus
extern "C" {
#endif

/* SUPA driver API function pointers (loaded at runtime from libsupa.so) */
extern SUresult (*p_suInit)(unsigned int flags);
/* Resolved against suCtxCreate_v2, falling back to suCtxCreate for older SDKs. */
extern SUresult (*p_suCtxCreate)(SUcontext *pctx, unsigned int flags, SUdevice device);
extern SUresult (*p_suCtxSetCurrent)(SUcontext ctx);
extern SUresult (*p_suCtxDestroy)(SUcontext ctx);
extern SUresult (*p_suDeviceGetCount)(int *count);
extern SUresult (*p_suDeviceGet)(SUdevice *device, int ordinal);
extern SUresult (*p_suDeviceGetAttribute)(int *value, SUdevice_attribute attr, SUdevice device);
extern SUresult (*p_suDeviceGetName)(char *deviceName, int maxLen, SUdevice device);
extern SUresult (*p_suDeviceGetByPCIBusId)(SUdevice *device, const char *pciBusId);
extern SUresult (*p_suMemAllocHost)(void **ptr, size_t size);
extern SUresult (*p_suMemAlloc)(SUdeviceptr *devPtr, size_t size);
extern SUresult (*p_suMemFreeHost)(void *ptr);
extern SUresult (*p_suMemFree)(SUdeviceptr ptr);
extern SUresult (*p_suMemcpy)(SUdeviceptr dst, SUdeviceptr src, size_t size);
extern SUresult (*p_suMemcpyDtoD)(SUdeviceptr dstDevice, SUdeviceptr srcDevice, size_t size);
#ifdef HAVE_SUPA_DMABUF
extern SUresult (*p_suMemGetHandleForAddressRange)(void *handle, SUdeviceptr dptr, size_t size,
		SUmemRangeHandleType handleType, unsigned long long flags);
#endif

/* Loader functions for the SUPA driver library */
int load_supa_library(void);
void unload_supa_library(void);

#ifdef __cplusplus
}
#endif

#endif /* SUPA_LOADER_H */
