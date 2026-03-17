/*
 * daxfs_gpu_map.h - User-space library for mapping DaxFS into GPU address space
 *
 * Provides two paths:
 * 1. dma-buf: kernel exports fd via DAXFS_IOC_GET_DMABUF ioctl
 * 2. Physical address: mmap /dev/mem + cuMemHostRegister
 */

#ifndef _DAXFS_GPU_MAP_H
#define _DAXFS_GPU_MAP_H

#include <stdint.h>
#include "../daxfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GPU context for passing to CUDA kernels */
struct daxfs_gpu_host_ctx {
    /* Host-side pointers */
    void       *host_ptr;          /* mmap'd DAX region */
    size_t      region_size;

    /* GPU device pointer */
    void       *dev_ptr;           /* CUdeviceptr as void* */

    /* GPU info from kernel */
    struct daxfs_gpu_info gpu_info;

    /* Internal state */
    int         dax_fd;
    int         mount_fd;          /* fd to mounted daxfs file */
    int         mapping_type;      /* 0=phys, 1=dmabuf */
};

/*
 * Map DaxFS region into GPU address space via physical address path.
 *
 * @phys_addr: Physical address of DAX region
 * @size: Size of DAX region
 * @ctx: Output context
 *
 * Returns 0 on success, negative errno on failure.
 *
 * Requires: /dev/mem access, CUDA runtime, PCIe AtomicOps enabled.
 */
int daxfs_gpu_map_phys(uint64_t phys_addr, size_t size,
                        struct daxfs_gpu_host_ctx *ctx);

/*
 * Map DaxFS region into GPU address space via dma-buf path.
 *
 * @mount_path: Path to a file on the mounted daxfs
 * @ctx: Output context
 *
 * Returns 0 on success, negative errno on failure.
 */
int daxfs_gpu_map_dmabuf(const char *mount_path,
                          struct daxfs_gpu_host_ctx *ctx);

/*
 * Unmap and clean up GPU mapping.
 */
void daxfs_gpu_unmap(struct daxfs_gpu_host_ctx *ctx);

/*
 * Check if PCIe AtomicOps are supported on the current GPU.
 * Returns 1 if supported, 0 otherwise.
 */
int daxfs_gpu_check_atomics(void);

#ifdef __cplusplus
}
#endif

#endif /* _DAXFS_GPU_MAP_H */
