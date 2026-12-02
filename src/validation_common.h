/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * The portable core of perftest data validation.
 *
 * Everything both backends must agree on lives here: the negotiated
 * protocol, the buffer geometry and layout, what the bytes on the wire are
 * supposed to contain, how a mismatch is classified, and how the one
 * reported error is described.  The host backend (host_validation.c) and the
 * GPU backend (cuda_kernels.cu) add only the machinery for running it.
 *
 * Pure C: no CUDA, no pthreads, no SIMD, no libc beyond <string.h>.  Safe to
 * include from .c, .cu and .h files.
 *
 * Sections, in order:
 *
 *   1. Protocol: algorithms, capabilities and the fixed-width wire record
 *   2. Geometry and layout, with checked arithmetic
 *   3. The sliding-window sequence
 *   4. Geometry entry point
 *   5. Scanning and triage
 *   6. Verdicts and error reporting
 */

#ifndef VALIDATION_COMMON_H
#define VALIDATION_COMMON_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Portable inline qualifier: works in C (.c), CUDA (.cu), and HIP (.hip) files.
 */
#ifndef VALIDATION_INLINE
#if defined(__CUDACC__) || defined(__HIPCC__)
#define VALIDATION_INLINE __host__ __device__ static inline
#else
#define VALIDATION_INLINE static inline
#endif
#endif

/*
 * Unified log prefix for diagnostic output from both backends.  User-facing
 * result lines (PASSED/FAILED) use their own format and are unaffected.
 */
#define VALIDATION_LOG_PREFIX  "[DATA_VALIDATION]"

/* ======================================================================
 * 1. Protocol
 * ====================================================================== */

/*
 * The payload algorithms perftest knows how to speak.
 *
 * WINDOW is the only one.  Value 1 was the rotating 0x01/0x02/0x03 payload
 * of earlier perftest versions; it is retired and must never be reused, so
 * that a record from such a peer can still be recognised for what it is.
 */
enum validation_algorithm {
	VALIDATION_ALGO_NONE    = 0,
	VALIDATION_ALGO_WINDOW  = 2   /* sliding window over a counting ramp */
};

/* Bit 0 is retired with algorithm 1 above and must never be reused. */
#define VALIDATION_CAP_WINDOW   (1u << 1)

/* What this build can speak. */
#define VALIDATION_CAPS_LOCAL  (VALIDATION_CAP_WINDOW)

/*
 * Independent of the perftest package version.  Bump this whenever the window
 * payload, marker protocol, classification/accounting semantics, or another
 * mechanism detail changes in a way that two peers must not mix.  It is part
 * of the geometry signature, so a mixed-protocol pair fails loudly instead
 * of reporting corruption.
 *
 * 1: initial sliding window, window = lap*(slots_per_qp+num_qps)+slot+qp
 * 2: collision-free window indexing (see section 3)
 * 3: fixed lap delta, chosen for maximum bit distance (see section 3)
 */
#define VALIDATION_WINDOW_VERSION  3u

/*
 * Words are defined to sit in memory in the host's native byte order, which
 * makes the arithmetic ramp a ramp in memory too and so keeps the vector
 * scan a single compare per word.  The order is therefore part of the
 * contract: it goes into the signature, and a mixed-endian pair is rejected
 * during negotiation rather than drowning in false corruption reports.
 */
#define VALIDATION_BYTE_ORDER_LE 1u
#define VALIDATION_BYTE_ORDER_BE 2u

VALIDATION_INLINE uint32_t validation_byte_order(void)
{
	const uint32_t probe = 1u;
	uint8_t first;

	memcpy(&first, &probe, 1);
	return first ? VALIDATION_BYTE_ORDER_LE : VALIDATION_BYTE_ORDER_BE;
}

/*
 * The capability record the two peers exchange during parameter
 * negotiation.  Fixed width and fixed field order: it is a wire structure,
 * so it is serialised big-endian field by field rather than memcpy'd, and
 * its size is asserted at compile time.
 */
#define VALIDATION_WIRE_MAGIC  0x44564331u  /* "DVC1" */
#define VALIDATION_WIRE_BYTES  32

struct validation_wire_caps {
	uint32_t magic;          /* VALIDATION_WIRE_MAGIC */
	uint32_t caps;           /* VALIDATION_CAP_* bitmap */
	uint32_t window_version; /* VALIDATION_WINDOW_VERSION */
	uint32_t byte_order;     /* VALIDATION_BYTE_ORDER_* */
	uint32_t algorithm;      /* enum validation_algorithm this peer resolved */
	uint32_t signature;      /* geometry signature for that algorithm */
	uint32_t reserved1;      /* must be zero */
	uint32_t reserved2;      /* must be zero */
};

typedef char validation_wire_caps_size_check[
	sizeof(struct validation_wire_caps) == VALIDATION_WIRE_BYTES ? 1 : -1];

VALIDATION_INLINE void validation_wire_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

VALIDATION_INLINE uint32_t validation_wire_get32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

VALIDATION_INLINE void
validation_caps_encode(const struct validation_wire_caps *in,
		       uint8_t out[VALIDATION_WIRE_BYTES])
{
	validation_wire_put32(out +  0, in->magic);
	validation_wire_put32(out +  4, in->caps);
	validation_wire_put32(out +  8, in->window_version);
	validation_wire_put32(out + 12, in->byte_order);
	validation_wire_put32(out + 16, in->algorithm);
	validation_wire_put32(out + 20, in->signature);
	validation_wire_put32(out + 24, in->reserved1);
	validation_wire_put32(out + 28, in->reserved2);
}

VALIDATION_INLINE void
validation_caps_decode(const uint8_t in[VALIDATION_WIRE_BYTES],
		       struct validation_wire_caps *out)
{
	out->magic          = validation_wire_get32(in +  0);
	out->caps           = validation_wire_get32(in +  4);
	out->window_version = validation_wire_get32(in +  8);
	out->byte_order     = validation_wire_get32(in + 12);
	out->algorithm      = validation_wire_get32(in + 16);
	out->signature      = validation_wire_get32(in + 20);
	out->reserved1      = validation_wire_get32(in + 24);
	out->reserved2      = validation_wire_get32(in + 28);
}

/* --- capability resolution ---------------------------------------------- */

/*
 * Why a run was refused.  Every one of these is reported before any buffer
 * is allocated or any QP is created, so a refusal costs nothing and cannot
 * be confused with a data error.
 */
enum validation_resolve_status {
	VALIDATION_RESOLVE_OK = 0,
	VALIDATION_RESOLVE_PEER_TOO_OLD,
	VALIDATION_RESOLVE_NO_COMMON_ALGO,
	VALIDATION_RESOLVE_BAD_RECORD,
	VALIDATION_RESOLVE_VERSION_MISMATCH,
	VALIDATION_RESOLVE_BYTE_ORDER,
	VALIDATION_RESOLVE_ALGO_DISAGREE,
	VALIDATION_RESOLVE_SIGNATURE
};

/*
 * The one sentence every refusal of an older peer ends with.  Both the
 * version check and the missing-record check reach it, so they have to say
 * the same thing.
 */
#define VALIDATION_INCOMPATIBLE_MSG \
	"data validation in this perftest is not compatible with earlier" \
	" perftest versions; both peers must advertise the same validation" \
	" protocol"

VALIDATION_INLINE const char *
validation_resolve_status_str(enum validation_resolve_status s)
{
	switch (s) {
	case VALIDATION_RESOLVE_OK:
		return "compatible";
	case VALIDATION_RESOLVE_PEER_TOO_OLD:
		return VALIDATION_INCOMPATIBLE_MSG;
	case VALIDATION_RESOLVE_NO_COMMON_ALGO:
		return "the peer supports no validation payload this build can speak";
	case VALIDATION_RESOLVE_BAD_RECORD:
		return "the peer sent a malformed validation capability record";
	case VALIDATION_RESOLVE_VERSION_MISMATCH:
		return "the peer implements a different version of the validation"
		       " payload";
	case VALIDATION_RESOLVE_BYTE_ORDER:
		return "the peers have different byte order, which the validation"
		       " payload does not cross";
	case VALIDATION_RESOLVE_ALGO_DISAGREE:
		return "the peers selected different validation payloads";
	case VALIDATION_RESOLVE_SIGNATURE:
		return "the peer derived a different validation geometry;"
		       " both sides must use the same -s, -t, -q and verb";
	default:
		return "unknown";
	}
}

/*
 * Verify an exchanged pair of records.  Both sides run this on the same two
 * records and so reach the same verdict, which is what makes a refusal
 * symmetric rather than a hang.
 */
VALIDATION_INLINE enum validation_resolve_status
validation_check_peer_caps(const struct validation_wire_caps *local,
			   const struct validation_wire_caps *peer)
{
	if (peer->magic != VALIDATION_WIRE_MAGIC ||
	    peer->reserved1 != 0 || peer->reserved2 != 0)
		return VALIDATION_RESOLVE_BAD_RECORD;

	if (peer->byte_order != local->byte_order)
		return VALIDATION_RESOLVE_BYTE_ORDER;

	if ((local->caps & peer->caps & VALIDATION_CAP_WINDOW) == 0)
		return VALIDATION_RESOLVE_NO_COMMON_ALGO;

	if (peer->window_version != local->window_version)
		return VALIDATION_RESOLVE_VERSION_MISMATCH;

	/* A peer that advertises the payload but resolved nothing gave up for
	 * a reason of its own; it is not going to run either way. */
	if (local->algorithm == VALIDATION_ALGO_NONE ||
	    peer->algorithm == VALIDATION_ALGO_NONE)
		return VALIDATION_RESOLVE_NO_COMMON_ALGO;

	if (peer->algorithm != local->algorithm)
		return VALIDATION_RESOLVE_ALGO_DISAGREE;

	if (peer->signature != local->signature)
		return VALIDATION_RESOLVE_SIGNATURE;

	return VALIDATION_RESOLVE_OK;
}

