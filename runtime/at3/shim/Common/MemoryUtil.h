/* Stand-in for PPSSPP's Common/MemoryUtil.h: aligned memory */
#pragma once
#include <malloc.h>
#include <stddef.h>
static inline void *AllocateAlignedMemory(size_t size, size_t align) { return _aligned_malloc(size ? size : 1, align); }
static inline void FreeAlignedMemory(void *p) { _aligned_free(p); }
