/**************************************************************************/
/*  pool_vector.cpp                                                       */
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

#include "pool_vector.h"

Mutex pool_vector_lock;

PoolAllocator *MemoryPool::memory_pool = nullptr;
uint8_t *MemoryPool::pool_memory = nullptr;
size_t *MemoryPool::pool_size = nullptr;

#ifndef POOL_VECTOR_CHUNK_ALLOCS
#define POOL_VECTOR_CHUNK_ALLOCS 1024
#endif

struct MemoryPool::Chunk {
	Chunk *next = nullptr;
	Alloc allocs[POOL_VECTOR_CHUNK_ALLOCS];
};

MemoryPool::Chunk *MemoryPool::chunks = nullptr;
MemoryPool::Alloc *MemoryPool::free_list = nullptr;
uint32_t MemoryPool::alloc_count = 0;
uint32_t MemoryPool::max_allocs = 0;
uint32_t MemoryPool::allocs_used = 0;
Mutex MemoryPool::alloc_mutex;

size_t MemoryPool::total_memory = 0;
size_t MemoryPool::max_memory = 0;

void MemoryPool::setup(uint32_t p_max_allocs) {
	max_allocs = p_max_allocs;
	alloc_count = 0;
	allocs_used = 0;
	free_list = nullptr;
	grow();
}

bool MemoryPool::grow() {
	if (alloc_count >= max_allocs) {
		return false;
	}

	Chunk *chunk = memnew(Chunk);
	chunk->next = chunks;
	chunks = chunk;

	uint32_t count = MIN((uint32_t)POOL_VECTOR_CHUNK_ALLOCS, max_allocs - alloc_count);
	for (uint32_t i = 0; i < count; i++) {
		chunk->allocs[i].free_list = (i + 1 < count) ? &chunk->allocs[i + 1] : free_list;
	}
	free_list = &chunk->allocs[0];
	alloc_count += count;
	return true;
}

void MemoryPool::cleanup() {
	while (chunks) {
		Chunk *next = chunks->next;
		memdelete(chunks);
		chunks = next;
	}
	free_list = nullptr;
	alloc_count = 0;

	ERR_FAIL_COND_MSG(allocs_used > 0, "There are still MemoryPool allocs in use at exit!");
}