/* ======================================================================
 * 2. Geometry and layout
 * ====================================================================== */

/*
 * Maximum ring depth per QP.  The actual depth is derived; both backends
 * must respect this bound for buffer sizing and array allocation.
 */
#define VALIDATION_MAX_CHUNKS_PER_QP  65535

/* Target time before the sender can reuse a QP's receive ring.  The local
 * requirement is scaled up when one validator covers several QPs, then both
 * peers negotiate the larger requirement before allocating memory. */
#define VALIDATION_RING_TARGET_NS  (1ULL * 1000 * 1000)

/* Chunk sizing bounds: a chunk is the unit one marker announces. */
#define VALIDATION_MIN_CHUNK_BYTES  (64ULL * 1024)
#define VALIDATION_MAX_CHUNK_BYTES  (8ULL * 1024 * 1024)

/* Laps before a slot's content repeats.  Four, so that "one lap ahead" and
 * "two laps behind" can never encode the same way, and a power of two so
 * the lap is a mask of the marker rather than a division.  The mask is on
 * the scan hot path, so the second property is checked, not trusted. */
#define VALIDATION_WINDOW_LAPS   4

typedef char validation_laps_must_be_a_power_of_two[
	((VALIDATION_WINDOW_LAPS & (VALIDATION_WINDOW_LAPS - 1)) == 0)
	? 1 : -1];

/*
 * How long to wait for a write the marker says has landed but which PCIe
 * relaxed ordering may still be delivering.  Reordering delays a write by
 * microseconds at most, so this leaves ample head-room, and it is only ever
 * paid on the rare mismatch that shows data from another pass.
 *
 * The wait restarts from here every time the number of unresolved words
 * drops, because a chunk arriving in pieces is making progress and deserves
 * more time; VALIDATION_SETTLE_MAX_NS is the point at which it stops being
 * given, so a sender rewriting the chunk cannot hold a validator forever.
 */
#define VALIDATION_LATE_WRITE_NS   100000ULL
#define VALIDATION_SETTLE_MAX_NS   1000000ULL

/*
 * Source-region budgets.
 *
 * Making every (lap, qp, slot) read a distinct window is what lets a
 * misplaced write be named rather than guessed at, and it costs one distinct
 * source word per triple.  Two layouts are derived from that (section 3):
 * the dense one, which keeps a whole chunk a single contiguous ramp and so
 * can be scanned in one pass, and the compact one, which spends one word per
 * window and is scanned message by message.
 *
 * Dense is used when it fits DENSE_SOURCE_BYTES.  Beyond that the compact
 * layout is used, and a geometry whose window-offset overhead exceeds
 * MAX_SOURCE_BYTES (beyond the single message length) even compactly is
 * rejected: a blind spot in misplacement detection is not an acceptable way
 * to save memory.
 */
#define VALIDATION_DENSE_SOURCE_BYTES (64ULL * 1024 * 1024)
#define VALIDATION_MAX_SOURCE_BYTES  (512ULL * 1024 * 1024)

/*
 * Everything about where bytes live and what they should contain.  Derived
 * once on each peer from -s / -t / -q / verb; the peers then compare
 * `signature`, so a disagreement aborts the run instead of being reported
 * as corruption.
 */
struct validation_geometry {
	uint32_t algorithm;	/* enum validation_algorithm: always WINDOW,
				 * and in the signature so that a future one
				 * cannot be mistaken for this */

	uint64_t msg_bytes;	/* -s: bytes per WR, unchanged on the wire */
	uint64_t slot_stride;	/* ring spacing: msg_bytes rounded up to 4 */
	uint64_t chunk_bytes;	/* ops_per_chunk * slot_stride */
	uint64_t qp_ring_bytes;	/* slots_per_qp * slot_stride */
	uint64_t source_bytes;	/* the source region at buffer offset 0 */

	uint32_t ops_per_chunk;	/* messages between marker firings */
	uint32_t chunks_per_qp;	/* ring depth */
	uint32_t slots_per_qp;	/* ops_per_chunk * chunks_per_qp */
	uint32_t num_qps;

	uint32_t msg_words;	/* msg_bytes / 4 */
	uint32_t msg_tail;	/* msg_bytes % 4: bytes compared under a mask */
	uint32_t source_words;	/* source_bytes / 4 */

	uint32_t laps;		/* laps before a slot's content repeats */
	uint32_t lap_mask;	/* laps - 1: laps is a power of two */

	/*
	 * Source window indexing, in words.  A window start is
	 *
	 *   lap*lap_step + (qp/qp_per_band)*band_step
	 *                + (qp%qp_per_band)*qp_step + slot*slot_step
	 *
	 * which is injective in (lap, qp, slot) by construction; see
	 * validation_geometry_init().
	 */
	uint32_t src_lap_step;
	uint32_t src_band_step;
	uint32_t src_qp_step;
	uint32_t src_slot_step;
	uint32_t src_qp_per_band;

	uint32_t mul;		/* odd multiplier of the counting ramp */
	uint32_t mul_inv;	/* mul^-1 mod 2^32: decodes a word to an offset */
	uint32_t lap_delta;	/* word step between consecutive laps of a slot */

	uint32_t dense;		/* a chunk is one contiguous ramp */
	uint32_t signature;	/* hash of everything above that both peers
				 * must agree on */
};

/* --- small helpers ------------------------------------------------------ */

VALIDATION_INLINE uint64_t validation_round_up4(uint64_t v)
{
	return (v + 3u) & ~(uint64_t)3u;
}

VALIDATION_INLINE uint32_t validation_popcount32(uint32_t v)
{
	uint32_t n = 0;

	while (v) {
		v &= v - 1u;
		n++;
	}
	return n;
}

/* --- how far apart two words are ---------------------------------------- */

/* Larger than any distance a 32-bit word can have. */
#define VALIDATION_DISTANCE_INF  64u

/*
 * The fewest bits a corruption would have to flip to turn some word into
 * that word plus `step`: min over x of popcount(x ^ (x + step)), counted
 * over the `bits` bits a comparison actually looks at.
 *
 * popcount(step) is not that number.  Adding a step flips a carry chain,
 * not the set bits of the step, and the chain is usually shorter.  Walking
 * the bits bottom-up, the step bit plus the carry coming in is either 0 or
 * 2 -- the two words agree at that bit and the outgoing carry is forced --
 * or 1, in which case they differ, which costs one flip, and the outgoing
 * carry can be either, because x is free there.  The cheapest path through
 * that choice is the answer.  A carry out of the top bit is dropped: the
 * arithmetic is modulo 2^bits.
 *
 * `high` takes the top `bits` bits of a 32-bit word instead of the bottom
 * ones, which is where a partial-word tail sits on a big-endian host.  The
 * carry arriving into them is then free whenever the bits below hold any of
 * the step at all, which is why a big-endian tail is worth one bit less.
 */
VALIDATION_INLINE uint32_t
validation_step_distance(uint32_t step, uint32_t bits, int high)
{
	uint32_t cost[2];
	uint32_t i;

	if (bits == 0u || bits > 32u)
		return 0;

	cost[0] = 0;
	cost[1] = VALIDATION_DISTANCE_INF;

	if (high) {
		uint32_t below = 32u - bits;

		if (below && (step & ((1u << below) - 1u)) != 0u)
			cost[1] = 0;
		step >>= below;
	}

	for (i = 0; i < bits; i++) {
		uint32_t s = (step >> i) & 1u;
		uint32_t next[2];
		uint32_t c;

		next[0] = VALIDATION_DISTANCE_INF;
		next[1] = VALIDATION_DISTANCE_INF;

		for (c = 0; c < 2u; c++) {
			uint32_t sum = s + c;
			uint32_t have = cost[c];

			if (have >= VALIDATION_DISTANCE_INF)
				continue;

			if (sum == 0u) {
				if (have < next[0])
					next[0] = have;
			} else if (sum == 2u) {
				if (have < next[1])
					next[1] = have;
			} else {
				if (have + 1u < next[0])
					next[0] = have + 1u;
				if (have + 1u < next[1])
					next[1] = have + 1u;
			}
		}

		cost[0] = next[0];
		cost[1] = next[1];
	}

	return cost[0] < cost[1] ? cost[0] : cost[1];
}

/*
 * The weakest of the steps a word is compared against.  Every lap of a
 * position other than the expected one is one, two or three lap deltas
 * away, so this is what a corruption would have to get right to be excused
 * as another pass's data.
 */
VALIDATION_INLINE uint32_t
validation_lap_distance(uint32_t lap_delta, uint32_t laps, uint32_t bits,
			int high)
{
	uint32_t worst = VALIDATION_DISTANCE_INF;
	uint32_t k;

	for (k = 1u; k < laps; k++) {
		uint32_t d = validation_step_distance(lap_delta * k, bits,
						      high);

		if (d < worst)
			worst = d;
	}

	return worst;
}

/* Inverse of an odd 32-bit value, by Newton iteration: x <- x * (2 - a*x)
 * doubles the number of correct bits, and x = a is already correct mod 8. */
VALIDATION_INLINE uint32_t validation_odd_inverse(uint32_t a)
{
	uint32_t x = a;
	int i;

	for (i = 0; i < 4; i++)
		x *= 2u - a * x;

	return x;
}

/* Checked multiplication: 0 on success, -1 on overflow. */
VALIDATION_INLINE int validation_safe_mul_u64(uint64_t a, uint64_t b,
					      uint64_t *result)
{
	if (a != 0 && b > UINT64_MAX / a)
		return -1;
	*result = a * b;
	return 0;
}

