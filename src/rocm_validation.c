/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * Data validation for ROCm device memory.  See rocm_validation.h for how the
 * live kernel path and the host-staged fallback relate.
 *
 * Geometry, payload, triage and verdicts are validation_common.h's, shared
 * with the host and CUDA validators.  The staged compare below walks a host
 * copy of the buffer with those same helpers, so a chunk means the same
 * thing here as it does to the kernel.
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
#include <hip/hip_runtime_api.h>

#ifdef HAVE_ROCM_KERNELS
#include "rocm_kernels.h"
#endif

#define RVLOG(fmt, ...) \
	do { if (g_rv.debug) \
		printf(VALIDATION_LOG_PREFIX " rocm: " fmt "\n", ##__VA_ARGS__); \
	} while (0)

static struct {
	int initialized;
	int debug;
	struct validation_config cfg;
	struct validation_buffer_layout layout;
	int device_id;
#ifdef HAVE_ROCM_KERNELS
	struct rocm_validation_instance *inst;  /* non-NULL while live */
#endif
} g_rv;

int rocm_validation_init(struct memory_ctx *ctx,
			 const struct validation_config *cfg)
{
	struct validation_buffer_layout layout;

	if (!ctx || !cfg || !cfg->buffer_base)
		return -1;

	/*
	 * Stage the whole buffer, as the layout sizes it. Do not re-derive a
	 * size the layout already computed: in READ mode the regions the
	 * check needs are not the ones a WRITE-mode reading would guess.
	 */
	if (compute_validation_layout(&cfg->geom,
				      cfg->validation_mode == VALIDATION_MODE_READ,
				      &layout) != 0)
		return -1;

	if (cfg->markers_offset + layout.markers_size > layout.total_size ||
	    cfg->recv_slots_offset + layout.recv_slots_size > layout.total_size) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: validation regions do not fit the buffer "
			"(markers @%llu, slots @%llu, buffer %llu)\n",
			(unsigned long long)cfg->markers_offset,
			(unsigned long long)cfg->recv_slots_offset,
			(unsigned long long)layout.total_size);
		return -1;
	}

	memset(&g_rv, 0, sizeof(g_rv));
	g_rv.debug     = cfg->debug_enabled;
	g_rv.cfg       = *cfg;
	g_rv.layout    = layout;
	g_rv.device_id = rocm_memory_device_id(ctx);
	g_rv.initialized = 1;

	RVLOG("init: base=%p span=%llu markers@%llu slots@%llu msg=%llu "
	      "ops_per_chunk=%u qps=%u chunks_per_qp=%u dense=%u",
	      cfg->buffer_base, (unsigned long long)layout.total_size,
	      (unsigned long long)cfg->markers_offset,
	      (unsigned long long)cfg->recv_slots_offset,
	      (unsigned long long)cfg->geom.msg_bytes,
	      cfg->geom.ops_per_chunk, cfg->geom.num_qps,
	      cfg->geom.chunks_per_qp, cfg->geom.dense);
	return 0;
}

int rocm_validation_start(struct memory_ctx *ctx)
{
	(void)ctx;

	if (!g_rv.initialized)
		return -1;

#ifdef HAVE_ROCM_KERNELS
	/*
	 * Live validation by default, driven as cuda_memory.c drives the CUDA
	 * plugin: create an instance, then launch 1 monitor block plus N
	 * validator blocks. PERFTEST_ROCM_VALIDATION=staged selects the host
	 * compare instead, as does PERFTEST_ROCM_VALIDATION_STAGED=1.
	 */
	const char *mode = getenv("PERFTEST_ROCM_VALIDATION");

	if ((!mode || !strcmp(mode, "persistent")) &&
	    !rocm_env_enabled("PERFTEST_ROCM_VALIDATION_STAGED") &&
	    rocm_kernels_available()) {
		/*
		 * Defaults (0) let the kernel pick its launch shape. A device
		 * that cannot retire that many spinning threads -- a
		 * functional simulator, say -- can ask for a smaller launch
		 * without changing the kernel.
		 */
		const char *b = getenv("PERFTEST_ROCM_VALIDATION_BLOCKS");
		const char *t = getenv("PERFTEST_ROCM_VALIDATION_THREADS");
		struct rocm_validation_instance *inst = NULL;
		int rc;

		rc = rocm_kernel_validation_create(&g_rv.cfg, g_rv.device_id,
						   b ? atoi(b) : 0,
						   t ? atoi(t) : 0,
						   rocm_env_enabled("PERFTEST_ROCM_VALIDATION_FAULT"),
						   &inst);
		if (rc == ROCM_VALIDATION_OK) {
			rc = rocm_kernel_validation_start(inst);
			if (rc == ROCM_VALIDATION_OK) {
				g_rv.inst = inst;
				printf(VALIDATION_LOG_PREFIX
				       " rocm: live GPU validation\n");
				return 0;
			}
			(void)rocm_kernel_validation_destroy(inst);
		}
		/*
		 * A geometry the caller asked for and cannot have is a usage
		 * error, not a device that cannot run the kernel. Falling
		 * back would quietly run a different check from the one
		 * requested.
		 */
		if (rc == ROCM_VALIDATION_ERR_GEOMETRY)
			return -1;
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: live validation unavailable (%s), falling back\n",
			rocm_kernel_validation_strerror(rc));
	}
