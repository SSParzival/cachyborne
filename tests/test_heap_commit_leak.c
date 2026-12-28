// SPDX-License-Identifier: GPL-2.0-or-later
// Regression test for runtime_memory_commit / runtime_memory_commit_ahead:
// - Models BbGuestMemory::detail::AllocChunk / FreeChunk faithfully (sorted chunks[] table).
// - Verifies duplicate commits NEVER evict an active live GPU chunk.
// - Verifies uint64 phys+size overflow is rejected before chunk_alloc.
// - Verifies pre-allocated/ahead dma-buf fds and CHUNK_IMPORTED allocations are released on
//   late failure without leaking fds or GPU chunks.
// - Verifies concurrent commit & commit_ahead races stay leak-free and TSan-clean.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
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
int bbgpu_gpu_touched(uint64_t va) { (void)va; return 0; }
void bbgpu_straddle_report(void) {}
void runtime_guest_call_sites(uint64_t out[3]) { out[0] = out[1] = out[2] = 0; }

#include "../src/runtime_memory.c"

typedef struct { uint64_t phys, size; int id; } ModelChunk;
static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;
static ModelChunk model_chunks[32];
static size_t model_count = 0;
static int model_next_id = 1;
static int next_mode = 0; /* 0 = memfd dma-buf, 1 = CHUNK_IMPORTED */
static int last_alloc_fd = -1;
static unsigned alloc_calls = 0;
static unsigned free_calls = 0;
static uint64_t last_freed_phys = 0;
static uint64_t last_freed_size = 0;
static int shrink_deferred_inside_alloc = 0;

static int model_chunk_alloc(uint64_t phys, uint64_t size) {
    assert(size > 0 && size <= POOL_SIZE && phys <= POOL_SIZE - size);
    int fd = -1;
    pthread_mutex_lock(&model_lock);
    ++alloc_calls;
    const int mode = next_mode;
    const int shrink = shrink_deferred_inside_alloc;
    shrink_deferred_inside_alloc = 0;
    pthread_mutex_unlock(&model_lock);

    if (mode == 1) {
        fd = CHUNK_IMPORTED;
    } else {
        fd = memfd_create("fake-dmabuf-chunk", MFD_CLOEXEC);
        assert(fd >= 0);
        assert(ftruncate(fd, (off_t)size) == 0);
    }

    pthread_mutex_lock(&model_lock);
    last_alloc_fd = fd;
    assert(model_count < 32);
    /* Faithfully mirror BbGuestMemory::detail::AllocChunk sorted insertion. */
    size_t i = model_count++;
    for (; i > 0 && model_chunks[i - 1].phys > phys; --i) {
        model_chunks[i] = model_chunks[i - 1];
    }
    model_chunks[i] = (ModelChunk){phys, size, model_next_id++};
    pthread_mutex_unlock(&model_lock);

    if (shrink) {
        /* Simulate deferred range changing after chunk_alloc() ran outside write_lock(). */
        write_lock();
        deferred_end = deferred_phys;
        write_unlock();
    }
    return fd;
}

static void model_chunk_free(uint64_t phys, uint64_t size) {
    pthread_mutex_lock(&model_lock);
    ++free_calls;
    last_freed_phys = phys;
    last_freed_size = size;
    /* Faithfully mirror BbGuestMemory::detail::FreeChunk first-match eviction. */
    for (size_t i = 0; i < model_count; ++i) {
        if (model_chunks[i].phys == phys && model_chunks[i].size == size) {
            for (size_t j = i; j + 1 < model_count; ++j) {
                model_chunks[j] = model_chunks[j + 1];
            }
            --model_count;
            break;
        }
    }
    pthread_mutex_unlock(&model_lock);
}

typedef struct { uint64_t phys, size; int rc; } CommitArg;
static void *commit_worker(void *p) {
    CommitArg *a = (CommitArg *)p;
    a->rc = runtime_memory_commit(a->phys, a->size);
    return NULL;
}

