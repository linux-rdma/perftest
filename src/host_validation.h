/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Host-memory data validation.
 *
 * Sharded inline validation: no monitor thread and no inter-thread queues.
 * Each validator thread owns a slice of the markers taken from across all
 * QPs, polls them itself, and checks the chunk a marker announces straight
 * away.  Placement and idle policy are automatic; see host_validation.c.
 *
 * The context is owned by the host memory context, so init/destroy can be
 * repeated and two contexts could coexist.  Nothing about its contents is
 * public.
 */

#ifndef HOST_VALIDATION_H
#define HOST_VALIDATION_H

#include <stdint.h>

#include "memory.h"
#include "validation_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Host validation backend, plugged into the memory_ctx interface.
 */
int host_validation_init(struct memory_ctx *ctx,
			 const struct validation_config *cfg);
int host_validation_start(struct memory_ctx *ctx);
int host_validation_stop(struct memory_ctx *ctx,
			 struct data_validation_result *result);
void host_validation_destroy(struct memory_ctx *ctx);

/* Which scan implementation this host selected, for diagnostics. */
const char *host_validation_simd_name(void);

#ifdef __cplusplus
}
#endif

#endif /* HOST_VALIDATION_H */
