/*
 * daxfs_gpu.h - GPU-side coordination header for DaxFS
 *
 * CUDA device functions that mirror the kernel's CAS-based
 * coordination protocol. Uses PCIe AtomicOp TLPs via
 * atomicCAS() and __threadfence_system() to participate
 * in the same atomic protocol as CPU hosts.
 *
 * Include this header in CUDA kernels. Pass a daxfs_gpu_ctx
 * structure (obtained from daxfs-gpu-map library) as a
 * kernel launch parameter.
 */

#ifndef _DAXFS_GPU_H
#define _DAXFS_GPU_H

#ifdef __CUDACC__

#include <cuda_runtime.h>
#include <stdint.h>

/* ---- DaxFS constants (must match daxfs.h) ---- */
#define DAXFS_GPU_BLOCK_SIZE     4096

#define DAXFS_GPU_PCACHE_FREE    0
#define DAXFS_GPU_PCACHE_PENDING 1
#define DAXFS_GPU_PCACHE_VALID   2

#define DAXFS_GPU_STATE_MASK     3ULL
#define DAXFS_GPU_REF_SHIFT      2
#define DAXFS_GPU_REF_MASK       (0xFULL << DAXFS_GPU_REF_SHIFT)
#define DAXFS_GPU_TAG_SHIFT      6

#define DAXFS_GPU_KEY_PGOFF_BITS 20
#define DAXFS_GPU_DATA_KEY(ino, pgoff) \
    (((uint64_t)(ino) << DAXFS_GPU_KEY_PGOFF_BITS) | \
     ((pgoff) & ((1ULL << DAXFS_GPU_KEY_PGOFF_BITS) - 1)))

/* ---- GPU context structure ---- */
struct daxfs_gpu_ctx {
    /* Device pointers into the DAX region */
    volatile uint64_t *coord_lock;     /* coordination lock */
    volatile uint64_t *commit_seq;     /* commit sequence counter */

    /* Page cache */
    volatile uint64_t *pcache_slots;   /* slot state_tag array */
    volatile uint32_t *pcache_refbits; /* slot ref_bit array */
    void              *pcache_data;    /* slot data pages */
    uint32_t           pcache_slot_count;
    uint32_t           pcache_probe_length;

    /* Overlay (optional, for GPU-side lookups) */
    volatile uint64_t *ovl_buckets_state; /* bucket state_key array */
    volatile uint64_t *ovl_buckets_pool;  /* bucket pool_off array */
    void              *ovl_pool;          /* pool base */
    uint32_t           ovl_bucket_count;
};

/* ================================================================
 * Coordination lock (for rare global operations)
 * ================================================================ */

__device__ __forceinline__
int daxfs_gpu_coord_lock(struct daxfs_gpu_ctx *ctx)
{
    uint64_t old;
    int retries = 0;
    const int max_retries = 1000000;

    do {
        old = atomicCAS((unsigned long long *)ctx->coord_lock,
                        0ULL, 1ULL);
        if (old == 0) {
            __threadfence_system();
            return 0;  /* acquired */
        }
        retries++;
    } while (retries < max_retries);

    return -1;  /* timeout */
}

__device__ __forceinline__
void daxfs_gpu_coord_unlock(struct daxfs_gpu_ctx *ctx)
{
    __threadfence_system();
    atomicExch((unsigned long long *)ctx->coord_lock, 0ULL);
}

/* ================================================================
 * Commit sequence detection
 * ================================================================ */

__device__ __forceinline__
uint64_t daxfs_gpu_read_commit_seq(struct daxfs_gpu_ctx *ctx)
{
    /* Volatile read across PCIe - one round trip */
    uint64_t seq = *(ctx->commit_seq);
    __threadfence_system();
    return seq;
}

__device__ __forceinline__
int daxfs_gpu_commit_seq_changed(struct daxfs_gpu_ctx *ctx,
                                  uint64_t last_seq)
{
    return daxfs_gpu_read_commit_seq(ctx) != last_seq;
}

/* ================================================================
 * Page cache operations
 * ================================================================ */

/*
 * Fast-path lookup: volatile read + tag comparison.
 * Returns pointer to slot data if VALID and tag matches, NULL otherwise.
 * No atomics needed on the fast path.
 */
