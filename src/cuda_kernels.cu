/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * CUDA Kernel Plugin for perftest
 *
 * This file is compiled into libperftest_kernels.so and loaded
 * dynamically at runtime, allowing perftest to run on systems
 * without CUDA installed.
 *
 * All functions marked extern "C" are exported and loaded via dlsym().
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <cuda_runtime.h>

#include "cuda_validation.h"

#define VDBG(c, fmt, ...) \
	do { if ((c)->debug_enabled) \
		printf(VALIDATION_LOG_PREFIX " " fmt, ##__VA_ARGS__); \
	} while (0)

/*
 * One validation run.  Allocated per instance and handed back to perftest as
 * an opaque pointer, so nothing here is process-global and a second run can
 * be set up while the first is being torn down.
 */
struct validation_instance {
	/* Device memory */
	volatile uint64_t *d_tail_markers;	/* into the data buffer, not owned */
	uint64_t *d_marker_last_seen;		/* [num_qps * chunks_per_qp] */
	struct ValidationWorkQueue *d_work_queue;
	struct ValidationWorkSlot *d_work_slots;
	struct validation_error_info *d_error_info;
	struct ValidationStats *d_stats;
	volatile uint32_t *d_validation_failed;
	volatile uint32_t *d_monitor_done;

	/* Mapped host memory: the host raises it while the kernel runs */
	volatile uint32_t *h_should_stop;
	volatile uint32_t *d_should_stop;	/* device alias of h_should_stop */

	cudaStream_t stream;		/* non-blocking: the kernel never ends
					 * on its own, so nothing may queue
					 * behind it */
	struct ValidationParams params;

	int kernel_running;
	int num_blocks;			/* 1 monitor + N validators */
	int threads_per_block;
	uint32_t queue_capacity;
	int cuda_device_id;
	int debug_enabled;
};

/* --- Error Handling --- */

static const char *validation_strerror(int err)
{
	switch (err) {
		case VALIDATION_OK:
			return "Success";
		case VALIDATION_ERR_NULL_PARAM:
			return "NULL parameter passed";
		case VALIDATION_ERR_CUDA_DEVICE:
			return "Failed to set CUDA device";
		case VALIDATION_ERR_ALLOC_QUEUE:
			return "Failed to allocate work queue";
		case VALIDATION_ERR_ALLOC_ERROR_INFO:
			return "Failed to allocate error info";
		case VALIDATION_ERR_ALLOC_STATS:
			return "Failed to allocate stats";
		case VALIDATION_ERR_ALLOC_FLAGS:
			return "Failed to allocate control flags";
		case VALIDATION_ERR_MEMSET:
			return "Failed to zero memory";
		case VALIDATION_ERR_ALREADY_RUNNING:
			return "Kernel already running";
		case VALIDATION_ERR_INIT_FAILED:
			return "Context initialization failed";
		case VALIDATION_ERR_LAUNCH:
			return "Kernel launch failed";
		case VALIDATION_ERR_SYNC:
			return "Device synchronization failed";
		case VALIDATION_ERR_NOT_RUNNING:
			return "Kernel not running";
		case VALIDATION_ERR_GEOMETRY:
			return "Geometry outside the supported range";
		default:
			return "Unknown error";
	}
}

/* --- Lock-free work queue (monitor threads produce, validator blocks consume) --- */

/* Push a work item without advancing head on queue-full failure. */
__device__ bool work_queue_push(struct ValidationWorkQueue *queue,
                                uint32_t qp_id,
                                uint16_t chunk_id,
                                uint8_t lap,
                                uint64_t marker_epoch)
{
	unsigned long long position;
	struct ValidationWorkSlot *slot;

	while (true) {
		unsigned long long sequence;
		long long difference;

		position = *(volatile unsigned long long *)&queue->head;
		slot = &queue->slots[position & queue->mask];
		sequence = *(volatile unsigned long long *)&slot->sequence;
		difference = (long long)(sequence - position);
		if (difference == 0) {
			unsigned long long claimed = atomicCAS(
				(unsigned long long *)&queue->head,
				position, position + 1ULL);

			if (claimed == position)
				break;
		} else if (difference < 0) {
			return false;
		}
	}

	slot->item.qp_id = qp_id;
	slot->item.marker_epoch = marker_epoch;
	slot->item.chunk_id = chunk_id;
	slot->item.lap = lap;
	slot->item.reserved = 0;

	__threadfence();
	atomicExch((unsigned long long *)&slot->sequence, position + 1ULL);

	return true;
}

/* Non-blocking pop (returns false on empty or CAS contention). */
__device__ bool work_queue_try_pop(struct ValidationWorkQueue *queue,
                                   struct ValidationWorkItem *item_out)
{
	unsigned long long position;
	struct ValidationWorkSlot *slot;
	const volatile struct ValidationWorkItem *item;

	while (true) {
		unsigned long long sequence;
		long long difference;

		position = *(volatile unsigned long long *)&queue->tail;
		slot = &queue->slots[position & queue->mask];
		sequence = *(volatile unsigned long long *)&slot->sequence;
		difference = (long long)(sequence - (position + 1ULL));
		if (difference == 0) {
			unsigned long long claimed = atomicCAS(
				(unsigned long long *)&queue->tail,
				position, position + 1ULL);

			if (claimed == position)
				break;
		} else if (difference < 0) {
			return false;
		}
	}

	/* Volatile, like the loads above: a plain load may be served from
	 * this SM's L1, which still holds the item a lap ago. */
	item = &slot->item;
	__threadfence();
	item_out->marker_epoch = item->marker_epoch;
	item_out->qp_id = item->qp_id;
	item_out->chunk_id = item->chunk_id;
	item_out->lap = item->lap;
	__threadfence();
	atomicExch((unsigned long long *)&slot->sequence,
		   position + queue->capacity);
	return true;
}

/* --- Monitor block: scan tail markers, push work items to queue --- */

__device__ void monitor_scan_tails(
	const struct validation_geometry &g,
	volatile uint64_t *tail_markers,
	uint64_t *marker_last_seen,
	struct ValidationWorkQueue *work_queue,
	volatile uint32_t *validation_failed,
	volatile uint32_t *should_stop,
	volatile uint32_t *monitor_done,
	struct ValidationStats *stats)
{
	__shared__ uint32_t flags;
	uint32_t tid = threadIdx.x;
	uint32_t num_threads = blockDim.x;
	uint32_t chunks_per_qp = g.chunks_per_qp;
	uint32_t total_tails = g.num_qps * chunks_per_qp;
	uint32_t scan_passes = 0;
	uint32_t last;

	/*
	 * should_stop is in host memory, so only thread 0 reads it.  The pass
	 * that sees it is the last one, and pushes everything it finds: the
	 * validators stop once monitor_done is set and the queue is empty.
	 */
	do {
		if (tid == 0)
			flags = *validation_failed ? 2u : (*should_stop ? 1u : 0u);
		__syncthreads();
		last = flags;
		if (last > 1u)
			break;

		if (tid == 0 && (++scan_passes & 0x3FF) == 0)
			atomicAdd((unsigned long long*)&stats->markers_scanned,
			          (unsigned long long)total_tails * 1024ULL);

		for (uint32_t i = tid; i < total_tails; i += num_threads) {
			uint64_t marker_value = *(volatile uint64_t*)&tail_markers[i];
			uint64_t last_seen = marker_last_seen[i];

			if (marker_value == 0 || marker_value <= last_seen)
				continue;

			/* Force L2→DRAM writeback for GPUDirect RDMA coherency */
			__threadfence_system();

			uint32_t qp_id = i / chunks_per_qp;
			uint32_t chunk_id = i % chunks_per_qp;

			atomicAdd((unsigned long long*)&stats->monitor_detections, 1);

			uint8_t lap = (uint8_t)validation_marker_lap(&g, marker_value);
			bool pushed;

			do {
				pushed = work_queue_push(work_queue, qp_id,
							 (uint16_t)chunk_id,
							 lap, marker_value);
			} while (!pushed && last && !*validation_failed);
			if (pushed) {
				atomicAdd((unsigned long long*)&stats->markers_hit, 1);
				if (marker_value - last_seen > 1)
					atomicAdd((unsigned long long*)&stats->skipped_steps,
					          (unsigned long long)(marker_value - last_seen - 1));
				marker_last_seen[i] = marker_value;
			} else {
				atomicAdd((unsigned long long*)&stats->queue_full_drops, 1);
			}
		}
		__syncthreads();
	} while (!last);

	if (tid == 0) {
		__threadfence();
		*monitor_done = 1;
	}
}

/* --- Validator block logic: pop work items, validate data --- */

/*
 * The chunk as a flat array of 32-bit words.
 *
 * Messages sit slot_stride bytes apart, so word index w belongs to message
 * w / (slot_stride/4) at offset w % (slot_stride/4).  When the geometry is
 * dense that spacing equals the message size and the whole chunk is one
 * unbroken run, which is why the scan below does not need the division on
 * the hot path.
 */
__device__ __forceinline__ uint32_t chunk_msg_first_word(
	const struct validation_geometry &g,
	uint32_t lap, uint32_t qp, uint32_t first_slot, uint32_t m)
{
	return validation_word_at(&g, lap, qp, first_slot + m, 0);
}

/*
 * How the receive ring is read.
 *
 * Not __ldg().  That goes through the read-only data cache, which is only
 * guaranteed coherent for memory nothing writes while the kernel runs --
 * and this kernel exists precisely to watch memory the NIC is writing, so
 * a line cached early could hide every write that followed.  __ldcg()
 * stays in L2, which the NIC's writes land in, and __ldcv() goes past L2
 * as well, for the loop that is waiting for a specific word to change.
 */
__device__ __forceinline__ uint32_t chunk_load(const uint32_t *p, bool fresh)
{
	return fresh ? __ldcv(p) : __ldcg(p);
}

/*
 * clock64() in nanoseconds, which is what the settle deadlines are
 * expressed in.  Split around the division rather than scaling first: the
 * counter is free-running and has been counting since well before this
 * kernel started, so multiplying it by a million first would overflow.
 */
__device__ __forceinline__ uint64_t validation_clock_ns(
	const struct ValidationParams &params, long long cycles)
{
	uint64_t c = (uint64_t)cycles;
	uint64_t khz = params.clock_khz;

	return (c / khz) * 1000000ULL + (c % khz) * 1000000ULL / khz;
}

/* Read back a word next to one already reported, for the misplacement
 * test.  Only ever called by one thread, so the divide costs nothing. */
__device__ uint32_t chunk_word_read(
	const struct validation_geometry &g, const uint8_t *data,
	uint64_t widx)
{
	uint64_t spw = g.slot_stride / 4;
	uint64_t m = widx / spw;
	uint32_t k = (uint32_t)(widx - m * spw);

	return __ldcg((const uint32_t *)(data + m * g.slot_stride) + k);
}

/*
 * Fast path.  Returns the number of words in this thread's stripe that are
 * not what they should be; the caller only cares whether the block total is
 * zero.
 *
 * Dense chunks are scanned as one ramp with uint4 loads.  Otherwise the
 * messages are walked in a uniform outer loop: a message wide enough to
 * occupy the whole block gets the whole block, narrower ones get a warp
 * each, so neither case leaves lanes idle.
 */
__device__ uint32_t validate_chunk_portion(
	const struct validation_geometry &g,
	struct validation_lap_deltas d, const uint8_t *data,
	uint32_t lap, uint32_t qp, uint32_t first_slot)
{
	const uint32_t tid = threadIdx.x;
	const uint32_t nthreads = blockDim.x;
	uint32_t errors = 0;

	if (g.dense) {
		const uint4 *v = (const uint4 *)data;
		uint64_t groups = ((uintptr_t)data & (alignof(uint4) - 1u))
				  ? 0u : (g.chunk_bytes / 4) / 4;
		uint32_t first = chunk_msg_first_word(g, lap, qp, first_slot, 0);
		uint64_t i;

		for (i = tid; i < groups; i += nthreads) {
			uint4 got = __ldcg(&v[i]);
			uint32_t base = first + g.mul * (uint32_t)(4 * i);

			errors += (got.x != base);
			errors += (got.y != (uint32_t)(base + g.mul));
			errors += (got.z != (uint32_t)(base + 2 * g.mul));
			errors += (got.w != (uint32_t)(base + 3 * g.mul));
		}

		/* chunk_bytes is ops_per_chunk * slot_stride, which need not be
		 * a multiple of 16; mop up the last few words. */
		for (i = groups * 4 + tid; i < g.chunk_bytes / 4; i += nthreads) {
			uint32_t got = __ldcg((const uint32_t *)data + i);

			errors += (got != (uint32_t)(first + g.mul * (uint32_t)i));
		}

		return errors;
	}

	if (g.msg_words >= nthreads) {
		/* Block per message. */
		for (uint32_t m = 0; m < g.ops_per_chunk; m++) {
			const uint32_t *msg =
				(const uint32_t *)(data + (uint64_t)m * g.slot_stride);
			uint32_t first = chunk_msg_first_word(g, lap, qp,
							      first_slot, m);

			for (uint32_t k = tid; k < g.msg_words; k += nthreads) {
				uint32_t got = __ldcg(&msg[k]);

				errors += (got != (uint32_t)(first + g.mul * k));
			}
			if (g.msg_tail && tid == 0)
				errors += (validation_classify_tail(d,
						first + g.mul * g.msg_words,
						__ldcg(msg + g.msg_words),
						g.msg_tail) != VALIDATION_WORD_OK);
		}
		return errors;
	}

	/* Warp per message. */
	{
		const uint32_t lane = tid & 31u;
		const uint32_t warp = tid >> 5;
		const uint32_t nwarps = nthreads >> 5;

		for (uint32_t m = warp; m < g.ops_per_chunk; m += nwarps) {
			const uint32_t *msg =
				(const uint32_t *)(data + (uint64_t)m * g.slot_stride);
			uint32_t first = chunk_msg_first_word(g, lap, qp,
							      first_slot, m);

			for (uint32_t k = lane; k < g.msg_words; k += 32) {
				uint32_t got = __ldcg(&msg[k]);

				errors += (got != (uint32_t)(first + g.mul * k));
			}
			if (g.msg_tail && lane == 0)
				errors += (validation_classify_tail(d,
						first + g.mul * g.msg_words,
						__ldcg(msg + g.msg_words),
						g.msg_tail) != VALIDATION_WORD_OK);
		}
	}

	return errors;
}

/*
 * Slow path.  Every thread classifies its share of a chunk-relative word
 * range into a tally of its own, then folds that into the block's shared
 * tally with one round of shared-memory atomics.
 *
 * A witness -- the first word of a class, which is what the run will
 * report -- is the word index and the value that was actually loaded,
 * packed into one 64-bit word with the index on top.  atomicMin then keeps
 * the earliest word together with the value that was seen at it, in one
 * operation.  Going back to memory for the value afterwards would read a
 * word the sender may have changed in between, and the run would print a
 * value that does not match the class it was filed under.
 */
#define BLOCK_WITNESS_NONE  ULLONG_MAX

struct BlockTriage {
	unsigned long long n_bad;
	unsigned long long n_prev;
	unsigned long long n_next;
	unsigned long long n_lapped;
	unsigned long long nonok_bytes;
	unsigned long long first_nonok;
	unsigned long long last_nonok;
	unsigned long long w_bad;
	unsigned long long w_prev;
	unsigned long long w_lapped;
	unsigned long long w_next;
};

__device__ __forceinline__ void block_triage_reset(struct BlockTriage *t)
{
	t->n_bad = 0;
	t->n_prev = 0;
	t->n_next = 0;
	t->n_lapped = 0;
	t->nonok_bytes = 0;
	t->first_nonok = ULLONG_MAX;
	t->last_nonok = 0;
	t->w_bad = BLOCK_WITNESS_NONE;
	t->w_prev = BLOCK_WITNESS_NONE;
	t->w_lapped = BLOCK_WITNESS_NONE;
	t->w_next = BLOCK_WITNESS_NONE;
}

__device__ __forceinline__ void block_triage_add(struct BlockTriage *t,
						 enum validation_word_class c,
						 uint64_t widx, uint32_t actual,
						 uint32_t nbytes)
{
	unsigned long long witness = ((unsigned long long)widx << 32) | actual;

	if (c == VALIDATION_WORD_OK)
		return;

	t->nonok_bytes += nbytes;
	if (widx < t->first_nonok)
		t->first_nonok = widx;
	if (widx > t->last_nonok)
		t->last_nonok = widx;

	switch (c) {
	case VALIDATION_WORD_NEXT:
		t->n_next++;
		if (witness < t->w_next)
			t->w_next = witness;
		break;
	case VALIDATION_WORD_LAPPED:
		t->n_lapped++;
		if (witness < t->w_lapped)
			t->w_lapped = witness;
		break;
	case VALIDATION_WORD_PREV:
		t->n_prev++;
		if (witness < t->w_prev)
			t->w_prev = witness;
		break;
	default:
		t->n_bad++;
		if (witness < t->w_bad)
			t->w_bad = witness;
		break;
	}
}

__device__ __forceinline__ void block_triage_merge(struct BlockTriage *t,
						   const struct BlockTriage *m)
{
	if (!m->nonok_bytes)
		return;

	atomicAdd(&t->n_bad, m->n_bad);
	atomicAdd(&t->n_prev, m->n_prev);
	atomicAdd(&t->n_next, m->n_next);
	atomicAdd(&t->n_lapped, m->n_lapped);
	atomicAdd(&t->nonok_bytes, m->nonok_bytes);
	atomicMin(&t->first_nonok, m->first_nonok);
	atomicMax(&t->last_nonok, m->last_nonok);
	atomicMin(&t->w_bad, m->w_bad);
	atomicMin(&t->w_prev, m->w_prev);
	atomicMin(&t->w_lapped, m->w_lapped);
	atomicMin(&t->w_next, m->w_next);
}

/*
 * The stride is the message rounded up to a word, so word k of a message
 * is the partial tail exactly when k == msg_words.  Chunk word indices fit
 * in 32 bits, as the witness packing above already relies on.
 */
__device__ void block_triage_range(
	const struct validation_geometry &g,
	struct validation_lap_deltas d, const uint8_t *data,
	uint32_t lap, uint32_t qp, uint32_t first_slot,
	uint64_t wfirst, uint64_t wlast, bool fresh, struct BlockTriage *t)
{
	const uint32_t spw = (uint32_t)(g.slot_stride / 4);
	struct BlockTriage mine;
	uint64_t w;

	block_triage_reset(&mine);
	for (w = wfirst + threadIdx.x; w <= wlast; w += blockDim.x) {
		uint32_t m = (uint32_t)w / spw;
		uint32_t k = (uint32_t)w - m * spw;
		uint32_t want = chunk_msg_first_word(g, lap, qp, first_slot,
						     m) + g.mul * k;
		uint32_t got = chunk_load((const uint32_t *)data + w, fresh);

		if (k < g.msg_words)
			block_triage_add(&mine,
				validation_classify_word(d, want, got),
				w, got, 4);
		else
			block_triage_add(&mine,
				validation_classify_tail(d, want, got,
							 g.msg_tail),
				w, got & validation_tail_mask(g.msg_tail),
				g.msg_tail);
	}
	block_triage_merge(t, &mine);
}

/* Unpack one witness into the portable tally. */
__device__ __forceinline__ void block_witness_get(
	const struct validation_geometry &g, uint32_t lap, uint32_t qp,
	uint32_t first_slot, unsigned long long packed,
	struct validation_witness *w)
{
	uint64_t spw = g.slot_stride / 4;
	uint64_t widx, m;

	if (packed == BLOCK_WITNESS_NONE)
		return;

	widx = packed >> 32;
	m = widx / spw;

	w->index = widx;
	w->actual = (uint32_t)packed;
	w->expected = chunk_msg_first_word(g, lap, qp, first_slot,
					   (uint32_t)m) +
		      g.mul * (uint32_t)(widx - m * spw);
}

/* Turn the block tally into the struct validation_decide() understands. */
__device__ void block_triage_finish(
	const struct validation_geometry &g, const uint8_t *data,
	uint32_t lap, uint32_t qp, uint32_t first_slot,
	const struct BlockTriage *b, struct validation_triage *t)
{
	validation_triage_init(t);
	t->n_bad = b->n_bad;
	t->n_prev = b->n_prev;
	t->n_next = b->n_next;
	t->n_lapped = b->n_lapped;
	t->nonok_bytes = b->nonok_bytes;

	if (b->first_nonok != ULLONG_MAX) {
		t->first_nonok = b->first_nonok;
		t->last_nonok = b->last_nonok;
	}

	block_witness_get(g, lap, qp, first_slot, b->w_bad, &t->bad);
	block_witness_get(g, lap, qp, first_slot, b->w_prev, &t->prev);
	block_witness_get(g, lap, qp, first_slot, b->w_lapped, &t->lapped);
	block_witness_get(g, lap, qp, first_slot, b->w_next, &t->next);

	/* The words either side of the first bad one, for the misplacement
	 * test.  Only a word of the same message qualifies. */
	if (t->bad.index != UINT64_MAX) {
		uint32_t spw = g.slot_stride / 4;
		uint32_t k = (uint32_t)(t->bad.index % spw);

		if (k + 1 < g.msg_words) {
			t->bad_next_actual = chunk_word_read(g, data,
						t->bad.index + 1);
			t->has_bad_next = 1;
		}
		if (k > 0) {
			t->bad_prev_actual = chunk_word_read(g, data,
						t->bad.index - 1);
			t->has_bad_prev = 1;
		}
	}
}

/* Pop work items, validate data, classify mismatches. */
__device__ void validator_process_work(
	struct ValidationParams params,
	volatile uint64_t *tail_markers,
	const uint8_t *recv_slots_base,
	struct ValidationWorkQueue *work_queue,
	volatile uint32_t *validation_failed,
	volatile uint32_t *monitor_done,
	struct validation_error_info *error_info,
	struct ValidationStats *stats)
{
	const struct validation_geometry &g = params.geom;

	__shared__ struct ValidationWorkItem work;
	__shared__ struct BlockTriage bt;
	__shared__ struct validation_triage chunk_t;
	__shared__ struct validation_triage settle_t;
	__shared__ struct validation_settle settle;
	__shared__ int have_work;
	__shared__ int should_exit;
	__shared__ int stale_work;
	__shared__ int settled;
	__shared__ int real_error;
	__shared__ unsigned long long unverified;

	const uint32_t tid = threadIdx.x;
	const uint64_t chunk_words = (uint64_t)g.ops_per_chunk *
				     (g.slot_stride / 4);

	while (true) {
		/* Thread 0 reads volatile flags into shared memory so ALL threads
		 * see the same value — prevents divergent __syncthreads() deadlock.
		 * monitor_done is read before the pop: once it is set nothing
		 * more is pushed, so an empty queue stays empty. */
		if (tid == 0) {
			uint32_t done = *monitor_done;

			__threadfence();
			should_exit = *validation_failed ? 1 : 0;
			have_work = 0;
			if (!should_exit) {
				have_work = work_queue_try_pop(work_queue, &work) ? 1 : 0;
				should_exit = !have_work && done;
			}
		}
		__syncthreads();

		if (should_exit)
			break;
		if (!have_work) {
			for (volatile int i = 0; i < 1; i++) {}
			continue;
		}

		const uint8_t *chunk_data = recv_slots_base +
			(uint64_t)work.qp_id * g.qp_ring_bytes +
			(uint64_t)work.chunk_id * g.chunk_bytes;
		const uint32_t marker_idx = work.qp_id * g.chunks_per_qp +
					    work.chunk_id;
		const uint32_t first_slot = work.chunk_id * g.ops_per_chunk;
		const uint32_t lap = work.lap;
		const struct validation_lap_deltas deltas =
			validation_lap_deltas_for(&g, lap);

		/* Thread 0 snapshots the marker so all threads take the same branch. */
		if (tid == 0) {
			uint64_t marker_before = *(volatile uint64_t*)&tail_markers[marker_idx];
			stale_work = (marker_before > work.marker_epoch) ? 1 : 0;
			if (stale_work)
				atomicAdd((unsigned long long*)&stats->stale_work_skips, 1);
		}
		__syncthreads();

		if (stale_work)
			continue;

		/* Ensure RDMA PCIe writes are visible before validation */
		__threadfence_system();

		if (tid == 0) {
			unverified = 0;
			real_error = 0;
		}
		__syncthreads();

		if (__syncthreads_or(validate_chunk_portion(g, deltas,
							    chunk_data,
							    lap, work.qp_id,
							    first_slot) > 0)) {
			const uint32_t pred_idx = work.qp_id * g.chunks_per_qp +
				validation_pred_chunk(&g, work.chunk_id);

			if (tid == 0)
				block_triage_reset(&bt);
			__syncthreads();


			block_triage_range(g, deltas, chunk_data, lap,
					   work.qp_id, first_slot,
					   0, chunk_words - 1, false, &bt);
			__syncthreads();

			if (tid == 0) {
				block_triage_finish(g, chunk_data, lap,
						    work.qp_id, first_slot,
						    &bt, &chunk_t);
				validation_triage_init(&settle_t);
				/* Read the marker after the triage: a late
				 * read can only leave a chunk unverified,
				 * never turn corruption into a clean pass. */
				settled = validation_decide(&g, &chunk_t,
					*(volatile uint64_t*)&tail_markers[marker_idx]
						!= work.marker_epoch,
					validation_clock_ns(params, clock64()),
					&settle);
			}
			__syncthreads();

			/*
			 * Data from another pass behind a fired marker: it is
			 * either the sender getting ahead or writes that went
			 * missing, and only re-reading tells those apart.
			 */
			while (!settled) {
				if (tid == 0)
					block_triage_reset(&bt);
				__syncthreads();

				__threadfence_system();
				block_triage_range(g, deltas, chunk_data,
						   lap, work.qp_id,
						   first_slot,
						   chunk_t.first_nonok,
						   chunk_t.last_nonok,
						   true, &bt);
				__syncthreads();

				if (tid == 0) {
					block_triage_finish(g, chunk_data, lap,
							    work.qp_id,
							    first_slot, &bt,
							    &settle_t);
					settled = validation_settle_step(
						&settle_t,
						*(volatile uint64_t*)&tail_markers[marker_idx]
							!= work.marker_epoch,
						validation_pred_reached(&g,
							work.chunk_id,
							work.marker_epoch,
							*(volatile uint64_t*)&tail_markers[pred_idx]),
						0,
						validation_clock_ns(params,
								    clock64()),
						&settle);
				}
				__syncthreads();
			}

			if (tid == 0) {
				if (settle.verdict == VALIDATION_VERDICT_UNVERIFIED) {
					unverified = chunk_t.nonok_bytes;
					atomicAdd((unsigned long long *)&stats->unverified_chunks, 1);
					atomicAdd((unsigned long long *)&stats->unverified_bytes,
						  unverified);
				} else if (settle.verdict == VALIDATION_VERDICT_LATE) {
					atomicAdd((unsigned long long *)&stats->late_writes, 1);
				} else if (settle.verdict == VALIDATION_VERDICT_REAL) {
					real_error = 1;
					if (atomicCAS(
						    (uint32_t *)validation_failed,
						    0u, 2u) == 0u) {
						validation_fill_error(
							&g,
							settle_t.n_bad
								? &settle_t
								: &chunk_t,
							settle.kind,
							settle.age,
							work.qp_id,
							work.chunk_id,
							error_info);
						__threadfence_system();
						atomicExch(
							(uint32_t *)
								validation_failed,
							1u);
					}
					atomicAdd((unsigned long long *)&stats->errors_found, 1);
				}
			}
			__syncthreads();
		}

		if (tid == 0) {
			/* Only the bytes that were read holding the value
			 * this pass wrote count as checked. REAL chunks
			 * contribute neither chunks nor bytes. */
			if (!real_error && !unverified)
				atomicAdd((unsigned long long*)&stats->chunks_validated, 1);
			if (!real_error)
				atomicAdd((unsigned long long*)&stats->bytes_validated,
					  (unsigned long long)g.ops_per_chunk *
					  g.msg_bytes - unverified);
		}
		__syncthreads();
	}
}

/* --- Main kernel entry point (block 0 = monitor, blocks 1..N = validators) --- */
__global__ void validation_kernel(
	struct ValidationParams params,
	volatile uint64_t *tail_markers,
	const uint8_t *recv_slots_base,
	struct ValidationWorkQueue *work_queue,
	uint64_t *marker_last_seen,
	volatile uint32_t *validation_failed,
	volatile uint32_t *should_stop,
	volatile uint32_t *monitor_done,
	struct validation_error_info *error_info,
	struct ValidationStats *stats)
{
	/* Block 0 is the monitor, blocks 1..N are validators */
	if (blockIdx.x == 0) {
		monitor_scan_tails(params.geom, tail_markers, marker_last_seen,
		                   work_queue, validation_failed, should_stop,
		                   monitor_done, stats);
	} else {
		validator_process_work(params, tail_markers, recv_slots_base,
		                       work_queue, validation_failed, monitor_done,
		                       error_info, stats);
	}
}

/* --- Exported Plugin API (loaded via dlsym) --- */

extern "C" const struct perftest_kernel_abi *perftest_kernel_abi(void)
{
	static const struct perftest_kernel_abi abi = {
		PERFTEST_KERNEL_ABI_VERSION,
		(uint32_t)sizeof(struct perftest_kernel_abi),
		(uint32_t)sizeof(struct validation_config),
		(uint32_t)sizeof(struct validation_geometry),
		(uint32_t)sizeof(struct validation_error_info),
		(uint32_t)sizeof(struct ValidationStats),
		VALIDATION_WINDOW_VERSION,
		VALIDATION_CAP_WINDOW,
	};

	return &abi;
}

/* NULL-safe and idempotent; the marker array points into the data buffer
 * and is not ours to free. */
static void free_instance_memory(struct validation_instance *c)
{
	if (c->d_work_slots)        cudaFree(c->d_work_slots);
	if (c->d_work_queue)        cudaFree(c->d_work_queue);
	if (c->d_marker_last_seen)  cudaFree(c->d_marker_last_seen);
	if (c->d_error_info)        cudaFree(c->d_error_info);
	if (c->d_stats)             cudaFree(c->d_stats);
	if (c->d_validation_failed) cudaFree((void *)c->d_validation_failed);
	if (c->d_monitor_done)      cudaFree((void *)c->d_monitor_done);
	if (c->h_should_stop)       cudaFreeHost((void *)c->h_should_stop);
	if (c->stream)              cudaStreamDestroy(c->stream);
}

__global__ static void initialize_work_slots(
	struct ValidationWorkSlot *slots, uint32_t capacity)
{
	uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;

	if (i < capacity) {
		slots[i].sequence = i;
		slots[i].item.marker_epoch = 0;
		slots[i].item.qp_id = 0;
		slots[i].item.chunk_id = 0;
		slots[i].item.lap = 0;
		slots[i].item.reserved = 0;
	}
}

/* Zero all runtime state so a stopped instance can be started again. */
static cudaError_t reset_instance_state(struct validation_instance *c)
{
	struct ValidationWorkQueue q = {};
	cudaError_t err;
	uint32_t init_threads = 256;
	uint32_t init_blocks =
		(c->queue_capacity + init_threads - 1u) / init_threads;

	q.capacity = c->queue_capacity;
	q.mask = c->queue_capacity - 1u;
	q.slots = c->d_work_slots;
	err = cudaMemcpyAsync(c->d_work_queue, &q, sizeof(q),
			      cudaMemcpyHostToDevice, c->stream);
	if (err != cudaSuccess)
		return err;

	initialize_work_slots<<<init_blocks, init_threads, 0, c->stream>>>(
		c->d_work_slots, c->queue_capacity);
	err = cudaGetLastError();
	if (err != cudaSuccess)
		return err;

	err = cudaMemsetAsync(c->d_marker_last_seen, 0,
			      (size_t)c->params.geom.num_qps *
			      c->params.geom.chunks_per_qp * sizeof(uint64_t),
			      c->stream);
	if (err != cudaSuccess)
		return err;
	err = cudaMemsetAsync(c->d_error_info, 0,
			      sizeof(struct validation_error_info), c->stream);
	if (err != cudaSuccess)
		return err;
	err = cudaMemsetAsync(c->d_stats, 0, sizeof(struct ValidationStats),
			      c->stream);
	if (err != cudaSuccess)
		return err;
	err = cudaMemsetAsync((void *)c->d_validation_failed, 0,
			      sizeof(uint32_t), c->stream);
	if (err != cudaSuccess)
		return err;
	err = cudaMemsetAsync((void *)c->d_monitor_done, 0, sizeof(uint32_t),
			      c->stream);
	if (err != cudaSuccess)
		return err;

	*c->h_should_stop = 0;
	return cudaStreamSynchronize(c->stream);
}

static int calculate_launch_shape(const struct validation_geometry *geom,
				  int cuda_device_id,
				  int *threads_out, int *validators_out)
{
	const int candidates[] = { 256, 512, 1024 };
	int max_threads = 0, sm_count = 0;
	int best_threads = 0, best_active = 0, best_score = 0;
	int i, validators, resident_blocks;

	if (cudaDeviceGetAttribute(&max_threads,
				   cudaDevAttrMaxThreadsPerBlock,
				   cuda_device_id) != cudaSuccess ||
	    cudaDeviceGetAttribute(&sm_count,
				   cudaDevAttrMultiProcessorCount,
				   cuda_device_id) != cudaSuccess)
		return -1;

	for (i = 0; i < (int)(sizeof(candidates) / sizeof(candidates[0])); i++) {
		int active = 0;
		int score;

		if (candidates[i] > max_threads)
			continue;
		if (cudaOccupancyMaxActiveBlocksPerMultiprocessor(
			    &active, validation_kernel, candidates[i], 0) !=
		    cudaSuccess || active <= 0)
			continue;
		score = active * candidates[i];
		bool prefer_wide = geom->chunk_bytes >= 1024ULL * 1024;
		bool better_tie = best_threads == 0 ||
			(prefer_wide ? candidates[i] > best_threads
				     : candidates[i] < best_threads);

		if (score > best_score ||
		    (score == best_score && better_tie)) {
			best_score = score;
			best_threads = candidates[i];
			best_active = active;
		}
	}
	if (!best_threads || sm_count <= 0)
		return -1;

	resident_blocks = sm_count * best_active;
	if (resident_blocks < 2)
		return -1;
	/* The grid never exits on its own, so it takes at most half of the
	 * GPU: a loopback peer or another stream may need the other half. */
	validators = (int)geom->num_qps * 2;
	if (validators < 4)
		validators = 4;
	if (validators > VALIDATION_MAX_VALIDATOR_BLOCKS)
		validators = VALIDATION_MAX_VALIDATOR_BLOCKS;
	if (validators > resident_blocks / 2 - 1)
		validators = resident_blocks / 2 - 1;
	if (validators < 1)
		validators = 1;

	*threads_out = best_threads;
	*validators_out = validators;
	return 0;
}

static uint32_t queue_capacity_for(uint32_t total_markers)
{
	uint64_t want = (uint64_t)total_markers * VALIDATION_QUEUE_PER_MARKER;
	uint32_t cap = VALIDATION_QUEUE_MIN_SIZE;

	while (cap < want && cap < VALIDATION_QUEUE_MAX_SIZE)
		cap <<= 1;

	return cap;
}

/* Create one validation run and allocate its GPU memory. */
extern "C" struct validation_instance *validation_create(
	const struct validation_config *cfg, int cuda_device_id)
{
	const struct validation_geometry *geom;
	struct validation_instance *c;
	uint32_t total_markers, capacity;
	cudaError_t err;
	int clock_khz = 0;
	int num_validators;

	if (cfg == NULL || cfg->buffer_base == NULL) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " Error: %s\n",
			validation_strerror(VALIDATION_ERR_NULL_PARAM));
		return NULL;
	}
	geom = &cfg->geom;

	if (geom->chunks_per_qp == 0 ||
	    geom->chunks_per_qp > VALIDATION_MAX_CHUNKS_PER_QP) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error: chunks_per_qp=%u out of range [1, %d]\n",
			geom->chunks_per_qp, VALIDATION_MAX_CHUNKS_PER_QP);
		return NULL;
	}
	if ((uint64_t)geom->num_qps * geom->chunks_per_qp > UINT32_MAX) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " Error: %s\n",
			validation_strerror(VALIDATION_ERR_GEOMETRY));
		return NULL;
	}

	err = cudaSetDevice(cuda_device_id);
	if (err != cudaSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error setting CUDA device %d: %s\n",
			cuda_device_id, cudaGetErrorString(err));
		return NULL;
	}

	c = (struct validation_instance *)calloc(1, sizeof(*c));
	if (!c) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " out of memory\n");
		return NULL;
	}

	c->cuda_device_id = cuda_device_id;
	c->debug_enabled = cfg->debug_enabled;

	c->params.geom = *geom;
	c->params.tail_markers_addr = (uint64_t)cfg->buffer_base +
				      cfg->markers_offset;
	c->params.recv_slots_addr = (uint64_t)cfg->buffer_base +
				    cfg->recv_slots_offset;
	c->params.source_addr = (uint64_t)cfg->buffer_base;
	c->d_tail_markers = (volatile uint64_t *)c->params.tail_markers_addr;

	/* clock64() counts SM clocks, so reading the settle deadlines in
	 * nanoseconds needs the rate.  If the attribute is unavailable,
	 * assume 1 GHz -- the bound only has to be the right order of
	 * magnitude. */
	if (cudaDeviceGetAttribute(&clock_khz, cudaDevAttrClockRate,
				   cuda_device_id) != cudaSuccess || clock_khz <= 0)
		clock_khz = 1000000;
	c->params.clock_khz = (uint32_t)clock_khz;

	if (calculate_launch_shape(geom, cuda_device_id,
				   &c->threads_per_block,
				   &num_validators) != 0) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error: could not derive an occupancy-safe launch shape\n");
		free(c);
		return NULL;
	}
	c->params.num_validator_blocks = num_validators;
	c->num_blocks = 1 + num_validators;

	total_markers = geom->num_qps * geom->chunks_per_qp;
	capacity = queue_capacity_for(total_markers);

	VDBG(c, "%s payload on CUDA device %d: num_qps=%u, msg=%lu,"
	     " stride=%lu, ops/chunk=%u, chunks/qp=%u, dense=%u\n",
	     validation_algorithm_str(
		     (enum validation_algorithm)geom->algorithm),
	     cuda_device_id, geom->num_qps, geom->msg_bytes, geom->slot_stride,
	     geom->ops_per_chunk, geom->chunks_per_qp, geom->dense);
	VDBG(c, "Blocks: 1 monitor + %d validators, %d threads/block,"
	     " queue %u items for %u markers, SM clock %u kHz\n",
	     num_validators, c->threads_per_block, capacity, total_markers,
	     c->params.clock_khz);

	err = cudaMalloc((void **)&c->d_work_queue, sizeof(*c->d_work_queue));
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaMalloc((void **)&c->d_work_slots,
			 (size_t)capacity * sizeof(struct ValidationWorkSlot));
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaMalloc((void **)&c->d_marker_last_seen,
			 (size_t)total_markers * sizeof(uint64_t));
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaMalloc((void **)&c->d_error_info,
			 sizeof(struct validation_error_info));
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaMalloc((void **)&c->d_stats, sizeof(struct ValidationStats));
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaMalloc((void **)&c->d_validation_failed, sizeof(uint32_t));
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaMalloc((void **)&c->d_monitor_done, sizeof(uint32_t));
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaHostAlloc((void **)&c->h_should_stop, sizeof(uint32_t),
			    cudaHostAllocMapped);
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaHostGetDevicePointer((void **)&c->d_should_stop,
				       (void *)c->h_should_stop, 0);
	if (err != cudaSuccess) goto alloc_fail;

	err = cudaStreamCreateWithFlags(&c->stream, cudaStreamNonBlocking);
	if (err != cudaSuccess) goto alloc_fail;

	c->queue_capacity = capacity;
	err = reset_instance_state(c);
	if (err != cudaSuccess) {
		goto alloc_fail;
	}

	VDBG(c, "Instance created successfully\n");
	return c;

