/*
 * daxfs-bench - Comprehensive DaxFS/CXL benchmark
 *
 * Outputs CSV to stdout for graphing. Runs:
 *   1. CAS increment throughput (varying threads)
 *   2. fetch_add throughput (varying threads)
 *   3. Overlay hash insert throughput (varying threads)
 *   4. Read/write latency (single-threaded, varying access sizes)
 *   5. Lock contention throughput (varying threads)
 *   6. Cross-host round-trip (write+fence+signal)
 *
 * Usage:
 *   daxfs-bench -d /dev/dax0.0 -b <bench> [-T max_threads] [-N ops]
 *   bench: cas, fetchadd, overlay, latency, lock, all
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
#include <sched.h>

#include "../daxfs.h"

/* ---- Config ---- */
#define BENCH_REGION_OFF  (4096 * 64)   /* 256KB into the device */
#define NUM_COUNTERS      4096
#define OVERLAY_BUCKETS   65536
#define WARMUP_OPS        1000

/* ---- Shared state ---- */
static volatile uint64_t *g_counters;
static volatile uint64_t *g_overlay;
static volatile uint64_t *g_lock;
static void *g_region;
static size_t g_region_size;
static int g_use_devmem = 0;

struct thread_ctx {
    int thread_id;
    uint64_t ops_done;
    uint64_t cas_retries;
    double elapsed_ms;
};

/* ---- Helpers ---- */
static double elapsed_ms(struct timespec *a, struct timespec *b)
{
    return (b->tv_sec - a->tv_sec) * 1000.0 +
           (b->tv_nsec - a->tv_nsec) / 1000000.0;
}

static double elapsed_ns(struct timespec *a, struct timespec *b)
{
    return (b->tv_sec - a->tv_sec) * 1e9 +
           (b->tv_nsec - a->tv_nsec);
}

