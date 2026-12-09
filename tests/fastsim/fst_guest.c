// SPDX-License-Identifier: BSD-3-Clause
#define _GNU_SOURCE
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static unsigned char data[4][128] __attribute__((aligned(64)));
static unsigned char *aliases;

#define MARKERS(n)                                                        \
    static void begin##n(void)                                            \
    {                                                                     \
        asm volatile(".globl fst_begin_" #n "\n fst_begin_" #n ": nop"    \
                     : : "D"(0x100UL + n), "S"((unsigned long)n)         \
                     : "memory");                                        \
    }                                                                     \
    static void end##n(uint64_t work)                                      \
    {                                                                     \
        asm volatile(".globl fst_end_" #n "\n fst_end_" #n ": nop"        \
                     : : "D"(0x100UL + n), "S"((unsigned long)n),        \
                         "d"(work) : "memory");                          \
    }

MARKERS(0)
MARKERS(1)
MARKERS(2)
MARKERS(3)

static void (*const begins[])(void) = {begin0, begin1, begin2, begin3};
static void (*const ends[])(uint64_t) = {end0, end1, end2, end3};

static void
exit_gem5(unsigned code)
{
    asm volatile(".byte 0x0f,0x04; .word 0x21" : : "D"(0UL) : "memory");
    _Exit(code);
}

static void *
worker(void *id)
{
    const unsigned core = (uintptr_t)id;
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(core, &affinity);
    if (sched_setaffinity(0, sizeof(affinity), &affinity) != 0) {
        perror("sched_setaffinity");
        exit_gem5(1);
    }

    for (unsigned i = 0; i < sizeof(data[core]); ++i)
        data[core][i] = i + core;
    begins[core]();
    if (aliases) {
        uint64_t split;
        // Both virtual pages alias the same physical page.
        asm volatile("movq 4093(%1), %0" : "=r"(split) : "r"(aliases)
                     : "memory");
    }
    uint64_t sum;
    asm volatile("movq 61(%1), %0\n\t"
                 "addq $7, %0\n\t"
                 "jnz 1f\n\t"
                 "ud2\n"
                 "1: nop"
                 : "=&r"(sum) : "r"(data[core]) : "cc", "memory");

    // The first instruction after SYSCALL overwrites RAX.
    register long result asm("r10") = -1;
    long nr = SYS_getpid;
    asm volatile("syscall\n\txchg %%rax, %%r10"
                 : "+a"(nr), "+r"(result) : : "rcx", "r11", "memory");
    if (result <= 0)
        exit_gem5(1);
    printf("FST worker %u result %" PRIu64 "\n", core, sum);
    fflush(stdout);
    ends[core](sum);
    return NULL;
}

int
main(int argc, char **argv)
{
    int early = 0, noncontiguous = 0;
    long cores = 1;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "switch") == 0)
            asm volatile(".byte 0x0f,0x04; .word 0x52" : : : "memory");
        else if (strcmp(argv[i], "exit") == 0)
            early = 1;
        else if (strcmp(argv[i], "noncontiguous") == 0)
            noncontiguous = 1;
        else if (strcmp(argv[i], "c4") == 0)
            cores = 4;
    }
    if (early)
        exit_gem5(2);
    if (noncontiguous) {
        const int file = syscall(SYS_memfd_create, "fst-alias", 0);
        aliases = mmap(NULL, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                       -1, 0);
        if (file < 0 || aliases == MAP_FAILED || ftruncate(file, 4096) ||
            mmap(aliases, 4096, PROT_READ | PROT_WRITE,
                 MAP_FIXED | MAP_SHARED, file, 0) != aliases ||
            mmap(aliases + 4096, 4096, PROT_READ | PROT_WRITE,
                 MAP_FIXED | MAP_SHARED, file, 0) != aliases + 4096) {
            perror("map aliased pages");
            exit_gem5(1);
        }
        *(volatile unsigned char *)aliases = 1;
        (void)*(volatile unsigned char *)(aliases + 4096);
    }
    pthread_t children[3];
    for (uintptr_t core = 1; core < (uintptr_t)cores; ++core) {
        if (pthread_create(&children[core - 1], NULL, worker,
                           (void *)core) != 0)
            exit_gem5(1);
    }
    worker(NULL);
    for (long i = 0; i < cores - 1; ++i)
        pthread_join(children[i], NULL);
    exit_gem5(0);
}