alloc_fail:
	fprintf(stderr, VALIDATION_LOG_PREFIX " CUDA allocation failed: %s\n",
		cudaGetErrorString(err));
	free_instance_memory(c);
	free(c);
	return NULL;
}

extern "C" int validation_start(struct validation_instance *c)
{
	cudaError_t err;
	uint8_t *recv_slots_base;

	if (!c)
		return -1;
	if (c->kernel_running) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " Error: %s\n",
			validation_strerror(VALIDATION_ERR_ALREADY_RUNNING));
		return -1;
	}

	err = cudaSetDevice(c->cuda_device_id);
	if (err != cudaSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error setting CUDA device: %s\n",
			cudaGetErrorString(err));
		return -1;
	}

	err = reset_instance_state(c);
	if (err != cudaSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error resetting validation state: %s\n",
			cudaGetErrorString(err));
		return -1;
	}

	recv_slots_base = (uint8_t *)c->params.recv_slots_addr;

	VDBG(c, "Launching kernel with %d blocks (%d threads each)\n",
	     c->num_blocks, c->threads_per_block);
	VDBG(c, "tail_markers: %p, recv_slots: %p, geometry signature 0x%08x\n",
	     (void *)c->d_tail_markers, recv_slots_base,
	     c->params.geom.signature);

	validation_kernel<<<c->num_blocks, c->threads_per_block, 0,
			    c->stream>>>(
		c->params,
		c->d_tail_markers,
		recv_slots_base,
		c->d_work_queue,
		c->d_marker_last_seen,
		c->d_validation_failed,
		c->d_should_stop,
		c->d_monitor_done,
		c->d_error_info,
		c->d_stats);

	err = cudaGetLastError();
	if (err != cudaSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error launching kernel: %s\n",
			cudaGetErrorString(err));
		return -1;
	}

	c->kernel_running = 1;
	VDBG(c, "Kernel launched successfully\n");
	return 0;
}

