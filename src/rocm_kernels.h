/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * C interface to the HIP validation kernel in rocm_kernels.hip -- a port of
 * cuda_kernels.cu.
 *
 * The entry points mirror the CUDA plugin's one for one; the names carry a
 * rocm_kernel_ prefix because these are linked into libperftest.a rather
 * than dlopen'd from libperftest_kernels.so, so they share a namespace with
 * everything else and must not collide with either the CUDA plugin or the
 * memory_ctx hooks in rocm_validation.c.
 *
 * The protocol itself -- geometry, payload, triage, verdicts -- is
 * validation_common.h's and is shared with every backend. What is declared
 * here is only the kernel's own machinery, kept separate from
 * cuda_validation.h on purpose: the two kernels are built and versioned
 * independently, and neither should have to move because the other one did.
 */

#ifndef ROCM_KERNELS_H
#define ROCM_KERNELS_H

#include <stdint.h>
#include "validation_common.h"

#ifdef __cplusplus
extern "C" {
#endif

enum RocmValidationError {
	ROCM_VALIDATION_OK = 0,
	ROCM_VALIDATION_ERR_NULL_PARAM,
	ROCM_VALIDATION_ERR_DEVICE,
	ROCM_VALIDATION_ERR_ALLOC,
	ROCM_VALIDATION_ERR_MEMSET,
	ROCM_VALIDATION_ERR_ALREADY_RUNNING,
	ROCM_VALIDATION_ERR_LAUNCH,
	ROCM_VALIDATION_ERR_SYNC,
	ROCM_VALIDATION_ERR_NOT_RUNNING,
	ROCM_VALIDATION_ERR_GEOMETRY
};

#define ROCM_VALIDATION_THREADS_PER_BLOCK    1024
#define ROCM_VALIDATION_MAX_VALIDATOR_BLOCKS 32

/* Queue depth is marker-scaled and rounded to a power of two. */
#define ROCM_VALIDATION_QUEUE_PER_MARKER  4u
#define ROCM_VALIDATION_QUEUE_MIN_SIZE    1024u
#define ROCM_VALIDATION_QUEUE_MAX_SIZE    (1u << 20)

/* Work passed from the monitor block to the validator blocks. */
struct RocmValidationWorkItem {
	uint64_t marker_epoch;
	uint32_t qp_id;
	uint16_t chunk_id;
	uint8_t  lap;              /* (marker_epoch - 1) % geom.laps */
	uint8_t  reserved;
};

/* Sequence-numbered slot for the bounded MPMC queue. */
struct RocmValidationWorkSlot {
	uint64_t sequence;
	struct RocmValidationWorkItem item;
};

/* Lock-free queue; head and tail sit on separate 128-byte lines. */
struct RocmValidationWorkQueue {
	uint64_t head;             /* next write position */
	uint8_t  head_padding[120];
	uint64_t tail;             /* next read position */
	uint8_t  tail_padding[120];
	uint32_t capacity;         /* power of two */
	uint32_t mask;             /* capacity - 1 */
	struct RocmValidationWorkSlot *slots;
};

struct RocmValidationStats {
	uint64_t chunks_validated;    /* chunks with no byte left unverified */
	uint64_t bytes_validated;     /* bytes read holding the value they should */
	uint64_t errors_found;        /* chunks that failed */
	uint64_t monitor_detections;
	uint64_t markers_scanned;
	uint64_t markers_hit;
	uint64_t skipped_steps;       /* marker jumps > 1 */
	uint64_t queue_full_drops;    /* push failures, retried later */
	uint64_t stale_work_skips;    /* queued epochs superseded before validation */
	uint64_t unverified_chunks;   /* chunks the sender was rewriting */
	uint64_t unverified_bytes;    /* their bytes, left out of the total */
	uint64_t late_writes;         /* chunks a bounded re-read resolved */
};

/* Passed to the kernel by value. */
struct RocmValidationParams {
	struct validation_geometry geom;
	uint64_t tail_markers_addr;
	uint64_t recv_slots_addr;
	uint32_t fault;            /* test only: see rocm_kernel_validation_create() */
	uint32_t reserved;
};

/* One validation run. Opaque to callers. */
struct rocm_validation_instance;

const char *rocm_kernel_validation_strerror(int err);

/*
 * num_blocks and threads_per_block override the launch shape when non-zero;
 * an override the device cannot run fails with ROCM_VALIDATION_ERR_GEOMETRY.
 *
 * A non-zero fault makes the kernel check the first chunk of QP 0 against
 * the wrong lap, so a run with it set must fail. It exists to prove that the
 * triage and settle path -- which clean traffic never enters -- reports.
 */
int rocm_kernel_validation_create(const struct validation_config *cfg,
				  int device_id, int num_blocks,
				  int threads_per_block, int fault,
				  struct rocm_validation_instance **out);
int rocm_kernel_validation_start(struct rocm_validation_instance *inst);
int rocm_kernel_validation_stop(struct rocm_validation_instance *inst);
int rocm_kernel_validation_get_stats(struct rocm_validation_instance *inst,
				     struct RocmValidationStats *out);
int rocm_kernel_validation_get_error(struct rocm_validation_instance *inst,
				     struct validation_error_info *out);
/* Non-zero if the kernel could not be stopped; the instance is then kept. */
int rocm_kernel_validation_destroy(struct rocm_validation_instance *inst);
int rocm_kernel_validation_is_running(struct rocm_validation_instance *inst);

/* 1 if a HIP device is usable, 0 otherwise. */
int rocm_kernels_available(void);

#ifdef __cplusplus
}
#endif

#endif /* ROCM_KERNELS_H */
