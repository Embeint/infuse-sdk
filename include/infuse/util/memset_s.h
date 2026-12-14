/**
 * @file
 * @brief C11 memset_s() for clearing sensitive data
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * memset_s() is only declared when __STDC_WANT_LIB_EXT1__ is defined before the first
 * inclusion of <string.h>, so this header must be included before any other header in
 * the source file.
 */

#ifndef INFUSE_SDK_INCLUDE_INFUSE_UTIL_MEMSET_S_H_
#define INFUSE_SDK_INCLUDE_INFUSE_UTIL_MEMSET_S_H_

#ifndef __STDC_WANT_LIB_EXT1__
#define __STDC_WANT_LIB_EXT1__ 1 /* Ask for the C11 memset_s() */
#endif

#include <stddef.h>
#include <string.h>

#include <zephyr/toolchain.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Picolibc supports memset_s but doesn't define __STDC_LIB_EXT1__ */
#if !defined(__STDC_LIB_EXT1__) && !defined(CONFIG_PICOLIBC)
/* Only CONFIG_NATIVE_LIBC has been observed to not support __STDC_LIB_EXT1__ */
BUILD_ASSERT(IS_ENABLED(CONFIG_NATIVE_LIBC), "Unexpected libc doesn't support __STDC_LIB_EXT1__");

static inline int memset_s(void *dest, size_t destsz, int ch, size_t count)
{
	ARG_UNUSED(destsz);

	memset(dest, ch, count);
	/* Compiler barrier, as in picolibc, to prevent the clear being elided */
	__asm__ volatile("" : : "r"(dest) : "memory");
	return 0;
}
#endif /* !defined(__STDC_LIB_EXT1__) && !defined(CONFIG_PICOLIBC) */

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SDK_INCLUDE_INFUSE_UTIL_MEMSET_S_H_ */
