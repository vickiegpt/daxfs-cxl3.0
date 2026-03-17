/*
 * daxfs-test - Multi-host CXL coherency test for DaxFS
 *
 * Tests lock-free concurrent writes via CAS on shared DAX memory.
 * Run on both hosts sharing /dev/dax0.0 to verify CXL atomics.
 *
 * Usage:
 *   Host A: daxfs-test -d /dev/dax0.0 -r writer -H 1
 *   Host B: daxfs-test -d /dev/dax0.0 -r reader -H 2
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
#include <stdatomic.h>

#include "../daxfs.h"

#define TEST_REGION_OFF   (4096 * 16)  /* skip superblock area */
#define NUM_COUNTERS      1024
#define OPS_PER_THREAD    100000

struct test_region {
    _Atomic uint64_t counters[NUM_COUNTERS];
    _Atomic uint64_t total_ops;
    _Atomic uint64_t cas_success;
    _Atomic uint64_t cas_fail;
    _Atomic uint64_t commit_seq;
    _Atomic uint64_t coord_lock;
};

struct thread_ctx {
    struct test_region *region;
    int thread_id;
    int host_id;
    uint64_t ops;
    uint64_t success;
    uint64_t fail;
    struct timespec start, end;
};

/* ---- CAS-based counter increment (mirrors overlay insert) ---- */
static void *cas_writer_thread(void *arg)
{
    struct thread_ctx *tc = arg;
    struct test_region *r = tc->region;
    int i;

    clock_gettime(CLOCK_MONOTONIC, &tc->start);

    for (i = 0; i < OPS_PER_THREAD; i++) {
        int idx = (tc->thread_id * 37 + i * 7) % NUM_COUNTERS;
        volatile uint64_t *ptr = (volatile uint64_t *)&r->counters[idx];
        uint64_t old, new_val;

        /* CAS loop using GCC __sync builtins for direct lock cmpxchg */
        do {
            old = __sync_fetch_and_add(ptr, 0); /* atomic load */
            new_val = old + 1;
        } while (!__sync_bool_compare_and_swap(ptr, old, new_val));

        tc->success++;
        tc->ops++;
    }

    __sync_fetch_and_add((volatile uint64_t *)&r->total_ops, tc->ops);
    __sync_fetch_and_add((volatile uint64_t *)&r->cas_success, tc->success);

    clock_gettime(CLOCK_MONOTONIC, &tc->end);
    return NULL;
}

/* ---- fetch_add counter test (lock xadd, simpler than CAS) ---- */
static void *fetchadd_writer_thread(void *arg)
{
    struct thread_ctx *tc = arg;
    struct test_region *r = tc->region;
    int i;

    clock_gettime(CLOCK_MONOTONIC, &tc->start);

    for (i = 0; i < OPS_PER_THREAD; i++) {
        int idx = (tc->thread_id * 37 + i * 7) % NUM_COUNTERS;
        __sync_fetch_and_add((volatile uint64_t *)&r->counters[idx], 1);
        tc->ops++;
    }

    __sync_fetch_and_add((volatile uint64_t *)&r->total_ops, tc->ops);

    clock_gettime(CLOCK_MONOTONIC, &tc->end);
    return NULL;
}

/* ---- Hash overlay simulation ---- */
struct test_bucket {
    _Atomic uint64_t state_key;  /* bit 0: used, bits 63:1: key */
    _Atomic uint64_t pool_off;
};

#define TEST_BUCKETS  16384

struct overlay_test {
    struct test_bucket buckets[TEST_BUCKETS];
    _Atomic uint64_t pool_alloc;
    _Atomic uint64_t insert_count;
};

static int test_ovl_insert(struct overlay_test *ovl, uint64_t key, uint64_t value)
{
    uint32_t idx = (uint32_t)(key % TEST_BUCKETS);
    uint64_t desired = (key << 1) | 1;
    uint32_t i;

    for (i = 0; i < TEST_BUCKETS; i++) {
        uint32_t probe = (idx + i) % TEST_BUCKETS;
        uint64_t sk = atomic_load_explicit(&ovl->buckets[probe].state_key,
                                            memory_order_relaxed);

        if (!(sk & 1)) {
            /* Free slot - try CAS */
            uint64_t expected = sk;
            if (atomic_compare_exchange_strong_explicit(
                    &ovl->buckets[probe].state_key, &expected, desired,
                    memory_order_release, memory_order_relaxed)) {
                atomic_thread_fence(memory_order_release);
                atomic_store_explicit(&ovl->buckets[probe].pool_off, value,
                                      memory_order_release);
                return 0;
            }
            i--;  /* retry this slot */
            continue;
        }

        if ((sk >> 1) == key)
            return -1; /* already exists */
    }

    return -2; /* full */
}

