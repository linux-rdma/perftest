/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright (c) 2026 Shanghai Biren Technology Co., Ltd. All rights reserved.
 */

#include "supa_loader.h"
#include <dlfcn.h>
#include <stdio.h>

static void *supa_library_handle = NULL;

/* SUPA driver API function pointers */
SUresult (*p_suInit)(unsigned int flags) = NULL;
SUresult (*p_suCtxCreate)(SUcontext *pctx, unsigned int flags, SUdevice device) = NULL;
SUresult (*p_suCtxSetCurrent)(SUcontext ctx) = NULL;
SUresult (*p_suCtxDestroy)(SUcontext ctx) = NULL;
SUresult (*p_suDeviceGetCount)(int *count) = NULL;
SUresult (*p_suDeviceGet)(SUdevice *device, int ordinal) = NULL;
SUresult (*p_suDeviceGetAttribute)(int *value, SUdevice_attribute attr, SUdevice device) = NULL;
SUresult (*p_suDeviceGetName)(char *deviceName, int maxLen, SUdevice device) = NULL;
SUresult (*p_suDeviceGetByPCIBusId)(SUdevice *device, const char *pciBusId) = NULL;
SUresult (*p_suMemAllocHost)(void **ptr, size_t size) = NULL;
SUresult (*p_suMemAlloc)(SUdeviceptr *devPtr, size_t size) = NULL;
SUresult (*p_suMemFreeHost)(void *ptr) = NULL;
SUresult (*p_suMemFree)(SUdeviceptr ptr) = NULL;
SUresult (*p_suMemcpy)(SUdeviceptr dst, SUdeviceptr src, size_t size) = NULL;
SUresult (*p_suMemcpyDtoD)(SUdeviceptr dstDevice, SUdeviceptr srcDevice, size_t size) = NULL;
#ifdef HAVE_SUPA_DMABUF
SUresult (*p_suMemGetHandleForAddressRange)(void *handle, SUdeviceptr dptr, size_t size,
		SUmemRangeHandleType handleType, unsigned long long flags) = NULL;
#endif

static void reset_supa_symbols(void)
{
	p_suInit = NULL;
	p_suCtxCreate = NULL;
	p_suCtxSetCurrent = NULL;
	p_suCtxDestroy = NULL;
	p_suDeviceGetCount = NULL;
	p_suDeviceGet = NULL;
	p_suDeviceGetAttribute = NULL;
	p_suDeviceGetName = NULL;
	p_suDeviceGetByPCIBusId = NULL;
	p_suMemAllocHost = NULL;
	p_suMemAlloc = NULL;
	p_suMemFreeHost = NULL;
	p_suMemFree = NULL;
	p_suMemcpy = NULL;
	p_suMemcpyDtoD = NULL;
#ifdef HAVE_SUPA_DMABUF
	p_suMemGetHandleForAddressRange = NULL;
#endif
}

static void clear_dlerror(void)
{
	(void)dlerror();
}

static int supa_resolve_failed(const char *name)
{
	const char *err = dlerror();

	fprintf(stderr, "Failed to resolve SUPA driver symbol '%s': %s\n",
		name, err ? err : "unknown error");
	dlclose(supa_library_handle);
	supa_library_handle = NULL;
	reset_supa_symbols();
	return -1;
}

int load_supa_library(void)
{
	const char *paths[] = {
		"libsupa.so.2",
		"libsupa.so",
		NULL
	};
	int i;

	if (supa_library_handle)
		return 0;

	for (i = 0; paths[i] != NULL; i++) {
		supa_library_handle = dlopen(paths[i], RTLD_LAZY);
		if (supa_library_handle)
			break;
	}

	if (!supa_library_handle) {
		fprintf(stderr, "Failed to load SUPA library dynamically: %s\n", dlerror());
		return -1;
	}

#define LOAD_SUPA_SYMBOL(ptr, name) \
	do { \
		clear_dlerror(); \
		(ptr) = dlsym(supa_library_handle, name); \
		if (!(ptr)) \
			return supa_resolve_failed(name); \
	} while (0)

	LOAD_SUPA_SYMBOL(p_suInit, "suInit");
	clear_dlerror();
	p_suCtxCreate = dlsym(supa_library_handle, "suCtxCreate_v2");
	if (!p_suCtxCreate) {
		clear_dlerror();
		p_suCtxCreate = dlsym(supa_library_handle, "suCtxCreate");
	}
	if (!p_suCtxCreate)
		return supa_resolve_failed("suCtxCreate_v2/suCtxCreate");
	LOAD_SUPA_SYMBOL(p_suCtxSetCurrent, "suCtxSetCurrent");
	LOAD_SUPA_SYMBOL(p_suCtxDestroy, "suCtxDestroy");
	LOAD_SUPA_SYMBOL(p_suDeviceGetCount, "suDeviceGetCount");
	LOAD_SUPA_SYMBOL(p_suDeviceGet, "suDeviceGet");
	LOAD_SUPA_SYMBOL(p_suDeviceGetAttribute, "suDeviceGetAttribute");
	LOAD_SUPA_SYMBOL(p_suDeviceGetName, "suDeviceGetName");
	LOAD_SUPA_SYMBOL(p_suDeviceGetByPCIBusId, "suDeviceGetByPCIBusId");
	LOAD_SUPA_SYMBOL(p_suMemAllocHost, "suMemAllocHost");
	LOAD_SUPA_SYMBOL(p_suMemAlloc, "suMemAlloc");
	LOAD_SUPA_SYMBOL(p_suMemFreeHost, "suMemFreeHost");
	LOAD_SUPA_SYMBOL(p_suMemFree, "suMemFree");
	LOAD_SUPA_SYMBOL(p_suMemcpy, "suMemcpy");
	LOAD_SUPA_SYMBOL(p_suMemcpyDtoD, "suMemcpyDtoD");
#ifdef HAVE_SUPA_DMABUF
	LOAD_SUPA_SYMBOL(p_suMemGetHandleForAddressRange, "suMemGetHandleForAddressRange");
#endif
#undef LOAD_SUPA_SYMBOL

	return 0;
}

void unload_supa_library(void)
{
	if (supa_library_handle) {
		dlclose(supa_library_handle);
		supa_library_handle = NULL;
		reset_supa_symbols();
	}
}
