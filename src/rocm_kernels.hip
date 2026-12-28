/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Copyright 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * HIP validation kernels for perftest ROCm memory.
 *
 * A port of src/cuda_kernels.cu, kept deliberately close to it: same
 * monitor/validator split, same lock-free work queue, same fast scan and
 * block triage, same exported entry points (prefixed rocm_kernel_ because
 * these are linked into libperftest.a rather than dlopen'd from a plugin
 * .so, and must not collide when both backends are enabled). The kernel's
 * types and error codes are its own, declared in rocm_kernels.h, so the
 * CUDA plugin's ABI can change without touching this. Everything that
 * decides what a word should hold and what a mismatch means is
 * validation_common.h's, shared with the host and CUDA validators.
 *
 * Divergences from the CUDA original are only where CUDA semantics do not
 * exist on AMD, and each is marked PORT: below. The important one is warp
 * width -- the CUDA code assumes 32 lanes, AMD wavefronts are 32 or 64 --
 * which is a correctness issue, not a tuning one.
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <hip/hip_runtime.h>

#include "validation_common.h"
#include "rocm_kernels.h"

/*
 * PORT: a real backoff in the poll loops.
 *
 * The CUDA original spins tightly -- its idle hint is an empty
 * `for (volatile int i = 0; i < 1; i++) {}`, which costs a few cycles and
 * never yields. That is fine on hardware that preempts waves. It is not fine
 * everywhere: a device that runs a wave until it blocks will never retire a
 * tight poll loop, so the kernel cannot observe should_stop and the host
 * hangs in hipDeviceSynchronize() forever. s_sleep yields the wave for a
 * short interval and costs nothing on real silicon.
 */
#define PORT_POLL_BACKOFF() __builtin_amdgcn_s_sleep(1)

/*
 * PORT: scoped atomics in place of the CUDA original's volatile idiom.
 *
 * The CUDA code polls through `*(volatile T *)p` and orders with
 * __threadfence[_system](). volatile is not a synchronisation primitive: it
 * constrains the compiler for one access and says nothing about which agents
 * the access must be coherent with. It works on NVIDIA because the emitted
 * loads happen to bypass cache, not because the language promises it.
 *
 * HIP can state the scope exactly, and on AMD the scope is what selects which
 * cache levels are bypassed and invalidated -- so being explicit is both more
 * honest and cheaper than the uniform __threadfence_system() it replaces.
 * Two scopes are in play:
 *
 *   SYSTEM  the tail markers and receive slots, written by the NIC's DMA, and
 *           should_stop and validation_failed, shared with the host.
 *   AGENT   the work queue, which only this kernel's own blocks touch.
 *
 * The queue handoff is a release/acquire pair on the slot's sequence number:
 * the producer's release publishes the item fields written before it, and
 * the consumer's acquire makes them visible. That ordering is what the bare
 * __threadfence() calls around the sequence were standing in for.
 */
#define PORT_LOAD_SYSTEM(p) \
	__hip_atomic_load((p), __ATOMIC_RELAXED, __HIP_MEMORY_SCOPE_SYSTEM)
#define PORT_ACQUIRE_SYSTEM(p) \
	__hip_atomic_load((p), __ATOMIC_ACQUIRE, __HIP_MEMORY_SCOPE_SYSTEM)
#define PORT_LOAD_AGENT(p) \
	__hip_atomic_load((p), __ATOMIC_RELAXED, __HIP_MEMORY_SCOPE_AGENT)
#define PORT_ACQUIRE_AGENT(p) \
	__hip_atomic_load((p), __ATOMIC_ACQUIRE, __HIP_MEMORY_SCOPE_AGENT)
#define PORT_RELEASE_AGENT(p, v) \
	__hip_atomic_store((p), (v), __ATOMIC_RELEASE, __HIP_MEMORY_SCOPE_AGENT)

/*
 * PORT: the settle deadlines are counted in re-read passes, not read from a
 * clock.
 *
 * The CUDA original converts clock64() to nanoseconds with the device's
 * clock-rate attribute. HIP has clock64(), but what it counts and how fast
 * differs across AMD generations, and a functional simulator need not
 * advance it at all -- a deadline that never arrives is a kernel that never
 * exits. Every pass of the settle loop backs off and re-reads the unsettled
 * words, so charging each pass a nominal interval gives the shared
 * decide/settle logic a clock that always moves forward. The bounds it
 * enforces only have to be the right order of magnitude.
 */
#define PORT_SETTLE_PASS_NS 1000ULL

