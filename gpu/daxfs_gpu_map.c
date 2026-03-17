/*
 * daxfs_gpu_map.c - User-space library for mapping DaxFS into GPU
 *
 * Physical address path implementation (dma-buf requires kernel support).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <errno.h>

#include "daxfs_gpu_map.h"

int daxfs_gpu_map_phys(uint64_t phys_addr, size_t size,
                        struct daxfs_gpu_host_ctx *ctx)
{
    int fd;

    memset(ctx, 0, sizeof(*ctx));
    ctx->mapping_type = 0;
    ctx->region_size = size;

    /* Map via /dev/mem */
    fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        fprintf(stderr, "daxfs_gpu_map: cannot open /dev/mem: %s\n",
                strerror(errno));
        fprintf(stderr, "  Try: boot with iomem=relaxed kernel parameter\n");
        return -errno;
    }

    ctx->host_ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
                          MAP_SHARED, fd, phys_addr);
    close(fd);

    if (ctx->host_ptr == MAP_FAILED) {
        fprintf(stderr, "daxfs_gpu_map: mmap /dev/mem at 0x%llx: %s\n",
                (unsigned long long)phys_addr, strerror(errno));
        return -errno;
    }

    /*
     * GPU mapping would use:
     *   cuMemHostRegister(ctx->host_ptr, size,
     *                     CU_MEMHOSTREGISTER_DEVICEMAP);
     *   cuMemHostGetDevicePointer(&ctx->dev_ptr, ctx->host_ptr, 0);
     *
     * Omitted here - requires CUDA runtime linked in.
     * The calling code should do this after getting host_ptr.
     */

    ctx->gpu_info.region_phys_addr = phys_addr;
    ctx->gpu_info.region_size = size;

    printf("daxfs_gpu_map: mapped phys 0x%llx, size %zu at %p\n",
           (unsigned long long)phys_addr, size, ctx->host_ptr);

    return 0;
}

int daxfs_gpu_map_dmabuf(const char *mount_path,
                          struct daxfs_gpu_host_ctx *ctx)
{
    int fd, dmabuf_fd;

    memset(ctx, 0, sizeof(*ctx));
    ctx->mapping_type = 1;

    fd = open(mount_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "daxfs_gpu_map: cannot open %s: %s\n",
                mount_path, strerror(errno));
        return -errno;
    }

    /* Get GPU info */
    if (ioctl(fd, DAXFS_IOC_GET_GPU_INFO, &ctx->gpu_info) < 0) {
        fprintf(stderr, "daxfs_gpu_map: DAXFS_IOC_GET_GPU_INFO: %s\n",
                strerror(errno));
        close(fd);
        return -errno;
    }

    /* Get dma-buf fd */
    if (ioctl(fd, DAXFS_IOC_GET_DMABUF, &dmabuf_fd) < 0) {
        fprintf(stderr, "daxfs_gpu_map: DAXFS_IOC_GET_DMABUF: %s\n",
                strerror(errno));
        close(fd);
        return -errno;
    }

    ctx->mount_fd = fd;
    ctx->dax_fd = dmabuf_fd;

    /*
     * GPU import would use:
     *   CUDA_EXTERNAL_MEMORY_HANDLE_DESC desc = {};
     *   desc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
     *   desc.handle.fd = dmabuf_fd;
     *   desc.size = ctx->gpu_info.region_size;
     *   cuImportExternalMemory(&extMem, &desc);
     *   cuExternalMemoryGetMappedBuffer(&ctx->dev_ptr, extMem, &bufDesc);
     */

    printf("daxfs_gpu_map: dma-buf fd=%d, region_size=%llu\n",
           dmabuf_fd, (unsigned long long)ctx->gpu_info.region_size);

    return 0;
}

void daxfs_gpu_unmap(struct daxfs_gpu_host_ctx *ctx)
{
    if (ctx->host_ptr && ctx->host_ptr != MAP_FAILED) {
        munmap(ctx->host_ptr, ctx->region_size);
        ctx->host_ptr = NULL;
    }
    if (ctx->dax_fd > 0) {
        close(ctx->dax_fd);
        ctx->dax_fd = -1;
    }
    if (ctx->mount_fd > 0) {
        close(ctx->mount_fd);
        ctx->mount_fd = -1;
    }
}

int daxfs_gpu_check_atomics(void)
{
    /*
     * Would use cudaDeviceGetAttribute with
     * cudaDevAttrHostNativeAtomicSupported
     * to check PCIe AtomicOp support.
     *
     * For now, check if PCIe config space has AtomicOp enabled.
     */
    FILE *f;
    char buf[256];
    int found = 0;

    /* Check for PCIe AtomicOp capability in GPU devices */
    f = popen("lspci -vvv 2>/dev/null | grep -i 'AtomicOp'", "r");
    if (f) {
        while (fgets(buf, sizeof(buf), f)) {
            if (strstr(buf, "AtomicOp")) {
                found = 1;
                break;
            }
        }
        pclose(f);
    }

    return found;
}