/* Checked 32-bit multiply-accumulate used while sizing the source region. */
VALIDATION_INLINE int validation_safe_mac_u32(uint32_t a, uint32_t b,
					      uint32_t *acc)
{
	uint64_t prod = (uint64_t)a * b;
	uint64_t sum = prod + *acc;

	if (sum > UINT32_MAX)
		return -1;
	*acc = (uint32_t)sum;
	return 0;
}

/* --- chunk sizing and ring depth ---------------------------------------- */

/*
 * Derive ops_per_chunk (operations between marker firings) from the slot
 * stride and tx_depth.  Takes the stride rather than the message size so
 * the resulting chunk really is the byte size it is aiming for even when
 * the message size had to be padded up to a word boundary.
 */
VALIDATION_INLINE uint32_t
derive_validation_chunk_size(uint64_t slot_stride, uint32_t tx_depth)
{
	uint64_t raw_chunk_bytes;
	uint32_t vcs = tx_depth;

	if (validation_safe_mul_u64(slot_stride, tx_depth,
				    &raw_chunk_bytes) != 0)
		raw_chunk_bytes = UINT64_MAX;

	if (raw_chunk_bytes < VALIDATION_MIN_CHUNK_BYTES && slot_stride > 0) {
		uint32_t needed = (uint32_t)
			((VALIDATION_MIN_CHUNK_BYTES + slot_stride - 1) / slot_stride);
		vcs = ((needed + tx_depth - 1) / tx_depth) * tx_depth;
	} else if (raw_chunk_bytes > VALIDATION_MAX_CHUNK_BYTES && slot_stride > 0) {
		uint32_t target = (uint32_t)(VALIDATION_MAX_CHUNK_BYTES / slot_stride);

		if (target >= tx_depth)
			vcs = (target / tx_depth) * tx_depth;
		else
			vcs = target > 0 ? target : 1;
	}
	return vcs;
}

/*
 * Derive chunks_per_qp (ring depth).  Smaller chunks mean the sender wraps
 * faster and so needs a deeper ring.  Capped at the array bound.
 */
VALIDATION_INLINE int
derive_validation_chunks_per_qp(uint64_t chunk_bytes,
				int num_qps, int is_read)
{
	int base;

	if (chunk_bytes < 128 * 1024)
		base = 12;
	else if (chunk_bytes < 512 * 1024)
		base = 10;
	else if (chunk_bytes < 2 * 1024 * 1024)
		base = 8;
	else if (chunk_bytes < 8 * 1024 * 1024)
		base = 6;
	else
		base = 4;

	if (num_qps <= 2)
		base *= 2;
	else if (num_qps <= 4)
		base = (base * 3) / 2;

	if (is_read)
		base = (base * 3) / 2;

	if (base > VALIDATION_MAX_CHUNKS_PER_QP)
		base = VALIDATION_MAX_CHUNKS_PER_QP;

	return base;
}

/* ceil(rate_per_second * ns / 1e9), avoiding an overflowing intermediate. */
VALIDATION_INLINE uint64_t
validation_rate_for_ns(uint64_t rate_per_second, uint64_t ns)
{
	uint64_t rate_hi = rate_per_second / 1000000000ULL;
	uint64_t rate_lo = rate_per_second % 1000000000ULL;
	uint64_t ns_hi = ns / 1000000000ULL;
	uint64_t ns_lo = ns % 1000000000ULL;
	uint64_t result;

	if (validation_safe_mul_u64(rate_per_second, ns_hi, &result) != 0)
		return UINT64_MAX;
	if (rate_hi && ns_lo > (UINT64_MAX - result) / rate_hi)
		return UINT64_MAX;
	result += rate_hi * ns_lo;
	if (rate_lo && ns_lo > UINT64_MAX / rate_lo)
		return UINT64_MAX;
	if (UINT64_MAX - result < (rate_lo * ns_lo) / 1000000000ULL)
		return UINT64_MAX;
	result += (rate_lo * ns_lo) / 1000000000ULL;
	if ((rate_lo * ns_lo) % 1000000000ULL) {
		if (result == UINT64_MAX)
			return UINT64_MAX;
		result++;
	}
	return result;
}

/*
 * Framing every message carries on the wire besides its payload, at least
 * (headers, CRCs, inter-frame gap).  Low on purpose: underestimating it can
 * only make the ring deeper than it needs to be.
 */
#define VALIDATION_WIRE_HEADER_BYTES  64u

/*
 * Minimum ring depth for a target reuse interval.
 *
 * link_bits_per_second is the aggregate local port rate.  Each QP is assigned
 * an equal share for sizing; if fewer validators than QPs are available, the
 * target interval is multiplied by the number of QPs each validator covers.
 * The static policy remains a floor for low-rate/small configurations, and
 * the array bound a ceiling.
 */
VALIDATION_INLINE int
validation_required_chunks_per_qp(const struct validation_geometry *g,
				   int is_read, uint64_t link_bits_per_second,
				   uint32_t validator_count,
				   uint64_t target_reuse_ns,
				   uint32_t *chunks_out)
{
	uint64_t ring_bps, bytes_per_second, target_ns, bytes_needed, needed;
	uint32_t sharing, base;

	if (!g || !g->chunk_bytes || !g->num_qps || !validator_count ||
	    !chunks_out || !link_bits_per_second || !target_reuse_ns)
		return -1;

	sharing = (g->num_qps + validator_count - 1u) / validator_count;
	if (sharing == 0 ||
	    validation_safe_mul_u64(target_reuse_ns, sharing,
				    &target_ns) != 0)
		return -1;

	/* The ring fills at the link's message rate times the slot stride,
	 * which for small messages is far below the link rate. */
	ring_bps = link_bits_per_second /
		   (g->msg_bytes + VALIDATION_WIRE_HEADER_BYTES) * g->slot_stride;
	bytes_per_second =
		(ring_bps + (8ULL * g->num_qps - 1u)) / (8ULL * g->num_qps);
	bytes_needed = validation_rate_for_ns(bytes_per_second, target_ns);
	if (bytes_needed == UINT64_MAX ||
	    bytes_needed > UINT64_MAX - (g->chunk_bytes - 1u))
		return -1;

	needed = (bytes_needed + g->chunk_bytes - 1u) / g->chunk_bytes;
	base = (uint32_t)derive_validation_chunks_per_qp(
		g->chunk_bytes, (int)g->num_qps, is_read);
	if (needed < base)
		needed = base;
	if (needed > VALIDATION_MAX_CHUNKS_PER_QP)
		needed = VALIDATION_MAX_CHUNKS_PER_QP;

	*chunks_out = (uint32_t)needed;
	return 0;
}

/* --- buffer layout ------------------------------------------------------ */

#define VALIDATION_CACHE_LINE_ALIGN(x)  (((x) + 63) & ~63ULL)

/* Checked addition: 0 on success, -1 on overflow. */
VALIDATION_INLINE int validation_safe_add_u64(uint64_t a, uint64_t b,
					      uint64_t *result)
{
	if (b > UINT64_MAX - a)
		return -1;
	*result = a + b;
	return 0;
}

/* Checked VALIDATION_CACHE_LINE_ALIGN(base + len). */
VALIDATION_INLINE int validation_safe_align64(uint64_t base, uint64_t len,
					      uint64_t *result)
{
	if (validation_safe_add_u64(base, len, result) != 0 ||
	    *result > UINT64_MAX - 63)
		return -1;
	*result = VALIDATION_CACHE_LINE_ALIGN(*result);
	return 0;
}

/*
 * One registered buffer, laid out as
 *
 *   [ source ][ markers ][ receive ring ][ atomic returns ]
 *
 * The source sits at offset 0 so a READ peer can advertise the buffer base
 * as the region it serves, and so the sender's source cursor is just an
 * offset from the buffer start.  Both algorithms use this layout; they
 * differ only in how big the source is and what it holds.
 */
struct validation_buffer_layout {
	uint64_t total_size;
	uint64_t source_size;
	uint64_t markers_offset;
	uint64_t recv_slots_offset;
	uint64_t atomic_returns_offset;
	uint64_t markers_size;
	uint64_t recv_slots_size;
	uint64_t atomic_returns_size;
};

VALIDATION_INLINE int
compute_validation_layout(const struct validation_geometry *g,
			  int is_read_mode,
			  struct validation_buffer_layout *out)
{
	uint64_t total_chunks;

	if (!out || !g || g->msg_bytes == 0 || g->num_qps == 0 ||
	    g->chunks_per_qp == 0)
		return -1;

	memset(out, 0, sizeof(*out));

	total_chunks = (uint64_t)g->num_qps * g->chunks_per_qp;

	out->source_size = g->source_bytes;
	out->markers_size = total_chunks * sizeof(uint64_t);

	if (validation_safe_mul_u64(g->qp_ring_bytes, g->num_qps,
				    &out->recv_slots_size) != 0)
		return -1;

	out->atomic_returns_size = is_read_mode
		? total_chunks * sizeof(uint64_t)
		: (uint64_t)g->num_qps * sizeof(uint64_t);

	if (validation_safe_align64(out->source_size, 0,
				    &out->markers_offset) != 0 ||
	    validation_safe_align64(out->markers_offset, out->markers_size,
				    &out->recv_slots_offset) != 0 ||
	    validation_safe_align64(out->recv_slots_offset,
				    out->recv_slots_size,
				    &out->atomic_returns_offset) != 0 ||
	    validation_safe_add_u64(out->atomic_returns_offset,
				    out->atomic_returns_size,
				    &out->total_size) != 0)
		return -1;

	return 0;
}

/*
 * Configuration bundle handed to a backend's init.  Placement and idle
 * policy are not in here: production has exactly one of each, chosen by the
 * backend itself.  Backends that need the total buffer size (e.g. a staged
 * host-copy fallback) can derive it via compute_validation_layout(&cfg->geom,
 * cfg->validation_mode == VALIDATION_MODE_READ, &layout).
 */