#define VDBG(c, fmt, ...) \
	do { if ((c)->debug_enabled) \
		printf(VALIDATION_LOG_PREFIX " " fmt, ##__VA_ARGS__); \
	} while (0)

/*
 * One validation run. Allocated per instance and handed back as an opaque
 * pointer, so nothing here is process-global.
 */
struct rocm_validation_instance {
	/* Device memory */
	uint64_t *d_tail_markers;		/* into the data buffer, not owned */
	uint64_t *d_marker_last_seen;		/* [num_qps * chunks_per_qp] */
	struct RocmValidationWorkQueue *d_work_queue;
	struct RocmValidationWorkSlot *d_work_slots;
	struct validation_error_info *d_error_info;
	struct RocmValidationStats *d_stats;
	uint32_t *d_validation_failed;
	uint32_t *d_monitor_done;

	/* Managed memory: the host raises it while the kernel runs */
	volatile uint32_t *d_should_stop;

	/* Host image of the empty queue, copied down on every start */
	struct RocmValidationWorkSlot *h_work_slots;

	hipStream_t stream;		/* the kernel never ends on its own, so
					 * nothing may queue behind it */
	struct RocmValidationParams params;

	int kernel_running;
	int num_blocks;			/* 1 monitor + N validators */
	int threads_per_block;
	uint32_t queue_capacity;
	int device_id;
	int debug_enabled;
};

/* --- Error Handling --- */

extern "C" const char *rocm_kernel_validation_strerror(int err)
{
	switch (err) {
		case ROCM_VALIDATION_OK:
			return "Success";
		case ROCM_VALIDATION_ERR_NULL_PARAM:
			return "NULL parameter passed";
		case ROCM_VALIDATION_ERR_DEVICE:
			return "Failed to set GPU device";
		case ROCM_VALIDATION_ERR_ALLOC:
			return "GPU allocation failed";
		case ROCM_VALIDATION_ERR_MEMSET:
			return "Failed to initialise validation state";
		case ROCM_VALIDATION_ERR_ALREADY_RUNNING:
			return "Kernel already running";
		case ROCM_VALIDATION_ERR_LAUNCH:
			return "Kernel launch failed";
		case ROCM_VALIDATION_ERR_SYNC:
			return "Device synchronization failed";
		case ROCM_VALIDATION_ERR_NOT_RUNNING:
			return "Kernel not running";
		case ROCM_VALIDATION_ERR_GEOMETRY:
			return "Geometry outside the supported range";
		default:
			return "Unknown error";
	}
}

/* --- Lock-free work queue (monitor threads produce, validator blocks consume) --- */

/* Push a work item without advancing head on queue-full failure. */
__device__ bool work_queue_push(struct RocmValidationWorkQueue *queue,
                                uint32_t qp_id,
                                uint16_t chunk_id,
                                uint8_t lap,
                                uint64_t marker_epoch)
{
	unsigned long long position;
	struct RocmValidationWorkSlot *slot;

	while (true) {
		unsigned long long sequence;
		long long difference;

		position = PORT_LOAD_AGENT(&queue->head);
		slot = &queue->slots[position & queue->mask];
		sequence = PORT_ACQUIRE_AGENT(&slot->sequence);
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

	/* Release: publishes the item fields written above to the consumer. */
	PORT_RELEASE_AGENT(&slot->sequence, (uint64_t)(position + 1ULL));

	return true;
}

/* Non-blocking pop (returns false on empty). */
__device__ bool work_queue_try_pop(struct RocmValidationWorkQueue *queue,
                                   struct RocmValidationWorkItem *item_out)
{
	unsigned long long position;
	struct RocmValidationWorkSlot *slot;

	while (true) {
		unsigned long long sequence;
		long long difference;

		position = PORT_LOAD_AGENT(&queue->tail);
		slot = &queue->slots[position & queue->mask];
		/* Acquire: pairs with the producer's release, so the item
		 * fields read below are the ones it published. */
		sequence = PORT_ACQUIRE_AGENT(&slot->sequence);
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

	item_out->marker_epoch = PORT_LOAD_AGENT(&slot->item.marker_epoch);
	item_out->qp_id = PORT_LOAD_AGENT(&slot->item.qp_id);
	item_out->chunk_id = PORT_LOAD_AGENT(&slot->item.chunk_id);
	item_out->lap = PORT_LOAD_AGENT(&slot->item.lap);
	item_out->reserved = 0;

	PORT_RELEASE_AGENT(&slot->sequence,
			   (uint64_t)(position + queue->capacity));
	return true;
}

/* --- Monitor block: scan tail markers, push work items to queue --- */

__device__ void monitor_scan_tails(
	const struct validation_geometry &g,
	uint64_t *tail_markers,
	uint64_t *marker_last_seen,
	struct RocmValidationWorkQueue *work_queue,
	uint32_t *validation_failed,
	volatile uint32_t *should_stop,
	uint32_t *monitor_done,
	struct RocmValidationStats *stats)
{
	__shared__ uint32_t flags;
	uint32_t tid = threadIdx.x;
	uint32_t num_threads = blockDim.x;
	uint32_t chunks_per_qp = g.chunks_per_qp;
	uint32_t total_tails = g.num_qps * chunks_per_qp;
	uint32_t scan_passes = 0;
	uint32_t last;

	/*
	 * Thread 0 reads the flags into shared memory so every thread takes
	 * the same branch. The pass that sees should_stop is the last one, and
	 * pushes everything it finds: the validators stop once monitor_done is
	 * set and the queue is empty.
	 */
	do {
		if (tid == 0)
			flags = PORT_LOAD_SYSTEM(validation_failed) ? 2u :
				(PORT_LOAD_SYSTEM(should_stop) ? 1u : 0u);
		__syncthreads();
		last = flags;
		if (last > 1u)
			break;

		if (!last)
			PORT_POLL_BACKOFF();

		if (tid == 0 && (++scan_passes & 0x3FF) == 0)
			atomicAdd((unsigned long long*)&stats->markers_scanned,
			          (unsigned long long)total_tails * 1024ULL);

		for (uint32_t i = tid; i < total_tails; i += num_threads) {
			/*
			 * Acquire at system scope: seeing this marker is what
			 * makes the payload the NIC DMA'd beneath it visible.
			 * The CUDA original expressed that as a volatile read
			 * followed by __threadfence_system(); the acquire is
			 * the same ordering, attached to the load that needs it.
			 */
			uint64_t marker_value = PORT_ACQUIRE_SYSTEM(&tail_markers[i]);
			uint64_t last_seen = marker_last_seen[i];

			if (marker_value == 0 || marker_value <= last_seen)
				continue;

			uint32_t qp_id = i / chunks_per_qp;
			uint32_t chunk_id = i % chunks_per_qp;

			atomicAdd((unsigned long long*)&stats->monitor_detections, 1);

			uint8_t lap = (uint8_t)validation_marker_lap(&g, marker_value);
			bool pushed;

			do {
				pushed = work_queue_push(work_queue, qp_id,
							 (uint16_t)chunk_id,
							 lap, marker_value);
				if (!pushed && last)
					PORT_POLL_BACKOFF();
			} while (!pushed && last &&
				 !PORT_LOAD_SYSTEM(validation_failed));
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

	if (tid == 0)
		PORT_RELEASE_AGENT(monitor_done, 1u);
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
 * PORT: the CUDA original picks between __ldcg and __ldcv, which choose a
 * cache level by name. HIP states the scope instead. The first scan of a
 * chunk follows a system-scope acquire of its marker, which is what orders
 * the NIC's writes ahead of it, so a plain load is enough there. A re-read
 * is waiting for a specific word to change under it and is made at system
 * scope, which is both the fence and the uncached fetch.
 */
__device__ __forceinline__ uint32_t chunk_load(const uint32_t *p, bool fresh)
{
	return fresh ? PORT_LOAD_SYSTEM((uint32_t *)p) : *p;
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

	return chunk_load((const uint32_t *)(data + m * g.slot_stride) + k,
			  true);
}

/*
 * Fast path.  Returns the number of words in this thread's stripe that are
 * not what they should be; the caller only cares whether the block total is
 * zero.
 *
 * Dense chunks are scanned as one ramp.  Otherwise the messages are walked
 * in a uniform outer loop: a message wide enough to occupy the whole block
 * gets the whole block, narrower ones get a wavefront each, so neither case
 * leaves lanes idle.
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
		const uint32_t *w = (const uint32_t *)data;
		const uint64_t nwords = g.chunk_bytes / 4;
		uint32_t first = chunk_msg_first_word(g, lap, qp, first_slot, 0);

		for (uint64_t i = tid; i < nwords; i += nthreads)
			errors += (w[i] != (uint32_t)(first + g.mul * (uint32_t)i));

		return errors;
	}

	if (g.msg_words >= nthreads) {
		/* Block per message. */
		for (uint32_t m = 0; m < g.ops_per_chunk; m++) {
			const uint32_t *msg =
				(const uint32_t *)(data + (uint64_t)m * g.slot_stride);
			uint32_t first = chunk_msg_first_word(g, lap, qp,
							      first_slot, m);

			for (uint32_t k = tid; k < g.msg_words; k += nthreads)
				errors += (msg[k] != (uint32_t)(first + g.mul * k));

			if (g.msg_tail && tid == 0)
				errors += (validation_classify_tail(d,
						first + g.mul * g.msg_words,
						msg[g.msg_words],
						g.msg_tail) != VALIDATION_WORD_OK);
		}
		return errors;
	}

	/*
	 * Wavefront per message.
	 *
	 * PORT: the CUDA original uses a literal 32-lane warp (tid & 31,
	 * tid >> 5). An AMD wavefront is 64 lanes on CDNA and 32 on RDNA, so
	 * a literal 32 would hand two messages to one wavefront and leave
	 * half the messages unscanned. The launch shape guarantees the block
	 * is a whole number of wavefronts.
	 */
	{
		const uint32_t lane = tid % warpSize;
		const uint32_t warp = tid / warpSize;
		const uint32_t nwarps = nthreads / warpSize;

		for (uint32_t m = warp; m < g.ops_per_chunk; m += nwarps) {
			const uint32_t *msg =
				(const uint32_t *)(data + (uint64_t)m * g.slot_stride);
			uint32_t first = chunk_msg_first_word(g, lap, qp,
							      first_slot, m);

			for (uint32_t k = lane; k < g.msg_words; k += warpSize)
				errors += (msg[k] != (uint32_t)(first + g.mul * k));

			if (g.msg_tail && lane == 0)
				errors += (validation_classify_tail(d,
						first + g.mul * g.msg_words,
						msg[g.msg_words],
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
	const struct RocmValidationParams &params,
	uint64_t *tail_markers,
	const uint8_t *recv_slots_base,
	struct RocmValidationWorkQueue *work_queue,
	uint32_t *validation_failed,
	uint32_t *monitor_done,
	struct validation_error_info *error_info,
	struct RocmValidationStats *stats)
{
	const struct validation_geometry &g = params.geom;

	__shared__ struct RocmValidationWorkItem work;
	__shared__ struct BlockTriage bt;
	__shared__ struct validation_triage chunk_t;
	__shared__ struct validation_triage settle_t;
	__shared__ struct validation_settle settle;
	__shared__ uint64_t settle_ns;
	__shared__ uint32_t scan_errors;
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
		/* Thread 0 reads the flags into shared memory so ALL threads
		 * see the same value — prevents divergent __syncthreads() deadlock.
		 * monitor_done is read before the pop: once it is set nothing
		 * more is pushed, so an empty queue stays empty. */
		if (tid == 0) {
			uint32_t done = PORT_ACQUIRE_AGENT(monitor_done);

			should_exit = PORT_LOAD_SYSTEM(validation_failed) ? 1 : 0;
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
			PORT_POLL_BACKOFF();
			continue;
		}

		const uint8_t *chunk_data = recv_slots_base +
			(uint64_t)work.qp_id * g.qp_ring_bytes +
			(uint64_t)work.chunk_id * g.chunk_bytes;
		const uint32_t marker_idx = work.qp_id * g.chunks_per_qp +
					    work.chunk_id;
		const uint32_t first_slot = work.chunk_id * g.ops_per_chunk;
		/* The injected fault: one chunk is held to the lap after the
		 * one its marker names, which no amount of waiting excuses. */
		const uint32_t lap = (params.fault && marker_idx == 0)
			? ((work.lap + 1u) & g.lap_mask) : work.lap;
		const struct validation_lap_deltas deltas =
			validation_lap_deltas_for(&g, lap);

		/* Thread 0 snapshots the marker so all threads take the same branch. */
		if (tid == 0) {
			uint64_t marker_before =
				PORT_ACQUIRE_SYSTEM(&tail_markers[marker_idx]);
			stale_work = (marker_before > work.marker_epoch) ? 1 : 0;
			if (stale_work)
				atomicAdd((unsigned long long*)&stats->stale_work_skips, 1);
			unverified = 0;
			real_error = 0;
			scan_errors = 0;
		}
		__syncthreads();

		if (stale_work)
			continue;

		/*
		 * No fence here: thread 0's acquire on marker_before above
		 * already ordered the NIC's payload writes ahead of this
		 * block's reads, and the __syncthreads() propagated that to
		 * every thread.
		 *
		 * PORT: the CUDA original folds the per-thread results with
		 * __syncthreads_or(), which HIP does not have; a shared flag
		 * and a barrier say the same thing.
		 */
		if (validate_chunk_portion(g, deltas, chunk_data, lap,
					   work.qp_id, first_slot) > 0)
			atomicOr(&scan_errors, 1u);
		__syncthreads();

		if (scan_errors) {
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
				settle_ns = 0;
				/* Read the marker after the triage: a late
				 * read can only leave a chunk unverified,
				 * never turn corruption into a clean pass. */
				settled = validation_decide(&g, &chunk_t,
					PORT_LOAD_SYSTEM(&tail_markers[marker_idx])
						!= work.marker_epoch,
					settle_ns, &settle);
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

				PORT_POLL_BACKOFF();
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
					settle_ns += PORT_SETTLE_PASS_NS;
					settled = validation_settle_step(
						&settle_t,
						PORT_LOAD_SYSTEM(&tail_markers[marker_idx])
							!= work.marker_epoch,
						validation_pred_reached(&g,
							work.chunk_id,
							work.marker_epoch,
							PORT_LOAD_SYSTEM(&tail_markers[pred_idx])),
						0, settle_ns, &settle);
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
					/* 2 while the record is being written,
					 * 1 once it is complete. */
					if (atomicCAS(validation_failed, 0u, 2u) == 0u) {
						validation_fill_error(
							&g,
							settle_t.n_bad ? &settle_t
								       : &chunk_t,
							settle.kind, settle.age,
							work.qp_id, work.chunk_id,
							error_info);
						atomicExch(validation_failed, 1u);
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
	struct RocmValidationParams params,
	uint64_t *tail_markers,
	const uint8_t *recv_slots_base,
	struct RocmValidationWorkQueue *work_queue,
	uint64_t *marker_last_seen,
	uint32_t *validation_failed,
	volatile uint32_t *should_stop,
	uint32_t *monitor_done,
	struct validation_error_info *error_info,
	struct RocmValidationStats *stats)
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

/* --- Host API --- */

/*
 * NULL-safe and idempotent; the marker array points into the data buffer
 * and is not ours to free.
 *
 * The results are discarded deliberately, and the casts say so: this runs on
 * the teardown path, where every caller goes on to report a failure that is
 * already more specific than "a free failed". hipcc marks the HIP entry
 * points nodiscard, which nvcc does not.
 */
static void free_instance_memory(struct rocm_validation_instance *c)
{
	if (c->d_work_slots)        (void)hipFree(c->d_work_slots);
	if (c->d_work_queue)        (void)hipFree(c->d_work_queue);
	if (c->d_marker_last_seen)  (void)hipFree(c->d_marker_last_seen);
	if (c->d_error_info)        (void)hipFree(c->d_error_info);
	if (c->d_stats)             (void)hipFree(c->d_stats);
	if (c->d_validation_failed) (void)hipFree(c->d_validation_failed);
	if (c->d_monitor_done)      (void)hipFree(c->d_monitor_done);
	if (c->d_should_stop)       (void)hipFree((void *)c->d_should_stop);
	if (c->stream)              (void)hipStreamDestroy(c->stream);
	free(c->h_work_slots);
}

/*
 * Zero all runtime state so a stopped instance can be started again.
 *
 * Unlike the frees above these results do matter: a reset that silently
 * failed would leave a previous run's markers, stats or error record in place
 * and the validator would report them as this run's.
 */
static hipError_t reset_instance_state(struct rocm_validation_instance *c)
{
	struct RocmValidationWorkQueue q;
	hipError_t err, sync_err;

	memset(&q, 0, sizeof(q));
	q.capacity = c->queue_capacity;
	q.mask = c->queue_capacity - 1u;
	q.slots = c->d_work_slots;

	/*
	 * On the instance's stream, not the default one: that stream is
	 * non-blocking, so nothing orders the kernel launched on it after a
	 * default-stream copy or memset, and the monitor could start on state
	 * that is not yet zero. Wait for all of it even after a failure, since
	 * q lives on this stack.
	 */
	err = hipMemcpyAsync(c->d_work_queue, &q, sizeof(q),
			     hipMemcpyHostToDevice, c->stream);
	if (err == hipSuccess)
		err = hipMemcpyAsync(c->d_work_slots, c->h_work_slots,
				     (size_t)c->queue_capacity *
				     sizeof(struct RocmValidationWorkSlot),
				     hipMemcpyHostToDevice, c->stream);
	if (err == hipSuccess)
		err = hipMemsetAsync(c->d_marker_last_seen, 0,
				     (size_t)c->params.geom.num_qps *
				     c->params.geom.chunks_per_qp *
				     sizeof(uint64_t), c->stream);
	if (err == hipSuccess)
		err = hipMemsetAsync(c->d_error_info, 0,
				     sizeof(struct validation_error_info),
				     c->stream);
	if (err == hipSuccess)
		err = hipMemsetAsync(c->d_stats, 0,
				     sizeof(struct RocmValidationStats),
				     c->stream);
	if (err == hipSuccess)
		err = hipMemsetAsync(c->d_validation_failed, 0,
				     sizeof(uint32_t), c->stream);
	if (err == hipSuccess)
		err = hipMemsetAsync(c->d_monitor_done, 0, sizeof(uint32_t),
				     c->stream);

	sync_err = hipStreamSynchronize(c->stream);
	if (err == hipSuccess)
		err = sync_err;
	if (err != hipSuccess)
		return err;

	*c->d_should_stop = 0;
	return hipSuccess;
}

/*
 * Pick the launch shape, honouring the overrides when non-zero.
 *
 * PORT: the overrides have no CUDA counterpart. The default geometry is the
 * one thing about this design that does not carry across devices unchanged:
 * a discrete GPU retires it trivially and a functional simulator may not
 * retire it at all. Nothing about the algorithm changes with a smaller
 * launch, so making it settable keeps one implementation for both.
 */
static int calculate_launch_shape(const struct validation_geometry *geom,
				  int device_id, int blocks_override,
				  int threads_override,
				  int *threads_out, int *blocks_out)
{
	hipDeviceProp_t prop;
	hipError_t err;
	int threads, validators, active = 0;

	err = hipGetDeviceProperties(&prop, device_id);
	if (err != hipSuccess || prop.warpSize <= 0) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error reading GPU properties: %s\n",
			hipGetErrorString(err));
		return ROCM_VALIDATION_ERR_DEVICE;
	}

	threads = threads_override > 0 ? threads_override
				       : ROCM_VALIDATION_THREADS_PER_BLOCK;
	if (threads_override <= 0) {
		if (threads > prop.maxThreadsPerBlock)
			threads = prop.maxThreadsPerBlock;
		threads -= threads % prop.warpSize;
	}

	/*
	 * The wavefront-per-message scan hands whole wavefronts to messages,
	 * so a partial one would leave some of a message's words unread.
	 */
	if (threads < prop.warpSize || threads % prop.warpSize != 0 ||
	    threads > prop.maxThreadsPerBlock) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error: %d threads per block requested; need a multiple of the"
			" wavefront size (%d), at most %d\n",
			threads, prop.warpSize, prop.maxThreadsPerBlock);
		return ROCM_VALIDATION_ERR_GEOMETRY;
	}

	if (blocks_override > 0) {
		/* Block 0 is the monitor, so fewer than two blocks launches
		 * no validator and the run would check nothing. */
		if (blocks_override < 2) {
			fprintf(stderr, VALIDATION_LOG_PREFIX
				" Error: %d block(s) requested; need the monitor"
				" plus at least one validator\n", blocks_override);
			return ROCM_VALIDATION_ERR_GEOMETRY;
		}
		*threads_out = threads;
		*blocks_out = blocks_override;
		return ROCM_VALIDATION_OK;
	}

	validators = (int)geom->num_qps * 2;
	if (validators < 4)
		validators = 4;
	if (validators > ROCM_VALIDATION_MAX_VALIDATOR_BLOCKS)
		validators = ROCM_VALIDATION_MAX_VALIDATOR_BLOCKS;

	/* The grid never exits on its own, so it takes at most half of the
	 * GPU: a loopback peer or another stream may need the other half.
	 * Best effort -- a device that cannot answer keeps the default. */
	if (hipOccupancyMaxActiveBlocksPerMultiprocessor(
		    &active, validation_kernel, threads, 0) == hipSuccess &&
	    active > 0 && prop.multiProcessorCount > 0) {
		int resident = prop.multiProcessorCount * active;

		if (validators > resident / 2 - 1)
			validators = resident / 2 - 1;
	}
	if (validators < 1)
		validators = 1;

	*threads_out = threads;
	*blocks_out = 1 + validators;
	return ROCM_VALIDATION_OK;
}

static uint32_t queue_capacity_for(uint32_t total_markers)
{
	uint64_t want = (uint64_t)total_markers * ROCM_VALIDATION_QUEUE_PER_MARKER;
	uint32_t cap = ROCM_VALIDATION_QUEUE_MIN_SIZE;

	while (cap < want && cap < ROCM_VALIDATION_QUEUE_MAX_SIZE)
		cap <<= 1;

	return cap;
}

/* Create one validation run and allocate its GPU memory. */
extern "C" int rocm_kernel_validation_create(
	const struct validation_config *cfg, int device_id, int num_blocks,
	int threads_per_block, int fault,
	struct rocm_validation_instance **out)
{
	const struct validation_geometry *geom;
	struct rocm_validation_instance *c;
	uint32_t total_markers, capacity, i;
	hipError_t err;
	int rc;

	if (!cfg || !cfg->buffer_base || !out)
		return ROCM_VALIDATION_ERR_NULL_PARAM;
	*out = NULL;
	geom = &cfg->geom;

	if (geom->chunks_per_qp == 0 ||
	    geom->chunks_per_qp > VALIDATION_MAX_CHUNKS_PER_QP ||
	    (uint64_t)geom->num_qps * geom->chunks_per_qp > UINT32_MAX)
		return ROCM_VALIDATION_ERR_GEOMETRY;

	err = hipSetDevice(device_id);
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error setting GPU device %d: %s\n",
			device_id, hipGetErrorString(err));
		return ROCM_VALIDATION_ERR_DEVICE;
	}

	c = (struct rocm_validation_instance *)calloc(1, sizeof(*c));
	if (!c)
		return ROCM_VALIDATION_ERR_ALLOC;

	c->device_id = device_id;
	c->debug_enabled = cfg->debug_enabled;

	c->params.geom = *geom;
	c->params.tail_markers_addr = (uint64_t)cfg->buffer_base +
				      cfg->markers_offset;
	c->params.recv_slots_addr = (uint64_t)cfg->buffer_base +
				    cfg->recv_slots_offset;
	c->params.fault = fault ? 1u : 0u;
	c->d_tail_markers = (uint64_t *)c->params.tail_markers_addr;

	rc = calculate_launch_shape(geom, device_id, num_blocks,
				    threads_per_block, &c->threads_per_block,
				    &c->num_blocks);
	if (rc != ROCM_VALIDATION_OK) {
		free(c);
		return rc;
	}

	total_markers = geom->num_qps * geom->chunks_per_qp;
	capacity = queue_capacity_for(total_markers);
	c->queue_capacity = capacity;

	VDBG(c, "%s payload on GPU device %d: num_qps=%u, msg=%lu,"
	     " stride=%lu, ops/chunk=%u, chunks/qp=%u, dense=%u\n",
	     validation_algorithm_str(
		     (enum validation_algorithm)geom->algorithm),
	     device_id, geom->num_qps, (unsigned long)geom->msg_bytes,
	     (unsigned long)geom->slot_stride,
	     geom->ops_per_chunk, geom->chunks_per_qp, geom->dense);
	VDBG(c, "Blocks: 1 monitor + %d validators, %d threads/block,"
	     " queue %u items for %u markers\n",
	     c->num_blocks - 1, c->threads_per_block, capacity, total_markers);

	c->h_work_slots = (struct RocmValidationWorkSlot *)
		calloc(capacity, sizeof(*c->h_work_slots));
	if (!c->h_work_slots) {
		free(c);
		return ROCM_VALIDATION_ERR_ALLOC;
	}
	for (i = 0; i < capacity; i++)
		c->h_work_slots[i].sequence = i;

	err = hipMalloc((void **)&c->d_work_queue, sizeof(*c->d_work_queue));
	if (err != hipSuccess) goto alloc_fail;

	err = hipMalloc((void **)&c->d_work_slots,
			(size_t)capacity * sizeof(struct RocmValidationWorkSlot));
	if (err != hipSuccess) goto alloc_fail;

	err = hipMalloc((void **)&c->d_marker_last_seen,
			(size_t)total_markers * sizeof(uint64_t));
	if (err != hipSuccess) goto alloc_fail;

	err = hipMalloc((void **)&c->d_error_info,
			sizeof(struct validation_error_info));
	if (err != hipSuccess) goto alloc_fail;

	err = hipMalloc((void **)&c->d_stats, sizeof(struct RocmValidationStats));
	if (err != hipSuccess) goto alloc_fail;

	err = hipMalloc((void **)&c->d_validation_failed, sizeof(uint32_t));
	if (err != hipSuccess) goto alloc_fail;

	err = hipMalloc((void **)&c->d_monitor_done, sizeof(uint32_t));
	if (err != hipSuccess) goto alloc_fail;

	err = hipMallocManaged((void **)&c->d_should_stop, sizeof(uint32_t));
	if (err != hipSuccess) goto alloc_fail;

	err = hipStreamCreateWithFlags(&c->stream, hipStreamNonBlocking);
	if (err != hipSuccess) goto alloc_fail;

	err = reset_instance_state(c);
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Failed to initialise validation state: %s\n",
			hipGetErrorString(err));
		free_instance_memory(c);
		free(c);
		return ROCM_VALIDATION_ERR_MEMSET;
	}

	VDBG(c, "Instance created successfully\n");
	*out = c;
	return ROCM_VALIDATION_OK;

alloc_fail:
	fprintf(stderr, VALIDATION_LOG_PREFIX " GPU allocation failed: %s\n",
		hipGetErrorString(err));
	free_instance_memory(c);
	free(c);
	return ROCM_VALIDATION_ERR_ALLOC;
}

extern "C" int rocm_kernel_validation_start(struct rocm_validation_instance *c)
{
	hipError_t err;
	uint8_t *recv_slots_base;

	if (!c)
		return ROCM_VALIDATION_ERR_NULL_PARAM;
	if (c->kernel_running)
		return ROCM_VALIDATION_ERR_ALREADY_RUNNING;

	err = hipSetDevice(c->device_id);
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error setting GPU device: %s\n",
			hipGetErrorString(err));
		return ROCM_VALIDATION_ERR_DEVICE;
	}

	err = reset_instance_state(c);
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error resetting validation state: %s\n",
			hipGetErrorString(err));
		return ROCM_VALIDATION_ERR_MEMSET;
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

	err = hipGetLastError();
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error launching kernel: %s\n",
			hipGetErrorString(err));
		return ROCM_VALIDATION_ERR_LAUNCH;
	}

	c->kernel_running = 1;
	VDBG(c, "Kernel launched successfully\n");
	return ROCM_VALIDATION_OK;
}