__device__ __forceinline__
void *daxfs_gpu_pcache_lookup(struct daxfs_gpu_ctx *ctx,
                               uint32_t ino, uint32_t pgoff)
{
    uint64_t tag = DAXFS_GPU_DATA_KEY(ino, pgoff);
    uint32_t hash = (uint32_t)(tag % ctx->pcache_slot_count);
    uint32_t i;

    for (i = 0; i < ctx->pcache_probe_length; i++) {
        uint32_t idx = (hash + i) % ctx->pcache_slot_count;
        uint64_t state_tag = ctx->pcache_slots[idx];

        uint64_t state = state_tag & DAXFS_GPU_STATE_MASK;
        uint64_t slot_tag = state_tag >> DAXFS_GPU_TAG_SHIFT;

        if (state == DAXFS_GPU_PCACHE_VALID && slot_tag == tag) {
            /* Cache hit - return pointer to slot data */
            return (void *)((uint8_t *)ctx->pcache_data +
                            (uint64_t)idx * DAXFS_GPU_BLOCK_SIZE);
        }

        if (state == DAXFS_GPU_PCACHE_FREE)
            break;  /* empty slot = not cached */
    }

    return NULL;  /* cache miss */
}

/*
 * Slot CAS operation: atomically transition a slot.
 * Returns the old value (for compare-and-swap loops).
 */
__device__ __forceinline__
uint64_t daxfs_gpu_slot_cmpxchg(struct daxfs_gpu_ctx *ctx,
                                 uint32_t slot_idx,
                                 uint64_t expected,
                                 uint64_t desired)
{
    uint64_t old = atomicCAS(
        (unsigned long long *)&ctx->pcache_slots[slot_idx],
        (unsigned long long)expected,
        (unsigned long long)desired);
    __threadfence_system();
    return old;
}

/*
 * Claim a FREE slot for a page (FREE -> PENDING).
 * Returns the slot index on success, -1 on failure.
 * The CPU kernel will detect the PENDING slot and fill it.
 */
__device__ __forceinline__
int daxfs_gpu_pcache_claim(struct daxfs_gpu_ctx *ctx,
                            uint32_t ino, uint32_t pgoff)
{
    uint64_t tag = DAXFS_GPU_DATA_KEY(ino, pgoff);
    uint32_t hash = (uint32_t)(tag % ctx->pcache_slot_count);
    uint32_t i;

    for (i = 0; i < ctx->pcache_probe_length; i++) {
        uint32_t idx = (hash + i) % ctx->pcache_slot_count;
        uint64_t state_tag = ctx->pcache_slots[idx];

        uint64_t state = state_tag & DAXFS_GPU_STATE_MASK;

        /* Already cached? */
        if (state == DAXFS_GPU_PCACHE_VALID) {
            uint64_t slot_tag = state_tag >> DAXFS_GPU_TAG_SHIFT;
            if (slot_tag == tag)
                return (int)idx;  /* already valid */
        }

        /* Claim FREE slot */
        if (state == DAXFS_GPU_PCACHE_FREE) {
            uint64_t pending = (tag << DAXFS_GPU_TAG_SHIFT) |
                               DAXFS_GPU_PCACHE_PENDING;
            uint64_t old = daxfs_gpu_slot_cmpxchg(ctx, idx,
                                                    state_tag, pending);
            if (old == state_tag)
                return (int)idx;  /* claimed! CPU will fill */
            /* Lost race, retry this slot */
            i--;
            continue;
        }
    }

    return -1;  /* no free slot in probe window */
}

/*
 * Wait for a PENDING slot to become VALID.
 * Returns pointer to slot data when ready, NULL on timeout.
 */
__device__ __forceinline__
void *daxfs_gpu_pcache_wait_valid(struct daxfs_gpu_ctx *ctx,
                                   uint32_t slot_idx,
                                   uint32_t max_iters)
{
    uint32_t iter = 0;

    while (iter < max_iters) {
        uint64_t state_tag = ctx->pcache_slots[slot_idx];
        uint64_t state = state_tag & DAXFS_GPU_STATE_MASK;

        if (state == DAXFS_GPU_PCACHE_VALID) {
            return (void *)((uint8_t *)ctx->pcache_data +
                            (uint64_t)slot_idx * DAXFS_GPU_BLOCK_SIZE);
        }

        iter++;
        /* No explicit sleep - GPU warp scheduler handles latency hiding */
    }

    return NULL;  /* timeout */
}