/* Which side validates, which decides where the markers live and whether a
 * failed scan is worth re-reading. */
enum validation_mode {
	VALIDATION_MODE_WRITE,  /* Receiver validates incoming WRITEs */
	VALIDATION_MODE_READ    /* Initiator validates data it READ */
};

struct validation_config {
	void *buffer_base;
	struct validation_geometry geom;
	uint64_t markers_offset;
	uint64_t recv_slots_offset;
	int validation_mode;
	int debug_enabled;
	int numa_node;
};

/* ======================================================================
 * 3. The sliding-window sequence
 * ====================================================================== */

/*
 * The source region holds one long ramp of 32-bit words,
 *
 *	source_word[j] = (j + 1) * mul		(mod 2^32, mul odd)
 *
 * and every message is sent from a different offset into it.  Because mul is
 * odd, j -> (j+1)*mul is a bijection on 32 bits, so distinct source offsets
 * always hold distinct words, no word is ever zero, and a word can be
 * decoded back to the offset it came from.
 *
 * The offset for a message is its window:
 *
 *	window(lap, qp, slot) = lap*lap_step + (qp/qpb)*band_step
 *			      + (qp%qpb)*qp_step + slot*slot_step
 *
 * Two layouts are derived from the message size.
 *
 * Dense (slot_stride <= 64 and word-aligned).  slot_step is the message
 * width itself, so the slots of a chunk are adjacent in the source and the
 * whole chunk is one unbroken ramp that a single vector pass can check.  The
 * other two dimensions then have to fit in the stride's own residues:
 * qp_step is one word and qpb = slot_stride/4 QPs share a band, with
 * band_step a full slot span.  Each (qp%qpb, slot) pair lands on a distinct
 * word because qp%qpb < slot_step, and each (lap, qp/qpb) pair gets its own
 * band, so the map is injective.
 *
 * Compact (everything else).  slot_step is one word, qp_step a full slot
 * span and lap_step a full QP span, which is injective trivially and costs
 * one word per window.  Messages are then checked one at a time, which for
 * anything above 64 bytes is what the dense layout did anyway.
 *
 * This gives four properties the rotating-pattern payload of earlier
 * perftest versions could not:
 *
 *   - memory that was never written cannot look valid, because no valid
 *     word is zero;
 *   - a word that landed in the wrong place decodes to the source offset it
 *     really came from, which names the bug;
 *   - data left over from the previous lap differs from the current lap by
 *     exactly lap_delta, so a dropped write is distinguishable from a benign
 *     late write instead of being guessed at;
 *   - byte order inside a message matters, because every word differs.
 *
 * The cost is the source region.  Full injectivity needs one word per
 * (lap, qp, slot), so a tiny message size combined with a large QP count
 * reserves tens of megabytes; VALIDATION_MAX_SOURCE_BYTES bounds it and
 * geometries past the bound are refused rather than silently losing the
 * ability to detect a misplaced write.
 */

/* Index of the first source word a (lap, qp, slot) message reads. */
VALIDATION_INLINE uint32_t
validation_window_word(const struct validation_geometry *g,
		       uint32_t lap, uint32_t qp, uint32_t slot)
{
	return lap * g->src_lap_step +
	       (qp / g->src_qp_per_band) * g->src_band_step +
	       (qp % g->src_qp_per_band) * g->src_qp_step +
	       slot * g->src_slot_step;
}

/* The word stored at source index j. */
VALIDATION_INLINE uint32_t
validation_source_word(const struct validation_geometry *g, uint32_t j)
{
	return (j + 1u) * g->mul;
}

/* Word k of the message for (lap, qp, slot). */
VALIDATION_INLINE uint32_t
validation_word_at(const struct validation_geometry *g,
		   uint32_t lap, uint32_t qp, uint32_t slot, uint32_t k)
{
	return validation_source_word(g,
			validation_window_word(g, lap, qp, slot) + k);
}

/* Source word index a word claims to come from.  The result is >=
 * source_words when the word corresponds to no source offset at all. */
VALIDATION_INLINE uint32_t
validation_decode_word(const struct validation_geometry *g, uint32_t w)
{
	return w * g->mul_inv - 1u;
}

VALIDATION_INLINE int
validation_decode_in_range(const struct validation_geometry *g, uint32_t w)
{
	return validation_decode_word(g, w) < g->source_words;
}

/*
 * The inverse of validation_window_word(): which (lap, qp, slot) reads from
 * source word `base`, if any.  Both layouts are mixed-radix splits, so this
 * is three divisions; the last line re-derives the window from the answer,
 * which is what makes a `base` that falls between windows say so rather
 * than name the nearest one.  Returns 0 when it is a real window start.
 */
VALIDATION_INLINE int
validation_window_locate(const struct validation_geometry *g, uint32_t base,
			 uint32_t *lap, uint32_t *qp, uint32_t *slot)
{
	uint32_t l = base / g->src_lap_step;
	uint32_t rem = base % g->src_lap_step;
	uint32_t q, s;

	if (l >= g->laps)
		return -1;

	if (g->src_band_step) {
		uint32_t band = rem / g->src_band_step;
		uint32_t within = rem % g->src_band_step;

		s = within / g->src_slot_step;
		q = band * g->src_qp_per_band + within % g->src_slot_step;
	} else {
		q = rem / g->src_qp_step;
		s = rem % g->src_qp_step;
	}

	if (q >= g->num_qps || s >= g->slots_per_qp)
		return -1;
	if (validation_window_word(g, l, q, s) != base)
		return -1;

	*lap = l;
	*qp = q;
	*slot = s;
	return 0;
}

/* Byte offset into the source region that a (lap, qp, slot) message reads. */
VALIDATION_INLINE uint64_t
validation_source_offset(const struct validation_geometry *g,
			 uint32_t lap, uint32_t qp, uint32_t slot)
{
	return (uint64_t)validation_window_word(g, lap, qp, slot) * 4;
}

/*
 * The sender does not evaluate validation_source_offset() per message.  It
 * keeps one byte cursor per QP, starting at the QP's base, advancing by
 * validation_slot_advance() on every post and by an extra
 * validation_lap_advance() when a lap closes, then resetting after `laps`
 * laps.  These three are what make that walk land exactly on the windows
 * the validator will compute.
 */
VALIDATION_INLINE uint64_t
validation_qp_base_offset(const struct validation_geometry *g, uint32_t qp)
{
	return 4ull * ((qp / g->src_qp_per_band) * g->src_band_step +
		       (qp % g->src_qp_per_band) * g->src_qp_step);
}

VALIDATION_INLINE uint64_t
validation_slot_advance(const struct validation_geometry *g)
{
	return 4ull * g->src_slot_step;
}

VALIDATION_INLINE uint64_t
validation_lap_advance(const struct validation_geometry *g)
{
	return 4ull * ((uint64_t)g->src_lap_step -
		       (uint64_t)g->slots_per_qp * g->src_slot_step);
}

/*
 * The lap a marker value describes.  Markers count completed passes over a
 * chunk and start at 1 (READ seeds them to 1 so the first FETCH_AND_ADD
 * returns non-zero), so pass N carries lap (N-1) mod laps.
 */
VALIDATION_INLINE uint32_t
validation_marker_lap(const struct validation_geometry *g, uint64_t marker_val)
{
	return (uint32_t)((marker_val - 1u) & g->lap_mask);
}

/* --- word classification ------------------------------------------------ */

/*
 * How a word that is not the expected one relates to the expected one.
 */
enum validation_word_class {
	VALIDATION_WORD_OK     = 0, /* exactly the expected word */
	VALIDATION_WORD_NEXT   = 1, /* the next lap's word: sender is overwriting */
	VALIDATION_WORD_PREV   = 2, /* the previous lap's word: not (yet) written */
	VALIDATION_WORD_LAPPED = 3, /* this position, but some further lap away */
	VALIDATION_WORD_BAD    = 4  /* none of the above */
};

/*
 * The word-value steps from the lap a marker announced to every other lap of
 * the same position, filled in once per chunk.  All are added, so backward
 * steps are already negated.
 *
 * `next` and `prev` are the neighbours, checked first because they are what
 * a healthy run produces. `far` holds the rest: a word that sits there is
 * still unmistakably this position's word from another pass, so it says the
 * sender has lapped more than once rather than that the data is wrong. That
 * distinction cannot be skipped -- those words decode to real, consecutive
 * source offsets, so without it a validator that falls two laps behind
 * reports its own lag as misplaced data.
 */
#define VALIDATION_MAX_FAR_LAPS 2

struct validation_lap_deltas {
	uint32_t next;
	uint32_t prev;
	uint32_t far[VALIDATION_MAX_FAR_LAPS];
	uint32_t n_far;
};

/*
 * Laps are numbered 0..laps-1 and the sender wraps from the last back to the
 * first, so the step is +lap_delta between consecutive laps but
 * -(laps-1)*lap_delta across the wrap.  Deriving every step per chunk keeps
 * the wrap from being mistaken for corruption, which is the one place a
 * genuinely late write would otherwise be reported as an error.
 */
VALIDATION_INLINE struct validation_lap_deltas
validation_lap_deltas_for(const struct validation_geometry *g, uint32_t lap)
{
	struct validation_lap_deltas d;
	uint32_t wrap = (g->laps - 1u) * g->lap_delta;
	uint32_t k;

	d.next = (lap + 1u < g->laps) ? g->lap_delta : (uint32_t)(0u - wrap);
	d.prev = (lap > 0u) ? (uint32_t)(0u - g->lap_delta) : wrap;
	d.n_far = 0;
	d.far[0] = 0;
	d.far[1] = 0;

	/*
	 * Every lap that is neither this one nor a neighbour of it.  The step
	 * is the difference between where the two laps start, worked out in
	 * unsigned arithmetic because it is negative for a lap behind this
	 * one and only unsigned wrapping is defined.
	 */
	for (k = 2; k + 1 < g->laps; k++) {
		uint32_t other = (lap + k) % g->laps;

		if (d.n_far < VALIDATION_MAX_FAR_LAPS)
			d.far[d.n_far++] = (uint32_t)(other * g->lap_delta) -
					   (uint32_t)(lap * g->lap_delta);
	}

	return d;
}

