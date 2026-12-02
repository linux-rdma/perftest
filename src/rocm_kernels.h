/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * C interface to the HIP validation kernel in rocm_kernels.hip -- a port of
 * cuda_kernels.cu.
 *
 * The signatures mirror the CUDA plugin's exported entry points one for one;
 * the names carry a rocm_kernel_ prefix because these are linked into
 * libperftest.a rather than dlopen'd from libperftest_kernels.so, so they
 * share a namespace with everything else and must not collide with either
 * the CUDA plugin or the memory_ctx hooks in rocm_validation.c.
 */

#ifndef ROCM_KERNELS_H
#define ROCM_KERNELS_H

#include <stdint.h>
#include "validation_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Three-pattern legacy validation helpers owned by the ROCm backend so that
 * internal sliding-window (v3) and CUDA plugin ABI 2 remain untouched.
 */
#define ROCM_VALIDATION_PATTERNS_COUNT     3
#define ROCM_VALIDATION_PATTERN_0          0x01
#define ROCM_VALIDATION_PATTERN_1          0x02
#define ROCM_VALIDATION_PATTERN_2          0x03
#define ROCM_VALIDATION_MAX_CHUNKS_PER_QP  24

enum rocm_validation_mismatch_type {
	ROCM_VALIDATION_MISMATCH_NONE  = 0,
	ROCM_VALIDATION_MISMATCH_REAL  = 1,
	ROCM_VALIDATION_MISMATCH_RACE  = 2,
	ROCM_VALIDATION_MISMATCH_STALE = 3
};

VALIDATION_INLINE uint8_t rocm_validation_cycle_to_pattern(uint64_t cycle)
{
	return (uint8_t)(ROCM_VALIDATION_PATTERN_0 +
			 (cycle % ROCM_VALIDATION_PATTERNS_COUNT));
}

VALIDATION_INLINE int rocm_validation_is_pattern(uint8_t value)
{
	return value >= ROCM_VALIDATION_PATTERN_0 &&
	       value < ROCM_VALIDATION_PATTERN_0 + ROCM_VALIDATION_PATTERNS_COUNT;
}

VALIDATION_INLINE enum rocm_validation_mismatch_type
rocm_classify_validation_mismatch(uint64_t error_offset,
				  uint64_t chunk_size,
				  uint64_t payload_size,
				  uint8_t  expected,
				  uint8_t  actual,
				  int      retry_matched,
				  const uint8_t fwd[4],
				  int      fwd_valid)
{
	uint64_t tail_bytes = payload_size * 2;
	if (tail_bytes < 256)
		tail_bytes = 256;

	if (error_offset >= chunk_size - tail_bytes && retry_matched)
		return ROCM_VALIDATION_MISMATCH_STALE;

	if (fwd_valid &&
	    actual != expected &&
	    rocm_validation_is_pattern(actual) &&
	    actual == fwd[0] && actual == fwd[1] &&
	    actual == fwd[2] && actual == fwd[3])
		return ROCM_VALIDATION_MISMATCH_RACE;

	return ROCM_VALIDATION_MISMATCH_REAL;
}

/*
 * Everything below is owned by the ROCm kernel. It started as a copy of the
 * definitions in cuda_validation.h and is kept separate on purpose: the two
 * kernels are built and versioned independently, and neither should have to
 * move because the other one did.
 */

enum RocmValidationError {
	ROCM_VALIDATION_OK = 0,
	ROCM_VALIDATION_ERR_NULL_PARAM,
	ROCM_VALIDATION_ERR_DEVICE,
	ROCM_VALIDATION_ERR_ALLOC_QUEUE,
	ROCM_VALIDATION_ERR_ALLOC_QP_STATE,
	ROCM_VALIDATION_ERR_ALLOC_ERROR_INFO,
	ROCM_VALIDATION_ERR_ALLOC_STATS,
	ROCM_VALIDATION_ERR_ALLOC_FLAGS,
	ROCM_VALIDATION_ERR_MEMSET,
	ROCM_VALIDATION_ERR_ALREADY_RUNNING,
	ROCM_VALIDATION_ERR_INIT_FAILED,
	ROCM_VALIDATION_ERR_LAUNCH,
	ROCM_VALIDATION_ERR_SYNC,
	ROCM_VALIDATION_ERR_NOT_RUNNING,
	ROCM_VALIDATION_ERR_GEOMETRY
};

#define ROCM_VALIDATION_QUEUE_SIZE           1048576   /* must be a power of 2 */
#define ROCM_VALIDATION_THREADS_PER_BLOCK    1024
#define ROCM_VALIDATION_MAX_VALIDATOR_BLOCKS 128

