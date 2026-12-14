/**************************************************************************/
/*  psp_runtime.c                                                         */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

// Runtime glue the PSP toolchain doesn't provide in a form Godot can use.

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#ifndef PSP_THREAD_STACK_KB
#define PSP_THREAD_STACK_KB 256
#endif

/* Default stack size for std::thread.
 *
 * std::thread calls pthread_create() without attributes, and
 * pthread-embedded then uses a 4 KB stack, far too small for Godot.
 * The linker is told to --wrap=pthread_create, so every call lands here
 * first; calls that pass their own attributes are left alone. */

int __real_pthread_create(pthread_t *p_thread, const pthread_attr_t *p_attr, void *(*p_start)(void *), void *p_arg);

int __wrap_pthread_create(pthread_t *p_thread, const pthread_attr_t *p_attr, void *(*p_start)(void *), void *p_arg) {
	if (p_attr) {
		return __real_pthread_create(p_thread, p_attr, p_start, p_arg);
	}

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, PSP_THREAD_STACK_KB * 1024);
	int ret = __real_pthread_create(p_thread, &attr, p_start, p_arg);
	pthread_attr_destroy(&attr);
	return ret;
}

/* 64-bit atomics.
 *
 * The Allegrex is a 32-bit MIPS: std::atomic<uint64_t> (used by Memory's
 * counters) compiles to __atomic_*_8 library calls. pspdev doesn't
 * reliably ship libatomic, so these are provided here, serialized by one
 * mutex. A blocking mutex rather than a spinlock: the PSP scheduler is
 * strictly priority based, and a spinning high-priority thread would
 * never let a preempted low-priority lock holder finish. */

static pthread_mutex_t atomic64_mutex = PTHREAD_MUTEX_INITIALIZER;

#define ATOMIC64_LOCK() pthread_mutex_lock(&atomic64_mutex)
#define ATOMIC64_UNLOCK() pthread_mutex_unlock(&atomic64_mutex)

uint64_t __atomic_load_8(const volatile void *p_ptr, int p_order) {
	(void)p_order;
	ATOMIC64_LOCK();
	uint64_t ret = *(const volatile uint64_t *)p_ptr;
	ATOMIC64_UNLOCK();
	return ret;
}

void __atomic_store_8(volatile void *p_ptr, uint64_t p_value, int p_order) {
	(void)p_order;
	ATOMIC64_LOCK();
	*(volatile uint64_t *)p_ptr = p_value;
	ATOMIC64_UNLOCK();
}

uint64_t __atomic_exchange_8(volatile void *p_ptr, uint64_t p_value, int p_order) {
	(void)p_order;
	ATOMIC64_LOCK();
	uint64_t ret = *(volatile uint64_t *)p_ptr;
	*(volatile uint64_t *)p_ptr = p_value;
	ATOMIC64_UNLOCK();
	return ret;
}

bool __atomic_compare_exchange_8(volatile void *p_ptr, void *p_expected, uint64_t p_desired, bool p_weak, int p_success, int p_failure) {
	(void)p_weak;
	(void)p_success;
	(void)p_failure;
	ATOMIC64_LOCK();
	uint64_t current = *(volatile uint64_t *)p_ptr;
	bool ok = current == *(uint64_t *)p_expected;
	if (ok) {
		*(volatile uint64_t *)p_ptr = p_desired;
	} else {
		*(uint64_t *)p_expected = current;
	}
	ATOMIC64_UNLOCK();
	return ok;
}

#define ATOMIC64_FETCH_OP(m_name, m_op)                                                 \
	uint64_t __atomic_fetch_##m_name##_8(volatile void *p_ptr, uint64_t p_value, int p_order) { \
		(void)p_order;                                                                    \
		ATOMIC64_LOCK();                                                                  \
		uint64_t ret = *(volatile uint64_t *)p_ptr;                                       \
		*(volatile uint64_t *)p_ptr = ret m_op p_value;                                   \
		ATOMIC64_UNLOCK();                                                                \
		return ret;                                                                       \
	}                                                                                     \
	uint64_t __atomic_##m_name##_fetch_8(volatile void *p_ptr, uint64_t p_value, int p_order) { \
		(void)p_order;                                                                    \
		ATOMIC64_LOCK();                                                                  \
		uint64_t ret = *(volatile uint64_t *)p_ptr m_op p_value;                          \
		*(volatile uint64_t *)p_ptr = ret;                                                \
		ATOMIC64_UNLOCK();                                                                \
		return ret;                                                                       \
	}

ATOMIC64_FETCH_OP(add, +)
ATOMIC64_FETCH_OP(sub, -)
ATOMIC64_FETCH_OP(and, &)
ATOMIC64_FETCH_OP(or, |)
ATOMIC64_FETCH_OP(xor, ^)

bool __atomic_is_lock_free(unsigned int p_size, const volatile void *p_ptr) {
	(void)p_ptr;
	return p_size <= 4;
}