VALIDATION_INLINE enum validation_word_class
validation_classify_word(struct validation_lap_deltas d,
			 uint32_t expected, uint32_t actual)
{
	uint32_t k;

	if (actual == expected)
		return VALIDATION_WORD_OK;
	if (actual == (uint32_t)(expected + d.next))
		return VALIDATION_WORD_NEXT;
	if (actual == (uint32_t)(expected + d.prev))
		return VALIDATION_WORD_PREV;
	for (k = 0; k < d.n_far; k++)
		if (actual == (uint32_t)(expected + d.far[k]))
			return VALIDATION_WORD_LAPPED;
	return VALIDATION_WORD_BAD;
}

/*
 * The bytes of a word a partial-word tail occupies, as a mask over the word
 * rather than a byte count, so a tail can be compared the way a whole word
 * is.  Built through memcpy because which end of the word the first bytes
 * in memory belong to is the host's business, not ours.
 */
VALIDATION_INLINE uint32_t validation_tail_mask(uint32_t nbytes)
{
	uint8_t bytes[4];
	uint32_t mask;
	uint32_t i;

	for (i = 0; i < 4u; i++)
		bytes[i] = (i < nbytes) ? 0xffu : 0u;

	memcpy(&mask, bytes, 4);
	return mask;
}

/*
 * One aligned load of the word that holds a message's 1-3 trailing bytes.
 *
 * Being a single load is the point.  Those bytes belong to one word the
 * sender writes in one go, so reading them a byte at a time can catch half
 * of one lap and half of the next while that write lands -- a tear no lap
 * explains, which would be reported as corruption.  The word is inside the
 * slot either way, because the slot stride is the message size rounded up
 * to four.
 */
VALIDATION_INLINE uint32_t validation_tail_load(const void *p)
{
	uint32_t w;

	memcpy(&w, p, 4);
	return w;
}

/*
 * Classify the 1-3 trailing bytes of a message whose length is not a
 * multiple of four.  `actual` is the whole word they sit in; the padding
 * bytes past the message are masked away.
 */
VALIDATION_INLINE enum validation_word_class
validation_classify_tail(struct validation_lap_deltas d,
			 uint32_t expected, uint32_t actual, uint32_t nbytes)
{
	uint32_t mask = validation_tail_mask(nbytes);
	uint32_t got = actual & mask;
	uint32_t k;

	if (got == (expected & mask))
		return VALIDATION_WORD_OK;
	if (got == ((uint32_t)(expected + d.next) & mask))
		return VALIDATION_WORD_NEXT;
	if (got == ((uint32_t)(expected + d.prev) & mask))
		return VALIDATION_WORD_PREV;
	for (k = 0; k < d.n_far; k++)
		if (got == ((uint32_t)(expected + d.far[k]) & mask))
			return VALIDATION_WORD_LAPPED;
	return VALIDATION_WORD_BAD;
}

/* --- geometry derivation ------------------------------------------------ */

VALIDATION_INLINE uint32_t
validation_signature(const struct validation_geometry *g)
{
	/* FNV-1a over exactly the fields that both peers must agree on. */
	uint32_t h = 2166136261u;
	uint64_t fields[14];
	uint32_t i, b;

	fields[0]  = g->algorithm;
	fields[1]  = VALIDATION_WINDOW_VERSION;
	fields[2]  = validation_byte_order();
	fields[3]  = g->msg_bytes;
	fields[4]  = g->slot_stride;
	fields[5]  = g->ops_per_chunk;
	fields[6]  = g->chunks_per_qp;
	fields[7]  = g->num_qps;
	fields[8]  = g->laps;
	fields[9]  = g->mul;
	fields[10] = g->src_lap_step;
	fields[11] = g->src_band_step;
	fields[12] = g->src_qp_step;
	fields[13] = g->src_slot_step;

	for (i = 0; i < 14; i++) {
		for (b = 0; b < 8; b++) {
			h ^= (uint32_t)((fields[i] >> (b * 8)) & 0xffu);
			h *= 16777619u;
		}
	}
	return h;
}

/*
 * The word step between consecutive laps of a slot.
 *
 * A word is compared against the words one, two and three laps away, and
 * anything that lands on one of those is excused as another pass's data.
 * What stops a corruption from being excused is the number of bits it would
 * have to get right, and that number is
 * validation_step_distance(k*delta), not popcount(k*delta).
 *
 * 0x33333333 maximises the smallest of the three.  Alternating pairs of
 * bits leave a carry chain no room to run: every second bit disagrees,
 * whichever way the carries fall, for the doubled and tripled steps as well
 * as the plain one.  It reaches 16 bits on a whole word and four per byte
 * of a partial-word tail, which is the most any 32-bit value can do --
 * a 32-bit step has at most 16 non-zero signed digits.
 *
 * Fixing the delta fixes the multiplier, because lap_delta is lap_step*mul
 * and lap_step is always odd.
 */
#define VALIDATION_LAP_DELTA  0x33333333u

/*
 * What the delta above achieves, and so what a geometry has to reach before
 * it is allowed to run.  A big-endian host is worth one bit less on a
 * partial-word tail, because the tail sits at the top of the word where a
 * carry from the padding below it can arrive.
 */
VALIDATION_INLINE uint32_t
validation_required_distance(uint32_t nbytes, uint32_t byte_order)
{
	if (nbytes >= 4u)
		return 16u;

	return 4u * nbytes -
	       ((byte_order == VALIDATION_BYTE_ORDER_BE) ? 1u : 0u);
}

/*
 * Derive the multiplier from the fixed lap delta, then check that the
 * geometry really does keep the laps as far apart as it is supposed to.
 *
 * The distance check is a tripwire rather than a search: the answer does
 * not depend on the geometry at all, so if it ever fails, the delta or the
 * lap count has been changed without the consequences being worked out.
 * Refusing to run is the right response to that.
 */
VALIDATION_INLINE int
validation_derive_mul(struct validation_geometry *g)
{
	uint32_t byte_order = validation_byte_order();
	uint32_t k;

	if ((g->src_lap_step & 1u) == 0u)
		return -1;

	g->lap_delta = VALIDATION_LAP_DELTA;
	g->mul = VALIDATION_LAP_DELTA *
		 validation_odd_inverse(g->src_lap_step);
	g->mul_inv = validation_odd_inverse(g->mul);

	if ((g->mul & 1u) == 0u || g->mul * g->mul_inv != 1u)
		return -1;
	if (g->src_lap_step * g->mul != g->lap_delta)
		return -1;

	/*
	 * A write that landed one slot over must not read as another lap of
	 * the slot it landed in.  Every step is a multiple of mul and mul is
	 * invertible, so this is a statement about the window indices and
	 * holds whatever the multiplier turns out to be.
	 */
	for (k = 1u; k < g->laps; k++) {
		uint32_t lap_step = k * g->src_lap_step;

		if (g->src_slot_step == lap_step ||
		    g->src_slot_step == (uint32_t)(0u - lap_step))
			return -1;
	}

	if (validation_lap_distance(g->lap_delta, g->laps, 32u, 0) <
	    validation_required_distance(4u, byte_order))
		return -1;

	if (g->msg_tail) {
		int high = (byte_order == VALIDATION_BYTE_ORDER_BE);

		if (validation_lap_distance(g->lap_delta, g->laps,
					    8u * g->msg_tail, high) <
		    validation_required_distance(g->msg_tail, byte_order))
			return -1;
	}

	return 0;
}

/*
 * Fill in the source window steps and size for one candidate layout, then
 * report how many source words it needs.  `dense` picks between the two
 * layouts described above.  Returns 0 on success, -1 when the arithmetic
 * would overflow 32 bits.
 */
VALIDATION_INLINE int
validation_plan_source(struct validation_geometry *g, int dense)
{
	uint32_t stride_w = (uint32_t)(g->slot_stride / 4);
	uint64_t span;
	uint32_t last = 0;

	if (dense) {
		uint32_t qpb = stride_w;
		uint32_t bands;

		if (qpb == 0)
			return -1;
		bands = (g->num_qps + qpb - 1u) / qpb;

		g->src_slot_step = stride_w;
		g->src_qp_step = 1;
		g->src_qp_per_band = qpb;

		if ((uint64_t)g->slots_per_qp * stride_w > UINT32_MAX)
			return -1;
		g->src_band_step = g->slots_per_qp * stride_w;

		/* A band covers one full slot span, so the bands of a lap
		 * tile [0, bands*band_step) exactly. */
		span = (uint64_t)bands * g->src_band_step;
	} else {
		g->src_slot_step = 1;
		g->src_qp_step = g->slots_per_qp;
		g->src_qp_per_band = g->num_qps;
		g->src_band_step = 0;

		span = (uint64_t)g->num_qps * g->slots_per_qp;
	}

	/*
	 * Laps only have to not overlap, so the step is the within-lap span
	 * rounded up to the next odd number.  Odd matters: lap_delta is
	 * lap_step*mul and the delta is fixed, so the multiplier only exists
	 * when lap_step can be inverted.
	 */
	span += (span % 2u) ? 2u : 1u;
	if (span > UINT32_MAX)
		return -1;
	g->src_lap_step = (uint32_t)span;

	/* Highest window actually used, plus the message read from it. */
	if (validation_safe_mac_u32(g->laps - 1u, g->src_lap_step, &last) != 0)
		return -1;
	if (validation_safe_mac_u32((g->num_qps - 1u) / g->src_qp_per_band,
				    g->src_band_step, &last) != 0)
		return -1;
	if (validation_safe_mac_u32((g->num_qps - 1u) % g->src_qp_per_band,
				    g->src_qp_step, &last) != 0)
		return -1;
	if (validation_safe_mac_u32(g->slots_per_qp - 1u, g->src_slot_step,
				    &last) != 0)
		return -1;
	if (validation_safe_mac_u32(1, g->msg_words + (g->msg_tail ? 1u : 0u),
				    &last) != 0)
		return -1;

	g->source_words = last;
	g->source_bytes = VALIDATION_CACHE_LINE_ALIGN((uint64_t)last * 4);
	return 0;
}

