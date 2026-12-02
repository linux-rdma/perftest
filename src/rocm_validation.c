/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * Data validation for ROCm device memory.  See rocm_validation.h for how the
 * live kernel path and the host-staged fallback relate.
 *
 * Buffer layout is the one compute_validation_layout() builds and
 * host_validation.c consumes:
 *
 *   [3 pattern buffers] [markers] [recv_slots] [atomic_returns]
 *
 * with, per QP q and chunk c:
 *
 *   marker index  = q * chunks_per_qp + c           (uint64_t each)
 *   slot base     = recv_slots
 *                   + (q * ops_per_chunk * chunks_per_qp
 *                      + c * ops_per_chunk) * payload_size
 *   chunk bytes   = ops_per_chunk * payload_size
 *   expected byte = validation_cycle_to_pattern(marker - 1)
 *
 * The addressing is duplicated from host_validation.c rather than shared
 * because that file keeps it in a file-scope singleton tied to its thread
 * pool; lifting it out is a bigger change than this needs.  If either side
 * moves, they must move together.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * rocm_memory.h pulls in config.h, which is where configure's
 * AC_DEFINE([__HIP_PLATFORM_AMD__]) lands.  The HIP headers #error out
 * without it, so this include must come first -- same ordering as
 * rocm_memory.c.
 */
#include "rocm_memory.h"
#include "rocm_validation.h"
#include "rocm_kernels.h"
#include <hip/hip_runtime_api.h>

#define RVLOG(fmt, ...) \
	do { if (g_rv.debug) \
		printf(VALIDATION_LOG_PREFIX " rocm: " fmt "\n", ##__VA_ARGS__); \
	} while (0)

static struct {
	int initialized;
	int debug;
	void *device_base;      /* start of the validation region in device memory */
	uint64_t device_span;   /* bytes the staged path copies back at stop */
	uint64_t markers_offset;
	uint64_t recv_slots_offset;
	uint64_t slots_bytes;   /* size of the recv_slots region */
	uint64_t payload_size;
	uint32_t ops_per_chunk;
	uint32_t num_qps;
	uint32_t chunks_per_qp;
	int validation_mode;
	int device_id;
#ifdef HAVE_ROCM_KERNELS
	void *persist;          /* non-NULL while the live kernel is running */
#endif
} g_rv;

int rocm_validation_init(struct memory_ctx *ctx,
			 const struct rocm_validation_config *cfg)
{
	if (!ctx || !cfg || !cfg->buffer_base)
		return -1;
	if (cfg->payload_size == 0 || cfg->ops_per_chunk == 0 ||
	    cfg->num_qps == 0 || cfg->chunks_per_qp == 0)
		return -1;

	memset(&g_rv, 0, sizeof(g_rv));
	g_rv.debug             = cfg->debug_enabled;
	g_rv.device_base       = cfg->buffer_base;
	g_rv.markers_offset    = cfg->markers_offset;
	g_rv.recv_slots_offset = cfg->recv_slots_offset;
	g_rv.payload_size      = cfg->payload_size;
	g_rv.ops_per_chunk     = cfg->ops_per_chunk;
	g_rv.num_qps           = cfg->num_qps;
	g_rv.chunks_per_qp     = cfg->chunks_per_qp;
	g_rv.validation_mode   = cfg->validation_mode;
	g_rv.device_id         = rocm_memory_device_id(ctx);

	/*
	 * Stage the whole buffer, as the layout sizes it.
	 *
	 * This used to stop at the end of recv_slots, reasoning that
	 * atomic_returns lies beyond it and is not checked here. That is true
	 * in WRITE mode and false in READ, where markers_offset *is*
	 * atomic_returns_offset -- the last region in the layout, past
	 * recv_slots. Reading the markers then ran one past the allocation and
	 * fed heap bytes to the comparison as if they were marker epochs,
	 * which surfaced as a mismatch in the first chunk the traffic never
	 * reached. Do not re-derive a size the layout already computed.
	 */
	uint64_t markers_bytes, markers_end, slots_bytes, slots_end;

	if (validation_safe_mul_u64((uint64_t)cfg->num_qps * cfg->chunks_per_qp,
				    sizeof(uint64_t), &markers_bytes) != 0)
		return -1;
	if (validation_safe_mul_u64(cfg->payload_size, cfg->ops_per_chunk,
				    &slots_bytes) != 0)
		return -1;
	if (validation_safe_mul_u64(slots_bytes, cfg->chunks_per_qp,
				    &slots_bytes) != 0)
		return -1;
	if (validation_safe_mul_u64(slots_bytes, cfg->num_qps,
				    &slots_bytes) != 0)
		return -1;

	markers_end = cfg->markers_offset + markers_bytes;
	slots_end = cfg->recv_slots_offset + slots_bytes;

	g_rv.device_span = cfg->buffer_size;
	g_rv.slots_bytes = slots_bytes;

	if (markers_end < cfg->markers_offset || slots_end < cfg->recv_slots_offset ||
	    markers_end > g_rv.device_span || slots_end > g_rv.device_span) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: validation regions do not fit the buffer "
			"(markers end %llu, slots end %llu, buffer %llu)\n",
			(unsigned long long)markers_end,
			(unsigned long long)slots_end,
			(unsigned long long)g_rv.device_span);
		return -1;
	}

	g_rv.initialized = 1;
	RVLOG("init: base=%p span=%llu markers@%llu slots@%llu payload=%llu "
	      "ops_per_chunk=%u qps=%u chunks_per_qp=%u",
	      g_rv.device_base, (unsigned long long)g_rv.device_span,
	      (unsigned long long)g_rv.markers_offset,
	      (unsigned long long)g_rv.recv_slots_offset,
	      (unsigned long long)g_rv.payload_size,
	      g_rv.ops_per_chunk, g_rv.num_qps, g_rv.chunks_per_qp);
	return 0;
}