extern "C" int validation_stop(struct validation_instance *c)
{
	struct ValidationStats s;
	cudaError_t err;

	if (!c || !c->kernel_running)
		return 0;

	VDBG(c, "Stopping kernel...\n");
	*c->h_should_stop = 1;

	err = cudaStreamSynchronize(c->stream);
	if (err != cudaSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error waiting for kernel: %s\n",
			cudaGetErrorString(err));
		return -1;
	}

	c->kernel_running = 0;

	if (c->debug_enabled &&
	    cudaMemcpy(&s, c->d_stats, sizeof(s),
		       cudaMemcpyDeviceToHost) == cudaSuccess)
		VDBG(c, "Final stats: chunks=%lu, bytes=%lu, errors=%lu,"
		     " detections=%lu, skips=%lu, queue_full=%lu,"
		     " stale_work=%lu, unverified=%lu/%lu, late=%lu\n",
		     s.chunks_validated, s.bytes_validated, s.errors_found,
		     s.monitor_detections, s.skipped_steps,
		     s.queue_full_drops, s.stale_work_skips,
		     s.unverified_chunks, s.unverified_bytes,
		     s.late_writes);

	return 0;
}

extern "C" int validation_get_stats(struct validation_instance *c,
				    struct ValidationStats *out)
{
	if (!c || !out ||
	    cudaMemcpy(out, c->d_stats, sizeof(*out),
		       cudaMemcpyDeviceToHost) != cudaSuccess)
		return -1;
	return 0;
}