/*
 * Pin a VALID slot (increment refcount) to prevent eviction.
 * Returns 0 on success, -1 if slot state changed.
 */
__device__ __forceinline__
int daxfs_gpu_pcache_pin(struct daxfs_gpu_ctx *ctx, uint32_t slot_idx)
{
    uint64_t state_tag, new_state_tag;
    uint64_t state, ref;

    do {
        state_tag = ctx->pcache_slots[slot_idx];
        state = state_tag & DAXFS_GPU_STATE_MASK;
        ref = (state_tag & DAXFS_GPU_REF_MASK) >> DAXFS_GPU_REF_SHIFT;

        if (state != DAXFS_GPU_PCACHE_VALID)
            return -1;
        if (ref >= 15)
            return -1;  /* refcount overflow */

        new_state_tag = (state_tag & ~DAXFS_GPU_REF_MASK) |
                        ((ref + 1) << DAXFS_GPU_REF_SHIFT);
    } while (daxfs_gpu_slot_cmpxchg(ctx, slot_idx,
                                      state_tag, new_state_tag) != state_tag);

    /* Mark recently used */
    ctx->pcache_refbits[slot_idx] = 1;

    return 0;
}

/*
 * Unpin a VALID slot (decrement refcount).
 */
__device__ __forceinline__
void daxfs_gpu_pcache_unpin(struct daxfs_gpu_ctx *ctx, uint32_t slot_idx)
{
    uint64_t state_tag, new_state_tag;
    uint64_t ref;

    do {
        state_tag = ctx->pcache_slots[slot_idx];
        ref = (state_tag & DAXFS_GPU_REF_MASK) >> DAXFS_GPU_REF_SHIFT;
        if (ref == 0) return;

        new_state_tag = (state_tag & ~DAXFS_GPU_REF_MASK) |
                        ((ref - 1) << DAXFS_GPU_REF_SHIFT);
    } while (daxfs_gpu_slot_cmpxchg(ctx, slot_idx,
                                      state_tag, new_state_tag) != state_tag);
}

/* ================================================================
 * Overlay hash table lookup (GPU-side, read-only)
 * ================================================================ */

/*
 * Look up a key in the overlay hash table.
 * Returns pool offset if found, 0 if not found.
 */
__device__ __forceinline__
uint64_t daxfs_gpu_ovl_lookup(struct daxfs_gpu_ctx *ctx, uint64_t key)
{
    if (!ctx->ovl_buckets_state || ctx->ovl_bucket_count == 0)
        return 0;

    uint32_t idx = (uint32_t)(key % ctx->ovl_bucket_count);
    uint32_t i;

    for (i = 0; i < ctx->ovl_bucket_count; i++) {
        uint32_t probe = (idx + i) % ctx->ovl_bucket_count;
        uint64_t sk = ctx->ovl_buckets_state[probe];

        if (!(sk & 1))
            return 0;  /* FREE = not found */

        if ((sk >> 1) == key) {
            __threadfence_system();
            return ctx->ovl_buckets_pool[probe];
        }
    }

    return 0;
}

/*
 * Read file data from overlay or page cache.
 * Returns pointer to data, NULL if not available.
 */
__device__ __forceinline__
void *daxfs_gpu_read_page(struct daxfs_gpu_ctx *ctx,
                           uint32_t ino, uint32_t pgoff)
{
    /* 1. Try overlay */
    uint64_t key = DAXFS_GPU_DATA_KEY(ino, pgoff);
    uint64_t pool_off = daxfs_gpu_ovl_lookup(ctx, key);
    if (pool_off) {
        /* Pool data entry: 8-byte header + 4096 bytes data */
        return (void *)((uint8_t *)ctx->ovl_pool + pool_off + 8);
    }

    /* 2. Try page cache */
    return daxfs_gpu_pcache_lookup(ctx, ino, pgoff);
}

#endif /* __CUDACC__ */
#endif /* _DAXFS_GPU_H */