#endif
	return 0;
}

/* Classify every word of one chunk of the staged copy. */
static void rocm_staged_triage(const struct validation_geometry *g,
			       const uint8_t *chunk, uint32_t lap,
			       uint32_t qp, uint32_t first_slot,
			       struct validation_triage *t)
{
	struct validation_lap_deltas d = validation_lap_deltas_for(g, lap);
	uint64_t spw = g->slot_stride / 4;
	uint32_t m;

	validation_triage_init(t);

	for (m = 0; m < g->ops_per_chunk; m++) {
		const uint8_t *msg = chunk + (uint64_t)m * g->slot_stride;
		uint32_t first = validation_word_at(g, lap, qp,
						    first_slot + m, 0);

		validation_triage_words(g, d, (const uint32_t *)msg,
					g->msg_words, first, m * spw, t);
		if (g->msg_tail)
			validation_triage_tail(d,
				validation_tail_load(msg + g->msg_words * 4ULL),
				g->msg_tail, first + g->mul * g->msg_words,
				m * spw + g->msg_words, t);
	}

	/* The words either side of the first bad one, for the misplacement
	 * test.  Only a word of the same message qualifies. */
	if (t->bad.index != UINT64_MAX) {
		const uint32_t *w = (const uint32_t *)chunk;
		uint64_t k = t->bad.index % spw;

		if (k + 1 < g->msg_words) {
			t->bad_next_actual = w[t->bad.index + 1];
			t->has_bad_next = 1;
		}
		if (k > 0) {
			t->bad_prev_actual = w[t->bad.index - 1];
			t->has_bad_prev = 1;
		}
	}
}

static int rocm_validation_stop_staged(struct data_validation_result *result)
{
	const struct validation_geometry *g = &g_rv.cfg.geom;
	uint64_t span = g_rv.layout.total_size;
	uint8_t *host_copy;
	uint32_t q, c;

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
	 * whole buffer, and a run the live kernel validates never needs it.
	 */
	host_copy = malloc(span);
	if (!host_copy) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: cannot allocate %llu-byte staging buffer\n",
			(unsigned long long)span);
		return -1;
	}

	err = hipMemcpy(host_copy, g_rv.cfg.buffer_base, span,
			hipMemcpyDeviceToHost);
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
	 * -- never in device memory -- before the comparison runs. (The live
	 * kernel honours the same switch by holding one chunk to the wrong
	 * lap; see rocm_kernel_validation_create().)
	 *
	 * The flips stay inside the receive ring: corrupting a marker changes
	 * which lap a chunk is expected to hold rather than the payload being
	 * checked.
	 */
	const char *fault = getenv("PERFTEST_ROCM_VALIDATION_FAULT");
	if (fault) {
		uint64_t n = strtoull(fault, NULL, 0);
		uint64_t flipped = 0;

		for (; flipped < n; flipped++) {
			uint64_t rel = flipped * 4096;

			if (rel >= g_rv.layout.recv_slots_size)
				break;
			host_copy[g_rv.cfg.recv_slots_offset + rel] ^= 0xFF;
		}
		RVLOG("fault injection: flipped %llu byte(s)",
		      (unsigned long long)flipped);
	}

	const uint64_t *markers =
		(const uint64_t *)(host_copy + g_rv.cfg.markers_offset);
	const uint8_t *slots = host_copy + g_rv.cfg.recv_slots_offset;
	const uint64_t payload = (uint64_t)g->ops_per_chunk * g->msg_bytes;

	for (q = 0; q < g->num_qps; q++) {
		for (c = 0; c < g->chunks_per_qp; c++) {
			uint64_t marker = markers[(uint64_t)q * g->chunks_per_qp + c];
			struct validation_triage t;
			struct validation_settle s;

			/*
			 * marker == 0 means the chunk never completed a pass.
			 * Skipping is not a pass: a run in which no chunk
			 * completed validates nothing, and the caller fails
			 * it for that.
			 */
			if (marker == 0)
				continue;

			result->markers_hit++;

			rocm_staged_triage(g,
				slots + (uint64_t)q * g->qp_ring_bytes +
					(uint64_t)c * g->chunk_bytes,
				validation_marker_lap(g, marker), q,
				c * g->ops_per_chunk, &t);

			/*
			 * This is a snapshot taken after the run: the marker
			 * cannot move and a second read would see the same
			 * words. So a chunk the first decision leaves open is
			 * settled at once, as if its deadline had passed --
			 * data from the next pass is excused only when the
			 * predecessor's marker shows the sender had come back
			 * round, and anything older is a write that never
			 * landed.
			 */
			if (!validation_decide(g, &t, 0, 0, &s))
				(void)validation_settle_step(&t, 0,
					validation_pred_reached(g, c, marker,
						markers[(uint64_t)q * g->chunks_per_qp +
							validation_pred_chunk(g, c)]),
					0, UINT64_MAX, &s);

			if (s.verdict == VALIDATION_VERDICT_REAL) {
				if (!result->errors_found++)
					validation_fill_error(g, &t, s.kind,
							      s.age, q, c,
							      &result->error);
				RVLOG("real mismatch qp=%u chunk=%u kind=%u",
				      q, c, (unsigned)s.kind);
				continue;
			}

			if (s.verdict == VALIDATION_VERDICT_UNVERIFIED) {
				result->unverified_chunks++;
				result->unverified_bytes += t.nonok_bytes;
				result->bytes_validated += payload - t.nonok_bytes;
				RVLOG("unverified qp=%u chunk=%u bytes=%llu",
				      q, c, (unsigned long long)t.nonok_bytes);
				continue;
			}

			result->bytes_validated += payload;
			result->chunks_validated++;
		}
	}

	result->markers_scanned = (uint64_t)g->num_qps * g->chunks_per_qp;
	result->passed = (result->errors_found == 0) ? 1 : 0;

	RVLOG("stop: chunks=%llu bytes=%llu errors=%llu passed=%d",
	      (unsigned long long)result->chunks_validated,
	      (unsigned long long)result->bytes_validated,
	      (unsigned long long)result->errors_found, result->passed);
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
	if (g_rv.inst && rocm_kernel_validation_destroy(g_rv.inst) != 0)
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: validation kernel could not be stopped\n");
#endif
	memset(&g_rv, 0, sizeof(g_rv));
}