extern "C" int validation_get_error(struct validation_instance *c,
				    struct validation_error_info *out)
{
	if (!c || !out ||
	    cudaMemcpy(out, c->d_error_info, sizeof(*out),
		       cudaMemcpyDeviceToHost) != cudaSuccess)
		return -1;
	return 0;
}

extern "C" void validation_destroy(struct validation_instance *c)
{
	int debug;

	if (!c)
		return;
	debug = c->debug_enabled;

	if (c->kernel_running && validation_stop(c) != 0) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Refusing to free memory while the kernel may run\n");
		return;
	}

	free_instance_memory(c);
	free(c);

	if (debug)
		printf(VALIDATION_LOG_PREFIX
		       " Instance destroyed, all memory freed\n");
}

extern "C" int validation_is_running(struct validation_instance *c)
{
	return c && c->kernel_running;
}

/* --- GPU page touch (--gpu_touch feature, ensures pages are resident for RDMA) --- */

#define GPU_TOUCH_STEP 4096

__global__ void cuda_touch_pages(volatile uint8_t *c, int size,
                                 volatile int *stop_flag, int is_infinite)
{
	do {
		for (int iter = 0; iter < size; iter += GPU_TOUCH_STEP)
			c[iter] = 0;
	} while (is_infinite && !*stop_flag);
}

extern "C" int touch_gpu_pages(uint8_t *addr, int buf_size,
                               int is_infinite, volatile int **stop_flag)
{
	cuda_touch_pages<<<1, 1>>>(addr, buf_size, *stop_flag, is_infinite);
	cudaError_t err = cudaGetLastError();
	if (err != cudaSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " GPU touch kernel launch error: %s\n",
		        cudaGetErrorString(err));
		return -1;
	}
	return 0;
}

extern "C" int init_gpu_stop_flag(volatile int **stop_flag)
{
	cudaError_t ret = cudaMallocManaged((void **)stop_flag, sizeof(int));
	if (ret != cudaSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " Failed to allocate stop flag: %s\n",
		        cudaGetErrorString(ret));
		return -1;
	}
	**stop_flag = 0;
	return 0;
}

