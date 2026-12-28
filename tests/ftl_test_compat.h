/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SWARMIO_FTL_TEST_COMPAT_H
#define SWARMIO_FTL_TEST_COMPAT_H
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef uint16_t u16;
typedef uint32_t u32;
/* Match Linux u64 for %llu in seq_printf, even when uint64_t is unsigned long. */
typedef unsigned long long u64;
typedef pthread_mutex_t spinlock_t;
#define spin_lock_init(p) pthread_mutex_init(p, NULL)
#define spin_lock(p) pthread_mutex_lock(p)
#define spin_unlock(p) pthread_mutex_unlock(p)
#define kvcalloc(n, size, flags) calloc(n, size)
#define kvfree free
#define cond_resched() ((void)0)
#define hweight64 __builtin_popcountll
#define sort(base, n, size, cmp, swap) qsort(base, n, size, cmp)
#endif