extern "C" int rocm_kernel_validation_stop(struct rocm_validation_instance *c)
{
	hipError_t err;

	if (!c || !c->kernel_running)
		return ROCM_VALIDATION_OK;

	VDBG(c, "Stopping kernel...\n");
	*c->d_should_stop = 1;

	err = hipStreamSynchronize(c->stream);
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Error waiting for kernel: %s\n",
			hipGetErrorString(err));
		return ROCM_VALIDATION_ERR_SYNC;
	}

	c->kernel_running = 0;
	return ROCM_VALIDATION_OK;
}

/*
 * A discarded result in the two getters below would be reported as zeroed
 * stats or a zeroed error record, which is the wrong direction to guess in.
 */
extern "C" int rocm_kernel_validation_get_stats(
	struct rocm_validation_instance *c, struct RocmValidationStats *out)
{
	if (!c || !out ||
	    hipMemcpy(out, c->d_stats, sizeof(*out),
		      hipMemcpyDeviceToHost) != hipSuccess)
		return -1;
	return 0;
}

extern "C" int rocm_kernel_validation_get_error(
	struct rocm_validation_instance *c, struct validation_error_info *out)
{
	if (!c || !out ||
	    hipMemcpy(out, c->d_error_info, sizeof(*out),
		      hipMemcpyDeviceToHost) != hipSuccess)
		return -1;
	return 0;
}

