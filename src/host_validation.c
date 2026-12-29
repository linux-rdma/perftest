/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Host-memory data validation.
 *
 * Four things live here, in this order:
 *
 *   1. Vector scanning.  One short per-instruction-set primitive, selected
 *      at run time, with the scan and triage algorithms written once on top
 *      of it so a vector path cannot disagree with the scalar reference.
 *   2. Validator placement.  Validator threads busy-read DMA'd memory, so
 *      two of them on one CPU halve each other's rate; placement is
 *      topology-aware and coordinated across processes.
 *   3. The validator engine.  Sharded inline validation of the window
 *      payload.
 *   4. The backend entry points.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <fcntl.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#endif

#include "host_validation.h"
#include "host_memory.h"
#include "perftest_parameters.h"

/* Cross-platform CPU yield hint for spin-wait loops. */
#if defined(__x86_64__) || defined(__i386__)
  #define cpu_relax() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
  #define cpu_relax() __asm__ __volatile__("yield" ::: "memory")
#else
  #define cpu_relax() __asm__ __volatile__("" ::: "memory")
#endif

/* ======================================================================
 * 1. Vector scanning
 * ======================================================================
 *
 * The only question the vector code answers is "how many leading words of
 * this range are exactly the ramp first, first+mul, first+2*mul, ...".  It
 * returns as soon as that stops being true, and everything from there is
 * handed to the scalar routines in validation_common.h.  So the vector code
 * can make a scan slower but never wrong, which is what lets the same
 * randomised test cover every instruction set.
 *
 * Comparison is by XOR and OR rather than compare-and-movemask: it needs no
 * per-instruction-set mask trick, costs one operation fewer per word, and
 * works through plain GNU C vector types, so the same source compiles for
 * x86 and AArch64 without intrinsics.
 */

/* Words checked between accumulator tests.  Four vectors deep keeps the
 * loads ahead of the compares; on a miss only this many words fall back to
 * scalar. */
#define DV_SIEVE_UNROLL 4

/* 512 bytes ahead, about eight cache lines: enough to cover DRAM latency
 * for data the NIC has just written and nothing has read. */
#define DV_PREFETCH_BYTES 512

/*
 * A wider-than-baseline kernel needs both an x86 target and a compiler that
 * can select an instruction set per function; configure checks the latter.
 */
#if (defined(__x86_64__) || defined(__i386__)) && defined(HAVE_SIMD_TARGET_ATTR)
#include <cpuid.h>
#define DV_HAVE_AVX2_KERNEL 1
#endif

typedef uint64_t (*dv_sieve_fn)(const uint32_t *p, uint64_t nwords,
				uint32_t first, uint32_t mul);

struct dv_simd {
	const char *name;
	unsigned lanes;
	dv_sieve_fn sieve;
};

static uint64_t dv_sieve_scalar(const uint32_t *p, uint64_t nwords,
				uint32_t first, uint32_t mul)
{
	(void)p;
	(void)nwords;
	(void)first;
	(void)mul;
	return 0;	/* let the scalar reference do all of it */
}

/*
 * One instantiation per vector width.  Each is the same fifteen lines; what
 * differs is the width and the instruction set the compiler may use for it,
 * which is why they cannot simply be one function.
 */
#define DV_DEFINE_SIEVE(NAME, LANES)					\
typedef uint32_t NAME##_vec __attribute__((vector_size((LANES) * 4)));	\
									\