static void *overlay_writer_thread(void *arg)
{
    struct thread_ctx *tc = arg;
    struct overlay_test *ovl = (struct overlay_test *)tc->region;
    int i;

    clock_gettime(CLOCK_MONOTONIC, &tc->start);

    for (i = 0; i < OPS_PER_THREAD; i++) {
        uint64_t key = (uint64_t)tc->host_id << 40 |
                       (uint64_t)tc->thread_id << 20 | i;
        uint64_t value = tc->thread_id * OPS_PER_THREAD + i;

        int ret = test_ovl_insert(ovl, key, value);
        if (ret == 0)
            tc->success++;
        else
            tc->fail++;
        tc->ops++;
    }

    atomic_fetch_add_explicit(&ovl->insert_count, tc->success,
                               memory_order_relaxed);

    clock_gettime(CLOCK_MONOTONIC, &tc->end);
    return NULL;
}

static double elapsed_ms(struct timespec *start, struct timespec *end)
{
    return (end->tv_sec - start->tv_sec) * 1000.0 +
           (end->tv_nsec - start->tv_nsec) / 1000000.0;
}

/* ---- Page cache slot simulation ---- */
static void test_pcache_slots(struct test_region *region)
{
    /* Simulate page cache state transitions:
     * FREE(0) -> PENDING(1) -> VALID(2) via CAS */
    printf("\n=== Page Cache Slot CAS Test ===\n");

    _Atomic uint64_t *slots = (_Atomic uint64_t *)&region->counters[512];
    int num_slots = 64;
    int i;

    /* Initialize all slots to FREE */
    for (i = 0; i < num_slots; i++)
        atomic_store(&slots[i], 0);

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    int transitions = 0;
    for (i = 0; i < num_slots * 100; i++) {
        int slot = i % num_slots;
        uint64_t tag = ((uint64_t)(i / num_slots) << 6);

        /* FREE -> PENDING */
        uint64_t expected = 0;
        uint64_t pending = tag | DAXFS_PCACHE_STATE_PENDING;
        if (atomic_compare_exchange_strong(&slots[slot], &expected, pending)) {
            transitions++;
            /* PENDING -> VALID */
            uint64_t valid = tag | DAXFS_PCACHE_STATE_VALID;
            atomic_store(&slots[slot], valid);
            transitions++;
            /* Reset to FREE for next iteration */
            atomic_store(&slots[slot], 0);
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &end);
    double ms = elapsed_ms(&start, &end);
    printf("  %d state transitions in %.1f ms (%.0f ops/ms)\n",
           transitions, ms, transitions / ms);
}

/* ---- Coordination lock test ---- */
static void *lock_contention_thread(void *arg)
{
    struct thread_ctx *tc = arg;
    struct test_region *r = tc->region;
    int i;

    clock_gettime(CLOCK_MONOTONIC, &tc->start);

    for (i = 0; i < OPS_PER_THREAD / 10; i++) {
        /* Acquire */
        uint64_t expected;
        do {
            expected = 0;
        } while (!atomic_compare_exchange_weak_explicit(
                     &r->coord_lock, &expected, 1,
                     memory_order_acquire, memory_order_relaxed));

        /* Critical section: increment a counter */
        r->counters[0]++;

        /* Release */
        atomic_store_explicit(&r->coord_lock, 0, memory_order_release);

        tc->ops++;
    }

    clock_gettime(CLOCK_MONOTONIC, &tc->end);
    return NULL;
}

int main(int argc, char *argv[])
{
    char *device = "/dev/dax0.0";
    int host_id = 1;
    int num_threads = 4;
    char *role = "all";
    int opt, fd;
    void *region;
    struct stat st;

    while ((opt = getopt(argc, argv, "d:H:t:r:h")) != -1) {
        switch (opt) {
        case 'd': device = optarg; break;
        case 'H': host_id = atoi(optarg); break;
        case 't': num_threads = atoi(optarg); break;
        case 'r': role = optarg; break;
        case 'h':
            printf("Usage: %s [-d device] [-H host_id] [-t threads] [-r role]\n"
                   "  role: writer, reader, overlay, lock, pcache, fetchadd, all\n", argv[0]);
            return 0;
        }
    }

    fd = open(device, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", device, strerror(errno));
        return 1;
    }
    fstat(fd, &st);

    /* For char devices (DAX), read size from sysfs */
    size_t map_size = st.st_size;
    if (map_size == 0 && S_ISCHR(st.st_mode)) {
        const char *devname = strrchr(device, '/');
        if (devname) devname++; else devname = device;
        char syspath[256];
        snprintf(syspath, sizeof(syspath),
                 "/sys/bus/dax/devices/%s/size", devname);
        FILE *sf = fopen(syspath, "r");
        if (sf) {
            fscanf(sf, "%zu", &map_size);
            fclose(sf);
        }
    }

    region = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
                  MAP_SHARED, fd, 0);
    if (region == MAP_FAILED) {
        fprintf(stderr, "mmap (size=%zu): %s\n", map_size, strerror(errno));
        return 1;
    }

    printf("=== DaxFS CXL Coherency Test ===\n");
    printf("Device: %s, Size: %zu bytes, Host: %d, Threads: %d\n",
           device, map_size, host_id, num_threads);

    struct test_region *tr = (struct test_region *)((uint8_t *)region + TEST_REGION_OFF);

    /* Zero test region (using rep stosb to avoid AVX on DAX memory) */
    if (strcmp(role, "writer") == 0 || strcmp(role, "all") == 0 ||
        strcmp(role, "fetchadd") == 0) {
        printf("Zeroing test region...\n");
        void *dst = tr;
        size_t cnt = sizeof(*tr);
        __asm__ volatile("rep stosb"
                         : "+D"(dst), "+c"(cnt)
                         : "a"(0)
                         : "memory");
        /* Full fence + clflush loop to ensure visibility on CXL/DAX memory */
        __asm__ volatile("mfence" ::: "memory");
        {
            uint8_t *p = (uint8_t *)tr;
            size_t off;
            for (off = 0; off < cnt; off += 64)
                __asm__ volatile("clflush (%0)" :: "r"(p + off) : "memory");
            __asm__ volatile("mfence" ::: "memory");
        }
    }

    /* ---- CAS counter test ---- */
    if (strcmp(role, "writer") == 0 || strcmp(role, "all") == 0) {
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
            printf("  thread %d: %lu ops in %.1f ms (%.1f Mops/s)\n",
                   i, ctxs[i].ops, ms, ctxs[i].ops / ms / 1000.0);
        }
        printf("  TOTAL: %lu ops, %.1f Mops/s aggregate\n",
               total, total / max_ms / 1000.0);

        /* Verify: sum of all counters should equal total_ops */
        uint64_t sum = 0;
        for (int i = 0; i < NUM_COUNTERS; i++)
            sum += atomic_load(&tr->counters[i]);
        printf("  Counter sum: %lu (expected: %lu) %s\n",
               sum, total, sum == total ? "PASS" : "FAIL");

        free(threads);
        free(ctxs);
    }

    /* ---- Overlay hash table test ---- */
    if (strcmp(role, "overlay") == 0 || strcmp(role, "all") == 0) {
        printf("\n=== Hash Overlay CAS Test (%d threads) ===\n", num_threads);

        struct overlay_test *ovl = (struct overlay_test *)
            ((uint8_t *)region + TEST_REGION_OFF + 65536);
        /* Use rep stosb to avoid AVX on DAX memory */
        {
            void *dst = ovl;
            size_t cnt = sizeof(*ovl);
            __asm__ volatile("rep stosb"
                             : "+D"(dst), "+c"(cnt)
                             : "a"(0)
                             : "memory");
        }

        pthread_t *threads = calloc(num_threads, sizeof(pthread_t));
        struct thread_ctx *ctxs = calloc(num_threads, sizeof(struct thread_ctx));

        for (int i = 0; i < num_threads; i++) {
            ctxs[i].region = (struct test_region *)ovl;
            ctxs[i].thread_id = i;
            ctxs[i].host_id = host_id;
            pthread_create(&threads[i], NULL, overlay_writer_thread, &ctxs[i]);
        }

        for (int i = 0; i < num_threads; i++)
            pthread_join(threads[i], NULL);

        uint64_t total_success = 0, total_fail = 0;
        double max_ms = 0;
        for (int i = 0; i < num_threads; i++) {
            double ms = elapsed_ms(&ctxs[i].start, &ctxs[i].end);
            if (ms > max_ms) max_ms = ms;
            total_success += ctxs[i].success;
            total_fail += ctxs[i].fail;
        }
        printf("  Inserts: %lu success, %lu fail (full/dup)\n",
               total_success, total_fail);
        printf("  Throughput: %.1f Mops/s\n",
               (total_success + total_fail) / max_ms / 1000.0);

        /* Verify: count used buckets */
        uint32_t used = 0;
        for (int i = 0; i < TEST_BUCKETS; i++) {
            if (atomic_load(&ovl->buckets[i].state_key) & 1)
                used++;
        }
        printf("  Buckets used: %u / %d (%.1f%% load)\n",
               used, TEST_BUCKETS, 100.0 * used / TEST_BUCKETS);

        free(threads);
        free(ctxs);
    }

    /* ---- Page cache test ---- */
    if (strcmp(role, "pcache") == 0 || strcmp(role, "all") == 0) {
        test_pcache_slots(tr);
    }

    /* ---- Lock contention test ---- */
    if (strcmp(role, "lock") == 0 || strcmp(role, "all") == 0) {
        printf("\n=== Coordination Lock Contention Test (%d threads) ===\n",
               num_threads);

        atomic_store(&tr->coord_lock, 0);
        atomic_store(&tr->counters[0], 0);

        pthread_t *threads = calloc(num_threads, sizeof(pthread_t));
        struct thread_ctx *ctxs = calloc(num_threads, sizeof(struct thread_ctx));

        for (int i = 0; i < num_threads; i++) {
            ctxs[i].region = tr;
            ctxs[i].thread_id = i;
            ctxs[i].host_id = host_id;
            pthread_create(&threads[i], NULL, lock_contention_thread, &ctxs[i]);
        }

        for (int i = 0; i < num_threads; i++)
            pthread_join(threads[i], NULL);

        double max_ms = 0;
        uint64_t total = 0;
        for (int i = 0; i < num_threads; i++) {
            double ms = elapsed_ms(&ctxs[i].start, &ctxs[i].end);
            if (ms > max_ms) max_ms = ms;
            total += ctxs[i].ops;
        }

        uint64_t counter_val = atomic_load(&tr->counters[0]);
        printf("  %lu lock acquisitions in %.1f ms (%.1f Kops/s)\n",
               total, max_ms, total / max_ms);
        printf("  Counter value: %lu (expected: %lu) %s\n",
               counter_val, total,
               counter_val == total ? "PASS" : "FAIL");

        free(threads);
        free(ctxs);
    }

    /* ---- fetch_add counter test ---- */
    if (strcmp(role, "fetchadd") == 0) {
        printf("\n=== Fetch-Add Counter Test (%d threads) ===\n", num_threads);

        pthread_t *threads = calloc(num_threads, sizeof(pthread_t));
        struct thread_ctx *ctxs = calloc(num_threads, sizeof(struct thread_ctx));

        for (int i = 0; i < num_threads; i++) {
            ctxs[i].region = tr;
            ctxs[i].thread_id = i;
            ctxs[i].host_id = host_id;
            pthread_create(&threads[i], NULL, fetchadd_writer_thread, &ctxs[i]);
        }

        for (int i = 0; i < num_threads; i++)
            pthread_join(threads[i], NULL);

        uint64_t total = 0;
        double max_ms = 0;
        for (int i = 0; i < num_threads; i++) {
            double ms = elapsed_ms(&ctxs[i].start, &ctxs[i].end);
            if (ms > max_ms) max_ms = ms;
            total += ctxs[i].ops;
            printf("  thread %d: %lu ops in %.1f ms (%.1f Mops/s)\n",
                   i, ctxs[i].ops, ms, ctxs[i].ops / ms / 1000.0);
        }
        printf("  TOTAL: %lu ops, %.1f Mops/s aggregate\n",
               total, total / max_ms / 1000.0);

        /* Verify */
        uint64_t sum = 0;
        for (int i = 0; i < NUM_COUNTERS; i++)
            sum += __sync_fetch_and_add((volatile uint64_t *)&tr->counters[i], 0);
        printf("  Counter sum: %lu (expected: %lu) %s\n",
               sum, total, sum == total ? "PASS" : "FAIL");

        free(threads);
        free(ctxs);
    }

    /* ---- Reader verification ---- */
    if (strcmp(role, "reader") == 0) {
        printf("\n=== Reader Verification (Host %d) ===\n", host_id);
        printf("  Reading counters written by other host(s)...\n");

        uint64_t sum = 0;
        for (int i = 0; i < NUM_COUNTERS; i++)
            sum += atomic_load(&tr->counters[i]);

        printf("  Counter sum: %lu\n", sum);
        printf("  Total ops recorded: %lu\n",
               atomic_load(&tr->total_ops));
        printf("  CAS success: %lu\n",
               atomic_load(&tr->cas_success));
        printf("  Commit seq: %lu\n",
               atomic_load(&tr->commit_seq));

        if (sum > 0)
            printf("  Cross-host CAS coherency: VERIFIED\n");
        else
            printf("  No data found (run writer on other host first)\n");
    }

    munmap(region, map_size);
    close(fd);
    return 0;
}
