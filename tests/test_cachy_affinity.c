#define _GNU_SOURCE
#include "src/cachy_affinity.h"
#include <assert.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--print-cpus")) {
        cpu_set_t mask;
        if (sched_getaffinity(0, sizeof(mask), &mask) != 0) return 2;
        int first_cpu = -1, count = CPU_COUNT(&mask);
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (CPU_ISSET(cpu, &mask)) { first_cpu = cpu; break; }
        }
        printf("%d %d\n", count, first_cpu);
        return 0;
    }
    cpu_set_t parsed, original, actual;
    assert(cachy_parse_cpus("0-11,15,19", &parsed));
    assert(CPU_COUNT(&parsed) == 14 && CPU_ISSET(19, &parsed));
    assert(!cachy_parse_cpus("3-1", &parsed));
    assert(!cachy_parse_cpus("0,", &parsed));
    assert(!cachy_parse_cpus("1024", &parsed));
    assert(!cachy_parse_cpus("-1", &parsed));
    assert(!cachy_parse_cpus("0-x", &parsed));
    assert(cachy_mesa_worker("bb-probe:disk$0"));
    assert(cachy_mesa_worker("bb-probe:sh12"));
    assert(cachy_mesa_worker("bb-probe:shlo0"));
    assert(cachy_mesa_worker("shlo3"));
    assert(cachy_mesa_worker("disk$3"));
    assert(!cachy_mesa_worker("bb:shadow"));
    assert(!cachy_mesa_worker("bb:sh"));
    assert(!cachy_mesa_worker("bb:shlo"));
    assert(!cachy_mesa_worker("bb:shlo1x"));
    assert(!cachy_mesa_worker("bb:sh1extra"));
    assert(!cachy_mesa_worker("bb-probe:cs0"));
    assert(!cachy_mesa_worker("disk$"));
    assert(!cachy_mesa_worker(NULL));
    assert(sched_getaffinity(0, sizeof(original), &original) == 0);
    int first = 0, last = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &original)) { last = cpu; if (!CPU_ISSET(first, &original)) first = cpu; }
    }
    char p[24], e[24];
    snprintf(p, sizeof(p), "%d", first);
    snprintf(e, sizeof(e), "%d", last);
    setenv("BB_P_CPUS", p, 1); setenv("BB_E_CPUS", e, 1); setenv("BB_CPU_PINNING", "1", 1);
    cachy_pin_thread(pthread_self(), "main");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0);
    assert(CPU_COUNT(&actual) == 1 && CPU_ISSET(first, &actual));
    /* Background work can move outside the foreground's inherited mask. */
    cachy_pin_thread(pthread_self(), "bb:ShaderCompile");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0);
    assert(CPU_COUNT(&actual) == 1 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb:ShaderImport");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb:FsrBuild");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb-probe:disk$0");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb-probe:sh12");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb-probe:shlo0");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb:Affinity");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb:StallWatch");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb:MemAhead");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb:pgo");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "ImageSpares");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "ShadNet:Reader");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bbFreeCheck");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    /* 15-char Linux /proc/<tid>/comm truncated shader workers still resolve to E cores. */
    cachy_pin_thread(pthread_self(), "bb:ShaderCompil");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    cachy_pin_thread(pthread_self(), "bb:ShaderRebuil");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    /* Critical render, submission, audio and game threads stay on P cores. */
    cachy_pin_thread(pthread_self(), "bb:GpuComm");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(first, &actual));
    cachy_pin_thread(pthread_self(), "bb:DrawRec");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(first, &actual));
    cachy_pin_thread(pthread_self(), "bb:FrameGen");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(first, &actual));
    cachy_pin_thread(pthread_self(), "bb-probe:cs0");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(first, &actual));
    cachy_pin_thread(pthread_self(), "bb:shadow");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(first, &actual));
    cachy_pin_thread(pthread_self(), "FMOD mixer");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(first, &actual));
    cachy_pin_thread(pthread_self(), "FMOD Decompress");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(first, &actual));
    cachy_pin_thread(pthread_self(), "SDLAudioP1");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(first, &actual));
    /* Verify posix_spawn inherits the E-core mask when temporarily pinned as bb:ShaderImport
     * (matching PipelineCache::StartShaderImport) and the parent restores its P-core mask. */
    cachy_pin_thread(pthread_self(), "main");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_COUNT(&actual) == 1 && CPU_ISSET(first, &actual));
    {
        int fds[2];
        assert(pipe(fds) == 0);
        posix_spawn_file_actions_t actions;
        assert(posix_spawn_file_actions_init(&actions) == 0);
        assert(posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO) == 0);
        assert(posix_spawn_file_actions_addclose(&actions, fds[0]) == 0);
        assert(posix_spawn_file_actions_addclose(&actions, fds[1]) == 0);
        cpu_set_t saved_mask;
        assert(sched_getaffinity(0, sizeof(saved_mask), &saved_mask) == 0);
        cachy_pin_thread(pthread_self(), "bb:ShaderImport");
        char *child_argv[] = {argv[0], "--print-cpus", NULL};
        pid_t child = -1;
        assert(posix_spawn(&child, "/proc/self/exe", &actions, NULL, child_argv, environ) == 0);
        assert(sched_setaffinity(0, sizeof(saved_mask), &saved_mask) == 0);
        posix_spawn_file_actions_destroy(&actions);
        close(fds[1]);
        char buf[64] = {0};
        ssize_t n = read(fds[0], buf, sizeof(buf) - 1);
        close(fds[0]);
        int status = 0;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        int child_count = -1, child_cpu = -1;
        assert(n > 0 && sscanf(buf, "%d %d", &child_count, &child_cpu) == 2);
        assert(child_count == 1 && child_cpu == last);
        assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_COUNT(&actual) == 1 && CPU_ISSET(first, &actual));
    }
    cachy_pin_thread(pthread_self(), "bb:FsrBuild");
    setenv("BB_CPU_PINNING", "0", 1);
    cachy_pin_thread(pthread_self(), "main");
    assert(sched_getaffinity(0, sizeof(actual), &actual) == 0 && CPU_ISSET(last, &actual));
    assert(pthread_setaffinity_np(pthread_self(), sizeof(original), &original) == 0);
    puts("Cachyborne affinity policy passed");
}
