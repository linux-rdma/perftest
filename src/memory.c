/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright 2026 Amazon.com, Inc. or its affiliates. All rights reserved.
 */

#include "memory.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

int compare_host_and_buffer_direct_access(struct memory_ctx *ctx, const void *host_addr, const void *addr, size_t size) {
	return memcmp(host_addr, addr, size);
}

int compare_host_and_buffer_non_direct_access(struct memory_ctx *ctx, const void *host_addr, const void *addr, size_t size) {
	int res;

	void* staging_buf = malloc(size);
	if (!staging_buf) {
		fprintf(stderr, "Failed to allocate staging buffer\n");
		exit(1);
	}

	staging_buf = ctx->copy_buffer_to_host(staging_buf, addr, size);
	res = memcmp(host_addr, staging_buf, size);
	free(staging_buf);
	return res;
}