int rocm_validation_start(struct memory_ctx *ctx)
{
	(void)ctx;

	if (!g_rv.initialized)
		return -1;

#ifdef HAVE_ROCM_KERNELS
	/*
	 * Live validation by default, driven exactly as cuda_memory.c drives
	 * the CUDA plugin: init the context, then launch 1 monitor block plus
	 * N validator blocks. PERFTEST_ROCM_VALIDATION=staged selects the host
	 * compare instead, as does PERFTEST_ROCM_VALIDATION_STAGED=1.
	 */
	const char *mode = getenv("PERFTEST_ROCM_VALIDATION");

	if ((!mode || !strcmp(mode, "persistent")) &&
	    !rocm_env_enabled("PERFTEST_ROCM_VALIDATION_STAGED") &&
	    rocm_kernels_available()) {
		int rc = rocm_kernel_validation_init(g_rv.device_base,
						     g_rv.markers_offset,
						     g_rv.recv_slots_offset,
						     g_rv.payload_size,
						     g_rv.ops_per_chunk,
						     g_rv.num_qps,
						     g_rv.chunks_per_qp,
						     g_rv.validation_mode,
						     g_rv.device_id,
						     g_rv.debug);
		if (rc == ROCM_VALIDATION_OK) {
			/*
			 * Defaults (0) reproduce the CUDA geometry. A device
			 * that cannot retire 33 blocks x 1024 spinning
			 * threads -- a functional simulator, say -- can ask
			 * for a smaller launch without changing the kernel.
			 */
			const char *b = getenv("PERFTEST_ROCM_VALIDATION_BLOCKS");
			const char *t = getenv("PERFTEST_ROCM_VALIDATION_THREADS");

			rc = rocm_kernel_validation_start(NULL,
							  b ? atoi(b) : 0,
							  t ? atoi(t) : 0);
			if (rc == ROCM_VALIDATION_OK) {
				g_rv.persist = (void *)1;
				printf(VALIDATION_LOG_PREFIX
				       " rocm: live GPU validation\n");
				return 0;
			}
			rocm_kernel_validation_destroy();
			/*
			 * A geometry the caller asked for and cannot have
			 * is a usage error, not a device that cannot run
			 * the kernel. Falling back would quietly run a
			 * different check from the one requested.
			 */
			if (rc == ROCM_VALIDATION_ERR_GEOMETRY)
				return -1;
		}
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: live validation unavailable (%s), falling back\n",
			rocm_kernel_validation_strerror(rc));
		g_rv.persist = NULL;
	}
#endif
	return 0;
}

