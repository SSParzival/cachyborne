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

    unlink(committed);
    rmdir(root);
    puts("PASS: runtime_file concurrent mounts_lock, stale .bbtmp cleanup ordering, and atomic save commit");
    return 0;
}
