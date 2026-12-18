/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
#ifndef PERFTEST_X86_SIMD_H
#define PERFTEST_X86_SIMD_H

#if (defined(__x86_64__) || defined(__i386__)) && \
	(defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <stdbool.h>

static inline bool supports_avx2(void)
{
	unsigned int eax, ebx, ecx, edx;
	unsigned int xcr0_eax, xcr0_edx;

	if (__builtin_cpu_supports("avx2"))
		return true;

	if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx))
		return false;
	if (!(ecx & (1U << 27)) || !(ecx & (1U << 28)))
		return false;

	__asm__ __volatile__("xgetbv"
			     : "=a" (xcr0_eax), "=d" (xcr0_edx)
			     : "c" (0));
	if ((xcr0_eax & 0x6) != 0x6)
		return false;

	if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx))
		return false;

	return (ebx & (1U << 5)) != 0;
}

static inline bool supports_sse42(void)
{
	unsigned int eax, ebx, ecx, edx;

	if (__builtin_cpu_supports("sse4.2"))
		return true;
	if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx))
		return false;

	return (ecx & (1U << 20)) != 0;
}
#endif
#endif