static inline int NAME##_any(NAME##_vec v)				\
{									\
	union { NAME##_vec v; uint32_t w[LANES]; } u;			\
	uint32_t acc = 0;						\
	unsigned l;							\
									\
	u.v = v;							\
	for (l = 0; l < (LANES); l++)					\
		acc |= u.w[l];						\
	return acc != 0;						\
}									\
									\
static uint64_t NAME(const uint32_t *p, uint64_t nwords,		\
		     uint32_t first, uint32_t mul)			\
{									\
	const uint64_t block = (uint64_t)DV_SIEVE_UNROLL * (LANES);	\
	union { NAME##_vec v; uint32_t w[LANES]; } ramp, lane, blk;	\
	NAME##_vec w[DV_SIEVE_UNROLL];					\
	uint64_t i = 0;							\
	unsigned l, k;							\
									\
	if (nwords < block)						\
		return 0;						\
									\
	for (l = 0; l < (LANES); l++) {					\
		ramp.w[l] = first + mul * l;				\
		lane.w[l] = mul * (LANES);				\
		blk.w[l] = mul * (uint32_t)block;			\
	}								\
	w[0] = ramp.v;							\
	for (k = 1; k < DV_SIEVE_UNROLL; k++)				\
		w[k] = w[k - 1] + lane.v;				\
									\
	for (; i + block <= nwords; i += block) {			\
		NAME##_vec got, acc;					\
									\
		__builtin_prefetch((const char *)(p + i) +		\
				   DV_PREFETCH_BYTES, 0, 0);		\
									\
		memcpy(&got, p + i, sizeof(got));			\
		acc = got ^ w[0];					\
		for (k = 1; k < DV_SIEVE_UNROLL; k++) {			\
			memcpy(&got, p + i + k * (LANES), sizeof(got));	\
			acc |= got ^ w[k];				\
		}							\
		if (NAME##_any(acc))					\
			break;						\
		for (k = 0; k < DV_SIEVE_UNROLL; k++)			\
			w[k] += blk.v;					\
	}								\
									\
	return i;							\
}

/*
 * Four lanes is SSE2 on x86-64 and NEON on AArch64, both of which are part
 * of the base architecture, so this one needs no opt-in.  On a target with
 * no vector unit at all the compiler lowers it to scalar code, which is
 * correct but pointless, so it is only ever selected below when there is
 * something to select it for.
 */
DV_DEFINE_SIEVE(dv_sieve_v4, 4)

#ifdef DV_HAVE_AVX2_KERNEL
/*
 * Eight lanes needs AVX2, which is not baseline anywhere, so this
 * translation unit asks for it around this one function and the dispatcher
 * below only calls it after asking the CPU.
 *
 * There is deliberately no sixteen-lane path: AVX-512 would need its own
 * frequency-licence trade-off on the shared hosts this runs on, and the
 * scan is already limited by how fast the NIC's writes reach memory rather
 * than by how many words a cycle can compare.
 */
#pragma GCC push_options
#pragma GCC target("avx2")
DV_DEFINE_SIEVE(dv_sieve_v8, 8)
#pragma GCC pop_options
#endif

#undef DV_DEFINE_SIEVE

static const struct dv_simd dv_simd_scalar = { "scalar", 1, dv_sieve_scalar };
static const struct dv_simd dv_simd_v4     = { "128-bit", 4, dv_sieve_v4 };
#ifdef DV_HAVE_AVX2_KERNEL
static const struct dv_simd dv_simd_v8     = { "avx2", 8, dv_sieve_v8 };
#endif

/*
 * Chosen once, before any validator starts, and never changed afterwards.
 * It starts out scalar rather than unset so that the scan paths can read it
 * without a NULL check on every chunk.
 */
static const struct dv_simd *dv_simd = &dv_simd_scalar;

#ifdef DV_HAVE_AVX2_KERNEL
/* GCC 8.5 can report neither AVX2 nor SSE2 on Hygon CPUs. */
static int dv_check_avx2_cpuid(void)
{
	unsigned int eax, ebx, ecx, edx;

	if (__get_cpuid_max(0, NULL) < 7)
		return 0;
	__cpuid(1, eax, ebx, ecx, edx);
	if (!(ecx & bit_AVX) || !(ecx & bit_OSXSAVE))
		return 0;
	__cpuid_count(7, 0, eax, ebx, ecx, edx);
	if (!(ebx & bit_AVX2))
		return 0;

	/* XCR0 must enable both XMM and YMM state. */
	__asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
	return (eax & 0x6) == 0x6;
}
#endif

static const struct dv_simd *dv_simd_detect(void)
{
#if defined(__x86_64__) || defined(__i386__)
	__builtin_cpu_init();
#ifdef DV_HAVE_AVX2_KERNEL
	if (__builtin_cpu_supports("avx2") || dv_check_avx2_cpuid())
		return &dv_simd_v8;
#endif
#ifdef __i386__
	if (!__builtin_cpu_supports("sse2"))
		return &dv_simd_scalar;
#endif
	/* SSE2 is part of the x86-64 baseline. */
	return &dv_simd_v4;
#elif defined(__aarch64__)
	/* Advanced SIMD is architectural on AArch64. */
	return &dv_simd_v4;
#elif defined(__ARM_NEON)
	return &dv_simd_v4;
#else
	/* Nothing to vectorise with: the scalar reference is still correct,
	 * so validation stays available rather than being refused. */
	return &dv_simd_scalar;
#endif
}

static void dv_simd_init(void)
{
	static int detected;

	if (!detected) {
		dv_simd = dv_simd_detect();
		detected = 1;
	}
}

const char *host_validation_simd_name(void)
{
	dv_simd_init();
	return dv_simd->name;
}

/* Index of the first word that is not what it should be, or -1. */
static inline int64_t dv_scan(const uint32_t *p, uint64_t nwords,
			      uint32_t first, uint32_t mul)
{
	uint64_t clean = dv_simd->sieve(p, nwords, first, mul);
	int64_t rest = validation_scan_words(p + clean, nwords - clean,
					     first + mul * (uint32_t)clean, mul);

	return rest < 0 ? -1 : (int64_t)clean + rest;
}

/*
 * Classify a range and accumulate into `t`.
 *
 * The sieve skips words that are exactly right, which contribute nothing to
 * the tally, and the scalar classifier handles the rest.  The run handed to
 * it widens whenever the sieve stops straight away, so a chunk the sender
 * has rewritten from end to end costs a handful of sieve set-ups rather
 * than one per vector.
 */
static void dv_triage(const struct validation_geometry *g,
		      struct validation_lap_deltas d,
		      const uint32_t *p, uint64_t nwords,
		      uint32_t first, uint64_t index_bias,
		      struct validation_triage *t)
{
	uint64_t run = dv_simd->lanes * DV_SIEVE_UNROLL;
	uint64_t i = 0;

	while (i < nwords) {
		uint64_t clean = dv_simd->sieve(p + i, nwords - i,
						first + g->mul * (uint32_t)i,
						g->mul);
		uint64_t take;

		i += clean;
		if (i >= nwords)
			break;

		run = clean ? (uint64_t)dv_simd->lanes * DV_SIEVE_UNROLL
			    : run * 2;
		take = (run < nwords - i) ? run : nwords - i;

		validation_triage_words(g, d, p + i, take,
					first + g->mul * (uint32_t)i,
					index_bias + i, t);
		i += take;
	}

	/*
	 * The misplacement test wants the words either side of the first bad
	 * one.  They are read back here rather than during the scan: by this
	 * point the chunk is already failing, and it is the word being
	 * reported, not its neighbours, that has to have been seen once.
	 */
	if (t->bad.index != UINT64_MAX && !t->has_bad_next &&
	    !t->has_bad_prev && t->bad.index >= index_bias) {
		uint64_t at = t->bad.index - index_bias;

		if (at + 1 < nwords) {
			t->bad_next_actual = p[at + 1];
			t->has_bad_next = 1;
		}
		if (at > 0) {
			t->bad_prev_actual = p[at - 1];
			t->has_bad_prev = 1;
		}
	}
}

/* ======================================================================
 * 2. Validator placement
 * ======================================================================
 *
 * Several perftest instances often run on one host, one per NIC, and each
 * starts its own validators.  Deriving a CPU from a thread index hands every
 * instance the same CPUs, so instead each process claims CPUs through
 * flock()ed files under a name older and newer builds both agree on.  The
 * kernel drops those locks when a process dies, so a crash never leaks a
 * claim, and the files are never unlinked, because unlinking a name another
 * process still holds open would let two processes each own one CPU.
 *
 * There is one policy and no way to ask for another: honour the process
 * affinity mask, prefer whole physical cores on the NIC's NUMA node, spread
 * across cache domains, coordinate with other processes, and fall back to
 * running unpinned inside the allowed mask.
 */

#define DV_LOCK_PREFIX      "perftest_dv_cpu"
#define DV_MAX_NBITS        (1 << 20)
#define DV_SYSFS_NBITS      (16 * 1024)

enum dv_placement {
	DV_PLACE_EXCLUSIVE = 0,	/* sole claimant of a CPU */
	DV_PLACE_FLOAT		/* unpinned within a CPU set */
};

struct dv_slot {
	enum dv_placement kind;
	int cpu;	/* EXCLUSIVE only, else -1 */
	int lock_fd;	/* holds the claim for the process lifetime, -1 if none */
};

struct dv_cpuset {
	cpu_set_t *set;
	size_t bytes;
	int nbits;
};

struct dv_affinity {
	int num;
	int debug;
	int numa_node;
	int nbits;
	struct dv_slot *slots;
	struct dv_cpuset float_set;	/* applied to FLOAT slots if non-empty */
	int have_float_set;
	struct dv_cpuset main_orig;	/* saved main-thread mask to restore */
	int have_main_orig;
	const char *reason;		/* why placement is not exclusive */
	atomic_int pin_failed;		/* validators set this, not reason */
};

/* --- CPU set helpers (CPU_ALLOC: logical CPU ids can exceed CPU_SETSIZE) -- */

static void dv_cpuset_release(struct dv_cpuset *cs)
{
	if (cs && cs->set) {
		CPU_FREE(cs->set);
		cs->set = NULL;
		cs->bytes = 0;
		cs->nbits = 0;
	}
}

static int dv_cpuset_alloc(struct dv_cpuset *cs, int nbits)
{
	cs->set = CPU_ALLOC(nbits);
	cs->bytes = 0;
	cs->nbits = 0;

	if (!cs->set)
		return -1;
	cs->bytes = CPU_ALLOC_SIZE(nbits);
	cs->nbits = nbits;
	CPU_ZERO_S(cs->bytes, cs->set);
	return 0;
}

/*
 * The affinity mask of the calling process, which already reflects cpusets,
 * taskset, numactl, --cpu_affinity and MPI binding.  Grows the allocation
 * until the kernel stops complaining, so hosts with more than CPU_SETSIZE
 * CPUs work.
 */
static int dv_get_process_mask(struct dv_cpuset *cs)
{
	int nbits;

	for (nbits = CPU_SETSIZE; nbits <= DV_MAX_NBITS; nbits *= 2) {
		if (dv_cpuset_alloc(cs, nbits) != 0)
			return -1;
		if (sched_getaffinity(0, cs->bytes, cs->set) == 0)
			return 0;
		dv_cpuset_release(cs);
		if (errno != EINVAL)
			return -1;
	}
	return -1;
}

#ifdef __linux__

/* --- sysfs topology --- */

static int dv_read_first_line(const char *path, char *buf, size_t len)
{
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	if (!fgets(buf, (int)len, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	return 0;
}

/* Parse a sysfs cpulist ("0-3,8,12-13") into `cs`.  Bits beyond the
 * allocation are dropped rather than treated as an error: the caller only
 * ever intersects the result with the process mask. */
static int dv_parse_cpulist(const char *s, struct dv_cpuset *cs)
{
	const char *p = s;
	int any = 0;

	while (*p) {
		char *end;
		long start, stop, cpu;

		while (*p == ',' || *p == ' ' || *p == '\t' || *p == '\n')
			p++;
		if (!*p)
			break;

		start = strtol(p, &end, 10);
		if (end == p)
			return -1;
		p = end;

		if (*p == '-') {
			p++;
			stop = strtol(p, &end, 10);
			if (end == p)
				return -1;
			p = end;
		} else {
			stop = start;
		}

		if (start < 0 || stop < start)
			return -1;

		for (cpu = start; cpu <= stop; cpu++)
			if (cpu < cs->nbits) {
				CPU_SET_S((size_t)cpu, cs->bytes, cs->set);
				any = 1;
			}
	}
	return any ? 0 : -1;
}

static int dv_read_cpulist_file(const char *path, struct dv_cpuset *cs)
{
	char buf[4096];

	if (dv_read_first_line(path, buf, sizeof(buf)) != 0)
		return -1;
	return dv_parse_cpulist(buf, cs);
}

/* Smallest CPU in a domain, used as the domain's identity. */
static int dv_leader_of(const struct dv_cpuset *domain)
{
	int cpu;

	for (cpu = 0; cpu < domain->nbits; cpu++)
		if (CPU_ISSET_S((size_t)cpu, domain->bytes, domain->set))
			return cpu;
	return -1;
}

static int dv_topology_leader(int cpu, const char *attr, int nbits)
{
	char path[256];
	struct dv_cpuset cs;
	int leader;

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/topology/%s", cpu, attr);

	if (dv_cpuset_alloc(&cs, nbits) != 0)
		return -1;
	if (dv_read_cpulist_file(path, &cs) != 0) {
		dv_cpuset_release(&cs);
		return -1;
	}
	leader = dv_leader_of(&cs);
	dv_cpuset_release(&cs);
	return leader;
}

/*
 * Leader of the cache domain of `cpu`.  `level` picks a specific cache
 * level; a negative level means the largest level present, the LLC.
 * Instruction caches are skipped.
 */
static int dv_cache_leader(int cpu, int level, int nbits)
{
	int idx;
	int best_level = -1;
	int best_leader = -1;

	for (idx = 0; idx < 16; idx++) {
		char path[256];
		char buf[64];
		struct dv_cpuset cs;
		int this_level, leader;

		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpu%d/cache/index%d/level",
			 cpu, idx);
		if (dv_read_first_line(path, buf, sizeof(buf)) != 0)
			continue;
		this_level = atoi(buf);

		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpu%d/cache/index%d/type",
			 cpu, idx);
		if (dv_read_first_line(path, buf, sizeof(buf)) == 0 &&
		    strncmp(buf, "Instruction", 11) == 0)
			continue;

		if (level >= 0 && this_level != level)
			continue;
		if (level < 0 && this_level <= best_level)
			continue;

		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list",
			 cpu, idx);
		if (dv_cpuset_alloc(&cs, nbits) != 0)
			continue;
		if (dv_read_cpulist_file(path, &cs) == 0) {
			leader = dv_leader_of(&cs);
			if (leader >= 0) {
				best_level = this_level;
				best_leader = leader;
			}
		}
		dv_cpuset_release(&cs);

		if (level >= 0 && best_leader >= 0)
			break;
	}
	return best_leader;
}

static int dv_max_node(void)
{
	char buf[256];
	const char *p;
	int max = -1;

	if (dv_read_first_line("/sys/devices/system/node/possible",
			       buf, sizeof(buf)) != 0 &&
	    dv_read_first_line("/sys/devices/system/node/online",
			       buf, sizeof(buf)) != 0)
		return -1;

	for (p = buf; *p; p++)
		if (*p >= '0' && *p <= '9') {
			char *end;
			long v = strtol(p, &end, 10);

			if (v > max)
				max = (int)v;
			p = end - 1;
		}
	return max;
}

/*
 * distance[] from `from` to every node, as published by sysfs.  The file has
 * one entry per online node, and online node IDs may have gaps; a node it
 * does not cover stays at INT_MAX, the farthest.
 */
static int dv_node_distances(int from, int *dist, int ndist)
{
	char path[256];
	char buf[1024];
	struct dv_cpuset online;
	const char *p;
	int node, n = 0;

	for (node = 0; node < ndist; node++)
		dist[node] = INT_MAX;
	if (from < 0)
		return 0;

	snprintf(path, sizeof(path),
		 "/sys/devices/system/node/node%d/distance", from);
	if (dv_read_first_line(path, buf, sizeof(buf)) != 0 ||
	    dv_cpuset_alloc(&online, ndist) != 0)
		return 0;
	if (dv_read_cpulist_file("/sys/devices/system/node/online",
				 &online) != 0)
		for (node = 0; node < ndist; node++)
			CPU_SET_S((size_t)node, online.bytes, online.set);

	node = 0;
	for (p = buf; *p; p++)
		if (*p >= '0' && *p <= '9') {
			char *end;
			long d = strtol(p, &end, 10);

			while (node < ndist &&
			       !CPU_ISSET_S((size_t)node, online.bytes,
					    online.set))
				node++;
			if (node == ndist)
				break;
			dist[node++] = (int)d;
			n++;
			p = end - 1;
		}
	dv_cpuset_release(&online);
	return n;
}
#endif /* __linux__ */

#ifdef __linux__

/* --- CPU ordering --- */

struct dv_cpu_info {
	int cpu;
	int tier;	/* NUMA distance rank from the NIC, 0 = local */
	int smt_rank;	/* position within the physical core, 0 = first */
	int deprio;	/* reasons to leave this CPU to somebody else */
	int l2_slot;	/* position of the core within its L2/cluster domain */
	int l2_rr;	/* position of the L2 domain within its LLC */
	int llc_rr;	/* position of the LLC domain within the tier */
};

/*
 * Ordering is a plain sort on this key vector.  The last keys vary fastest,
 * so consecutive picks land in different LLC domains, then in different
 * L2/cluster domains: validators stream megabytes each, and spreading them
 * keeps one cache (and, on chiplet parts, one die-to-IO link) from becoming
 * the bottleneck.  The earlier keys are hard preferences instead: stay on
 * the NIC's NUMA node, take whole physical cores before SMT siblings, and
 * leave contended CPUs for last.
 */
static int dv_cpu_info_cmp(const void *va, const void *vb)
{
	const struct dv_cpu_info *a = va;
	const struct dv_cpu_info *b = vb;
	int ka[7], kb[7];
	int i;

	ka[0] = a->tier;     kb[0] = b->tier;
	ka[1] = a->smt_rank; kb[1] = b->smt_rank;
	ka[2] = a->deprio;   kb[2] = b->deprio;
	ka[3] = a->l2_slot;  kb[3] = b->l2_slot;
	ka[4] = a->l2_rr;    kb[4] = b->l2_rr;
	ka[5] = a->llc_rr;   kb[5] = b->llc_rr;
	ka[6] = a->cpu;      kb[6] = b->cpu;

	for (i = 0; i < 7; i++)
		if (ka[i] != kb[i])
			return ka[i] < kb[i] ? -1 : 1;
	return 0;
}

struct dv_pair {
	int group;
	int value;
};

static int dv_pair_cmp(const void *va, const void *vb)
{
	const struct dv_pair *a = va;
	const struct dv_pair *b = vb;

	if (a->group != b->group)
		return a->group < b->group ? -1 : 1;
	if (a->value != b->value)
		return a->value < b->value ? -1 : 1;
	return 0;
}

/* Sort and de-duplicate in place; returns the surviving count. */
static int dv_pairs_compact(struct dv_pair *p, int n)
{
	int i, w = 0;

	if (n <= 0)
		return 0;
	qsort(p, (size_t)n, sizeof(*p), dv_pair_cmp);
	for (i = 1; i < n; i++)
		if (p[i].group != p[w].group || p[i].value != p[w].value)
			p[++w] = p[i];
	return w + 1;
}

/* Rank of `value` among the distinct values recorded against `group`. */
static int dv_pair_rank(const struct dv_pair *p, int n, int group, int value)
{
	int lo = 0, hi = n, first;

	while (lo < hi) {
		int mid = lo + (hi - lo) / 2;

		if (p[mid].group < group)
			lo = mid + 1;
		else
			hi = mid;
	}
	first = lo;
	while (lo < n && p[lo].group == group) {
		if (p[lo].value == value)
			return lo - first;
		lo++;
	}
	return 0;
}

/*
 * Build the deterministic preference-ordered CPU lists for `mask`:
 * `val_order` for validators and `dp_order` for the local data-path zone
 * (reserved so co-located perftest streams never starve each other's main
 * RDMA threads).  Returns total physical cores in `mask`, or -1 on OOM.
 */
static int dv_order_cpus(const struct dv_cpuset *mask, int numa_node,
			 int *val_order, int *nval_out, int *nval_t0_out,
			 int *dp_order, int *ndp_out, int max_order)
{
	struct dv_cpu_info *info = NULL;
	struct dv_pair *pairs = NULL;
	int *node_of = NULL;
	int *smt_leader = NULL;
	int *l2_leader = NULL;
	int *llc_leader = NULL;
	int *dist = NULL;
	int *tier_dist = NULL;
	int ncand = 0, npairs, ntier = 0;
	int max_node, nbits = mask->nbits;
	int i, j, cpu, rc = -1;
	int nphys, nval = 0, nval_t0 = 0, ndp = 0;

	for (cpu = 0; cpu < nbits; cpu++)
		if (CPU_ISSET_S((size_t)cpu, mask->bytes, mask->set))
			ncand++;
	if (ncand == 0)
		return 0;

	info = calloc((size_t)ncand, sizeof(*info));
	pairs = calloc((size_t)ncand, sizeof(*pairs));
	smt_leader = calloc((size_t)ncand, sizeof(*smt_leader));
	l2_leader = calloc((size_t)ncand, sizeof(*l2_leader));
	llc_leader = calloc((size_t)ncand, sizeof(*llc_leader));
	node_of = calloc((size_t)ncand, sizeof(*node_of));
	if (!info || !pairs || !smt_leader || !l2_leader || !llc_leader ||
	    !node_of)
		goto out;

	i = 0;
	for (cpu = 0; cpu < nbits; cpu++)
		if (CPU_ISSET_S((size_t)cpu, mask->bytes, mask->set))
			info[i++].cpu = cpu;

	/* Per-CPU domain identities. */
	for (i = 0; i < ncand; i++) {
		cpu = info[i].cpu;

		smt_leader[i] = dv_topology_leader(cpu, "thread_siblings_list",
						   nbits);
		if (smt_leader[i] < 0)
			smt_leader[i] = cpu;

		l2_leader[i] = dv_cache_leader(cpu, 2, nbits);
		if (l2_leader[i] < 0)
			l2_leader[i] = dv_topology_leader(cpu,
							  "cluster_cpus_list",
							  nbits);
		if (l2_leader[i] < 0)
			l2_leader[i] = smt_leader[i];

		llc_leader[i] = dv_cache_leader(cpu, -1, nbits);
		if (llc_leader[i] < 0)
			llc_leader[i] = 0;

		node_of[i] = -1;
	}

	/* smt_rank: how many siblings of this core sort before us. */
	for (i = 0; i < ncand; i++) {
		int rank = 0;

		for (j = 0; j < ncand; j++)
			if (smt_leader[j] == smt_leader[i] &&
			    info[j].cpu < info[i].cpu)
				rank++;
		info[i].smt_rank = rank;
	}

	/* CPU -> NUMA node, then distance tiers from the NIC's node. */
	max_node = dv_max_node();
	if (max_node >= 0) {
		struct dv_cpuset ncs;

		for (j = 0; j <= max_node; j++) {
			char path[256];

			snprintf(path, sizeof(path),
				 "/sys/devices/system/node/node%d/cpulist", j);
			if (dv_cpuset_alloc(&ncs, nbits) != 0)
				continue;
			if (dv_read_cpulist_file(path, &ncs) == 0)
				for (i = 0; i < ncand; i++)
					if (CPU_ISSET_S((size_t)info[i].cpu,
							ncs.bytes, ncs.set))
						node_of[i] = j;
			dv_cpuset_release(&ncs);
		}
	}

	if (numa_node >= 0 && max_node >= 0) {
		dist = calloc((size_t)max_node + 1, sizeof(*dist));
		tier_dist = calloc((size_t)max_node + 1, sizeof(*tier_dist));
		if (!dist || !tier_dist)
			goto out;

		if (dv_node_distances(numa_node, dist, max_node + 1) > 0) {
			/* Distinct distances, ascending: the tier ladder. */
			for (i = 0; i < ncand; i++) {
				int d;

				if (node_of[i] < 0 || node_of[i] > max_node)
					continue;
				d = dist[node_of[i]];
				for (j = 0; j < ntier; j++)
					if (tier_dist[j] == d)
						break;
				if (j == ntier)
					tier_dist[ntier++] = d;
			}
			for (i = 0; i < ntier; i++)
				for (j = i + 1; j < ntier; j++)
					if (tier_dist[j] < tier_dist[i]) {
						int t = tier_dist[i];

						tier_dist[i] = tier_dist[j];
						tier_dist[j] = t;
					}
			for (i = 0; i < ncand; i++) {
				int d;

				if (node_of[i] < 0 || node_of[i] > max_node) {
					info[i].tier = ntier;
					continue;
				}
				d = dist[node_of[i]];
				for (j = 0; j < ntier; j++)
					if (tier_dist[j] == d) {
						info[i].tier = j;
						break;
					}
			}
		}
	}

	/* Round-robin indices, innermost domain first. */
	for (i = 0; i < ncand; i++) {
		pairs[i].group = l2_leader[i];
		pairs[i].value = smt_leader[i];
	}
	npairs = dv_pairs_compact(pairs, ncand);
	for (i = 0; i < ncand; i++)
		info[i].l2_slot = dv_pair_rank(pairs, npairs, l2_leader[i],
					       smt_leader[i]);

	for (i = 0; i < ncand; i++) {
		pairs[i].group = llc_leader[i];
		pairs[i].value = l2_leader[i];
	}
	npairs = dv_pairs_compact(pairs, ncand);
	for (i = 0; i < ncand; i++)
		info[i].l2_rr = dv_pair_rank(pairs, npairs, llc_leader[i],
					     l2_leader[i]);

	for (i = 0; i < ncand; i++) {
		pairs[i].group = info[i].tier;
		pairs[i].value = llc_leader[i];
	}
	npairs = dv_pairs_compact(pairs, ncand);
	for (i = 0; i < ncand; i++)
		info[i].llc_rr = dv_pair_rank(pairs, npairs, info[i].tier,
					      llc_leader[i]);

	/* Keep the order identical across co-located processes (independent of
	 * which CPU the main thread happened to start on) so every stream
	 * agrees on the same validator vs data-path split.  CPU 0 still sorts
	 * last so interrupts and boot tasks stay off validator cores. */
	for (i = 0; i < ncand; i++)
		info[i].deprio = info[i].cpu == 0 ? 1 : 0;

	qsort(info, (size_t)ncand, sizeof(*info), dv_cpu_info_cmp);

	/* One candidate per allowed physical core.  When a cpuset contains only
	 * one SMT sibling, that sibling has rank 0 within the allowed set and is
	 * correctly treated as the usable representative of its core. */
	nphys = 0;
	for (i = 0; i < ncand; i++)
		if (info[i].smt_rank == 0)
			info[nphys++] = info[i];

	/* Reserve the tail quarter (at least one core on the local tier when
	 * 2+ physical cores are available) for main RDMA threads; skip the
	 * tail quarter of remote tiers too so spilling validators never invade
	 * another socket's data-path cores. */
	for (i = 0; i < nphys; ) {
		int t = info[i].tier;
		int s = i, e = i;
		int m, r;

		while (e < nphys && info[e].tier == t)
			e++;
		m = e - s;
		r = m / 4;
		if (s == 0 && nphys >= 2 && r < 1)
			r = 1;
		for (j = s; j < e - r && nval < max_order; j++) {
			val_order[nval++] = info[j].cpu;
			if (s == 0)
				nval_t0++;
		}
		if (s == 0)
			for (j = e - r; j < e && ndp < max_order; j++)
				dp_order[ndp++] = info[j].cpu;
		i = e;
	}

	*nval_out = nval;
	*nval_t0_out = nval_t0;
	*ndp_out = ndp;
	rc = nphys;

out:
	free(info);
	free(pairs);
	free(smt_leader);
	free(l2_leader);
	free(llc_leader);
	free(node_of);
	free(dist);
	free(tier_dist);
	return rc;
}

/* --- cross-process CPU claiming --- */

/* Writable directory for the lock files, or NULL when there is none. */
static const char *dv_lock_dir(void)
{
	static const char *cached;
	static int resolved;
	const char *candidates[3];
	int i;

	if (resolved)
		return cached;
	resolved = 1;

	candidates[0] = getenv("PERFTEST_LOCK_DIR");
	candidates[1] = "/dev/shm";
	candidates[2] = "/tmp";

	for (i = 0; i < 3; i++) {
		if (!candidates[i] || !candidates[i][0])
			continue;
		if (access(candidates[i], W_OK | X_OK) == 0) {
			cached = candidates[i];
			return cached;
		}
	}
	return NULL;
}

/*
 * Claim `cpu`.  Returns a descriptor that holds the claim, or -1 if somebody
 * else has it.  The descriptor stays open for the lifetime of the process so
 * the kernel releases the claim on exit, crash or SIGKILL.  The ".0" suffix
 * is the name other perftest builds lock, so it has to stay.
 */
static int dv_claim_cpu(const char *dir, int cpu)
{
	char path[512];
	struct stat st;
	int fd;

	snprintf(path, sizeof(path), "%s/%s%d.0", dir, DV_LOCK_PREFIX, cpu);

	fd = open(path, O_RDONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0666);
	if (fd < 0)
		return -1;

	/* Let other runs reach the lock file if our umask cleared bits, but
	 * only change the permissions on a regular file we own. */
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_nlink == 1 && st.st_uid == geteuid())
		(void)fchmod(fd, 0666);

	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Build a cpuset from `n` CPU ids; returns -1 if empty or OOM. */
static int dv_cpuset_from_list(struct dv_cpuset *cs, int nbits,
			       const int *cpus, int n)
{
	int i;

	if (n <= 0 || dv_cpuset_alloc(cs, nbits) != 0)
		return -1;
	for (i = 0; i < n; i++)
		if (cpus[i] >= 0 && cpus[i] < nbits)
			CPU_SET_S((size_t)cpus[i], cs->bytes, cs->set);
	return 0;
}
#endif /* __linux__ */

static void dv_slots_init(struct dv_affinity *aff)
{
	int i;

	for (i = 0; i < aff->num; i++) {
		aff->slots[i].kind = DV_PLACE_FLOAT;
		aff->slots[i].cpu = -1;
		aff->slots[i].lock_fd = -1;
	}
}

/*
 * Plan placement for `num_validators` threads.  Never fails in a way that
 * blocks the test: on any error every validator is left unpinned.  Returns
 * NULL only when out of memory.
 *
 * The claims have to be taken as one batch on the main thread, so that
 * concurrent perftest processes cannot interleave and end up sharing CPUs.
 */
static struct dv_affinity *dv_affinity_plan(int num_validators, int numa_node,
					    int debug)
{
	struct dv_affinity *aff;

	if (num_validators <= 0)
		return NULL;

	aff = calloc(1, sizeof(*aff));
	if (!aff)
		return NULL;
	aff->slots = calloc((size_t)num_validators, sizeof(*aff->slots));
	if (!aff->slots) {
		free(aff);
		return NULL;
	}

	aff->num = num_validators;
	aff->debug = debug;
	aff->numa_node = numa_node;
	aff->nbits = CPU_SETSIZE;
	dv_slots_init(aff);

#ifdef __linux__
	{
		struct dv_cpuset mask;
		int *val_order = NULL, *dp_order = NULL;
		int nphys = 0, nval = 0, nval_t0 = 0, ndp = 0;
		int allowed, desired = num_validators;
		int claim_limit, claimed = 0, k;
		const char *dir;

		if (dv_get_process_mask(&mask) != 0) {
			aff->reason = "CPU affinity mask unavailable";
			aff->num = 1;
			return aff;
		}
		aff->nbits = mask.nbits;
		allowed = CPU_COUNT_S(mask.bytes, mask.set);

		if (allowed < 2) {
			aff->reason = "only one CPU available to this process";
			aff->num = 1;
			dv_cpuset_release(&mask);
			return aff;
		}

		dir = dv_lock_dir();
		if (!dir) {
			aff->reason = "no writable directory for CPU lock files";
			aff->num = 1;
			dv_cpuset_release(&mask);
			return aff;
		}

		val_order = calloc((size_t)allowed, sizeof(*val_order));
		dp_order = calloc((size_t)allowed, sizeof(*dp_order));
		if (val_order && dp_order)
			nphys = dv_order_cpus(&mask, numa_node,
					      val_order, &nval, &nval_t0,
					      dp_order, &ndp, allowed);
		if (nphys <= 0 || nval <= 0) {
			aff->reason = "could not read CPU topology";
			aff->num = 1;
			free(val_order);
			free(dp_order);
			dv_cpuset_release(&mask);
			return aff;
		}

		/* Keep fallback validators inside the validator zone too so
		 * they never spill onto reserved data-path cores. */
		if (dv_cpuset_from_list(&aff->float_set, mask.nbits, val_order,
					nval_t0 > 0 ? nval_t0 : nval) == 0)
			aff->have_float_set = 1;

		/* Move the main RDMA thread into the validator-free data-path
		 * zone; validator threads override their own affinity in
		 * dv_affinity_apply(). */
		if (ndp > 0) {
			struct dv_cpuset dp_set;

			if (dv_cpuset_from_list(&dp_set, mask.nbits,
						dp_order, ndp) == 0) {
				if (pthread_setaffinity_np(pthread_self(),
							   dp_set.bytes,
							   dp_set.set) == 0) {
					aff->main_orig = mask;
					aff->have_main_orig = 1;
					mask.set = NULL;
				}
				dv_cpuset_release(&dp_set);
			}
		}

		/*
		 * Only exclusive physical-core claims inside the validator
		 * zone become validators; reduce the count instead of stacking
		 * shared threads.
		 */
		claim_limit = desired < nval ? desired : nval;
		for (k = 0; k < nval && claimed < claim_limit; k++) {
			int fd = dv_claim_cpu(dir, val_order[k]);

			if (fd < 0)
				continue;
			aff->slots[claimed].kind = DV_PLACE_EXCLUSIVE;
			aff->slots[claimed].cpu = val_order[k];
			aff->slots[claimed].lock_fd = fd;
			claimed++;
		}
		if (claimed == 0) {
			aff->num = 1;
			aff->reason = "no physical CPU available for an exclusive claim";
		} else {
			aff->num = claimed;
			if (claimed < desired)
				aff->reason =
					"validator count reduced to exclusive CPU claims";
		}

		free(val_order);
		free(dp_order);
		dv_cpuset_release(&mask);
	}
#else
	aff->reason = "CPU pinning is only implemented on Linux";
#endif
	return aff;
}

/*
 * Apply validator `id`'s slot to the calling thread.  Called from the
 * validator thread itself; downgrades the slot to unpinned if it fails.
 */
static void dv_affinity_apply(struct dv_affinity *aff, int id)
{
#ifdef __linux__
	struct dv_slot *slot;
	struct dv_cpuset one;

	if (!aff || id < 0 || id >= aff->num)
		return;
	slot = &aff->slots[id];

	if (slot->kind == DV_PLACE_FLOAT) {
		if (aff->have_float_set)
			pthread_setaffinity_np(pthread_self(),
					       aff->float_set.bytes,
					       aff->float_set.set);
		return;
	}

	if (dv_cpuset_alloc(&one, aff->nbits) != 0)
		return;
	CPU_SET_S((size_t)slot->cpu, one.bytes, one.set);

	if (pthread_setaffinity_np(pthread_self(), one.bytes, one.set) != 0) {
		/* A CPU we cannot actually use must not stay reserved. */
		if (slot->lock_fd >= 0) {
			close(slot->lock_fd);
			slot->lock_fd = -1;
		}
		slot->kind = DV_PLACE_FLOAT;
		slot->cpu = -1;
		atomic_store(&aff->pin_failed, 1);
		if (aff->have_float_set)
			pthread_setaffinity_np(pthread_self(),
					       aff->float_set.bytes,
					       aff->float_set.set);
	}
	dv_cpuset_release(&one);
#else
	(void)aff;
	(void)id;
#endif
}

static void dv_affinity_destroy(struct dv_affinity *aff)
{
	int i;

	if (!aff)
		return;

	for (i = 0; i < aff->num; i++)
		if (aff->slots[i].lock_fd >= 0) {
			close(aff->slots[i].lock_fd);
			aff->slots[i].lock_fd = -1;
		}
#ifdef __linux__
	if (aff->have_main_orig) {
		pthread_setaffinity_np(pthread_self(),
				       aff->main_orig.bytes,
				       aff->main_orig.set);
		dv_cpuset_release(&aff->main_orig);
	}
#endif
	dv_cpuset_release(&aff->float_set);
	free(aff->slots);
	free(aff);
}

static void dv_count_kinds(const struct dv_affinity *aff, int *excl,
			   int *floating)
{
	int i;

	*excl = *floating = 0;
	for (i = 0; i < aff->num; i++)
		if (aff->slots[i].kind == DV_PLACE_EXCLUSIVE)
			(*excl)++;
		else
			(*floating)++;
}

/* Non-zero when at least one validator did not get a CPU to itself. */
static int dv_affinity_degraded(const struct dv_affinity *aff)
{
	int excl, floating;

	if (!aff)
		return 0;
	dv_count_kinds(aff, &excl, &floating);
	return aff->reason || floating > 0;
}

static void dv_affinity_summary(const struct dv_affinity *aff, char *buf,
				size_t len)
{
	const char *reason;
	int excl, floating;

	if (!aff || !buf || len == 0)
		return;

	reason = aff->reason;
	if (!reason && atomic_load(&aff->pin_failed))
		reason = "pinning a validator thread failed";
	dv_count_kinds(aff, &excl, &floating);
	snprintf(buf, len,
		 "%d/%d validator threads have a CPU to themselves "
		 "(%d unpinned)%s%s",
		 excl, aff->num, floating,
		 reason ? ": " : "", reason ? reason : "");
}

static void dv_affinity_print_map(const struct dv_affinity *aff)
{
	int i;

	if (!aff)
		return;

	for (i = 0; i < aff->num; i++) {
		const struct dv_slot *s = &aff->slots[i];

		if (s->kind == DV_PLACE_FLOAT) {
			printf("  Validator[%d]: unpinned\n", i);
			continue;
		}
		printf("  Validator[%d]: CPU %d (exclusive)\n", i, s->cpu);
	}
}

/* ======================================================================
 * 3. The validator engine
 * ====================================================================== */

/*
 * How many validators a run gets.  The per-QP figures below are a proxy for
 * the work, not a measurement of it: a QP's chunks complete in order, so one
 * thread per QP would serialise behind the slowest chunk, and the second
 * (third, under READ) gives the ring somewhere to put the next marker while
 * the first is still being scanned.  Past a handful of QPs the proxy stops
 * tracking anything -- the link, not the QP count, bounds the arrival rate --
 * so the per-mode ceilings cut it off there.  32 stays as the ceiling on the
 * thread array itself, which no mode can now reach.
 */
#define HOST_VALIDATION_MAX_VALIDATORS       32
#define HOST_VALIDATION_MAX_VALIDATORS_WRITE 8
#define HOST_VALIDATION_MAX_VALIDATORS_READ  12
#define HOST_VALIDATION_DEFAULT_VALIDATORS   4

/* Iterations of an idle scan before the stop flag is rechecked. */
#define DV_SPIN_CHECK_INTERVAL 1024

/* Chunks this small are drained depth-first: a marker that has moved again
 * by the time we finish is cheaper to re-read than to come back to. */
#define DV_REPOLL_THRESHOLD_BYTES (64 * 1024)

/*
 * Idle back-off.  A marker fires once per chunk, every couple of hundred
 * microseconds even on a saturated link, while a poll costs nanoseconds; a
 * validator that spins flat out therefore spends almost all of its time
 * stealing cycles from whichever validator does have a chunk to scan.  Spin
 * for a fraction of the observed inter-chunk gap, then poll on a timer.
 * Chunks arriving faster than the fast-gap threshold keep pure spinning,
 * where wake-up latency would eat into the ring's slack.
 */
#define DV_IDLE_FAST_GAP_NS    200000ULL
#define DV_IDLE_MAX_SPIN_NS     50000ULL
#define DV_IDLE_MAX_SLEEP_NS    20000ULL
#define DV_IDLE_FIRST_SPIN_NS 1000000ULL
#define DV_IDLE_FIRST_SLEEP_NS  10000ULL

/* One chunk a validator owns, resolved once at init. */
struct dv_marker {
	volatile uint64_t *marker_ptr;
	/* The chunk the sender fills just before this one.  How far it has
	 * got is the only evidence that the sender has come back round to
	 * this chunk; see validation_pred_reached(). */
	volatile uint64_t *pred_marker_ptr;
	uint64_t last_seen;
	uint8_t *chunk_data;
	uint32_t qp_id;
	uint32_t chunk_id;
	uint32_t first_slot;	/* chunk_id * ops_per_chunk */
};

static inline uint64_t dv_marker_load(const volatile uint64_t *marker)
{
	/*
	 * The real writer is the NIC; the test harness uses an atomic CPU
	 * store.  An acquire load is correct for both and gives race tools the
	 * same synchronization edge the hardware contract supplies.
	 */
	return __atomic_load_n((const uint64_t *)marker, __ATOMIC_ACQUIRE);
}

struct dv_validator_stats {
	uint64_t work_items_processed;
	uint64_t chunks_validated;
	uint64_t bytes_validated;
	uint64_t markers_scanned;
	uint64_t markers_hit;
	uint64_t scan_cycles;
	uint64_t skipped_steps;
	uint64_t unverified_chunks;
	uint64_t unverified_bytes;
	uint64_t late_writes;
};

/*
 * Per-validator context, 128-byte aligned so adjacent validators cannot
 * false-share.  Each validator exclusively owns markers taken from across
 * all QPs, polls them itself, and validates inline with no queue handoff.
 */
struct dv_validator {
	int id;
	struct host_validation_ctx *parent;
	pthread_t thread;
	int thread_live;
	atomic_int running;
	struct dv_validator_stats stats;

	struct dv_marker *own_markers;
	uint32_t own_marker_count;
} __attribute__((aligned(128)));

struct host_validation_ctx {
	void *buffer_base;
	struct validation_geometry geom;
	int validation_mode;
	int debug_enabled;
	int numa_node;
	struct dv_affinity *affinity;

	volatile uint64_t *tail_markers;
	uint8_t *recv_slots;
	uint32_t total_markers;

	atomic_int stop_flag;
	atomic_int validators_running;

	int num_validators;
	struct dv_validator *validators;

	atomic_uint_fast64_t errors_found;
	atomic_int has_error;
	struct validation_error_info error;
};

#define HDBG(ctx, fmt, ...)						\
	do {								\
		if ((ctx)->debug_enabled)				\
			printf(VALIDATION_LOG_PREFIX " " fmt,		\
			       ##__VA_ARGS__);				\
	} while (0)

static struct host_validation_ctx *dv_ctx_of(struct memory_ctx *ctx)
{
	struct host_memory_ctx *host_ctx =
		container_of(ctx, struct host_memory_ctx, base);

	return host_ctx->validation_ctx;
}

/*
 * Monotonic nanoseconds.  Only called off the scan hot path: once per scan
 * cycle that found a chunk, and once per DV_SPIN_CHECK_INTERVAL empty scans.
 */
static inline uint64_t dv_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void dv_idle_backoff(uint64_t gap_ns, uint64_t last_hit_ns)
{
	uint64_t spin_ns, sleep_ns, idle_ns;
	struct timespec ts;

	if (gap_ns && gap_ns < DV_IDLE_FAST_GAP_NS) {
		cpu_relax();
		return;
	}

	if (!gap_ns) {
		spin_ns = DV_IDLE_FIRST_SPIN_NS;
		sleep_ns = DV_IDLE_FIRST_SLEEP_NS;
	} else {
		spin_ns = gap_ns / 8;
		if (spin_ns > DV_IDLE_MAX_SPIN_NS)
			spin_ns = DV_IDLE_MAX_SPIN_NS;
		sleep_ns = gap_ns / 16;
		if (sleep_ns > DV_IDLE_MAX_SLEEP_NS)
			sleep_ns = DV_IDLE_MAX_SLEEP_NS;
	}

	idle_ns = dv_now_ns() - last_hit_ns;
	if (idle_ns < spin_ns || sleep_ns == 0) {
		cpu_relax();
		return;
	}

	ts.tv_sec = 0;
	ts.tv_nsec = (long)sleep_ns;
	nanosleep(&ts, NULL);
}

/*
 * The count policy, with every input passed in rather than measured.
 * `available_cores` is the CPUs of the NIC's NUMA node, or of the host when
 * that is unknown; <= 0 means do not apply the core limit at all.
 */
static int dv_count_validators(uint32_t num_qps, uint32_t total_markers,
			       int validation_mode, int available_cores)
{
	int is_read = validation_mode == VALIDATION_MODE_READ;
	int mode_max = is_read ? HOST_VALIDATION_MAX_VALIDATORS_READ
			       : HOST_VALIDATION_MAX_VALIDATORS_WRITE;
	int num = (int)num_qps * (is_read ? 3 : 2);
	int marker_need = (int)((total_markers + 1u) / 2u);

	if (num < HOST_VALIDATION_DEFAULT_VALIDATORS)
		num = HOST_VALIDATION_DEFAULT_VALIDATORS;
	/* Adaptive rings can contain far more markers than the old static
	 * geometry.  Keep each validator's hot polling set near two markers
	 * until the per-mode CPU ceiling is reached. */
	if (num < marker_need)
		num = marker_need;

	/* A helper thread may not take more than half the node it shares
	 * with the data path.  Applied before the ceilings, so a small node
	 * can still take the count under the usual minimum. */
	if (available_cores > 0 && num > available_cores / 2)
		num = available_cores / 2;

	if (num > mode_max)
		num = mode_max;

	if (num > HOST_VALIDATION_MAX_VALIDATORS)
		num = HOST_VALIDATION_MAX_VALIDATORS;
	if ((uint32_t)num > total_markers)
		num = (int)total_markers;
	if (num < 1)
		num = 1;

	return num;
}

/* The affinity planner applies the allowed/exclusive physical-core limit. */
static int dv_num_validators(const struct validation_geometry *g,
			     int validation_mode, int numa_node)
{
	(void)numa_node;

	return dv_count_validators(g->num_qps,
				   g->num_qps * g->chunks_per_qp,
				   validation_mode, 0);
}

/* --- the window payload ------------------------------------------------- */

/*
 * A chunk holds ops_per_chunk messages, slot_stride bytes apart.  When the
 * geometry is dense every message is exactly one source window wide, so the
 * whole chunk is one unbroken run of the ramp and a single scan covers it.
 * Otherwise the messages are walked one at a time: the expected first word
 * advances by the window step per message, and 1-3 trailing bytes are
 * compared under a mask when the size is not a multiple of four.
 */
static inline uint32_t dv_chunk_first_word(const struct validation_geometry *g,
					   const struct dv_marker *e,
					   uint32_t lap)
{
	return validation_word_at(g, lap, e->qp_id, e->first_slot, 0);
}

/* Fast path: 1 if anything in the chunk is not the word it should be. */
static int dv_scan_chunk(const struct validation_geometry *g,
			 const struct dv_marker *e, uint32_t lap)
{
	const uint8_t *data = e->chunk_data;
	uint32_t first = dv_chunk_first_word(g, e, lap);
	uint32_t step = g->src_slot_step * g->mul;
	uint32_t m;

	if (g->dense)
		return dv_scan((const uint32_t *)data, g->chunk_bytes / 4,
			       first, g->mul) >= 0;

	for (m = 0; m < g->ops_per_chunk; m++, first += step) {
		const uint8_t *msg = data + (uint64_t)m * g->slot_stride;

		if (g->msg_words &&
		    dv_scan((const uint32_t *)msg, g->msg_words, first,
			    g->mul) >= 0)
			return 1;

		if (g->msg_tail) {
			uint32_t want = first + g->mul * g->msg_words;
			uint32_t got = validation_tail_load(msg +
						g->msg_words * 4);
			uint32_t mask = validation_tail_mask(g->msg_tail);

			if ((got & mask) != (want & mask))
				return 1;
		}
	}

	return 0;
}

/*
 * Slow path: classify a range of chunk-relative word indices.  Padding words
 * between messages are never written and never examined, so an index always
 * falls inside a message or on its masked tail.
 */
static void dv_triage_range(const struct validation_geometry *g,
			    const struct dv_marker *e, uint32_t lap,
			    uint64_t wfirst, uint64_t wlast,
			    struct validation_triage *t)
{
	struct validation_lap_deltas d = validation_lap_deltas_for(g, lap);
	const uint8_t *data = e->chunk_data;
	uint64_t spw = g->slot_stride / 4;
	uint64_t m, m0, m1;

	if (g->dense && wfirst == 0 && wlast + 1 == g->chunk_bytes / 4) {
		dv_triage(g, d, (const uint32_t *)data, g->chunk_bytes / 4,
			  dv_chunk_first_word(g, e, lap), 0, t);
		return;
	}

	m0 = wfirst / spw;
	m1 = wlast / spw;
	if (m1 >= g->ops_per_chunk)
		m1 = g->ops_per_chunk - 1;

	for (m = m0; m <= m1; m++) {
		const uint8_t *msg = data + m * g->slot_stride;
		uint32_t base = validation_word_at(g, lap, e->qp_id,
					e->first_slot + (uint32_t)m, 0);
		uint64_t lo = m * spw;
		uint64_t a = (wfirst > lo) ? wfirst - lo : 0;
		uint64_t b = (wlast < lo + spw - 1) ? wlast - lo : spw - 1;

		if (a < g->msg_words) {
			uint64_t hi = (b < g->msg_words) ? b : g->msg_words - 1;

			dv_triage(g, d, (const uint32_t *)msg + a, hi - a + 1,
				  base + g->mul * (uint32_t)a, lo + a, t);
		}

		if (g->msg_tail && a <= g->msg_words && b >= g->msg_words)
			validation_triage_tail(d,
					validation_tail_load(msg +
						g->msg_words * 4),
					g->msg_tail,
					base + g->mul * g->msg_words,
					lo + g->msg_words, t);
	}
}

static inline void dv_triage_chunk(const struct validation_geometry *g,
				   const struct dv_marker *e, uint32_t lap,
				   struct validation_triage *t)
{
	validation_triage_init(t);
	dv_triage_range(g, e, lap, 0,
			(uint64_t)g->ops_per_chunk * (g->slot_stride / 4) - 1,
			t);
}

static void dv_record_error(struct host_validation_ctx *ctx,
			    const struct validation_geometry *g,
			    const struct validation_triage *t,
			    enum validation_error_kind kind, uint32_t age,
			    uint32_t qp, uint32_t chunk)
{
	int unclaimed = 0;

	if (atomic_compare_exchange_strong(&ctx->has_error, &unclaimed, 1))
		validation_fill_error(g, t, kind, age, qp, chunk, &ctx->error);

	atomic_fetch_add(&ctx->errors_found, 1);
}

/*
 * Work out what a failed scan actually was, and record it if it is real.
 * Returns the bytes of the chunk that ended up with no settled answer, or
 * UINT64_MAX for a REAL error (failed bytes are never credited as validated).
 *
 * Words that disagreed are re-read until they stop changing, because data
 * from another pass means two different things -- the sender is ahead of
 * this validator, or writes went missing -- and only time and the markers
 * tell them apart.
 */
static uint64_t dv_resolve(struct dv_validator *v, const struct dv_marker *e,
			   uint64_t marker_val, uint32_t lap)
{
	struct host_validation_ctx *ctx = v->parent;
	const struct validation_geometry *g = &ctx->geom;
	const struct validation_triage *report;
	struct validation_triage t, r;
	struct validation_settle s;
	int done, marker_moved;

	dv_triage_chunk(g, e, lap, &t);

	/* Read the marker after the triage: a late read can only leave a
	 * chunk unverified, never turn corruption into a clean pass. */
	marker_moved = dv_marker_load(e->marker_ptr) != marker_val;
	done = validation_decide(g, &t, marker_moved,
				 dv_now_ns(), &s);
	report = &t;

	while (!done) {
		cpu_relax();

		validation_triage_init(&r);
		dv_triage_range(g, e, lap, t.first_nonok, t.last_nonok, &r);

		done = validation_settle_step(&r,
				dv_marker_load(e->marker_ptr) != marker_val,
				validation_pred_reached(g, e->chunk_id,
							marker_val,
							dv_marker_load(
								e->pred_marker_ptr)),
				atomic_load(&ctx->stop_flag),
				dv_now_ns(), &s);
		if (done)
			report = &r;
	}

	switch (s.verdict) {
	case VALIDATION_VERDICT_CLEAN:
	case VALIDATION_VERDICT_LATE:
		if (s.verdict == VALIDATION_VERDICT_LATE)
			v->stats.late_writes++;
		return 0;
	case VALIDATION_VERDICT_UNVERIFIED:
		v->stats.unverified_chunks++;
		v->stats.unverified_bytes += t.nonok_bytes;
		return t.nonok_bytes;
	case VALIDATION_VERDICT_REAL:
	default:
		break;
	}

	dv_record_error(ctx, g, report, s.kind, s.age, e->qp_id, e->chunk_id);
	return UINT64_MAX;
}

/* --- the validator thread ----------------------------------------------- */

/* Validate one marker transition.  Returns 1 if validated, 0 on a stop. */
static inline int dv_validate_marker(struct dv_validator *v,
				     struct dv_marker *e, uint64_t marker_val)
{
	struct host_validation_ctx *ctx = v->parent;
	const struct validation_geometry *g = &ctx->geom;
	uint64_t payload, unverified;
	uint32_t lap;
	uint64_t delta;

	if (marker_val == 0) {
		e->last_seen = marker_val;
		return 0;
	}

	atomic_thread_fence(memory_order_acquire);

	delta = marker_val - e->last_seen;
	if (delta > 1)
		v->stats.skipped_steps += delta - 1;

	lap = validation_marker_lap(g, marker_val);

	payload = (uint64_t)g->ops_per_chunk * g->msg_bytes;
	unverified = 0;

	if (dv_scan_chunk(g, e, lap)) {
		unverified = dv_resolve(v, e, marker_val, lap);
	}

	v->stats.work_items_processed += g->ops_per_chunk;
	if (unverified == UINT64_MAX) {
		e->last_seen = marker_val;
		return 1;
	}

	/* Only the bytes that were read holding the value this pass wrote
	 * count as checked.  A chunk the sender was rewriting contributes
	 * the words that were still right and nothing else. */
	v->stats.bytes_validated += payload - unverified;
	if (!unverified)
		v->stats.chunks_validated++;
	e->last_seen = marker_val;

	return 1;
}

static void *dv_validator_thread(void *arg)
{
	struct dv_validator *v = (struct dv_validator *)arg;
	struct host_validation_ctx *ctx = v->parent;
	struct dv_marker *my_markers = v->own_markers;
	uint32_t my_marker_count = v->own_marker_count;

	/* Re-poll in WRITE mode only: drains bursty markers depth-first. */
	int repoll = ctx->validation_mode == VALIDATION_MODE_WRITE &&
		     ctx->geom.chunk_bytes <= DV_REPOLL_THRESHOLD_BYTES;
	int should_run = 1;
	uint32_t spin_count = 0;

	/* Observed inter-chunk gap, smoothed; 0 until two chunks have been
	 * seen, because the first one measures connection setup. */
	uint64_t gap_ns = 0;
	uint64_t last_hit_ns = dv_now_ns();
	int have_hit = 0;

	/* Placement was planned at init; claim it before announcing that this
	 * validator is up, so start() can report the final map once every
	 * thread is running. */
	dv_affinity_apply(ctx->affinity, v->id);

#if defined(__linux__) && defined(PR_SET_TIMERSLACK)
	prctl(PR_SET_TIMERSLACK, 1000UL, 0, 0, 0);
#endif

	atomic_store(&v->running, 1);
	atomic_fetch_add(&ctx->validators_running, 1);

	while (should_run) {
		int found_work = 0;
		uint32_t m;

		v->stats.scan_cycles++;

		for (m = 0; m < my_marker_count; m++) {
			struct dv_marker *e = &my_markers[m];
			uint64_t marker_val;

			if (m + 1 < my_marker_count)
				__builtin_prefetch((const void *)
					my_markers[m + 1].marker_ptr, 0, 0);

			marker_val = dv_marker_load(e->marker_ptr);
			while (marker_val != e->last_seen && marker_val != 0) {
				found_work = 1;
				v->stats.markers_hit++;

				if (!dv_validate_marker(v, e, marker_val))
					break;
				if (!repoll)
					break;

				marker_val = dv_marker_load(e->marker_ptr);
			}

			v->stats.markers_scanned++;
		}

		if (!found_work) {
			if (++spin_count < DV_SPIN_CHECK_INTERVAL) {
				cpu_relax();
			} else {
				spin_count = 0;
				should_run = !atomic_load(&ctx->stop_flag);
				if (should_run)
					dv_idle_backoff(gap_ns, last_hit_ns);
			}
		} else {
			uint64_t now = dv_now_ns();

			spin_count = 0;

			if (have_hit) {
				uint64_t sample = now - last_hit_ns;

				gap_ns = gap_ns
					 ? (gap_ns * 7 + sample) / 8
					 : sample;
			}
			have_hit = 1;
			last_hit_ns = now;
		}
	}

	/* Final drain. */
	{
		uint32_t m;

		for (m = 0; m < my_marker_count; m++) {
			struct dv_marker *e = &my_markers[m];
			uint64_t marker_val = dv_marker_load(e->marker_ptr);

			if (marker_val == e->last_seen || marker_val == 0)
				continue;

			v->stats.markers_hit++;
			dv_validate_marker(v, e, marker_val);
		}
	}

	atomic_store(&v->running, 0);
	atomic_fetch_sub(&ctx->validators_running, 1);

	return NULL;
}

/* --- init and teardown -------------------------------------------------- */

/* Join every started thread and free the marker arrays.  Idempotent. */
static void dv_free_validators(struct host_validation_ctx *ctx)
{
	int i;

	if (!ctx->validators)
		return;

	for (i = 0; i < ctx->num_validators; i++) {
		if (ctx->validators[i].thread_live) {
			pthread_join(ctx->validators[i].thread, NULL);
			ctx->validators[i].thread_live = 0;
		}
		free(ctx->validators[i].own_markers);
		ctx->validators[i].own_markers = NULL;
	}
	free(ctx->validators);
	ctx->validators = NULL;
}

static void dv_print_marker_distribution(const struct host_validation_ctx *ctx)
{
	uint32_t num_qps = ctx->geom.num_qps;
	uint32_t mask_words = (num_qps + 31) / 32;
	int i;

	printf(VALIDATION_LOG_PREFIX " Marker distribution over %d validators"
	       " (%u markers):\n", ctx->num_validators, ctx->total_markers);

	for (i = 0; i < ctx->num_validators; i++) {
		const struct dv_validator *v = &ctx->validators[i];
		uint32_t *qp_mask = calloc(mask_words, sizeof(uint32_t));
		uint32_t qp_count = 0;

		if (qp_mask) {
			uint32_t s, w, b;

			for (s = 0; s < v->own_marker_count; s++) {
				uint32_t q = v->own_markers[s].qp_id;

				qp_mask[q / 32] |= 1u << (q % 32);
			}
			for (w = 0; w < mask_words; w++)
				for (b = 0; b < 32; b++)
					if (qp_mask[w] & (1u << b))
						qp_count++;
			free(qp_mask);
		}
		printf("  Validator[%d]: %u markers across %u QPs\n", i,
		       v->own_marker_count, qp_count);
	}
}

/*
 * Walk markers in chunk-major, QP-interleaved order so each validator gets
 * markers from all (or most) QPs, which balances the load regardless of
 * per-QP traffic skew.  Each validator's markers are then sorted by index,
 * so its polling walks memory forwards.
 *
 * Returns 0 on success, -1 on allocation failure.
 */
static int dv_distribute_markers(struct host_validation_ctx *ctx)
{
	const struct validation_geometry *g = &ctx->geom;
	uint32_t num_qps = g->num_qps;
	uint32_t chunks_per_qp = g->chunks_per_qp;
	uint32_t nv = (uint32_t)ctx->num_validators;
	uint32_t tm = ctx->total_markers;
	uint32_t base_count = tm / nv;
	uint32_t remainder = tm % nv;
	uint32_t *order;
	uint32_t pos = 0, logical_pos = 0;
	uint32_t qp, chunk;
	int i;

	order = calloc(tm, sizeof(*order));
	if (!order) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" could not allocate the marker order\n");
		return -1;
	}

	for (chunk = 0; chunk < chunks_per_qp; chunk++)
		for (qp = 0; qp < num_qps; qp++)
			order[pos++] = qp * chunks_per_qp + chunk;

	for (i = 0; i < ctx->num_validators; i++) {
		struct dv_validator *v = &ctx->validators[i];
		uint32_t count = base_count + ((uint32_t)i < remainder ? 1 : 0);
		uint32_t *mine = order + logical_pos;
		uint32_t a, slot;

		logical_pos += count;
		v->own_marker_count = count;
		v->own_markers = calloc(count ? count : 1,
					sizeof(*v->own_markers));
		if (!v->own_markers) {
			fprintf(stderr, VALIDATION_LOG_PREFIX
				" could not allocate validator %d's markers\n",
				i);
			free(order);
			return -1;
		}

		/* Insertion sort: the array is tiny. */
		for (a = 1; a < count; a++) {
			uint32_t key = mine[a];
			int b = (int)a - 1;

			while (b >= 0 && mine[b] > key) {
				mine[b + 1] = mine[b];
				b--;
			}
			mine[b + 1] = key;
		}

		for (slot = 0; slot < count; slot++) {
			uint32_t idx = mine[slot];
			struct dv_marker *e = &v->own_markers[slot];

			qp = idx / chunks_per_qp;
			chunk = idx % chunks_per_qp;

			e->marker_ptr = &ctx->tail_markers[idx];
			e->pred_marker_ptr = &ctx->tail_markers[
				qp * chunks_per_qp +
				validation_pred_chunk(g, chunk)];
			e->last_seen = 0;
			e->qp_id = qp;
			e->chunk_id = chunk;
			e->first_slot = chunk * g->ops_per_chunk;
			e->chunk_data = ctx->recv_slots +
					(uint64_t)qp * g->qp_ring_bytes +
					(uint64_t)chunk * g->chunk_bytes;
		}
	}

	free(order);
	return 0;
}

int host_validation_init(struct memory_ctx *ctx,
			 const struct validation_config *cfg)
{
	struct host_memory_ctx *host_ctx =
		container_of(ctx, struct host_memory_ctx, base);
	struct host_validation_ctx *c;
	const struct validation_geometry *geom;
	int desired_validators, i;

	/* Pick the scan path here, while there is still only one thread. */
	dv_simd_init();

	if (!cfg || !cfg->buffer_base) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" no buffer to validate\n");
		return -1;
	}

	if (host_ctx->validation_ctx) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" already initialised\n");
		return -1;
	}

	geom = &cfg->geom;

	if (geom->chunks_per_qp < 1 ||
	    geom->chunks_per_qp > VALIDATION_MAX_CHUNKS_PER_QP) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" chunks_per_qp=%u outside [1,%d]\n",
			geom->chunks_per_qp, VALIDATION_MAX_CHUNKS_PER_QP);
		return -1;
	}

	c = calloc(1, sizeof(*c));
	if (!c) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " out of memory\n");
		return -1;
	}

	c->buffer_base = cfg->buffer_base;
	c->geom = *geom;
	c->validation_mode = cfg->validation_mode;
	c->debug_enabled = cfg->debug_enabled;
	c->numa_node = cfg->numa_node;

	c->tail_markers = (volatile uint64_t *)
		((uint8_t *)cfg->buffer_base + cfg->markers_offset);
	c->recv_slots = (uint8_t *)cfg->buffer_base + cfg->recv_slots_offset;
	c->total_markers = geom->num_qps * geom->chunks_per_qp;

	desired_validators = dv_num_validators(
		geom, cfg->validation_mode, c->numa_node);
	c->affinity = dv_affinity_plan(
		desired_validators, c->numa_node, c->debug_enabled);
	c->num_validators = c->affinity ? c->affinity->num : 1;

	atomic_store(&c->errors_found, 0);
	atomic_store(&c->has_error, 0);
	atomic_store(&c->stop_flag, 0);
	atomic_store(&c->validators_running, 0);

	c->validators = aligned_alloc(128, (size_t)c->num_validators *
					    sizeof(*c->validators));
	if (!c->validators) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" could not allocate validator contexts\n");
		dv_affinity_destroy(c->affinity);
		free(c);
		return -1;
	}
	memset(c->validators, 0,
	       (size_t)c->num_validators * sizeof(*c->validators));

	for (i = 0; i < c->num_validators; i++) {
		c->validators[i].id = i;
		c->validators[i].parent = c;
		atomic_store(&c->validators[i].running, 0);
	}

	if (dv_distribute_markers(c) != 0) {
		dv_free_validators(c);
		dv_affinity_destroy(c->affinity);
		free(c);
		return -1;
	}

	host_ctx->validation_ctx = c;

	HDBG(c, "%s payload, %s scan, %d validators, %u markers,"
	     " NUMA node %d\n",
	     validation_algorithm_str(
		     (enum validation_algorithm)geom->algorithm),
	     host_validation_simd_name(), c->num_validators, c->total_markers,
	     c->numa_node);
	HDBG(c, "chunk %lu bytes (%u x %lu), %s\n",
	     (unsigned long)geom->chunk_bytes, geom->ops_per_chunk,
	     (unsigned long)geom->slot_stride,
	     geom->dense ? "one contiguous ramp" : "per-message");

	if (c->debug_enabled)
		dv_print_marker_distribution(c);

	return 0;
}