extern "C" int rocm_kernel_validation_destroy(struct rocm_validation_instance *c)
{
	int debug;

	if (!c)
		return ROCM_VALIDATION_OK;
	debug = c->debug_enabled;

	if (c->kernel_running &&
	    rocm_kernel_validation_stop(c) != ROCM_VALIDATION_OK) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" Refusing to free memory while the kernel may run\n");
		return ROCM_VALIDATION_ERR_SYNC;
	}

	free_instance_memory(c);
	free(c);

	if (debug)
		printf(VALIDATION_LOG_PREFIX
		       " Instance destroyed, all memory freed\n");
	return ROCM_VALIDATION_OK;
}

extern "C" int rocm_kernel_validation_is_running(
	struct rocm_validation_instance *c)
{
	return c && c->kernel_running;
}

/* --- GPU page touch (--gpu_touch feature, ensures pages are resident for RDMA) --- */

#define GPU_TOUCH_STEP 4096

__global__ void rocm_touch_pages_kernel(volatile uint8_t *c, int size,
                                 volatile int *stop_flag, int is_infinite)
{
	do {
		for (int iter = 0; iter < size; iter += GPU_TOUCH_STEP)
			c[iter] = 0;
	} while (is_infinite && !*stop_flag);
}

extern "C" int rocm_touch_gpu_pages(uint8_t *addr, int buf_size,
                               int is_infinite, volatile int **stop_flag)
{
	rocm_touch_pages_kernel<<<1, 1>>>(addr, buf_size, *stop_flag, is_infinite);
	hipError_t err = hipGetLastError();
	if (err != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " GPU touch kernel launch error: %s\n",
		        hipGetErrorString(err));
		return -1;
	}
	return 0;
}

extern "C" int rocm_init_gpu_stop_flag(volatile int **stop_flag)
{
	hipError_t ret = hipMallocManaged((void **)stop_flag, sizeof(int));
	if (ret != hipSuccess) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " Failed to allocate stop flag: %s\n",
		        hipGetErrorString(ret));
		return -1;
	}
	**stop_flag = 0;
	return 0;
}

/*
 * Has no CUDA counterpart: the CUDA plugin answers this question by whether
 * libperftest_kernels.so dlopen'd at all. These kernels are linked in
 * unconditionally, so rocm_validation.c needs a runtime probe instead.
 */
extern "C" int rocm_kernels_available(void)
{
	int count = 0;

	return (hipGetDeviceCount(&count) == hipSuccess && count > 0) ? 1 : 0;
}
