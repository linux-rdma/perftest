/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * Data validation for ROCm device memory.
 *
 * This backend mirrors the CUDA one.  src/rocm_kernels.hip is a port of
 * cuda_kernels.cu: a persistent kernel runs for the duration of the transfer,
 * a monitor block scanning tail markers and validator blocks draining a
 * lock-free queue, so each pass over a chunk is checked as it lands against
 * the source window its marker names.  That is the default and reports the
 * same counters the CUDA backend reports.
 *
 * Where it cannot run -- a build without hipcc, a device the kernel will not
 * launch on, or PERFTEST_ROCM_VALIDATION=staged -- the fallback is a host
 * compare: the whole buffer is copied device->host once, after the run, and
 * every chunk's final contents are checked with the same triage and verdict
 * logic (validation_common.h) the kernel uses.
 *
 * The fallback is a strictly weaker check.  It validates the final state of
 * each chunk rather than every pass, so bytes_validated is much lower than
 * the live path reports for the same run, and transient corruption that a
 * later pass overwrites is not detected.  Both paths catch what matters most
 * here -- address-translation and offset faults, where a transfer landing in
 * the wrong place holds another window's words and a bandwidth test cannot
 * see it.
 *
 * Which path ran is printed at stop.  Do not compare bytes_validated across
 * them.
 */

#ifndef ROCM_VALIDATION_H
#define ROCM_VALIDATION_H

#include "memory.h"
#include "validation_common.h"

#ifdef __cplusplus
extern "C" {
#endif

int rocm_validation_init(struct memory_ctx *ctx,
			 const struct validation_config *cfg);
int rocm_validation_start(struct memory_ctx *ctx);
int rocm_validation_stop(struct memory_ctx *ctx,
			 struct data_validation_result *result);
void rocm_validation_destroy(struct memory_ctx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* ROCM_VALIDATION_H */
