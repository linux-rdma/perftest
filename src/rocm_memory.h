/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright 2023 Amazon.com, Inc. or its affiliates. All rights reserved.
 */

#ifndef ROCM_MEMORY_H
#define ROCM_MEMORY_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "memory.h"
#include "config.h"


struct perftest_parameters;

bool rocm_memory_supported();

bool rocm_memory_dmabuf_supported();

struct memory_ctx *rocm_memory_create(struct perftest_parameters *params);

/* The HIP device --use_rocm selected for this context. */
int rocm_memory_device_id(struct memory_ctx *ctx);


/*
 * An opt-in environment switch. Set to anything but "0" or the empty string
 * turns it on, so NAME=0 means what it says.
 */
static inline bool rocm_env_enabled(const char *name)
{
	const char *v = getenv(name);

	return v && *v && strcmp(v, "0") != 0;
}

#ifndef HAVE_ROCM

inline bool rocm_memory_supported() {
	return false;
}

inline bool rocm_memory_dmabuf_supported() {
	return false;
}

inline struct memory_ctx *rocm_memory_create(struct perftest_parameters *params) {
	return NULL;
}

#endif

#endif /* ROCM_MEMORY_H */