static void dax_zero(void *dst, size_t n)
{
    __asm__ volatile("rep stosb"
                     : "+D"(dst), "+c"(n)
                     : "a"(0)
                     : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

/* ---- Benchmark 1: CAS increment ---- */
struct cas_ctx {
    struct thread_ctx base;
    uint64_t total_ops;
};

static void *bench_cas_thread(void *arg)
{
    struct cas_ctx *c = arg;
    uint64_t ops = c->total_ops;
    struct timespec t0, t1;
    uint64_t retries = 0;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (uint64_t i = 0; i < ops; i++) {
        int idx = (c->base.thread_id * 37 + i * 7) % NUM_COUNTERS;
        volatile uint64_t *ptr = &g_counters[idx];
        uint64_t old;
        do {
            old = __sync_fetch_and_add(ptr, 0);
            if (!__sync_bool_compare_and_swap(ptr, old, old + 1))
                retries++;
            else
                break;
        } while (1);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    c->base.ops_done = ops;
    c->base.cas_retries = retries;
    c->base.elapsed_ms = elapsed_ms(&t0, &t1);
    return NULL;
}

static void run_cas_bench(int max_threads, uint64_t ops_per_thread)
{
    fprintf(stderr, "Running CAS benchmark...\n");
    printf("# bench=cas\n");
    printf("threads,ops,throughput_mops,avg_latency_ns,cas_retries,accuracy_pct\n");

    for (int nt = 1; nt <= max_threads; nt *= 2) {
        dax_zero((void *)g_counters, NUM_COUNTERS * sizeof(uint64_t));

        pthread_t threads[nt];
        struct cas_ctx ctxs[nt];

        for (int i = 0; i < nt; i++) {
            ctxs[i].base.thread_id = i;
            ctxs[i].total_ops = ops_per_thread;
            pthread_create(&threads[i], NULL, bench_cas_thread, &ctxs[i]);
        }

        for (int i = 0; i < nt; i++)
            pthread_join(threads[i], NULL);

        uint64_t total_ops = 0, total_retries = 0;
        double max_ms = 0;
        for (int i = 0; i < nt; i++) {
            total_ops += ctxs[i].base.ops_done;
            total_retries += ctxs[i].base.cas_retries;
            if (ctxs[i].base.elapsed_ms > max_ms)
                max_ms = ctxs[i].base.elapsed_ms;
        }

        uint64_t sum = 0;
        for (int i = 0; i < NUM_COUNTERS; i++)
            sum += g_counters[i];

        double tput = total_ops / max_ms / 1000.0;
        double lat = max_ms * 1e6 / (total_ops / nt);
        double acc = 100.0 * sum / total_ops;

        printf("%d,%lu,%.4f,%.1f,%lu,%.4f\n",
               nt, total_ops, tput, lat, total_retries, acc);
    }
}

/* ---- Benchmark 2: fetch_add ---- */
static void *bench_fetchadd_thread(void *arg)
{
    struct cas_ctx *c = arg;
    uint64_t ops = c->total_ops;
    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (uint64_t i = 0; i < ops; i++) {
        int idx = (c->base.thread_id * 37 + i * 7) % NUM_COUNTERS;
        __sync_fetch_and_add(&g_counters[idx], 1);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    c->base.ops_done = ops;
    c->base.elapsed_ms = elapsed_ms(&t0, &t1);
    return NULL;
}

static void run_fetchadd_bench(int max_threads, uint64_t ops_per_thread)
{
    fprintf(stderr, "Running fetch_add benchmark...\n");
    printf("# bench=fetchadd\n");
    printf("threads,ops,throughput_mops,avg_latency_ns,accuracy_pct\n");

    for (int nt = 1; nt <= max_threads; nt *= 2) {
        dax_zero((void *)g_counters, NUM_COUNTERS * sizeof(uint64_t));

        pthread_t threads[nt];
        struct cas_ctx ctxs[nt];

        for (int i = 0; i < nt; i++) {
            ctxs[i].base.thread_id = i;
            ctxs[i].total_ops = ops_per_thread;
            pthread_create(&threads[i], NULL, bench_fetchadd_thread, &ctxs[i]);
        }

        for (int i = 0; i < nt; i++)
            pthread_join(threads[i], NULL);

        uint64_t total_ops = 0;
        double max_ms = 0;
        for (int i = 0; i < nt; i++) {
            total_ops += ctxs[i].base.ops_done;
            if (ctxs[i].base.elapsed_ms > max_ms)
                max_ms = ctxs[i].base.elapsed_ms;
        }

        uint64_t sum = 0;
        for (int i = 0; i < NUM_COUNTERS; i++)
            sum += g_counters[i];

        double tput = total_ops / max_ms / 1000.0;
        double lat = max_ms * 1e6 / (total_ops / nt);
        double acc = 100.0 * sum / total_ops;

        printf("%d,%lu,%.4f,%.1f,%.4f\n",
               nt, total_ops, tput, lat, acc);
    }
}

/* ---- Benchmark 3: Overlay hash insert ---- */
struct ovl_bench_ctx {
    struct thread_ctx base;
    uint64_t total_ops;
    uint64_t success;
    uint64_t collisions;
};

static void *bench_overlay_thread(void *arg)
{
    struct ovl_bench_ctx *c = arg;
    volatile uint64_t *buckets = g_overlay; /* state_key array */
    uint64_t ops = c->total_ops;
    uint64_t success = 0, collisions = 0;
    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (uint64_t i = 0; i < ops; i++) {
        uint64_t key = ((uint64_t)c->base.thread_id << 40) | i;
        uint64_t desired = (key << 1) | 1;
        uint32_t idx = (uint32_t)(key % OVERLAY_BUCKETS);

        for (uint32_t probe = 0; probe < OVERLAY_BUCKETS; probe++) {
            uint32_t slot = (idx + probe) % OVERLAY_BUCKETS;
            volatile uint64_t *sk = &buckets[slot * 2]; /* state_key */

            uint64_t cur = __sync_fetch_and_add(sk, 0);
            if (!(cur & 1)) {
                if (__sync_bool_compare_and_swap(sk, cur, desired)) {
                    /* Also write pool_off */
                    buckets[slot * 2 + 1] = i;
                    success++;
                    break;
                }
                collisions++;
                probe--; /* retry same slot */
            } else if ((cur >> 1) == key) {
                break; /* duplicate */
            } else {
                collisions++;
            }
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    c->base.ops_done = ops;
    c->success = success;
    c->collisions = collisions;
    c->base.elapsed_ms = elapsed_ms(&t0, &t1);
    return NULL;
}

static void run_overlay_bench(int max_threads, uint64_t ops_per_thread)
{
    fprintf(stderr, "Running overlay hash insert benchmark...\n");
    printf("# bench=overlay\n");
    printf("threads,ops,inserts,throughput_mops,avg_latency_ns,collisions,load_pct\n");

    /* Cap ops to avoid filling the table */
    if (ops_per_thread * max_threads > OVERLAY_BUCKETS * 0.7)
        ops_per_thread = (uint64_t)(OVERLAY_BUCKETS * 0.7 / max_threads);

    for (int nt = 1; nt <= max_threads; nt *= 2) {
        /* 2 uint64_t per bucket: state_key + pool_off */
        dax_zero((void *)g_overlay, OVERLAY_BUCKETS * 2 * sizeof(uint64_t));

        pthread_t threads[nt];
        struct ovl_bench_ctx ctxs[nt];

        for (int i = 0; i < nt; i++) {
            ctxs[i].base.thread_id = i;
            ctxs[i].total_ops = ops_per_thread;
            pthread_create(&threads[i], NULL, bench_overlay_thread, &ctxs[i]);
        }

        for (int i = 0; i < nt; i++)
            pthread_join(threads[i], NULL);

        uint64_t total_ops = 0, total_success = 0, total_coll = 0;
        double max_ms = 0;
        for (int i = 0; i < nt; i++) {
            total_ops += ctxs[i].base.ops_done;
            total_success += ctxs[i].success;
            total_coll += ctxs[i].collisions;
            if (ctxs[i].base.elapsed_ms > max_ms)
                max_ms = ctxs[i].base.elapsed_ms;
        }

        /* Count used buckets */
        uint32_t used = 0;
        for (uint32_t i = 0; i < OVERLAY_BUCKETS; i++) {
            if (g_overlay[i * 2] & 1)
                used++;
        }

        double tput = total_success / max_ms / 1000.0;
        double lat = max_ms * 1e6 / (total_ops / nt);
        double load = 100.0 * used / OVERLAY_BUCKETS;

        printf("%d,%lu,%lu,%.4f,%.1f,%lu,%.1f\n",
               nt, total_ops, total_success, tput, lat, total_coll, load);
    }
}

/* ---- Benchmark 4: Read/write latency ---- */
static void run_latency_bench(void)
{
    fprintf(stderr, "Running latency benchmark...\n");
    printf("# bench=latency\n");
    printf("operation,size_bytes,avg_latency_ns,throughput_mbps\n");

    volatile uint8_t *base = (volatile uint8_t *)g_region + BENCH_REGION_OFF;
    int sizes[] = {8, 64, 256, 1024, 4096, 65536, 262144, 1048576};
    int nsizes = sizeof(sizes) / sizeof(sizes[0]);
    int iters;

    for (int s = 0; s < nsizes; s++) {
        int sz = sizes[s];
        if (BENCH_REGION_OFF + sz * 2 > (int)g_region_size)
            break;

        /* Scale iterations inversely with size (tuned for CXL latency) */
        iters = 5000;
        if (sz >= 4096) iters = 1000;
        if (sz >= 65536) iters = 200;
        if (sz >= 262144) iters = 50;

        /* Write latency */
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < iters; i++) {
            /* Use rep movsb to avoid AVX */
            volatile void *dst = (void *)(base + (i % 16) * sz);
            volatile void *src = (void *)(base + g_region_size / 2);
            size_t cnt = sz;
            __asm__ volatile("rep movsb"
                             : "+D"(dst), "+S"(src), "+c"(cnt)
                             :: "memory");
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double write_ns = elapsed_ns(&t0, &t1) / iters;
        double write_mbps = (double)sz / write_ns * 1000.0;

        printf("write,%d,%.1f,%.1f\n", sz, write_ns, write_mbps);

        /* Read latency */
        volatile uint64_t sink = 0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < iters; i++) {
            volatile uint8_t *src = base + (i % 16) * sz;
            for (int j = 0; j < sz; j += 64)
                sink += src[j];
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double read_ns = elapsed_ns(&t0, &t1) / iters;
        double read_mbps = (double)sz / read_ns * 1000.0;

        printf("read,%d,%.1f,%.1f\n", sz, read_ns, read_mbps);
        (void)sink;
    }

    /* Atomic CAS latency (single-threaded, no contention) */
    volatile uint64_t *slot = (volatile uint64_t *)(base + g_region_size / 4);
    *slot = 0;
    iters = 5000;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < iters; i++) {
        uint64_t old;
        do {
            old = __sync_fetch_and_add(slot, 0);
        } while (!__sync_bool_compare_and_swap(slot, old, old + 1));
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double cas_ns = elapsed_ns(&t0, &t1) / iters;
    printf("cas_uncontended,8,%.1f,0\n", cas_ns);

    /* fetch_add latency (single-threaded) */
    *slot = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < iters; i++)
        __sync_fetch_and_add(slot, 1);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double fadd_ns = elapsed_ns(&t0, &t1) / iters;
    printf("fetchadd_uncontended,8,%.1f,0\n", fadd_ns);
}

/* ---- Benchmark 5: Coordination lock ---- */
static void *bench_lock_thread(void *arg)
{
    struct cas_ctx *c = arg;
    uint64_t ops = c->total_ops;
    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (uint64_t i = 0; i < ops; i++) {
        /* Acquire */
        uint64_t expected;
        do {
            expected = 0;
        } while (!__sync_bool_compare_and_swap(g_lock, 0, 1));

        /* Critical section: increment a counter */
        g_counters[0]++;

        /* Release */
        __sync_lock_release(g_lock);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    c->base.ops_done = ops;
    c->base.elapsed_ms = elapsed_ms(&t0, &t1);
    return NULL;
}

static void run_lock_bench(int max_threads, uint64_t ops_per_thread)
{
    fprintf(stderr, "Running lock contention benchmark...\n");
    printf("# bench=lock\n");
    printf("threads,ops,throughput_kops,avg_latency_us,accuracy_pct\n");

    for (int nt = 1; nt <= max_threads; nt *= 2) {
        dax_zero((void *)g_counters, 64);
        dax_zero((void *)g_lock, 8);

        pthread_t threads[nt];
        struct cas_ctx ctxs[nt];

        /* Fewer ops for lock test (very slow under contention) */
        uint64_t ops = ops_per_thread / 10;

        for (int i = 0; i < nt; i++) {
            ctxs[i].base.thread_id = i;
            ctxs[i].total_ops = ops;
            pthread_create(&threads[i], NULL, bench_lock_thread, &ctxs[i]);
        }

        for (int i = 0; i < nt; i++)
            pthread_join(threads[i], NULL);

        uint64_t total_ops = 0;
        double max_ms = 0;
        for (int i = 0; i < nt; i++) {
            total_ops += ctxs[i].base.ops_done;
            if (ctxs[i].base.elapsed_ms > max_ms)
                max_ms = ctxs[i].base.elapsed_ms;
        }

        uint64_t counter = g_counters[0];
        double tput = total_ops / max_ms;
        double lat = max_ms * 1000.0 / (total_ops / nt);
        double acc = 100.0 * counter / total_ops;

        printf("%d,%lu,%.1f,%.2f,%.4f\n",
               nt, total_ops, tput, lat, acc);
    }
}

/* ---- Benchmark 6: DRAM baseline comparison ---- */
static volatile uint64_t *dram_counters;

static void *bench_cas_dram_thread(void *arg)
{
    struct cas_ctx *c = arg;
    uint64_t ops = c->total_ops;
    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (uint64_t i = 0; i < ops; i++) {
        int idx = (c->base.thread_id * 37 + i * 7) % NUM_COUNTERS;
        volatile uint64_t *ptr = &dram_counters[idx];
        uint64_t old;
        do {
            old = __sync_fetch_and_add(ptr, 0);
        } while (!__sync_bool_compare_and_swap(ptr, old, old + 1));
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    c->base.ops_done = ops;
    c->base.elapsed_ms = elapsed_ms(&t0, &t1);
    return NULL;
}

static void *bench_fetchadd_dram_thread(void *arg)
{
    struct cas_ctx *c = arg;
    uint64_t ops = c->total_ops;
    struct timespec t0, t1;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (uint64_t i = 0; i < ops; i++) {
        int idx = (c->base.thread_id * 37 + i * 7) % NUM_COUNTERS;
        __sync_fetch_and_add(&dram_counters[idx], 1);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    c->base.ops_done = ops;
    c->base.elapsed_ms = elapsed_ms(&t0, &t1);
    return NULL;
}

static void run_dram_baseline(int max_threads, uint64_t ops_per_thread)
{
    fprintf(stderr, "Running DRAM baseline...\n");

    dram_counters = (volatile uint64_t *)calloc(NUM_COUNTERS, sizeof(uint64_t));

    printf("# bench=dram_cas\n");
    printf("threads,ops,throughput_mops,avg_latency_ns\n");

    for (int nt = 1; nt <= max_threads; nt *= 2) {
        memset((void *)dram_counters, 0, NUM_COUNTERS * sizeof(uint64_t));

        pthread_t threads[nt];
        struct cas_ctx ctxs[nt];
        for (int i = 0; i < nt; i++) {
            ctxs[i].base.thread_id = i;
            ctxs[i].total_ops = ops_per_thread;
            pthread_create(&threads[i], NULL, bench_cas_dram_thread, &ctxs[i]);
        }
        for (int i = 0; i < nt; i++) pthread_join(threads[i], NULL);

        uint64_t total = 0; double max_ms = 0;
        for (int i = 0; i < nt; i++) {
            total += ctxs[i].base.ops_done;
            if (ctxs[i].base.elapsed_ms > max_ms) max_ms = ctxs[i].base.elapsed_ms;
        }
        printf("%d,%lu,%.4f,%.1f\n", nt, total, total / max_ms / 1000.0,
               max_ms * 1e6 / (total / nt));
    }

    printf("# bench=dram_fetchadd\n");
    printf("threads,ops,throughput_mops,avg_latency_ns\n");

    for (int nt = 1; nt <= max_threads; nt *= 2) {
        memset((void *)dram_counters, 0, NUM_COUNTERS * sizeof(uint64_t));

        pthread_t threads[nt];
        struct cas_ctx ctxs[nt];
        for (int i = 0; i < nt; i++) {
            ctxs[i].base.thread_id = i;
            ctxs[i].total_ops = ops_per_thread;
            pthread_create(&threads[i], NULL, bench_fetchadd_dram_thread, &ctxs[i]);
        }
        for (int i = 0; i < nt; i++) pthread_join(threads[i], NULL);

        uint64_t total = 0; double max_ms = 0;
        for (int i = 0; i < nt; i++) {
            total += ctxs[i].base.ops_done;
            if (ctxs[i].base.elapsed_ms > max_ms) max_ms = ctxs[i].base.elapsed_ms;
        }
        printf("%d,%lu,%.4f,%.1f\n", nt, total, total / max_ms / 1000.0,
               max_ms * 1e6 / (total / nt));
    }

    free((void *)dram_counters);
}

/* ---- Main ---- */
int main(int argc, char *argv[])
{
    char *device = "/dev/dax0.0";
    char *bench = "all";
    int max_threads = 8;
    uint64_t ops_per_thread = 50000;
    int opt;

    while ((opt = getopt(argc, argv, "d:b:T:N:h")) != -1) {
        switch (opt) {
        case 'd': device = optarg; break;
        case 'b': bench = optarg; break;
        case 'T': max_threads = atoi(optarg); break;
        case 'N': ops_per_thread = strtoull(optarg, NULL, 0); break;
        case 'h':
            fprintf(stderr,
                "Usage: %s [-d device] [-b bench] [-T max_threads] [-N ops]\n"
                "  bench: cas, fetchadd, overlay, latency, lock, dram, all\n",
                argv[0]);
            return 0;
        }
    }

    /* Open and map device */
    int fd = open(device, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", device, strerror(errno));
        return 1;
    }

    struct stat st;
    fstat(fd, &st);
    g_region_size = st.st_size;

    /* For DAX char devices, read size from sysfs */
    if (g_region_size == 0 && S_ISCHR(st.st_mode)) {
        const char *devname = strrchr(device, '/');
        if (devname) devname++; else devname = device;
        char syspath[256];
        snprintf(syspath, sizeof(syspath),
                 "/sys/bus/dax/devices/%s/size", devname);
        FILE *sf = fopen(syspath, "r");
        if (sf) { fscanf(sf, "%zu", &g_region_size); fclose(sf); }
    }

    g_region = mmap(NULL, g_region_size, PROT_READ | PROT_WRITE,
                    MAP_SHARED, fd, 0);
    if (g_region == MAP_FAILED) {
        fprintf(stderr, "mmap: %s\n", strerror(errno));
        return 1;
    }

    /* Set up pointers into the bench region */
    uint8_t *base = (uint8_t *)g_region + BENCH_REGION_OFF;
    g_counters = (volatile uint64_t *)(base);
    g_overlay  = (volatile uint64_t *)(base + NUM_COUNTERS * sizeof(uint64_t));
    g_lock     = (volatile uint64_t *)(base + NUM_COUNTERS * sizeof(uint64_t)
                                       + OVERLAY_BUCKETS * 2 * sizeof(uint64_t));

    fprintf(stderr, "DaxFS Benchmark: device=%s size=%zuMB threads=%d ops=%lu\n",
            device, g_region_size / (1024*1024), max_threads, ops_per_thread);

    int do_all = strcmp(bench, "all") == 0;

    if (do_all || strcmp(bench, "dram") == 0)
        run_dram_baseline(max_threads, ops_per_thread);
    if (do_all || strcmp(bench, "cas") == 0)
        run_cas_bench(max_threads, ops_per_thread);
    if (do_all || strcmp(bench, "fetchadd") == 0)
        run_fetchadd_bench(max_threads, ops_per_thread);
    if (do_all || strcmp(bench, "overlay") == 0)
        run_overlay_bench(max_threads, ops_per_thread);
    if (do_all || strcmp(bench, "latency") == 0)
        run_latency_bench();
    if (do_all || strcmp(bench, "lock") == 0)
        run_lock_bench(max_threads, ops_per_thread);

    munmap(g_region, g_region_size);
    close(fd);
    return 0;
}
