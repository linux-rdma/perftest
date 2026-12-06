/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Intel GPU (Level Zero) device memory for GPUDirect RDMA testing.
 * Device buffers are exported as dma-buf and registered with ibv_reg_dmabuf_mr.
 */

#ifndef ZE_MEMORY_H
#define ZE_MEMORY_H

#include <stddef.h>
#include <stdint.h>
#include "memory.h"
#include "config.h"

struct perftest_parameters;

bool ze_memory_supported();

struct memory_ctx *ze_memory_create(struct perftest_parameters *params);

#ifndef HAVE_ZE

inline bool ze_memory_supported() {
	return false;
}

inline struct memory_ctx *ze_memory_create(struct perftest_parameters *params) {
	return NULL;
}

#endif

#endif /* ZE_MEMORY_H */