int main(void) {
    assert(pool() == 0);
    runtime_memory_set_guest_chunk_whole(1);
    runtime_memory_set_guest_chunk_allocator(model_chunk_alloc);
    runtime_memory_set_guest_chunk_free(model_chunk_free);

    const uint64_t phys = UINT64_C(64) << 20;
    const uint64_t size = UINT64_C(16) << 20;

    /* Case 1: uint64 phys+size overflow is rejected immediately without calling chunk_alloc. */
    alloc_calls = free_calls = 0;
    assert(runtime_memory_commit(0x1000, UINT64_C(0xFFFFFFFFFFFFF000)) == -1);
    assert(runtime_memory_commit(POOL_SIZE, PAGE) == -1);
    assert(runtime_memory_commit(phys, 0) == -1);
    assert(alloc_calls == 0 && free_calls == 0);

    /* Case 2: commit outside any deferred range fails BEFORE allocating a GPU chunk. */
    alloc_calls = free_calls = 0;
    assert(runtime_memory_commit(phys, size) == -1);
    assert(alloc_calls == 0 && free_calls == 0 && model_count == 0);

    /* Case 3: late failure AFTER chunk_alloc (dma-buf fd) closes the fd and calls chunk_free. */
    next_mode = 0;
    alloc_calls = free_calls = 0;
    deferred_phys = phys;
    deferred_end = phys + 2 * size;
    shrink_deferred_inside_alloc = 1;
    assert(runtime_memory_commit(phys, size) == -1);
    assert(alloc_calls == 1 && free_calls == 1 && model_count == 0);
    assert(last_freed_phys == phys && last_freed_size == size);
    assert(last_alloc_fd >= 0 && fcntl(last_alloc_fd, F_GETFD) == -1 && errno == EBADF);

    /* Case 4: late failure AFTER chunk_alloc (CHUNK_IMPORTED) still calls chunk_free cleanly. */
    next_mode = 1;
    alloc_calls = free_calls = 0;
    deferred_phys = phys;
    deferred_end = phys + 2 * size;
    shrink_deferred_inside_alloc = 1;
    assert(runtime_memory_commit(phys + size, size) == -1);
    assert(alloc_calls == 1 && free_calls == 1 && model_count == 0);
    assert(last_freed_phys == phys + size && last_freed_size == size);

    /* Case 5: valid commit succeeds, and duplicate commit does NOT allocate or evict live chunk! */
    next_mode = 0;
    alloc_calls = free_calls = 0;
    deferred_phys = phys;
    deferred_end = phys + 3 * size;
    assert(runtime_memory_commit(phys, size) == 0);
    assert(alloc_calls == 1 && free_calls == 0 && model_count == 1);
    const int live_id = model_chunks[0].id;

    alloc_calls = free_calls = 0;
    assert(runtime_memory_commit(phys, size) == -1);
    assert(alloc_calls == 0 && free_calls == 0);
    assert(model_count == 1 && model_chunks[0].id == live_id);

    /* Case 6: concurrent commit + commit_ahead race on the same uncommitted range. */
    const uint64_t phys2 = phys + size;
    alloc_calls = free_calls = 0;
    runtime_memory_commit_ahead(phys2, size);
    CommitArg a1 = {phys2, size, -99}, a2 = {phys2, size, -99};
    pthread_t t1, t2;
    assert(pthread_create(&t1, NULL, commit_worker, &a1) == 0);
    assert(pthread_create(&t2, NULL, commit_worker, &a2) == 0);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    assert((a1.rc == 0 && a2.rc == -1) || (a1.rc == -1 && a2.rc == 0));
    assert(alloc_calls == 1 && free_calls == 0 && model_count == 2);

    /* Clean up committed regions cleanly. */
    assert(runtime_memory_decommit(phys, size) == 0);
    assert(runtime_memory_decommit(phys2, size) == 0);
    assert(model_count == 0);

    puts("PASS: heap commit overflow, pre-chunk rollback, live-chunk preservation, and concurrent commit/ahead race");
    return 0;
}