#ifdef HAVE_ROCM_KERNELS
/*
 * Join the live validator and translate its stats into perftest's result
 * struct. The counter set is the CUDA plugin's, so the fields line up one
 * for one with what the CUDA backend reports.
 */
static int rocm_validation_stop_persistent(struct data_validation_result *result)
{
	struct rocm_validation_instance *inst = g_rv.inst;
	struct RocmValidationStats stats;
	int rc;

	rc = rocm_kernel_validation_stop(inst);
	if (rc != ROCM_VALIDATION_OK) {
		/* The kernel may still be running: keep the instance, so
		 * that destroy can refuse to free under it. */
		fprintf(stderr, VALIDATION_LOG_PREFIX " rocm: stop failed: %s\n",
			rocm_kernel_validation_strerror(rc));
		return -1;
	}
	g_rv.inst = NULL;

	if (rocm_kernel_validation_get_stats(inst, &stats) != 0) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: cannot read validation stats\n");
		(void)rocm_kernel_validation_destroy(inst);
		return -1;
	}

	result->chunks_validated = stats.chunks_validated;
	result->bytes_validated = stats.bytes_validated;
	result->errors_found = stats.errors_found;
	result->markers_scanned = stats.markers_scanned;
	result->markers_hit = stats.markers_hit;
	result->skipped_steps = stats.skipped_steps;
	result->queue_full_drops = stats.queue_full_drops;
	result->stale_work_skips = stats.stale_work_skips;
	result->unverified_chunks = stats.unverified_chunks;
	result->unverified_bytes = stats.unverified_bytes;
	result->late_writes = stats.late_writes;
	result->passed = (stats.errors_found == 0) ? 1 : 0;

	if (!result->passed &&
	    rocm_kernel_validation_get_error(inst, &result->error) != 0) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: cannot read validation error details\n");
		(void)rocm_kernel_validation_destroy(inst);
		return -1;
	}

	(void)rocm_kernel_validation_destroy(inst);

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
	if (stats.monitor_detections == 0) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" rocm: live validator saw no completed pass; "
			"falling back to host-staged compare\n");
		return rocm_validation_stop_staged(result);
	}

	return 0;
}

#endif /* HAVE_ROCM_KERNELS */

int rocm_validation_stop(struct memory_ctx *ctx,
			 struct data_validation_result *result)
{
	(void)ctx;

	if (!g_rv.initialized || !result)
		return -1;

	memset(result, 0, sizeof(*result));

#ifdef HAVE_ROCM_KERNELS
	if (g_rv.inst)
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
