// SPDX-License-Identifier: GPL-2.0-or-later
// Verify concurrent mount/unmount/translate/open safety and save stale-.bbtmp cleanup ordering.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "runtime.h"

int32_t runtime_guest_errno(int host_errno) { return host_errno; }
int32_t *runtime_errno(void) { static __thread int32_t e; return &e; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    for (size_t i = 0; i < count; ++i) if (!strcmp(table[i].name, name)) return (uintptr_t)table[i].function;
    return 0;
}
void runtime_remote_configure(const char *app0) { (void)app0; }
int runtime_remote_fetch(const char *host) { (void)host; return 0; }
int runtime_remote_size(const char *host, int64_t *size) { (void)host; (void)size; return 0; }
void runtime_memory_note_write(uintptr_t address, uint64_t size) { (void)address; (void)size; }
void runtime_memory_prepare_cpu_write(uintptr_t address, uint64_t size) { (void)address; (void)size; }
void runtime_memory_note_cpu_write(uintptr_t address, uint64_t size) { (void)address; (void)size; }
int runtime_net_online(void) { return 0; }

#include "../src/runtime_file.c"

static void *reader_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 400; ++i) {
        const int64_t fd = do_open("/app0/missing_probe_file", 0, 0);
        assert(fd == -ENOENT);
        char out[256];
        const int rc = runtime_file_translate("/savedata0/userdata0000", out, sizeof(out));
        assert(rc == 0 || rc == ENOENT);
    }
    return NULL;
}

static void *mount_worker(void *arg) {
    const char *dir = (const char *)arg;
    for (int i = 0; i < 200; ++i) {
        assert(runtime_file_mount("/savedata0", dir) == 0);
        runtime_file_unmount("/savedata0");
    }
    return NULL;
}

typedef struct {
    const char *dir;
    int start_flag;
    int stop_flag;
    int commits;
} SaveRaceCtx;

static void *double_mount_worker(void *arg) {
    SaveRaceCtx *ctx = (SaveRaceCtx *)arg;
    while (!__atomic_load_n(&ctx->start_flag, __ATOMIC_ACQUIRE)) {}
    for (int i = 0; i < 150; ++i) {
        assert(runtime_file_mount("/savedata1", ctx->dir) == 0);
    }
    return NULL;
}

static void *save_open_worker(void *arg) {
    SaveRaceCtx *ctx = (SaveRaceCtx *)arg;
    while (!__atomic_load_n(&ctx->start_flag, __ATOMIC_ACQUIRE)) {}
    while (!__atomic_load_n(&ctx->stop_flag, __ATOMIC_ACQUIRE)) {
        const int64_t fd = do_open("/savedata1/userdata0001", 0x601, 0644);
        if (fd == -ENOENT) continue;
        assert(fd >= 3);
        assert(do_write((int)fd, "RACE_OK", 7) == 7);
        assert(do_close((int)fd) == 0);
        ++ctx->commits;
    }
    return NULL;
}