static int rocm_validation_stop_staged(struct rocm_validation_result *result)
{
	uint8_t *host_copy;

	if (!g_rv.initialized || !result)
		return -1;

	memset(result, 0, sizeof(*result));

	hipError_t err = hipSetDevice(g_rv.device_id);
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: hipSetDevice(%d) failed: %d\n", g_rv.device_id, err);
		return -1;
	}

	/*
	 * Allocated here rather than at init: the copy is as large as the
	 * whole ring, and a run the live kernel validates never needs it.
	 */
	host_copy = malloc(g_rv.device_span);
	if (!host_copy) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: cannot allocate %llu-byte staging buffer\n",
			(unsigned long long)g_rv.device_span);
		return -1;
	}

	err = hipMemcpy(host_copy, g_rv.device_base,
			g_rv.device_span, hipMemcpyDeviceToHost);
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: hipMemcpy(DeviceToHost) failed: %d\n", err);
		free(host_copy);
		return -1;
	}

	/*
	 * Fault injection, for proving the checker can fail. A validator that
	 * only ever passes is indistinguishable from one that does not look.
	 * PERFTEST_ROCM_VALIDATION_FAULT=<n> flips n bytes in the staged copy
	 * -- never in device memory -- before the comparison runs.
	 *
	 * The flips stay inside recv_slots. In READ mode the markers follow
	 * that region, and corrupting a marker changes which pattern a chunk
	 * is expected to hold rather than the payload being checked.
	 */
	const char *fault = getenv("PERFTEST_ROCM_VALIDATION_FAULT");
	if (fault) {
		uint64_t n = strtoull(fault, NULL, 0);
		uint64_t flipped = 0;

		for (; flipped < n; flipped++) {
			uint64_t rel = flipped * 4096;

			if (rel >= g_rv.slots_bytes)
				break;
			host_copy[g_rv.recv_slots_offset + rel] ^= 0xFF;
		}
		RVLOG("fault injection: flipped %llu byte(s)",
		      (unsigned long long)flipped);
	}

	const uint64_t *markers =
		(const uint64_t *)(host_copy + g_rv.markers_offset);
	const uint8_t *slots = host_copy + g_rv.recv_slots_offset;
	const uint64_t chunk_bytes =
		(uint64_t)g_rv.ops_per_chunk * g_rv.payload_size;
	const uint64_t slots_per_qp =
		(uint64_t)g_rv.ops_per_chunk * g_rv.chunks_per_qp;

	uint64_t checked_bytes = 0, checked_chunks = 0, errors = 0;
	uint64_t races = 0;
	int first_error_recorded = 0;

	for (uint32_t q = 0; q < g_rv.num_qps; q++) {
		for (uint32_t c = 0; c < g_rv.chunks_per_qp; c++) {
			uint64_t marker = markers[q * g_rv.chunks_per_qp + c];

			/*
			 * marker == 0 means the chunk never completed a cycle.
			 * Skipping is not a pass: if no chunk completed, the
			 * "checked_chunks == 0" test below fails the run.
			 */
			if (marker == 0)
				continue;

			uint8_t want = rocm_validation_cycle_to_pattern(marker - 1);
			const uint8_t *base = slots +
				(q * slots_per_qp + (uint64_t)c * g_rv.ops_per_chunk) *
				g_rv.payload_size;

			/*
			 * First mismatch only, then classify -- the same
			 * shape the host and CUDA backends use. Checking every
			 * byte independently is wrong here: a run that stops
			 * mid-cycle leaves the head of a chunk on the new
			 * pattern and the tail on the previous one, which is
			 * an overwrite race, not corruption. The shared
			 * classifier's epoch guard is what tells them apart.
			 */
			uint64_t off = 0;
			int mismatch = 0;
			for (; off < chunk_bytes; off++) {
				if (base[off] != want) {
					mismatch = 1;
					break;
				}
			}

			if (mismatch) {
				uint8_t fwd[4] = {0, 0, 0, 0};
				int fwd_valid = (off + 4 < chunk_bytes);

				if (fwd_valid)
					memcpy(fwd, &base[off + 1], 4);

				/*
				 * retry_matched = 0: this is a snapshot taken
				 * after the run, so there is no second read to
				 * compare against and the STALE branch cannot
				 * apply.
				 */
				enum rocm_validation_mismatch_type kind =
					rocm_classify_validation_mismatch(off, chunk_bytes,
									  g_rv.payload_size,
									  want, base[off],
									  0, fwd, fwd_valid);

				if (kind == ROCM_VALIDATION_MISMATCH_REAL) {
					errors++;
					if (!first_error_recorded) {
						result->error_qp_id = q;
						result->error_chunk_id = c;
						/*
						 * Chunk-relative, matching the
						 * live kernel path and
						 * cuda_kernels.cu. Reporting a
						 * buffer-relative offset here
						 * made the two ROCm paths
						 * disagree about what this
						 * field means.
						 */
						result->error_byte_offset = off;
						result->error_expected = want;
						result->error_actual = base[off];
						first_error_recorded = 1;
						RVLOG("real mismatch qp=%u chunk=%u off=%llu "
						      "got=0x%02x want=0x%02x",
						      q, c, (unsigned long long)off,
						      base[off], want);
					}
				} else {
					races++;
					RVLOG("overwrite race qp=%u chunk=%u off=%llu",
					      q, c, (unsigned long long)off);
				}
			}

			checked_bytes += mismatch ? off : chunk_bytes;
			checked_chunks++;
		}
	}

	result->used_staged_fallback = 1;
	result->race_overwrites = races;
	result->bytes_validated = checked_bytes;
	result->chunks_validated = checked_chunks;
	result->errors_found = errors;
	result->passed = (errors == 0 && checked_chunks > 0 && checked_bytes > 0) ? 1 : 0;

	if (checked_chunks == 0)
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: no chunk completed a cycle; nothing validated\n");

	RVLOG("stop: chunks=%llu bytes=%llu errors=%llu passed=%d",
	      (unsigned long long)checked_chunks,
	      (unsigned long long)checked_bytes,
	      (unsigned long long)errors, result->passed);
	free(host_copy);
	return 0;
}

