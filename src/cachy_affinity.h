/* Linux host policy, independent of the PS4's seven logical CPU bits. */
#ifndef CACHY_AFFINITY_H
#define CACHY_AFFINITY_H
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
static cpu_set_t cachy_allowed;
static int cachy_allowed_valid;
/* Capture before main is pinned; every including module loads before main(). */
__attribute__((constructor)) static void cachy_capture_affinity(void) {
    cachy_allowed_valid = sched_getaffinity(0, sizeof(cachy_allowed), &cachy_allowed) == 0;
}
static inline int cachy_parse_cpus(const char *text, cpu_set_t *mask) {
    CPU_ZERO(mask);
    if (!text || !*text) return 0;
    while (*text) {
        char *end;
        long first = strtol(text, &end, 10), last = first;
        if (end == text || first < 0 || first >= CPU_SETSIZE) return 0;
        text = end;
        if (*text == '-') {
            text++;
            last = strtol(text, &end, 10);
            if (end == text || last < first || last >= CPU_SETSIZE) return 0;
            text = end;
        }
        for (long cpu = first; cpu <= last; cpu++) CPU_SET(cpu, mask);
        if (!*text) return 1;
        if (*text++ != ',' || !*text) return 0;
    }
    return 0;
}
/* Mesa util_queue names are process:queueN (u_queue.c). Match complete queue
 * suffixes, not incidental words in a guest thread's name. Includes RADV's
 * low-priority shader compilation queue (shloN) alongside shN and disk$N. */
static inline int cachy_mesa_worker(const char *name) {
    if (!name) return 0;
    const char *queue = strrchr(name, ':');
    queue = queue ? queue + 1 : name;
    if (!strncmp(queue, "disk$", 5)) queue += 5;
    else if (!strncmp(queue, "shlo", 4)) queue += 4;
    else if (!strncmp(queue, "sh", 2)) queue += 2;
    else return 0;
    if (!*queue) return 0;
    for (; *queue; ++queue) if (*queue < '0' || *queue > '9') return 0;
    return 1;
}
static inline int cachy_is_audio_worker(const char *name) {
    return name && (strcasestr(name, "audio") || strcasestr(name, "fmod"));
}
/* Background worker classification shared by entry pinning and KeepHybrid() /proc reconciliation.
 * Substrings cover 15-char Linux /proc/<tid>/comm truncation (e.g. "bb:ShaderCompil"). */
static inline int cachy_is_background_worker(const char *name) {
    if (!name || cachy_is_audio_worker(name)) return 0;
    return strstr(name, "ShaderCompil") || strstr(name, "ShaderImport") || strstr(name, "ShaderRebuil") ||
        strstr(name, "PipeCacheIO") || strstr(name, "AssetWorker") || strstr(name, "Decompress") ||
        strstr(name, "FsrBuild") || strstr(name, "bb:Affinity") || strstr(name, "bb:StallWatch") ||
        strstr(name, "bb:MemAhead") || strstr(name, "bb:pgo") || strstr(name, "ImageSpares") ||
        strstr(name, "bbFreeCheck") || strstr(name, "ShadNet:") || strstr(name, "Matching2:") ||
        cachy_mesa_worker(name);
}
static inline int cachy_select_cpus(const char *name, cpu_set_t *selected) {
    const char *enabled = getenv("BB_CPU_PINNING");
    if (!enabled || strcmp(enabled, "1") || !cachy_allowed_valid) return 0;
    /* Explicit known worker roles; unknown guest threads and all audio stay on P cores. */
    int background = cachy_is_background_worker(name);
    const char *cpus = getenv(background ? "BB_E_CPUS" : "BB_P_CPUS");
    cpu_set_t requested;
    if (!cachy_parse_cpus(cpus ? cpus : (background ? "12-19" : "0-11"), &requested)) return 0;
    CPU_AND(selected, &requested, &cachy_allowed);
    return CPU_COUNT(selected) != 0;
}
static inline void cachy_pin_thread(pthread_t thread, const char *name) {
    cpu_set_t selected;
    if (!cachy_select_cpus(name, &selected)) return;
    int error = pthread_setaffinity_np(thread, sizeof(selected), &selected);
    if (error) fprintf(stderr, "Cachyborne: affinity for %s: %s\n", name ? name : "thread", strerror(error));
}
#endif