/* Work item passed from the monitor block to the validator blocks. */
struct RocmValidationWorkItem {
	uint64_t marker_epoch;     /* diagnostic; expected_pattern is authoritative */
	uint32_t qp_id;
	uint16_t chunk_id;
	uint8_t  expected_pattern;
	uint8_t  valid;            /* 1 once the item is published */
};

/*
 * Lock-free ring: the monitor pushes, validators pop. head and tail sit on
 * separate 128-byte lines to avoid false sharing.
 */
struct RocmValidationWorkQueue {
	struct RocmValidationWorkItem items[ROCM_VALIDATION_QUEUE_SIZE];
	volatile uint32_t head;
	uint8_t  head_padding[124];
	volatile uint32_t tail;
	uint8_t  tail_padding[124];
};

/* Debug counter only; correctness derives patterns from marker epochs. */
struct RocmQpValidationState {
	uint32_t chunks_validated;
	uint32_t padding;
};

struct RocmValidationErrorInfo {
	uint32_t qp_id;
	uint32_t chunk_id;
	uint64_t byte_offset;      /* within the chunk */
	uint8_t  expected;
	uint8_t  actual;
	uint8_t  padding[6];
};

struct RocmValidationStats {
	uint64_t chunks_validated;
	uint64_t bytes_validated;
	uint64_t errors_found;
	uint64_t monitor_detections;
	uint64_t markers_scanned;
	uint64_t markers_hit;
	uint64_t skipped_steps;     /* marker jumps > 1 */
	uint64_t queue_full_drops;  /* push failures, retried later */
	uint64_t stale_work_skips;  /* queued epochs superseded before validation */
	uint64_t race_overwrites;   /* DMA overwrites caught by the epoch guard */
	uint64_t dma_stale_retries; /* tail mismatches resolved by a re-read */
};

struct RocmValidationParams {
	uint64_t tail_markers_addr;
	uint64_t recv_slots_addr;
	uint64_t patterns_addr;
	uint64_t payload_size;
	uint32_t tx_depth;
	uint32_t num_qps;
	uint32_t num_validator_blocks;
	uint32_t padding;
};

/* Host-side context; the d_ members are device pointers. */
struct RocmValidationContext {
	volatile uint64_t *d_tail_markers;      /* [num_qps * chunks_per_qp] */
	uint64_t *d_marker_last_seen;           /* [num_qps * chunks_per_qp] */
	struct RocmValidationWorkQueue *d_work_queue;
	struct RocmQpValidationState *d_qp_state; /* [num_qps] */
	struct RocmValidationErrorInfo *d_error_info;
	struct RocmValidationStats *d_stats;
	volatile uint32_t *d_validation_failed;
	volatile uint32_t *d_should_stop;

	struct RocmValidationErrorInfo h_error_info;
	struct RocmValidationStats h_stats;

	struct RocmValidationParams params;

	int kernel_running;
	int num_blocks;          /* 1 monitor + N validators */
	int device_id;
	int debug_enabled;
	uint32_t chunks_per_qp;
};

const char *rocm_kernel_validation_strerror(int err);

int rocm_kernel_validation_init(void *buffer_base,
				uint64_t markers_offset,
				uint64_t recv_slots_offset,
				uint64_t payload_size,
				uint32_t tx_depth,
				uint32_t num_qps,
				uint32_t chunks_per_qp,
				int validation_mode,
				int device_id,
				int debug_enabled);

int rocm_kernel_validation_start(void *params, int num_blocks,
				 int threads_per_block);
int rocm_kernel_validation_stop(void);
int rocm_kernel_validation_get_stats(uint64_t *chunks_validated,
				     uint64_t *bytes_validated,
				     uint64_t *errors_found,
				     uint64_t *markers_scanned,
				     uint64_t *markers_hit,
				     uint64_t *skipped_steps,
				     uint64_t *race_overwrites,
				     uint64_t *dma_stale_retries,
				     uint64_t *queue_full_drops,
				     uint64_t *stale_work_skips);
int rocm_kernel_validation_get_error(uint32_t *qp_id, uint32_t *chunk_id,
				     uint64_t *byte_offset, uint8_t *expected,
				     uint8_t *actual);
int rocm_kernel_validation_destroy(void);
int rocm_kernel_validation_is_running(void);
int rocm_kernel_validation_check_status(void);

/* 1 if a HIP device is usable, 0 otherwise. */
int rocm_kernels_available(void);

#ifdef __cplusplus
}
#endif

#endif /* ROCM_KERNELS_H */
