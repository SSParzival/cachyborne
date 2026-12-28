// SPDX-License-Identifier: GPL-2.0-or-later
// Verify runtime_memory_commit releases pre-allocated GPU chunks and closes dma-buf fds on every failure path.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Stub runtime hooks referenced by runtime_memory.c without pulling in the full runtime. */
#include "runtime.h"
int32_t runtime_guest_errno(int host_errno) { return host_errno; }
int32_t *runtime_errno(void) { static __thread int32_t e; return &e; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    for (size_t i = 0; i < count; ++i) if (!strcmp(table[i].name, name)) return (uintptr_t)table[i].function;
    return 0;
}
void runtime_wait_note(int kind, uint64_t ns) { (void)kind; (void)ns; }

#include "../src/runtime_memory.c"

static int next_mode = 0; /* 0 = memfd dma-buf, 1 = CHUNK_IMPORTED */
static int last_alloc_fd = -1;
static unsigned alloc_calls = 0;
static unsigned free_calls = 0;
static uint64_t last_freed_phys = 0;
static uint64_t last_freed_size = 0;

static int fake_chunk_alloc(uint64_t phys, uint64_t size) {
    (void)phys;
    ++alloc_calls;
    if (next_mode == 1) {
        last_alloc_fd = CHUNK_IMPORTED;
        return CHUNK_IMPORTED;
    }
    int fd = memfd_create("fake-dmabuf-chunk", MFD_CLOEXEC);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)size) == 0);
    last_alloc_fd = fd;
    return fd;
}

static void fake_chunk_free(uint64_t phys, uint64_t size) {
    ++free_calls;
    last_freed_phys = phys;
    last_freed_size = size;
}

int main(void) {
    assert(pool() == 0);
    runtime_memory_set_guest_chunk_whole(1);
    runtime_memory_set_guest_chunk_allocator(fake_chunk_alloc);
    runtime_memory_set_guest_chunk_free(fake_chunk_free);

    /* Case 1: commit outside any deferred range fails after pre-allocating a dma-buf fd.
     * The fd MUST be closed and chunk_free MUST be called. */
    next_mode = 0;
    alloc_calls = free_calls = 0;
    const uint64_t phys = UINT64_C(64) << 20;
    const uint64_t size = UINT64_C(16) << 20;
    assert(runtime_memory_commit(phys, size) == -1);
    assert(alloc_calls == 1);
    assert(free_calls == 1);
    assert(last_freed_phys == phys && last_freed_size == size);
    assert(last_alloc_fd >= 0);
    assert(fcntl(last_alloc_fd, F_GETFD) == -1 && errno == EBADF);

    /* Case 2: CHUNK_IMPORTED (-3) failure still invokes chunk_free without closing negative fd. */
    next_mode = 1;
    alloc_calls = free_calls = 0;
    assert(runtime_memory_commit(phys + size, size) == -1);
    assert(alloc_calls == 1);
    assert(free_calls == 1);
    assert(last_freed_phys == phys + size && last_freed_size == size);

    /* Case 3: valid commit inside deferred range succeeds and does NOT spuriously free. */
    next_mode = 0;
    alloc_calls = free_calls = 0;
    deferred_phys = phys;
    deferred_end = phys + 2 * size;
    assert(runtime_memory_commit(phys, size) == 0);
    assert(alloc_calls == 1);
    assert(free_calls == 0);

    /* Case 4: duplicate commit of the already-committed range fails and releases its pre-chunk. */
    alloc_calls = free_calls = 0;
    assert(runtime_memory_commit(phys, size) == -1);
    assert(alloc_calls == 1);
    assert(free_calls == 1);
    assert(last_freed_phys == phys && last_freed_size == size);
    assert(fcntl(last_alloc_fd, F_GETFD) == -1 && errno == EBADF);

    /* Clean up committed region cleanly. */
    assert(runtime_memory_decommit(phys, size) == 0);
    assert(free_calls == 2);

    puts("PASS: heap commit pre-chunk leak regression (outside deferred, CHUNK_IMPORTED, valid commit, duplicate race)");
    return 0;
}
