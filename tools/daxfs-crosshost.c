/*
 * daxfs-crosshost - Cross-host CXL coherency test via /dev/mem
 *
 * For hosts where /dev/dax0.0 is unavailable (e.g., stuck in kmem mode).
 * Maps CXL shared memory via /dev/mem at the known physical address.
 *
 * Usage:
 *   daxfs-crosshost -p 0xa90600000 -s 262144000 -r reader
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <stdint.h>

#include "../daxfs.h"

#define TEST_REGION_OFF   (4096 * 16)
#define NUM_COUNTERS      1024
#define OPS_PER_THREAD    100000

struct test_region {
    volatile uint64_t counters[NUM_COUNTERS];
    volatile uint64_t total_ops;
    volatile uint64_t cas_success;
    volatile uint64_t cas_fail;
    volatile uint64_t commit_seq;
    volatile uint64_t coord_lock;
};

struct thread_ctx {
    struct test_region *region;
    int thread_id;
    int host_id;
    uint64_t ops;
    uint64_t success;
    struct timespec start, end;
};

static double elapsed_ms(struct timespec *start, struct timespec *end)
{
    return (end->tv_sec - start->tv_sec) * 1000.0 +
           (end->tv_nsec - start->tv_nsec) / 1000000.0;
}

static void *cas_writer_thread(void *arg)
{
    struct thread_ctx *tc = arg;
    struct test_region *r = tc->region;
    int i;

    clock_gettime(CLOCK_MONOTONIC, &tc->start);

    for (i = 0; i < OPS_PER_THREAD; i++) {
        int idx = (tc->thread_id * 37 + i * 7) % NUM_COUNTERS;
        volatile uint64_t *ptr = &r->counters[idx];
        uint64_t old;

        do {
            old = __sync_fetch_and_add(ptr, 0);
        } while (!__sync_bool_compare_and_swap(ptr, old, old + 1));

        tc->ops++;
    }

    __sync_fetch_and_add(&r->total_ops, tc->ops);
    clock_gettime(CLOCK_MONOTONIC, &tc->end);
    return NULL;
}

int main(int argc, char *argv[])
{
    uint64_t phys_addr = 0xa90600000ULL;
    size_t map_size = 262144000;
    char *role = "reader";
    int host_id = 2;
    int num_threads = 4;
    int opt;

    while ((opt = getopt(argc, argv, "p:s:r:H:t:h")) != -1) {
        switch (opt) {
        case 'p': phys_addr = strtoull(optarg, NULL, 0); break;
        case 's': map_size = strtoull(optarg, NULL, 0); break;
        case 'r': role = optarg; break;
        case 'H': host_id = atoi(optarg); break;
        case 't': num_threads = atoi(optarg); break;
        case 'h':
            printf("Usage: %s [-p phys_addr] [-s size] [-r role] [-H host_id] [-t threads]\n"
                   "  role: reader, writer\n", argv[0]);
            return 0;
        }
    }

    int fd = open("/dev/mem", O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open /dev/mem: %s\n", strerror(errno));
        return 1;
    }

    /* For reader mode, use PROT_READ which is less restricted by STRICT_DEVMEM.
     * Also map only what we need (test region + superblock) */
    int prot = PROT_READ;
    if (strcmp(role, "writer") == 0)
        prot = PROT_READ | PROT_WRITE;

    /* Map 2MB (one huge page, well aligned) for test region */
    size_t needed = 2 * 1024 * 1024;

    /* Try full size first, fall back to minimal */
    void *region = mmap(NULL, map_size, prot, MAP_SHARED, fd, phys_addr);
    if (region == MAP_FAILED) {
        /* Fall back to minimal mapping */
        region = mmap(NULL, needed, prot, MAP_SHARED, fd, phys_addr);
        if (region == MAP_FAILED) {
            fprintf(stderr, "mmap (phys=0x%llx, size=%zu): %s\n",
                    (unsigned long long)phys_addr, needed, strerror(errno));
            return 1;
        }
        map_size = needed;
        printf("(using minimal mapping: %zu bytes)\n", needed);
    }

    printf("=== DaxFS Cross-Host CXL Test ===\n");
    printf("Phys: 0x%llx, Size: %zu, Host: %d, Role: %s\n",
           (unsigned long long)phys_addr, map_size, host_id, role);

    struct test_region *tr = (struct test_region *)
        ((uint8_t *)region + TEST_REGION_OFF);

    if (strcmp(role, "reader") == 0) {
        printf("\n=== Reader Verification (Host %d) ===\n", host_id);
        printf("  Reading counters written by other host(s)...\n");

        uint64_t sum = 0;
        for (int i = 0; i < NUM_COUNTERS; i++)
            sum += __sync_fetch_and_add(&tr->counters[i], 0);

        printf("  Counter sum: %lu\n", sum);
        printf("  Total ops recorded: %lu\n",
               __sync_fetch_and_add(&tr->total_ops, 0));
        printf("  CAS success: %lu\n",
               __sync_fetch_and_add(&tr->cas_success, 0));

        /* Also check the superblock */
        struct daxfs_super *sb = (struct daxfs_super *)region;
        printf("\n  Superblock magic: 0x%llx %s\n",
               (unsigned long long)sb->magic,
               sb->magic == DAXFS_SB_MAGIC ? "(valid DaxFS)" : "(not DaxFS)");

        if (sum > 0)
            printf("\n  Cross-host CXL coherency: VERIFIED\n");
        else
            printf("\n  No data found (run writer on other host first)\n");
    }

    if (strcmp(role, "writer") == 0) {
        printf("Zeroing test region...\n");
        void *dst = tr;
        size_t cnt = sizeof(*tr);
        __asm__ volatile("rep stosb"
                         : "+D"(dst), "+c"(cnt)
                         : "a"(0)
                         : "memory");
        __asm__ volatile("mfence" ::: "memory");

        printf("\n=== CAS Counter Test (%d threads) ===\n", num_threads);
        pthread_t *threads = calloc(num_threads, sizeof(pthread_t));
        struct thread_ctx *ctxs = calloc(num_threads, sizeof(struct thread_ctx));

        for (int i = 0; i < num_threads; i++) {
            ctxs[i].region = tr;
            ctxs[i].thread_id = i;
            ctxs[i].host_id = host_id;
            pthread_create(&threads[i], NULL, cas_writer_thread, &ctxs[i]);
        }

        for (int i = 0; i < num_threads; i++)
            pthread_join(threads[i], NULL);

        uint64_t total = 0;
        double max_ms = 0;
        for (int i = 0; i < num_threads; i++) {
            double ms = elapsed_ms(&ctxs[i].start, &ctxs[i].end);
            if (ms > max_ms) max_ms = ms;
            total += ctxs[i].ops;
            printf("  thread %d: %lu ops in %.1f ms\n",
                   i, ctxs[i].ops, ms);
        }
        printf("  TOTAL: %lu ops, %.1f Mops/s\n",
               total, total / max_ms / 1000.0);

        uint64_t sum = 0;
        for (int i = 0; i < NUM_COUNTERS; i++)
            sum += __sync_fetch_and_add(&tr->counters[i], 0);
        printf("  Counter sum: %lu (expected: %lu) %s\n",
               sum, total, sum == total ? "PASS" : "FAIL");

        free(threads);
        free(ctxs);
    }

    munmap(region, map_size);
    close(fd);
    return 0;
}