int host_validation_start(struct memory_ctx *ctx)
{
	struct host_validation_ctx *c = dv_ctx_of(ctx);
	int i;

	if (!c) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " not initialised\n");
		return -1;
	}

	if (atomic_load(&c->validators_running) > 0) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " already running\n");
		return -1;
	}

	atomic_store(&c->stop_flag, 0);

	for (i = 0; i < c->num_validators; i++) {
		if (pthread_create(&c->validators[i].thread, NULL,
				   dv_validator_thread,
				   &c->validators[i]) != 0) {
			fprintf(stderr, VALIDATION_LOG_PREFIX
				" could not create validator thread %d\n", i);
			atomic_store(&c->stop_flag, 1);
			dv_free_validators(c);
			return -1;
		}
		c->validators[i].thread_live = 1;
	}

	while (atomic_load(&c->validators_running) < c->num_validators)
		cpu_relax();

	/* Every validator has applied its slot by now, so the map is final. */
	if (c->debug_enabled) {
		printf(VALIDATION_LOG_PREFIX " Validator CPU placement:\n");
		dv_affinity_print_map(c->affinity);
	}
	if (dv_affinity_degraded(c->affinity)) {
		char summary[256];

		dv_affinity_summary(c->affinity, summary, sizeof(summary));
		fprintf(stderr, VALIDATION_LOG_PREFIX " WARNING: %s."
			" Validation coverage may drop.\n", summary);
	}

	return 0;
}

