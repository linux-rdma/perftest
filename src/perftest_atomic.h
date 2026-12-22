/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */

#ifndef PERFTEST_ATOMIC_H
#define PERFTEST_ATOMIC_H

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#if defined(HAVE_STDATOMIC_H) && !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
#else
#include <stdint.h>

/* Fallback to GCC 4.7+ __atomic builtins when C11 <stdatomic.h> is absent. */
typedef int atomic_int;
typedef uint_fast64_t atomic_uint_fast64_t;

#define memory_order_relaxed __ATOMIC_RELAXED
#define memory_order_acquire __ATOMIC_ACQUIRE
#define memory_order_release __ATOMIC_RELEASE
#define memory_order_acq_rel __ATOMIC_ACQ_REL
#define memory_order_seq_cst __ATOMIC_SEQ_CST

#define atomic_init(obj, val) (*(obj) = (val))
#define atomic_load_explicit(obj, order) __atomic_load_n((obj), (order))
#define atomic_store_explicit(obj, val, order) \
	__atomic_store_n((obj), (val), (order))
#define atomic_load(obj) __atomic_load_n((obj), __ATOMIC_SEQ_CST)
#define atomic_store(obj, val) __atomic_store_n((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_fetch_add(obj, val) \
	__atomic_fetch_add((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_fetch_sub(obj, val) \
	__atomic_fetch_sub((obj), (val), __ATOMIC_SEQ_CST)
#define atomic_compare_exchange_strong(obj, expected, desired) \
	__atomic_compare_exchange_n((obj), (expected), (desired), 0, \
				    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
#define atomic_thread_fence(order) __atomic_thread_fence((order))
#endif

#endif