/*
 * Fill in a WINDOW geometry from the message size and the already-derived
 * chunk geometry.  Returns 0 on success, -1 if the parameters are unusable.
 */
VALIDATION_INLINE int
validation_window_geometry_init(struct validation_geometry *g,
				uint64_t msg_bytes,
				uint32_t ops_per_chunk,
				uint32_t chunks_per_qp,
				uint32_t num_qps)
{
	int want_dense;

	if (!g || msg_bytes == 0 || msg_bytes > (uint64_t)UINT32_MAX * 4 ||
	    ops_per_chunk == 0 || chunks_per_qp == 0 || num_qps == 0)
		return -1;

	memset(g, 0, sizeof(*g));

	g->algorithm = VALIDATION_ALGO_WINDOW;
	g->laps = VALIDATION_WINDOW_LAPS;
	g->lap_mask = VALIDATION_WINDOW_LAPS - 1u;	/* power of two */

	g->msg_bytes = msg_bytes;
	g->slot_stride = validation_round_up4(msg_bytes);
	g->msg_words = (uint32_t)(msg_bytes / 4);
	g->msg_tail = (uint32_t)(msg_bytes % 4);

	g->ops_per_chunk = ops_per_chunk;
	g->chunks_per_qp = chunks_per_qp;
	g->num_qps = num_qps;

	if ((uint64_t)ops_per_chunk * chunks_per_qp > UINT32_MAX ||
	    (uint64_t)num_qps * chunks_per_qp > UINT32_MAX)
		return -1;
	g->slots_per_qp = ops_per_chunk * chunks_per_qp;

	if (validation_safe_mul_u64(ops_per_chunk, g->slot_stride,
				    &g->chunk_bytes) != 0 ||
	    validation_safe_mul_u64(g->slots_per_qp, g->slot_stride,
				    &g->qp_ring_bytes) != 0)
		return -1;

	/*
	 * A chunk can only be one ramp if the message fills its stride, and
	 * the single-pass scan only pays off while the stride is small; above
	 * 64 bytes the compact layout scans a message at a time at the same
	 * rate, so there is nothing to lose by using it.
	 */
	want_dense = (msg_bytes == g->slot_stride && g->slot_stride <= 64);

	if (want_dense) {
		struct validation_geometry compact = *g;
		int have_compact = validation_plan_source(&compact, 0) == 0;

		if (validation_plan_source(g, 1) != 0) {
			want_dense = 0;
		} else if (g->source_bytes > VALIDATION_DENSE_SOURCE_BYTES &&
			   have_compact &&
			   compact.source_bytes < g->source_bytes) {
			/* Only give up the fast scan when being compact
			 * actually buys something: for a one-word stride the
			 * two layouts are the same size. */
			want_dense = 0;
		}
	}

	if (!want_dense && validation_plan_source(g, 0) != 0)
		return -1;

	if (g->source_bytes - g->slot_stride > VALIDATION_MAX_SOURCE_BYTES)
		return -1;

	g->dense = (want_dense && g->src_slot_step == g->msg_words) ? 1u : 0u;

	if (validation_derive_mul(g) != 0)
		return -1;

	g->signature = validation_signature(g);
	return 0;
}

/* Write source words [first, first + n) of the counting ramp to dst, which
 * holds word first.  Called before traffic starts. */
VALIDATION_INLINE void
validation_window_fill_source(const struct validation_geometry *g, void *dst,
			      uint32_t first, uint32_t n)
{
	uint32_t *w = (uint32_t *)dst;
	uint32_t j;

	for (j = 0; j < n; j++)
		w[j] = validation_source_word(g, first + j);
}

/*
 * Fill the receive ring with the last lap's data, before any traffic runs.
 *
 * A slot nothing has written yet has to read as *something* a lap explains,
 * because a word that no lap explains is reported as corruption and a write
 * that is merely still in flight on the first pass is not corruption.  The
 * last lap is the one the first pass treats as its predecessor, so an
 * unwritten slot reads as the previous lap -- "not here yet" -- which is
 * exactly what it is.  Padding between messages is left alone; nothing ever
 * reads it.
 *
 * This fills ring bytes [off, off + len), both multiples of 4, into dst,
 * which holds ring byte off.
 */
VALIDATION_INLINE void
validation_seed_recv_slots(const struct validation_geometry *g, void *dst,
			   uint64_t off, uint64_t len)
{
	const uint64_t spw = g->slot_stride / 4;
	const uint32_t mul = g->mul;
	uint32_t *o = (uint32_t *)dst;
	uint64_t w = off / 4, end = (off + len) / 4;

	while (w < end) {
		uint64_t s = w / spw;		/* qp * slots_per_qp + slot */
		uint32_t k = (uint32_t)(w - s * spw);
		uint32_t v = validation_word_at(g, g->laps - 1u,
					(uint32_t)(s / g->slots_per_qp),
					(uint32_t)(s % g->slots_per_qp), k);
		uint64_t i, n = g->msg_words - k;

		if (k == g->msg_words) {
			/* The partial tail word */
			memcpy(o++, &v, g->msg_tail);
			w++;
			continue;
		}
		if (n > end - w)
			n = end - w;
		for (i = 0; i < n; i++, v += mul)
			o[i] = v;
		o += n;
		w += n;
	}
}

/*
 * Reproduce the bytes a message should contain, for callers that have to
 * write expected data rather than check it.  `byte_off` is relative to the
 * start of the message.
 */
VALIDATION_INLINE void
validation_window_expected_bytes(const struct validation_geometry *g,
				 uint32_t lap, uint32_t qp, uint32_t slot,
				 uint64_t byte_off, uint64_t len, void *out)
{
	uint8_t *o = (uint8_t *)out;
	uint32_t base = validation_window_word(g, lap, qp, slot);
	uint64_t i = 0;

	while (i < len) {
		uint64_t pos = byte_off + i;
		uint32_t word = validation_source_word(g,
					base + (uint32_t)(pos / 4));
		uint8_t bytes[4];
		uint64_t skip = pos % 4;
		uint64_t n = 4 - skip;

		if (n > len - i)
			n = len - i;

		memcpy(bytes, &word, 4);
		memcpy(o + i, bytes + skip, (size_t)n);
		i += n;
	}
}

/* ======================================================================
 * 4. Geometry entry point
 * ====================================================================== */

/*
 * The one place a geometry is built from user parameters.  Both peers run
 * this with the same -s/-t/-q/verb and must land on the same answer; the
 * signature they exchange is what proves they did.
 */
VALIDATION_INLINE int
validation_derive_geometry_with_chunks(struct validation_geometry *g,
				       uint64_t msg_bytes, uint32_t tx_depth,
				       uint32_t num_qps,
				       uint32_t chunks_per_qp)
{
	uint64_t slot_stride;
	uint32_t ops;

	if (msg_bytes == 0 || tx_depth == 0 || num_qps == 0 ||
	    chunks_per_qp == 0 ||
	    chunks_per_qp > VALIDATION_MAX_CHUNKS_PER_QP)
		return -1;

	slot_stride = validation_round_up4(msg_bytes);

	ops = derive_validation_chunk_size(slot_stride, tx_depth);
	return validation_window_geometry_init(g, msg_bytes, ops,
					       chunks_per_qp, num_qps);
}

VALIDATION_INLINE int
validation_derive_geometry(struct validation_geometry *g,
			   uint64_t msg_bytes, uint32_t tx_depth,
			   uint32_t num_qps, int is_read)
{
	uint64_t slot_stride, chunk_bytes;
	uint32_t ops;
	int chunks;

	if (msg_bytes == 0 || tx_depth == 0 || num_qps == 0)
		return -1;

	slot_stride = validation_round_up4(msg_bytes);
	ops = derive_validation_chunk_size(slot_stride, tx_depth);
	if (validation_safe_mul_u64(ops, slot_stride, &chunk_bytes) != 0)
		return -1;
	chunks = derive_validation_chunks_per_qp(chunk_bytes, (int)num_qps,
						 is_read);

	return validation_derive_geometry_with_chunks(
		g, msg_bytes, tx_depth, num_qps, (uint32_t)chunks);
}

VALIDATION_INLINE void
validation_expected_bytes(const struct validation_geometry *g,
			  uint32_t lap, uint32_t qp, uint32_t slot,
			  uint64_t byte_off, uint64_t len, void *out)
{
	validation_window_expected_bytes(g, lap, qp, slot, byte_off, len, out);
}

/* ======================================================================
 * 5. Scanning and triage
 * ====================================================================== */

/* No source offset explains the word that was found. */
#define VALIDATION_SRC_OFFSET_NONE UINT64_MAX

/* Everything needed to describe the first real validation error. */
struct validation_error_info {
	uint32_t qp;
	uint32_t chunk;
	uint32_t msg;
	uint32_t kind;
	uint64_t byte_offset;
	uint32_t expected;
	uint32_t actual;
	uint32_t age;
	uint64_t src_offset;
	uint32_t src_lap;
	uint32_t src_qp;
	uint32_t src_slot;
	uint32_t has_src_msg;
};

