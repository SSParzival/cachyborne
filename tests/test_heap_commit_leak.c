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
static unsigned alloc_delay_us = 0;
static int fail_next_allocs = 0;

static int model_has_overlap_locked(uint64_t phys, uint64_t size) {
    if (!size || phys > UINT64_MAX - size) return 1;
    const uint64_t end = phys + size;
    for (size_t i = 0; i < model_count; ++i) {
        const uint64_t c_phys = model_chunks[i].phys;
        const uint64_t c_end = c_phys + model_chunks[i].size;
        if (c_phys < end && phys < c_end) return 1;
    }
    return 0;
}

static int model_chunk_alloc(uint64_t phys, uint64_t size) {
    assert(size > 0 && size <= POOL_SIZE && phys <= POOL_SIZE - size);
    int fd = -1;
    pthread_mutex_lock(&model_lock);
    if (model_has_overlap_locked(phys, size)) {
        pthread_mutex_unlock(&model_lock);
        return -1;
    }
    ++alloc_calls;
    const int fail_now = fail_next_allocs > 0;
    if (fail_now) --fail_next_allocs;
    const int mode = next_mode;
    const int shrink = shrink_deferred_inside_alloc;
    const unsigned delay = alloc_delay_us;
    shrink_deferred_inside_alloc = 0;
    pthread_mutex_unlock(&model_lock);

    if (delay) usleep(delay);
    if (fail_now) return -1;

    if (mode == 1) {
        fd = CHUNK_IMPORTED;
    } else {
        fd = memfd_create("fake-dmabuf-chunk", MFD_CLOEXEC);
        assert(fd >= 0);
        assert(ftruncate(fd, (off_t)size) == 0);
    }

    pthread_mutex_lock(&model_lock);
    if (model_count >= 32 || model_has_overlap_locked(phys, size)) {
        pthread_mutex_unlock(&model_lock);
        if (fd >= 0) close(fd);
        return -1;
    }
    last_alloc_fd = fd;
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

typedef struct { uint64_t phys, size; int iters; } StressArg;
static void *stress_commit_decommit(void *p) {
    StressArg *a = (StressArg *)p;
    for (int i = 0; i < a->iters; ++i) {
        runtime_memory_commit_ahead(a->phys, a->size);
        (void)runtime_memory_commit(a->phys, a->size);
        (void)runtime_memory_decommit(a->phys, a->size);
    }
    return NULL;
}

static void wait_all_ahead_done(void) {
    pthread_mutex_lock(&ahead_mutex);
    for (;;) {
        int busy = 0;
        for (size_t i = 0; i < AHEAD_SLOTS; ++i) {
            if (ahead[i].state == 1) { busy = 1; break; }
        }
        if (!busy) break;
        pthread_cond_wait(&ahead_cond, &ahead_mutex);
    }
    pthread_mutex_unlock(&ahead_mutex);
}

static size_t count_ahead_slots(void) {
    pthread_mutex_lock(&ahead_mutex);
    size_t n = 0;
    for (size_t i = 0; i < AHEAD_SLOTS; ++i) {
        if (ahead[i].state) ++n;
    }
    pthread_mutex_unlock(&ahead_mutex);
    return n;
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

    /* Case 7: overlapping commit_ahead pieces (completed, dma-buf) followed by full-range commit
     * must drain/close/free overlapping ahead slots so AllocChunk never collides or leaks. */
    next_mode = 0;
    alloc_calls = free_calls = 0;
    deferred_phys = phys;
    deferred_end = phys + 3 * size;
    runtime_memory_commit_ahead(phys, size);
    wait_all_ahead_done();
    const int ahead_fd0 = last_alloc_fd;
    runtime_memory_commit_ahead(phys + size, size);
    wait_all_ahead_done();
    const int ahead_fd1 = last_alloc_fd;
    assert(ahead_fd0 >= 0 && ahead_fd1 >= 0 && ahead_fd0 != ahead_fd1);
    assert(count_ahead_slots() == 2 && model_count == 2);

    assert(runtime_memory_commit(phys, 3 * size) == 0);
    assert(count_ahead_slots() == 0);
    assert(alloc_calls == 3 && free_calls == 2 && model_count == 1);
    assert(model_chunks[0].phys == phys && model_chunks[0].size == 3 * size);
    /* Linux reuses the lowest closed fd number: the new 48 MiB chunk may reuse ahead_fd0 (the
     * lowest closed fd), while the other discarded fd must be closed (EBADF), and after decommit
     * both fd numbers must be EBADF (proving zero leaked fds). */
    assert(last_alloc_fd == ahead_fd0 || (fcntl(ahead_fd0, F_GETFD) == -1 && errno == EBADF));
    assert(last_alloc_fd == ahead_fd1 || (fcntl(ahead_fd1, F_GETFD) == -1 && errno == EBADF));
    assert(runtime_memory_decommit(phys, 3 * size) == 0);
    assert(fcntl(ahead_fd0, F_GETFD) == -1 && errno == EBADF);
    assert(fcntl(ahead_fd1, F_GETFD) == -1 && errno == EBADF);
    assert(model_count == 0);

    /* Case 8: in-flight overlapping commit_ahead (CHUNK_IMPORTED) followed by full-range commit
     * waits for ahead_main, releases the overlapping imported chunk, and commits cleanly. */
    next_mode = 1;
    alloc_delay_us = 20000;
    alloc_calls = free_calls = 0;
    runtime_memory_commit_ahead(phys, size);
    assert(runtime_memory_commit(phys, 2 * size) == 0);
    alloc_delay_us = 0;
    assert(count_ahead_slots() == 0 && model_count == 1);
    assert(model_chunks[0].phys == phys && model_chunks[0].size == 2 * size);
    assert(runtime_memory_decommit(phys, 2 * size) == 0);
    assert(model_count == 0);

    /* Case 9: runtime_memory_decommit rejects uint64 overflow, zero size, and unaligned ranges. */
    next_mode = 0;
    assert(runtime_memory_commit(phys, size) == 0);
    assert(runtime_memory_decommit(phys, UINT64_C(0xFFFFFFFFFFFFF000)) == -1);
    assert(runtime_memory_decommit(0x1000, UINT64_C(0xFFFFFFFFFFFFF000)) == -1);
    assert(runtime_memory_decommit(phys, 0) == -1);
    assert(runtime_memory_decommit(phys, PAGE / 2) == -1);
    assert(runtime_memory_decommit(POOL_SIZE, PAGE) == -1);
    assert(model_count == 1);
    assert(runtime_memory_decommit(phys, size) == 0);
    assert(model_count == 0);

    /* Case 10: concurrent commit / decommit / commit_ahead stress (TSan + leak-free). */
    next_mode = 0;
    StressArg sa1 = {phys, size, 40}, sa2 = {phys, size, 40};
    pthread_t st1, st2;
    assert(pthread_create(&st1, NULL, stress_commit_decommit, &sa1) == 0);
    assert(pthread_create(&st2, NULL, stress_commit_decommit, &sa2) == 0);
    pthread_join(st1, NULL);
    pthread_join(st2, NULL);
    (void)runtime_memory_decommit(phys, size);
    /* Drain any trailing speculative ahead slot via a full commit+decommit cycle. */
    assert(runtime_memory_commit(phys, size) == 0);
    assert(runtime_memory_decommit(phys, size) == 0);
    assert(count_ahead_slots() == 0 && model_count == 0);

    /* Case 11: transient chunk_alloc failure calls chunk_alloc once (not twice under write_lock),
     * leaves no -2 tombstone in regions[], and succeeds cleanly on retry. */
    next_mode = 0;
    alloc_calls = free_calls = 0;
    fail_next_allocs = 1;
    assert(runtime_memory_commit(phys, size) == -1);
    assert(alloc_calls == 1 && region_count == 0 && model_count == 0);
    assert(runtime_memory_commit(phys, size) == 0);
    assert(alloc_calls == 2 && region_count == 1 && model_count == 1);
    assert(runtime_memory_decommit(phys, size) == 0);
    assert(region_count == 0 && model_count == 0);

    /* Case 12: runtime_memory_decommit when chunk_free==NULL returns -1 WITHOUT draining/leaking
     * a completed ahead[] chunk; subsequent commit still consumes that ahead[] chunk cleanly. */
    alloc_calls = free_calls = 0;
    runtime_memory_commit_ahead(phys, size);
    wait_all_ahead_done();
    assert(count_ahead_slots() == 1 && model_count == 1 && alloc_calls == 1);
    runtime_memory_set_guest_chunk_free(NULL);
    assert(runtime_memory_decommit(phys, size) == -1);
    assert(count_ahead_slots() == 1 && model_count == 1);
    runtime_memory_set_guest_chunk_free(model_chunk_free);
    assert(runtime_memory_commit(phys, size) == 0);
    assert(count_ahead_slots() == 0 && alloc_calls == 1 && model_count == 1);
    assert(runtime_memory_decommit(phys, size) == 0);
    assert(model_count == 0);

    /* Case 13: in-flight ahead_main returning -1 while runtime_memory_commit waits in
     * drain_or_take_ahead (state 1 -> 0 failure wakeup path) falls back and commits cleanly. */
    alloc_calls = free_calls = 0;
    fail_next_allocs = 1;
    alloc_delay_us = 20000;
    runtime_memory_commit_ahead(phys, size);
    assert(runtime_memory_commit(phys, size) == 0);
    alloc_delay_us = 0;
    assert(count_ahead_slots() == 0 && alloc_calls == 2 && model_count == 1);
    assert(runtime_memory_decommit(phys, size) == 0);
    assert(model_count == 0);

    puts("PASS: heap commit overflow, pre-chunk rollback, live-chunk preservation, overlapping ahead drain, decommit overflow, transient retry, unarmed decommit, failed-ahead wakeup, and concurrent commit/decommit/ahead");
    return 0;
}
