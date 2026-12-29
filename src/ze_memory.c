/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Intel GPU (Level Zero) memory backend: device memory exported as dma-buf.
 * Host<->device copies run on a synchronous immediate command list that uses
 * a copy engine (BCS) when the device has one, so no compute kernel is used.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <level_zero/ze_api.h>
#include "ze_memory.h"
#include "perftest_parameters.h"

#define ZE_CHECK(call)								\
	do {									\
		ze_result_t _r = (call);					\
		if (_r != ZE_RESULT_SUCCESS) {					\
			printf("%s failed: ze_result_t=0x%x\n", #call, (unsigned)_r);	\
			return FAILURE;						\
		}								\
	} while (0)

#define ACCEL_PAGE_SIZE (64 * 1024)

struct ze_memory_ctx {
	struct memory_ctx base;
	int device_id;
	ze_driver_handle_t driver;
	ze_device_handle_t device;
	ze_context_handle_t context;
	ze_command_list_handle_t copy_list;
};

/* The copy callbacks carry no context argument, so keep the active one here. */
static struct ze_memory_ctx *g_ze_ctx;

static int ze_copy(void *dest, const void *src, size_t size)
{
	if (!g_ze_ctx || !g_ze_ctx->copy_list) {
		fprintf(stderr, "Level Zero copy requested before the copy command list was created\n");
		return FAILURE;
	}
	if (zeCommandListAppendMemoryCopy(g_ze_ctx->copy_list, dest, src, size, NULL, 0, NULL) !=
	    ZE_RESULT_SUCCESS) {
		printf("zeCommandListAppendMemoryCopy failed\n");
		return FAILURE;
	}
	return SUCCESS;
}

static void *ze_copy_cb(void *dest, const void *src, size_t size)
{
	if (ze_copy(dest, src, size) != SUCCESS)
		exit(1);
	return dest;
}

static int pick_copy_ordinal(ze_device_handle_t device, uint32_t *ordinal, int *copy_only)
{
	uint32_t groups = 0, i;
	ze_command_queue_group_properties_t *props;
	int pick = -1, any = -1;

	if (zeDeviceGetCommandQueueGroupProperties(device, &groups, NULL) != ZE_RESULT_SUCCESS || !groups)
		return FAILURE;
	props = calloc(groups, sizeof(*props));
	if (!props)
		return FAILURE;
	for (i = 0; i < groups; i++)
		props[i].stype = ZE_STRUCTURE_TYPE_COMMAND_QUEUE_GROUP_PROPERTIES;
	if (zeDeviceGetCommandQueueGroupProperties(device, &groups, props) != ZE_RESULT_SUCCESS) {
		free(props);
		return FAILURE;
	}
	for (i = 0; i < groups; i++) {
		if (!(props[i].flags & ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COPY))
			continue;
		if (any < 0)
			any = i;
		if (!(props[i].flags & ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COMPUTE)) {
			pick = i;
			break;
		}
	}
	free(props);
	*copy_only = pick >= 0;
	if (pick < 0)
		pick = any;
	if (pick < 0)
		return FAILURE;
	*ordinal = pick;
	return SUCCESS;
}

static int ze_memory_init(struct memory_ctx *ctx)
{
	struct ze_memory_ctx *z = container_of(ctx, struct ze_memory_ctx, base);
	uint32_t ndrv = 0, ndev = 0, ordinal = 0, i;
	int copy_only = 0;
	ze_driver_handle_t *drvs;
	ze_device_handle_t *devs;
	ze_device_properties_t dp = { .stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES };
	ze_context_desc_t cd = { .stype = ZE_STRUCTURE_TYPE_CONTEXT_DESC };
	ze_command_queue_desc_t qd = { .stype = ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC,
				       .mode = ZE_COMMAND_QUEUE_MODE_SYNCHRONOUS,
				       .priority = ZE_COMMAND_QUEUE_PRIORITY_NORMAL };

	/* Restrict enumeration to GPU drivers so NPU/CPU Level Zero drivers are skipped. */
	ZE_CHECK(zeInit(ZE_INIT_FLAG_GPU_ONLY));
	ZE_CHECK(zeDriverGet(&ndrv, NULL));
	if (ndrv == 0) {
		printf("No Level Zero GPU driver found\n");
		return FAILURE;
	}
	drvs = calloc(ndrv, sizeof(*drvs));
	if (!drvs)
		return FAILURE;
	if (zeDriverGet(&ndrv, drvs) != ZE_RESULT_SUCCESS) {
		free(drvs);
		return FAILURE;
	}
	for (i = 0; i < ndrv; i++) {
		ndev = 0;
		if (zeDeviceGet(drvs[i], &ndev, NULL) == ZE_RESULT_SUCCESS && ndev > 0) {
			z->driver = drvs[i];
			break;
		}
	}
	free(drvs);
	if (!z->driver) {
		printf("No Level Zero GPU device found\n");
		return FAILURE;
	}
	if (z->device_id < 0 || (uint32_t)z->device_id >= ndev) {
		printf("Requested Level Zero device %d but found only %u device(s)\n", z->device_id, ndev);
		return FAILURE;
	}
	devs = calloc(ndev, sizeof(*devs));
	if (!devs)
		return FAILURE;
	if (zeDeviceGet(z->driver, &ndev, devs) != ZE_RESULT_SUCCESS) {
		free(devs);
		return FAILURE;
	}
	z->device = devs[z->device_id];
	free(devs);

	ZE_CHECK(zeDeviceGetProperties(z->device, &dp));
	if (dp.type != ZE_DEVICE_TYPE_GPU) {
		printf("Level Zero device %d is not a GPU\n", z->device_id);
		return FAILURE;
	}
	ZE_CHECK(zeContextCreate(z->driver, &cd, &z->context));

	if (pick_copy_ordinal(z->device, &ordinal, &copy_only) != SUCCESS) {
		printf("Level Zero device %d has no copy-capable queue group\n", z->device_id);
		return FAILURE;
	}
	qd.ordinal = ordinal;
	ZE_CHECK(zeCommandListCreateImmediate(z->context, z->device, &qd, &z->copy_list));

	printf("Using Level Zero Device with ID: %d, Name: %s, PCI device id: 0x%x, copy queue group: %u (%s)\n",
	       z->device_id, dp.name, dp.deviceId, ordinal, copy_only ? "copy-only engine" : "shared with compute");
	g_ze_ctx = z;
	return SUCCESS;
}

static int ze_memory_destroy(struct memory_ctx *ctx)
{
	struct ze_memory_ctx *z = container_of(ctx, struct ze_memory_ctx, base);

	if (g_ze_ctx == z)
		g_ze_ctx = NULL;
	if (z->copy_list)
		zeCommandListDestroy(z->copy_list);
	if (z->context)
		zeContextDestroy(z->context);
	free(z);
	return SUCCESS;
}

static int ze_memory_allocate_buffer(struct memory_ctx *ctx, int alignment, uint64_t size, int *dmabuf_fd,
				     uint64_t *dmabuf_offset, void **addr, bool *can_init)
{
	struct ze_memory_ctx *z = container_of(ctx, struct ze_memory_ctx, base);
	size_t buf_size = (size + ACCEL_PAGE_SIZE - 1) & ~((size_t)ACCEL_PAGE_SIZE - 1);
	ze_external_memory_export_desc_t ex = {
		.stype = ZE_STRUCTURE_TYPE_EXTERNAL_MEMORY_EXPORT_DESC,
		.flags = ZE_EXTERNAL_MEMORY_TYPE_FLAG_DMA_BUF,
	};
	ze_device_mem_alloc_desc_t ad = { .stype = ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC, .pNext = &ex };
	ze_external_memory_export_fd_t efd = {
		.stype = ZE_STRUCTURE_TYPE_EXTERNAL_MEMORY_EXPORT_FD,
		.flags = ZE_EXTERNAL_MEMORY_TYPE_FLAG_DMA_BUF,
		.fd = -1,
	};
	ze_memory_allocation_properties_t mp = { .stype = ZE_STRUCTURE_TYPE_MEMORY_ALLOCATION_PROPERTIES,
						 .pNext = &efd };
	ze_device_handle_t owner = NULL;
	void *base = NULL, *p = NULL;
	size_t range = 0;
	size_t align = alignment > ACCEL_PAGE_SIZE ? (size_t)alignment : ACCEL_PAGE_SIZE;

	if (zeMemAllocDevice(z->context, &ad, buf_size, align, z->device, &p) != ZE_RESULT_SUCCESS) {
		printf("zeMemAllocDevice(%zu bytes) failed\n", buf_size);
		return FAILURE;
	}
	if (zeMemGetAddressRange(z->context, p, &base, &range) != ZE_RESULT_SUCCESS ||
	    zeMemGetAllocProperties(z->context, p, &mp, &owner) != ZE_RESULT_SUCCESS || efd.fd < 0) {
		printf("failed to export dma-buf for GPU buffer %p\n", p);
		zeMemFree(z->context, p);
		return FAILURE;
	}

	*dmabuf_fd = efd.fd;
	*dmabuf_offset = (uint64_t)((char *)p - (char *)base);
	printf("allocated %lu bytes of GPU buffer at %p, dma-buf fd %d offset %lu\n",
	       (unsigned long)buf_size, p, efd.fd, (unsigned long)*dmabuf_offset);
	*addr = p;
	*can_init = false;
	return SUCCESS;
}

static int ze_memory_free_buffer(struct memory_ctx *ctx, int dmabuf_fd, void *addr, uint64_t size)
{
	struct ze_memory_ctx *z = container_of(ctx, struct ze_memory_ctx, base);

	printf("deallocating GPU buffer %p\n", addr);
	zeMemFree(z->context, addr);
	return SUCCESS;
}

bool ze_memory_supported()
{
	return true;
}

struct memory_ctx *ze_memory_create(struct perftest_parameters *params)
{
	struct ze_memory_ctx *ctx;

	ALLOCATE(ctx, struct ze_memory_ctx, 1);
	memset(ctx, 0, sizeof(*ctx));
	ctx->base.init = ze_memory_init;
	ctx->base.destroy = ze_memory_destroy;
	ctx->base.allocate_buffer = ze_memory_allocate_buffer;
	ctx->base.free_buffer = ze_memory_free_buffer;
	ctx->base.copy_host_to_buffer = ze_copy_cb;
	ctx->base.copy_buffer_to_host = ze_copy_cb;
	ctx->base.copy_buffer_to_buffer = ze_copy_cb;
	ctx->device_id = params->ze_device_id;

	return &ctx->base;
}