int host_validation_stop(struct memory_ctx *ctx,
			 struct data_validation_result *result)
{
	struct host_validation_ctx *c = dv_ctx_of(ctx);
	uint64_t work_items = 0;
	int i;

	if (!c) {
		fprintf(stderr, VALIDATION_LOG_PREFIX " not initialised\n");
		return -1;
	}
	if (!result) {
		fprintf(stderr, VALIDATION_LOG_PREFIX
			" no result to report into\n");
		return -1;
	}

	atomic_store(&c->stop_flag, 1);

	for (i = 0; i < c->num_validators; i++)
		if (c->validators[i].thread_live) {
			pthread_join(c->validators[i].thread, NULL);
			c->validators[i].thread_live = 0;
		}

	memset(result, 0, sizeof(*result));

	for (i = 0; i < c->num_validators; i++) {
		const struct dv_validator_stats *s = &c->validators[i].stats;

		result->chunks_validated += s->chunks_validated;
		result->bytes_validated += s->bytes_validated;
		result->markers_scanned += s->markers_scanned;
		result->markers_hit += s->markers_hit;
		result->skipped_steps += s->skipped_steps;
		result->unverified_chunks += s->unverified_chunks;
		result->unverified_bytes += s->unverified_bytes;
		result->late_writes += s->late_writes;
		work_items += s->work_items_processed;
	}