static void *sibling_remount_worker(void *arg) {
    SaveRaceCtx *ctx = (SaveRaceCtx *)arg;
    char slash_dir[1024];
    snprintf(slash_dir, sizeof(slash_dir), "%s/", ctx->dir);
    while (!__atomic_load_n(&ctx->start_flag, __ATOMIC_ACQUIRE)) {}
    for (int i = 0; i < 200; ++i) {
        assert(runtime_file_mount("/savedata2", (i & 1) ? slash_dir : ctx->dir) == 0);
        runtime_file_unmount("/savedata2");
    }
    __atomic_store_n(&ctx->stop_flag, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *shared_dir_save_worker(void *arg) {
    SaveRaceCtx *ctx = (SaveRaceCtx *)arg;
    while (!__atomic_load_n(&ctx->start_flag, __ATOMIC_ACQUIRE)) {}
    while (!__atomic_load_n(&ctx->stop_flag, __ATOMIC_ACQUIRE)) {
        const int64_t fd = do_open("/savedata0/userdata0001", 0x601, 0644);
        assert(fd >= 3);
        assert(do_write((int)fd, "SAVE_ATOM", 9) == 9);
        assert(do_close((int)fd) == 0);
        ++ctx->commits;
    }
    return NULL;
}

int main(void) {
    char root[] = "/tmp/cachy_file_conc_XXXXXX";
    assert(mkdtemp(root) != NULL);

    /* Reject null/overlong mount arguments cleanly. */
    assert(runtime_file_mount(NULL, root) == -1);
    assert(runtime_file_mount("/savedata0", NULL) == -1);
    char long_guest[80];
    memset(long_guest, 'a', sizeof(long_guest) - 1);
    long_guest[sizeof(long_guest) - 1] = '\0';
    assert(runtime_file_mount(long_guest, root) == -1);

    /* Stale .bbtmp from an earlier crash is cleaned before /savedata0 becomes visible,
     * and a subsequent atomic save write+close succeeds cleanly. */
    char stale[1024];
    snprintf(stale, sizeof(stale), "%s/userdata0000.123.bbtmp", root);
    int sfd = open(stale, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(sfd >= 0);
    assert(write(sfd, "stale", 5) == 5);
    close(sfd);
    assert(access(stale, F_OK) == 0);

    assert(runtime_file_mount("/savedata0", root) == 0);
    assert(access(stale, F_OK) != 0 && errno == ENOENT);

    const int64_t wfd = do_open("/savedata0/userdata0000", 0x601 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
    assert(wfd >= 3);
    assert(do_write((int)wfd, "SAVE_OK", 7) == 7);
    assert(do_close((int)wfd) == 0);
    runtime_file_unmount("/savedata0");

    char committed[1024];
    snprintf(committed, sizeof(committed), "%s/userdata0000", root);
    int cfd = open(committed, O_RDONLY);
    assert(cfd >= 0);
    char buf[16] = {0};
    assert(read(cfd, buf, sizeof(buf)) == 7);
    assert(memcmp(buf, "SAVE_OK", 7) == 0);
    close(cfd);

    /* Concurrent translate + do_open + mount/unmount stress (must stay TSan-clean). */
    assert(runtime_file_mount("/app0", root) == 0);
    pthread_t r1, r2, m;
    assert(pthread_create(&r1, NULL, reader_worker, NULL) == 0);
    assert(pthread_create(&r2, NULL, reader_worker, NULL) == 0);
    assert(pthread_create(&m, NULL, mount_worker, root) == 0);
    pthread_join(r1, NULL);
    pthread_join(r2, NULL);
    pthread_join(m, NULL);

    /* Concurrent double-mount of /savedata1 racing with do_open/do_write/do_close must never
     * unlink a live .bbtmp file and must remain TSan-clean. */
    char save_dir[] = "/tmp/cachy_file_save_XXXXXX";
    assert(mkdtemp(save_dir) != NULL);
    for (int round = 0; round < 40; ++round) {
        SaveRaceCtx ctx = {.dir = save_dir, .start_flag = 0, .stop_flag = 0, .commits = 0};
        pthread_t dm1, dm2, opener;
        assert(pthread_create(&dm1, NULL, double_mount_worker, &ctx) == 0);
        assert(pthread_create(&dm2, NULL, double_mount_worker, &ctx) == 0);
        assert(pthread_create(&opener, NULL, save_open_worker, &ctx) == 0);
        __atomic_store_n(&ctx.start_flag, 1, __ATOMIC_RELEASE);
        pthread_join(dm1, NULL);
        pthread_join(dm2, NULL);
        __atomic_store_n(&ctx.stop_flag, 1, __ATOMIC_RELEASE);
        pthread_join(opener, NULL);
        runtime_file_unmount("/savedata1");
    }
    char saved1[1024];
    snprintf(saved1, sizeof(saved1), "%s/userdata0001", save_dir);
    unlink(saved1);

    /* Concurrent sibling /savedata2 mount/unmount (including trailing-slash host path) sharing
     * the same host directory as /savedata0 must NEVER unlink an in-flight .bbtmp during
     * open_for_commit() or do_close()->commit_file(). */
    assert(runtime_file_mount("/savedata0", save_dir) == 0);
    {
        SaveRaceCtx sctx = {.dir = save_dir, .start_flag = 0, .stop_flag = 0, .commits = 0};
        pthread_t remounter, saver;
        assert(pthread_create(&remounter, NULL, sibling_remount_worker, &sctx) == 0);
        assert(pthread_create(&saver, NULL, shared_dir_save_worker, &sctx) == 0);
        __atomic_store_n(&sctx.start_flag, 1, __ATOMIC_RELEASE);
        pthread_join(remounter, NULL);
        pthread_join(saver, NULL);
        assert(sctx.commits > 0);
    }
    assert(inflight_temp_count == 0);
    runtime_file_unmount("/savedata0");
    unlink(saved1);

    /* Saturated mount table (MAX_MOUNTS) fails cleanly WITHOUT running remove_stale_temps(). */
    char keep_tmp[1024];
    snprintf(keep_tmp, sizeof(keep_tmp), "%s/userdata0002.999.bbtmp", save_dir);
    int kfd = open(keep_tmp, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(kfd >= 0);
    close(kfd);
    char extra_mounts[MAX_MOUNTS][32];
    size_t added = 0;
    while (mount_count < MAX_MOUNTS) {
        snprintf(extra_mounts[added], sizeof(extra_mounts[added]), "/fill%zu", added);
        assert(runtime_file_mount(extra_mounts[added], root) == 0);
        ++added;
    }
    assert(runtime_file_mount("/savedata_overflow", save_dir) == -1);
    assert(access(keep_tmp, F_OK) == 0);
    for (size_t i = 0; i < added; ++i) runtime_file_unmount(extra_mounts[i]);
    runtime_file_unmount("/app0");

    unlink(keep_tmp);
    rmdir(save_dir);
    unlink(committed);
    rmdir(root);
    puts("PASS: runtime_file concurrent mounts_lock, stale .bbtmp cleanup ordering, double-mount save race, MAX_MOUNTS guard, and atomic save commit");
    return 0;
}