/*
 * Safe to call more than once, and before init: the memory backend calls it
 * on every teardown path so that the kernel is never left polling a buffer
 * that is about to be freed.
 */
void rocm_validation_destroy(struct memory_ctx *ctx)
{
	(void)ctx;
#ifdef HAVE_ROCM_KERNELS
	if (g_rv.persist)
		rocm_kernel_validation_destroy();
#endif
	memset(&g_rv, 0, sizeof(g_rv));
}

#ifdef HAVE_ROCM_KERNELS
/*
 * Join the live validator and translate its stats into perftest's result
 * struct. The counter set is the CUDA plugin's, so the fields line up one
 * for one with what the CUDA backend reports.
 */
static int rocm_validation_stop_persistent(struct rocm_validation_result *result)
{
	uint64_t chunks = 0, bytes = 0, errors = 0;
	uint64_t scanned = 0, hit = 0, skipped = 0;
	uint64_t races = 0, retries = 0, qfull = 0, stale = 0;
	int rc;

	rc = rocm_kernel_validation_stop();
	g_rv.persist = NULL;
	if (rc != ROCM_VALIDATION_OK) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " rocm: stop failed: %s\n",
			rocm_kernel_validation_strerror(rc));
		rocm_kernel_validation_destroy();
		return -1;
	}

	rocm_kernel_validation_get_stats(&chunks, &bytes, &errors, &scanned,
					 &hit, &skipped, &races, &retries,
					 &qfull, &stale);

	result->chunks_validated = chunks;
	result->bytes_validated = bytes;
	result->errors_found = errors;
	result->markers_scanned = scanned;
	result->markers_hit = hit;
	result->skipped_steps = skipped;
	result->race_overwrites = races;
	result->dma_stale_retries = retries;
	result->queue_full_drops = qfull;
	result->stale_work_skips = stale;
	result->used_staged_fallback = 0;
	result->passed = (errors == 0 && chunks > 0 && bytes > 0) ? 1 : 0;

	if (errors)
		rocm_kernel_validation_get_error(&result->error_qp_id,
						 &result->error_chunk_id,
						 &result->error_byte_offset,
						 &result->error_expected,
						 &result->error_actual);

	rocm_kernel_validation_destroy();

	/*
	 * A live validator that observed nothing has not passed and has not
	 * failed -- it has produced no result, and reporting that as either
	 * would be a lie. It happens when the kernel cannot see the markers
	 * the NIC DMA'd into GPU memory while it was running, which is a
	 * property of the platform rather than of the data.
	 *
	 * The staged compare reads the same markers from a host copy taken
	 * after the run, so it does not depend on that visibility. Fall back
	 * to it rather than returning an empty result, and say so: the run is
	 * still validated, just not live.
	 */
	if (chunks == 0) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: live validator saw no completed cycle; "
			"falling back to host-staged compare\n");
		return rocm_validation_stop_staged(result);
	}

	return 0;
}

#endif /* HAVE_ROCM_KERNELS */

int rocm_validation_stop(struct memory_ctx *ctx,
			 struct rocm_validation_result *result)
{
	(void)ctx;

	if (!g_rv.initialized || !result)
		return -1;

	memset(result, 0, sizeof(*result));

#ifdef HAVE_ROCM_KERNELS
	if (g_rv.persist)
		return rocm_validation_stop_persistent(result);
#endif
	/*
	 * The live kernel did not start, or this build has none. Compare on the
	 * host: the reference implementation, and the fallback for a device
	 * that cannot run the kernel at all.
	 */
	printf(VALIDATION_LOG_PREFIX " rocm: host-staged validation\n");
	return rocm_validation_stop_staged(result);
}