	result->errors_found = (uint64_t)atomic_load(&c->errors_found);
	result->passed = result->errors_found == 0;
	if (!result->passed)
		result->error = c->error;

	if (c->debug_enabled) {
		printf("\n--- Per-Validator Breakdown ---\n");
		for (i = 0; i < c->num_validators; i++) {
			const struct dv_validator *v = &c->validators[i];
			double share = work_items
				       ? 100.0 * v->stats.work_items_processed /
					 work_items
				       : 0.0;

			printf("  Validator[%d]: %lu slots (%.1f%%), %u markers"
			       " owned, %lu hits / %lu scans", i,
			       (unsigned long)v->stats.work_items_processed,
			       share, v->own_marker_count,
			       (unsigned long)v->stats.markers_hit,
			       (unsigned long)v->stats.markers_scanned);
			if (v->stats.unverified_chunks || v->stats.late_writes)
				printf(", unverified=%lu, late=%lu",
				       (unsigned long)v->stats.unverified_chunks,
				       (unsigned long)v->stats.late_writes);
			printf("\n");
		}
		printf("---\n");
	}

	return 0;
}

void host_validation_destroy(struct memory_ctx *ctx)
{
	struct host_memory_ctx *host_ctx =
		container_of(ctx, struct host_memory_ctx, base);
	struct host_validation_ctx *c = host_ctx->validation_ctx;

	if (!c)
		return;

	atomic_store(&c->stop_flag, 1);
	dv_free_validators(c);
	dv_affinity_destroy(c->affinity);

	host_ctx->validation_ctx = NULL;
	HDBG(c, "destroyed\n");
	free(c);
}