/* Backend-independent validation outcome and coverage counters. */
struct data_validation_result {
	int passed;
	uint64_t bytes_validated;
	uint64_t chunks_validated;
	uint64_t errors_found;
	struct validation_error_info error;
	uint64_t markers_scanned;
	uint64_t markers_hit;
	uint64_t skipped_steps;
	uint64_t queue_full_drops;
	uint64_t stale_work_skips;
	uint64_t unverified_chunks;
	uint64_t unverified_bytes;
	uint64_t late_writes;
};

/*
 * The first word of a class, kept so that whatever the verdict turns out to
 * be, the run can point at the word that produced it.  The index is
 * chunk-relative; UINT64_MAX means no word of that class was seen.
 */
struct validation_witness {
	uint64_t index;
	uint32_t expected;
	uint32_t actual;
};

/*
 * Per-chunk tally produced by the triage pass.  Additive, so a chunk made of
 * many messages accumulates into one of these.
 */
struct validation_triage {
	uint64_t n_bad;
	uint64_t n_prev;
	uint64_t n_next;
	uint64_t n_lapped;	/* this position, two or more laps away */

	uint64_t nonok_bytes;	/* payload bytes in words that were not OK */

	/* The span worth re-reading: everything that was not already right. */
	uint64_t first_nonok;	/* word indices, UINT64_MAX when none */
	uint64_t last_nonok;

	struct validation_witness bad;
	struct validation_witness prev;
	struct validation_witness lapped;
	struct validation_witness next;

	/* The words either side of the first bad one, for the misplacement
	 * test.  Read back afterwards rather than during the scan: by then
	 * the chunk is already failing, and only the word being reported has
	 * to have been seen exactly once. */
	uint32_t bad_prev_actual;
	uint32_t bad_next_actual;
	uint32_t has_bad_prev;
	uint32_t has_bad_next;
};

/*
 * Reference implementation of the fast path: walk `nwords` words expecting
 * `first`, `first + mul`, `first + 2*mul`, ...  Returns the index of the
 * first word that is not what it should be, or -1.
 *
 * The vector specialisations in host_validation.c are checked against this
 * one, and the GPU and the odd leftover words use it directly.
 */
VALIDATION_INLINE int64_t
validation_scan_words(const uint32_t *p, uint64_t nwords,
		      uint32_t first, uint32_t mul)
{
	uint32_t want = first;
	uint64_t i;

	for (i = 0; i < nwords; i++) {
		if (p[i] != want)
			return (int64_t)i;
		want += mul;
	}
	return -1;
}

VALIDATION_INLINE void
validation_triage_init(struct validation_triage *t)
{
	memset(t, 0, sizeof(*t));
	t->first_nonok = UINT64_MAX;
	t->last_nonok = UINT64_MAX;
	t->bad.index = UINT64_MAX;
	t->prev.index = UINT64_MAX;
	t->lapped.index = UINT64_MAX;
	t->next.index = UINT64_MAX;
}

/* Record one word that was not what it should be. */
VALIDATION_INLINE void
validation_triage_add(struct validation_triage *t,
		      enum validation_word_class c, uint64_t index,
		      uint32_t expected, uint32_t actual, uint32_t nbytes)
{
	struct validation_witness *w;

	if (c == VALIDATION_WORD_OK)
		return;

	t->nonok_bytes += nbytes;
	if (t->first_nonok == UINT64_MAX)
		t->first_nonok = index;
	t->last_nonok = index;

	switch (c) {
	case VALIDATION_WORD_NEXT:
		t->n_next++;
		w = &t->next;
		break;
	case VALIDATION_WORD_PREV:
		t->n_prev++;
		w = &t->prev;
		break;
	case VALIDATION_WORD_LAPPED:
		t->n_lapped++;
		w = &t->lapped;
		break;
	case VALIDATION_WORD_BAD:
	default:
		t->n_bad++;
		w = &t->bad;
		break;
	}

	if (w->index == UINT64_MAX) {
		w->index = index;
		w->expected = expected;
		w->actual = actual;
	}
}

/*
 * Slow path: classify every word of a range and accumulate into `t`.
 * `index_bias` is added to the recorded indices so a caller walking several
 * messages can report chunk-relative positions.
 *
 * Each word is loaded once and the loaded value is both classified and
 * recorded.  Going back to memory for the value to report would be reading
 * a word the sender may have changed in between, and the run would then
 * print a value that does not match the class it was filed under.
 */
VALIDATION_INLINE void
validation_triage_words(const struct validation_geometry *g,
			struct validation_lap_deltas d,
			const uint32_t *p, uint64_t nwords,
			uint32_t first, uint64_t index_bias,
			struct validation_triage *t)
{
	uint32_t want = first;
	uint64_t i;

	for (i = 0; i < nwords; i++, want += g->mul) {
		uint32_t got = p[i];

		validation_triage_add(t,
				      validation_classify_word(d, want, got),
				      index_bias + i, want, got, 4u);
	}
}

/* Fold a trailing partial word into the same tally. */
VALIDATION_INLINE void
validation_triage_tail(struct validation_lap_deltas d,
		       uint32_t actual, uint32_t nbytes,
		       uint32_t expected, uint64_t index,
		       struct validation_triage *t)
{
	if (nbytes == 0)
		return;

	validation_triage_add(t,
			      validation_classify_tail(d, expected, actual,
						       nbytes),
			      index, expected,
			      actual & validation_tail_mask(nbytes), nbytes);
}

/* ======================================================================
 * 6. Verdicts and error reporting
 * ====================================================================== */

/*
 * What a chunk turned out to be.  Only REAL is an error.
 *
 * UNVERIFIED is not a pass.  It says the sender was demonstrably writing
 * these bytes while they were being read, so what they should have
 * contained is not a question with an answer.  The words that were right
 * are still counted; the rest are reported as unverified rather than
 * quietly added to the total.
 */
enum validation_verdict {
	VALIDATION_VERDICT_CLEAN      = 0, /* every word as expected */
	VALIDATION_VERDICT_UNVERIFIED = 1, /* sender was rewriting these bytes */
	VALIDATION_VERDICT_LATE       = 2, /* write arrived late but did arrive */
	VALIDATION_VERDICT_REAL       = 3  /* data corruption */
};

/*
 * Which kind of corruption, for the failure message.
 */
enum validation_error_kind {
	VALIDATION_ERR_KIND_NONE      = 0,
	VALIDATION_ERR_KIND_CORRUPT   = 1, /* words belong to no valid position */
	VALIDATION_ERR_KIND_MISPLACED = 2, /* real data, wrong place */
	VALIDATION_ERR_KIND_UNLANDED  = 3  /* marker fired, data never arrived */
};

/*
 * Is the first bad word real data that landed somewhere it does not belong,
 * rather than garbage?
 *
 * Two things say so.  Either a word next to it continues the same run of
 * source offsets, which no coincidence produces; or the word sits at
 * exactly the offset within its message that it would have in some other
 * real message, which is what a whole message landing one slot over looks
 * like when only one of its words differs.
 *
 * A partial-word tail is never diagnosed: too few bytes are compared for
 * the answer to mean anything.  Either way the verdict is REAL -- this only
 * chooses which sentence the run prints.
 */
VALIDATION_INLINE int
validation_bad_is_misplaced(const struct validation_geometry *g,
			    const struct validation_triage *t)
{
	uint32_t spw = (uint32_t)(g->slot_stride / 4);
	uint32_t k = (uint32_t)(t->bad.index % spw);
	uint32_t j, lap, qp, slot;

	if (t->bad.index == UINT64_MAX || k >= g->msg_words)
		return 0;
	if (!validation_decode_in_range(g, t->bad.actual))
		return 0;

	j = validation_decode_word(g, t->bad.actual);

	/* Only a neighbour of the same message says anything: the word on the
	 * other side of a message boundary belongs to a different window. */
	if (t->has_bad_next && k + 1u < g->msg_words &&
	    validation_decode_in_range(g, t->bad_next_actual) &&
	    validation_decode_word(g, t->bad_next_actual) == (uint32_t)(j + 1u))
		return 1;

	if (t->has_bad_prev && k > 0u &&
	    validation_decode_in_range(g, t->bad_prev_actual) &&
	    (uint32_t)(validation_decode_word(g, t->bad_prev_actual) + 1u) == j)
		return 1;

	return j >= k &&
	       validation_window_locate(g, j - k, &lap, &qp, &slot) == 0;
}

/*
 * A chunk's words, re-read until they stop changing.
 *
 * `best` is the fewest unresolved words seen so far, and the deadline moves
 * out every time that drops: a chunk still arriving in pieces is making
 * progress and has earned more time, while one that has stopped changing
 * has said everything it is going to say.  `hard_ns` is where the giving
 * stops.
 */
struct validation_settle {
	uint64_t deadline_ns;
	uint64_t hard_ns;
	uint64_t best;
	enum validation_verdict verdict;
	enum validation_error_kind kind;
	uint32_t age;		/* UNLANDED: how many passes old the data is */
};

/*
 * Open a decision on a freshly triaged chunk.
 *
 * Returns 1 when `s` already holds the final verdict, 0 when the caller has
 * to re-read words [t->first_nonok, t->last_nonok] and feed each result to
 * validation_settle_step().
 *
 * The order is the whole argument:
 *
 *   any BAD word      -> REAL, whatever else is true of the chunk.  A word
 *                        that matches no lap of its own position was not
 *                        written by the sender: every write the sender
 *                        makes puts one of those laps there, and a word is
 *                        read in one piece, so there is no third thing it
 *                        could be.  This outranks a marker that moved and
 *                        it outranks lapped data, both of which used to
 *                        bury it.
 *   nothing unexpected-> CLEAN, even if the marker moved; every word was
 *                        observed holding the value this pass wrote.
 *   marker moved      -> UNVERIFIED.  The sender finished another pass
 *                        over this chunk, so the words that disagree have
 *                        no settled answer.
 *   anything else     -> keep reading.  Data from another pass is only
 *                        excused once the markers show the sender put it
 *                        there; until then it may be a write that never
 *                        happened, which is settle_step()'s business.
 */
