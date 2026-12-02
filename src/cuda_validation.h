/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Interface between perftest and the separately built CUDA kernel plugin.
 */

#ifndef CUDA_VALIDATION_H
#define CUDA_VALIDATION_H

#include <stdint.h>
#include "validation_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bump for any incompatible interface change. */
#define PERFTEST_KERNEL_ABI_VERSION  2u

/* Published by the plugin for strict ABI validation. */
struct perftest_kernel_abi {
	uint32_t abi_version;
	uint32_t abi_bytes;          /* sizeof(struct perftest_kernel_abi) */
	uint32_t config_bytes;       /* sizeof(struct validation_config) */
	uint32_t geometry_bytes;     /* sizeof(struct validation_geometry) */
	uint32_t error_info_bytes;   /* sizeof(struct validation_error_info) */
	uint32_t stats_bytes;        /* sizeof(struct ValidationStats) */
	uint32_t window_version;     /* VALIDATION_WINDOW_VERSION */
	uint32_t caps;               /* VALIDATION_CAP_* the kernels implement */
};

/* One validation run.  Opaque to perftest; several may exist at once. */
struct validation_instance;

/* Validation API errors. */
enum ValidationError {
	VALIDATION_OK = 0,                /* Success */
	VALIDATION_ERR_NULL_PARAM,        /* NULL parameter passed */
	VALIDATION_ERR_CUDA_DEVICE,       /* Failed to set CUDA device */
	VALIDATION_ERR_ALLOC_QUEUE,       /* Failed to allocate work queue */
	VALIDATION_ERR_ALLOC_ERROR_INFO,  /* Failed to allocate error info */
	VALIDATION_ERR_ALLOC_STATS,       /* Failed to allocate stats */
	VALIDATION_ERR_ALLOC_FLAGS,       /* Failed to allocate control flags */
	VALIDATION_ERR_MEMSET,            /* Failed to zero memory */
	VALIDATION_ERR_ALREADY_RUNNING,   /* Kernel already running */
	VALIDATION_ERR_INIT_FAILED,       /* Context initialization failed */
	VALIDATION_ERR_LAUNCH,            /* Kernel launch failed */
	VALIDATION_ERR_SYNC,              /* Device synchronization failed */
	VALIDATION_ERR_NOT_RUNNING,       /* Kernel not running */
	VALIDATION_ERR_GEOMETRY           /* Geometry out of supported range */
};

/* Sizing limits come from validation_common.h; these are GPU-only. */
#define VALIDATION_MIN_THREADS_PER_BLOCK 256
#define VALIDATION_MAX_THREADS_PER_BLOCK 1024
#define VALIDATION_MAX_VALIDATOR_BLOCKS  32

/* Queue depth is marker-scaled and rounded to a power of two. */
#define VALIDATION_QUEUE_PER_MARKER  4u
#define VALIDATION_QUEUE_MIN_SIZE    1024u
#define VALIDATION_QUEUE_MAX_SIZE    (1u << 20)

/* Work passed from the monitor to validator blocks. */
struct ValidationWorkItem {
	uint64_t marker_epoch;    /* Marker epoch that produced this work */
	uint32_t qp_id;           /* QP index (0 to num_qps-1) */
	uint16_t chunk_id;        /* Chunk within QP (0 to chunks_per_qp-1) */
	uint8_t  lap;             /* (marker_epoch - 1) % geom.laps */
	uint8_t  reserved;
};

/* Sequence-numbered slot for the bounded MPMC queue. */
struct ValidationWorkSlot {
	uint64_t sequence;
	struct ValidationWorkItem item;
};

/* Lock-free queue with head and tail on separate cache lines. */
struct ValidationWorkQueue {
	volatile uint64_t head;      /* Next write position (monitor increments) */
	uint8_t  head_padding[120];  /* Pad to 128-byte GPU cache line */
	volatile uint64_t tail;      /* Next read position (validators increment) */
	uint8_t  tail_padding[120];
	uint32_t capacity;           /* power of two */
	uint32_t mask;               /* capacity - 1 */
	struct ValidationWorkSlot *slots;
};

/* Fixed-width statistics shared across the plugin boundary. */
struct ValidationStats {
	uint64_t chunks_validated;    /* Chunks with no byte left unverified */
	uint64_t bytes_validated;     /* Bytes read holding the value they should */
	uint64_t errors_found;        /* Chunks that failed */
	uint64_t monitor_detections;  /* Total tail detections (by monitor) */
	uint64_t markers_scanned;     /* Total marker poll passes (approximate) */
	uint64_t markers_hit;         /* Markers that advanced */
	uint64_t skipped_steps;       /* Marker jumps > 1 (missed epochs) */
	uint64_t queue_full_drops;    /* Queue push failures, retried later */
	uint64_t stale_work_skips;    /* Queued epochs superseded before validation */
	uint64_t unverified_chunks;   /* Chunks the sender was rewriting */
	uint64_t unverified_bytes;    /* Their bytes, left out of the total */
	uint64_t late_writes;         /* Chunks a bounded re-read resolved */
};

/* Parameters passed to the validation kernel by value. */
struct ValidationParams {
	struct validation_geometry geom;
	uint64_t tail_markers_addr;    /* GPU address of tail_markers array */
	uint64_t recv_slots_addr;      /* GPU address of receive slots base */
	uint64_t source_addr;          /* GPU address of the source sequence */
	uint32_t clock_khz;            /* SM clock, to read clock64() in ns */
	uint32_t num_validator_blocks; /* 1..VALIDATION_MAX_VALIDATOR_BLOCKS */
};

#ifdef __cplusplus
}
#endif

#endif /* CUDA_VALIDATION_H */
