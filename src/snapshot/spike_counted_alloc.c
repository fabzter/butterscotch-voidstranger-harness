// The -D macro remap (malloc=spike_counted_malloc etc.) applies target-wide,
// including this file. Undefine the macros BEFORE including any header so the
// wrappers below call the real allocator entry points. Under ASan those real
// entry points resolve to the sanitizer interceptors, so memory-error
// detection is fully preserved in the instrumented build.
#undef malloc
#undef calloc
#undef realloc
#undef free
#undef strdup

#include "snapshot/spike_counted_alloc.h"

#include "common.h"

#include <malloc/malloc.h>
#include <stdlib.h>
#include <string.h>

static int64_t liveBytes = 0;
static int64_t liveBlocks = 0;
static uint64_t phaseAllocationCalls = 0;
static uint64_t phaseReallocCalls = 0;

void *spike_counted_malloc(size_t size) {
  phaseAllocationCalls++;
  void *ptr = malloc(size);
  if (ptr != nullptr) {
    liveBytes += (int64_t)malloc_size(ptr);
    liveBlocks += 1;
  }
  return ptr;
}

void *spike_counted_calloc(size_t count, size_t size) {
  phaseAllocationCalls++;
  void *ptr = calloc(count, size);
  if (ptr != nullptr) {
    liveBytes += (int64_t)malloc_size(ptr);
    liveBlocks += 1;
  }
  return ptr;
}

void *spike_counted_realloc(void *ptr, size_t size) {
  phaseAllocationCalls++;
  phaseReallocCalls++;
  int64_t oldSize = 0;
  if (ptr != nullptr) {
    oldSize = (int64_t)malloc_size(ptr);
  }
  void *result = realloc(ptr, size);
  if (result == nullptr) {
    // realloc failure leaves the original block untouched: no accounting
    // change. realloc(ptr, 0) on macOS also returns nullptr while leaving
    // ptr allocated, so the same rule applies.
    return nullptr;
  }
  liveBytes += (int64_t)malloc_size(result) - oldSize;
  if (ptr == nullptr) {
    liveBlocks += 1;
  }
  return result;
}

void spike_counted_free(void *ptr) {
  if (ptr == nullptr)
    return;
  liveBytes -= (int64_t)malloc_size(ptr);
  liveBlocks -= 1;
  free(ptr);
}

char *spike_counted_strdup(const char *s) {
  phaseAllocationCalls++;
  char *copy = strdup(s);
  if (copy != nullptr) {
    liveBytes += (int64_t)malloc_size(copy);
    liveBlocks += 1;
  }
  return copy;
}

int64_t spike_counted_live_bytes(void) { return liveBytes; }

int64_t spike_counted_live_blocks(void) { return liveBlocks; }

void spike_counted_phase_reset(void) {
  phaseAllocationCalls = 0;
  phaseReallocCalls = 0;
}

uint64_t spike_counted_phase_allocation_calls(void) {
  return phaseAllocationCalls;
}

uint64_t spike_counted_phase_realloc_calls(void) { return phaseReallocCalls; }
