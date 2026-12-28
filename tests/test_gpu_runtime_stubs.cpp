// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdlib>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <setjmp.h>
// Renderer tests have no guest process. Clock/host-thread services work; guest accesses abort.
extern "C" {
thread_local sigjmp_buf* runtime_fault_recover = nullptr;
uint32_t runtime_disabled_optimizations = 0;
uint64_t runtime_experiment_bits = 0;
uint64_t runtime_tsc_frequency() { return 1000000000; }
int runtime_file_translate(const char*, char*, size_t) { std::abort(); }
uint64_t runtime_memory_clamp(uintptr_t, uint64_t) { std::abort(); }
uint64_t runtime_process_time_us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int runtime_memory_region(uintptr_t, uintptr_t*, uintptr_t*, int*) { std::abort(); }
int runtime_memory_is_mapped(uintptr_t, uint64_t) { std::abort(); }
void runtime_memory_set_gpu_hooks(void (*)(uintptr_t, uint64_t),
    void (*)(uintptr_t, uint64_t), void (*)(uintptr_t, uint64_t)) { std::abort(); }
void runtime_thread_attach_host(const char*) {}
void runtime_memory_gpu_protect(uintptr_t, uint64_t, int, int) { std::abort(); }
void runtime_restart() { std::abort(); }
uint64_t runtime_process_time_counter() { return runtime_process_time_us() * 1000; }
int32_t* runtime_errno() { std::abort(); }
int runtime_memory_write_backing(uintptr_t, const void*, uint64_t) { std::abort(); }
int runtime_memory_write_backing_rows(uintptr_t, const void*, uint64_t, uint64_t, uint64_t) { std::abort(); }
static void (*backing_reader)(uintptr_t, void*, uint64_t) = nullptr;
void runtime_test_set_backing_reader(void (*reader)(uintptr_t, void*, uint64_t)) { backing_reader = reader; }
void runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size) {
    if (!backing_reader) std::abort();
    backing_reader(address, data, size);
}
const uint64_t* runtime_memory_generation() { static const uint64_t generation = 0; return &generation; }
void runtime_memory_note_write(uintptr_t, uint64_t) { std::abort(); }
void runtime_memory_set_note_write_hook(void (*)(uintptr_t, uint64_t)) {}
void runtime_memory_set_cpu_write_hook(void (*)(uintptr_t, uint64_t)) {}
void runtime_memory_set_write_watch(uintptr_t, uint64_t, int) { std::abort(); }
void runtime_memory_set_guest_chunk_allocator(int (*)(uint64_t, uint64_t)) {}
void runtime_memory_set_guest_chunk_whole(int) {}
int runtime_memory_vma_info(uintptr_t, int*, int*, uintptr_t*) { std::abort(); }
void runtime_memory_trap(uintptr_t, uint64_t, unsigned, int) { std::abort(); }
unsigned runtime_memory_trap_reasons(uintptr_t) { std::abort(); }
int runtime_memory_direct_phys(uintptr_t, uint64_t*, uintptr_t*) { std::abort(); }
void* runtime_memory_backing_pointer(uint64_t) { std::abort(); }
uintptr_t runtime_memory_resolve(const char*) { std::abort(); }
void runtime_wait_report(double) {}
void runtime_sleep_stats(uint64_t* calls, uint64_t* ns) { *calls = 0; *ns = 0; }
uint64_t runtime_heap_growths() { return 0; }
// Guest process services absent in standalone renderer tests.
int runtime_extra_direct_map(uint64_t, uint64_t, void**) { std::abort(); }
volatile int runtime_restarting = 0;
void runtime_toypad_lights(uint32_t out[3]) { out[0] = out[1] = out[2] = 0; }
}
// Input prompts and reverse-engineering watches (no pad, no game files here).
extern "C" {
int runtime_pad_prompt_device() { return 0; }
unsigned runtime_pad_prompt_generation() { return 0; }
int runtime_pad_mouse_look() { return 0; }
int runtime_pad_prompt(const char*, int, char*, int) { return 0; }
int runtime_file_host_path(const char*, char*, size_t) { return -1; }
void runtime_re_watch(uint64_t) {}
// Upstream 0.7 lazy heaps and streaming. Registrations/statistics work without
// a guest; an actual guest-memory operation remains a test failure.
void* runtime_low_map(size_t, int) { std::abort(); }
int runtime_memory_pool_fd() { return -1; }
void runtime_memory_trap_stats(uint64_t* wait, uint64_t* apply, uint64_t* calls, uint64_t* bytes) {
    *wait = *apply = *calls = *bytes = 0;
}
void runtime_memory_note_pinned(uint64_t, uint64_t) { std::abort(); }
void runtime_memory_set_guest_chunk_free(void (*)(uint64_t, uint64_t)) {}
void runtime_memory_set_guest_chunk_private(int (*)(uint64_t, uint64_t, void*)) {}
void runtime_memory_set_guest_lazy(int) {}
void runtime_memory_set_host_only_allocations(uint64_t) {}
void runtime_memory_set_grow(const uint64_t*, uint64_t) {}
int runtime_memory_deferred(uint64_t* phys, uint64_t* end) { *phys = *end = 0; return 0; }
int runtime_memory_commit(uint64_t, uint64_t) { std::abort(); }
void runtime_memory_commit_ahead(uint64_t, uint64_t) { std::abort(); }
int runtime_memory_decommit(uint64_t, uint64_t) { std::abort(); }
static void (*discard_direct)(uint64_t, uint64_t) = nullptr;
void runtime_test_set_discard_direct(void (*callback)(uint64_t, uint64_t)) { discard_direct=callback; }
void runtime_memory_discard_direct(uint64_t phys, uint64_t size) {
    if (!discard_direct) std::abort();
    discard_direct(phys,size);
}
const char* runtime_file_user_dir() { return ""; }
int runtime_savedata_active_slot(char*, size_t) { return -1; }
int runtime_pad_steam_only() { return 0; }
void runtime_arm_shutdown() {}
int runtime_shutdown_armed() { return 0; }
int runtime_shutdown_requested() { return 0; }
int runtime_wait_saves_for_shutdown(uint32_t) { return 1; }
}