VALIDATION_INLINE int
validation_decide(const struct validation_geometry *g,
		  const struct validation_triage *t,
		  int marker_moved, uint64_t now_ns,
		  struct validation_settle *s)
{
	s->verdict = VALIDATION_VERDICT_CLEAN;
	s->kind = VALIDATION_ERR_KIND_NONE;
	s->age = 0;
	s->best = 0;
	s->deadline_ns = now_ns;
	s->hard_ns = now_ns;

	if (t->n_bad) {
		s->verdict = VALIDATION_VERDICT_REAL;
		s->kind = validation_bad_is_misplaced(g, t)
				? VALIDATION_ERR_KIND_MISPLACED
				: VALIDATION_ERR_KIND_CORRUPT;
		return 1;
	}

	if (t->n_prev == 0 && t->n_next == 0 && t->n_lapped == 0)
		return 1;

	if (marker_moved) {
		s->verdict = VALIDATION_VERDICT_UNVERIFIED;
		return 1;
	}

	s->best = t->n_prev + t->n_next + t->n_lapped;
	s->deadline_ns = now_ns + VALIDATION_LATE_WRITE_NS;
	s->hard_ns = now_ns + VALIDATION_SETTLE_MAX_NS;
	if (s->deadline_ns > s->hard_ns)
		s->deadline_ns = s->hard_ns;

	return 0;
}

/*
 * Fold one re-read of the unsettled words into the decision.  Same return
 * convention as validation_decide().
 *
 * `marker_moved` is this chunk's own marker having left the value being
 * validated.  `pred_reached` is the predecessor chunk's marker showing that
 * the sender has started the next pass over this chunk; see
 * validation_pred_reached().
 *
 * Once the words have stopped changing, what is left has to be explained:
 *
 *   PREV    the previous pass's data, one pass old.  The marker for this
 *           pass fired and the write it announced never arrived.
 *   LAPPED  two passes old, and the only other reading -- the sender being
 *           two passes ahead -- would have moved this chunk's own marker by
 *           now.
 *   NEXT    either the next pass's data or three passes of stale data.  The
 *           predecessor's marker is what tells those apart: until the
 *           sender has reached this chunk again, the next pass's data
 *           cannot be here, so the data is stale and two writes are
 *           missing.
 */
VALIDATION_INLINE int
validation_settle_step(const struct validation_triage *r,
		       int marker_moved, int pred_reached, int stop,
		       uint64_t now_ns, struct validation_settle *s)
{
	uint64_t left;

	if (r->n_bad) {
		s->verdict = VALIDATION_VERDICT_REAL;
		s->kind = VALIDATION_ERR_KIND_CORRUPT;
		return 1;
	}

	left = r->n_prev + r->n_next + r->n_lapped;
	if (left == 0) {
		s->verdict = VALIDATION_VERDICT_LATE;
		return 1;
	}

	if (stop || marker_moved) {
		s->verdict = VALIDATION_VERDICT_UNVERIFIED;
		return 1;
	}

	if (left < s->best) {
		s->best = left;
		s->deadline_ns = now_ns + VALIDATION_LATE_WRITE_NS;
		if (s->deadline_ns > s->hard_ns)
			s->deadline_ns = s->hard_ns;
	}

	if (now_ns < s->deadline_ns)
		return 0;

	if (r->n_next && !r->n_prev && !r->n_lapped && pred_reached) {
		s->verdict = VALIDATION_VERDICT_UNVERIFIED;
		return 1;
	}

	s->verdict = VALIDATION_VERDICT_REAL;
	s->kind = VALIDATION_ERR_KIND_UNLANDED;
	s->age = r->n_prev ? 1u : (r->n_lapped ? 2u : 3u);
	return 1;
}

/*
 * Has the sender started the pass after `marker_val` over this chunk?
 *
 * The sender fills the chunks of a QP in order and bumps each chunk's
 * marker as it leaves, so the chunk before this one is the thing that moves
 * first.  For chunk 0 the predecessor is the last chunk of the ring, which
 * the previous pass left behind, so the value to look for is one lower.
 *
 * This is a necessary condition, not a sufficient one: the sender may have
 * reached the chunk and not written the word in question yet.  That is the
 * right shape for the use it is put to, which is refusing to excuse data
 * the sender provably cannot have written.  A one-chunk ring has no
 * predecessor and so no evidence either way; the derived ring depth is
 * never that shallow.
 */
VALIDATION_INLINE int
validation_pred_reached(const struct validation_geometry *g, uint32_t chunk,
			uint64_t marker_val, uint64_t pred_marker_val)
{
	if (g->chunks_per_qp < 2u)
		return 1;

	return pred_marker_val >= (chunk ? marker_val + 1u : marker_val);
}

/* Index of the chunk whose marker validation_pred_reached() wants. */
VALIDATION_INLINE uint32_t
validation_pred_chunk(const struct validation_geometry *g, uint32_t chunk)
{
	return chunk ? chunk - 1u : g->chunks_per_qp - 1u;
}

/*
 * Turn a tally into the one error the run will report.
 *
 * Word indices in a tally are chunk-relative: callers bias each message by
 * `msg_index * slot_stride/4`, so a word index times four is a byte offset
 * into the chunk whether or not the geometry is dense.
 */
VALIDATION_INLINE void
validation_fill_error(const struct validation_geometry *g,
		      const struct validation_triage *t,
		      enum validation_error_kind kind, uint32_t age,
		      uint32_t qp, uint32_t chunk,
		      struct validation_error_info *e)
{
	const struct validation_witness *w = &t->bad;
	uint64_t chunk_offset;

	memset(e, 0, sizeof(*e));
	e->qp = qp;
	e->chunk = chunk;
	e->kind = (uint32_t)kind;
	e->age = age;
	e->src_offset = VALIDATION_SRC_OFFSET_NONE;

	if (kind == VALIDATION_ERR_KIND_UNLANDED)
		w = (age == 1u) ? &t->prev : (age == 2u) ? &t->lapped
							 : &t->next;

	if (w->index == UINT64_MAX)
		return;

	chunk_offset = w->index * 4;
	e->msg = (uint32_t)(chunk_offset / g->slot_stride);
	e->byte_offset = chunk_offset % g->slot_stride;
	e->expected = w->expected;
	e->actual = w->actual;

	if (validation_decode_in_range(g, e->actual)) {
		uint32_t j = validation_decode_word(g, e->actual);
		uint32_t k = (uint32_t)(e->byte_offset / 4);

		e->src_offset = (uint64_t)j * 4;

		if (j >= k &&
		    validation_window_locate(g, j - k, &e->src_lap, &e->src_qp,
					     &e->src_slot) == 0)
			e->has_src_msg = 1;
	}
}

VALIDATION_INLINE const char *
validation_error_kind_str(enum validation_error_kind kind)
{
	switch (kind) {
	case VALIDATION_ERR_KIND_CORRUPT:   return "corrupted data";
	case VALIDATION_ERR_KIND_MISPLACED: return "misplaced data";
	case VALIDATION_ERR_KIND_UNLANDED:  return "data never arrived";
	case VALIDATION_ERR_KIND_NONE:
	default:                            return "no error";
	}
}

VALIDATION_INLINE const char *
validation_algorithm_str(enum validation_algorithm algo)
{
	switch (algo) {
	case VALIDATION_ALGO_WINDOW:  return "sliding-window";
	case VALIDATION_ALGO_NONE:
	default:                      return "none";
	}
}

/* Legacy 3-pattern helpers kept briefly until CUDA plugin ports to sliding-window. */
#define VALIDATION_PATTERNS_COUNT     3
#define VALIDATION_PATTERN_0          0x01
#define VALIDATION_PATTERN_1          0x02
#define VALIDATION_PATTERN_2          0x03

enum validation_mismatch_type {
	VALIDATION_MISMATCH_NONE  = 0,
	VALIDATION_MISMATCH_REAL  = 1,
	VALIDATION_MISMATCH_RACE  = 2,
	VALIDATION_MISMATCH_STALE = 3
};

VALIDATION_INLINE uint8_t validation_cycle_to_pattern(uint64_t cycle)
{
	return (uint8_t)(VALIDATION_PATTERN_0 + (cycle % VALIDATION_PATTERNS_COUNT));
}

VALIDATION_INLINE int validation_is_pattern(uint8_t value)
{
	return value >= VALIDATION_PATTERN_0 &&
	       value < VALIDATION_PATTERN_0 + VALIDATION_PATTERNS_COUNT;
}

VALIDATION_INLINE enum validation_mismatch_type
classify_validation_mismatch(uint64_t error_offset, uint64_t chunk_size,
			     uint64_t payload_size, uint8_t expected,
			     uint8_t actual, int retry_matched,
			     const uint8_t fwd[4], int fwd_valid)
{
	uint64_t tail_bytes = payload_size * 2;
	if (tail_bytes < 256)
		tail_bytes = 256;
	if (error_offset >= chunk_size - tail_bytes && retry_matched)
		return VALIDATION_MISMATCH_STALE;
	if (fwd_valid && actual != expected && validation_is_pattern(actual) &&
	    actual == fwd[0] && actual == fwd[1] &&
	    actual == fwd[2] && actual == fwd[3])
		return VALIDATION_MISMATCH_RACE;
	return VALIDATION_MISMATCH_REAL;
}

#ifdef __cplusplus
}
#endif

#endif /* VALIDATION_COMMON_H */
