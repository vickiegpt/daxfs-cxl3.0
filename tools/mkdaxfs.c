/*
 * mkdaxfs - Create a DaxFS filesystem image on a DAX device or file
 *
 * Usage:
 *   mkdaxfs -d /dev/dax0.0                    # Empty mode (writable, no base image)
 *   mkdaxfs -d /dev/dax0.0 -s /path/to/dir    # Static mode (read-only from dir tree)
 *   mkdaxfs -f output.img -S 512M             # Create image file
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <getopt.h>

#include "../daxfs.h"

/* Configurable defaults */
#define DEFAULT_OVERLAY_BUCKETS   65536
#define DEFAULT_PCACHE_SLOTS      4096
#define OVERLAY_POOL_RATIO        0.6    /* 60% of remaining space for pool */

struct mkdaxfs_ctx {
    void    *region;
    size_t   region_size;
    int      fd;
    int      mode;              /* 0=static, 1=split, 2=empty */
    char    *source_dir;        /* for static mode */
    uint32_t overlay_buckets;
    uint32_t pcache_slots;

    /* Layout tracking */
    uint64_t cur_off;           /* current write offset */
    uint32_t next_ino;
    uint32_t inode_count;

    /* Temp storage for two-pass inode/data layout */
    struct daxfs_inode *inodes;
    uint32_t inodes_cap;
    uint8_t *data_buf;
    uint64_t data_used;
    uint64_t data_cap;

    /* Dirent buffer */
    struct daxfs_dirent *dirents;
    uint32_t dirents_used;
    uint32_t dirents_cap;
};

static uint64_t align_up(uint64_t v, uint64_t align)
{
    return (v + align - 1) & ~(align - 1);
}

static uint32_t alloc_ino(struct mkdaxfs_ctx *ctx)
{
    return ctx->next_ino++;
}

static uint64_t alloc_data(struct mkdaxfs_ctx *ctx, const void *src, size_t len)
{
    uint64_t off = ctx->data_used;
    size_t aligned = align_up(len, 4096);

    if (ctx->data_used + aligned > ctx->data_cap) {
        ctx->data_cap = ctx->data_cap * 2 + aligned;
        ctx->data_buf = realloc(ctx->data_buf, ctx->data_cap);
        if (!ctx->data_buf) {
            fprintf(stderr, "mkdaxfs: out of memory for data\n");
            exit(1);
        }
    }

    memset(ctx->data_buf + ctx->data_used, 0, aligned);
    if (src)
        memcpy(ctx->data_buf + ctx->data_used, src, len);
    ctx->data_used += aligned;

    return off;
}

static void add_inode(struct mkdaxfs_ctx *ctx, struct daxfs_inode *di)
{
    if (ctx->inode_count >= ctx->inodes_cap) {
        ctx->inodes_cap = ctx->inodes_cap * 2 + 64;
        ctx->inodes = realloc(ctx->inodes, ctx->inodes_cap * sizeof(*ctx->inodes));
        if (!ctx->inodes) {
            fprintf(stderr, "mkdaxfs: out of memory for inodes\n");
            exit(1);
        }
    }
    ctx->inodes[ctx->inode_count++] = *di;
}

static uint32_t add_dirent(struct mkdaxfs_ctx *ctx, uint32_t parent_ino,
                            uint32_t ino, const char *name, uint8_t file_type)
{
    struct daxfs_dirent de = {};
    uint32_t idx;

    if (ctx->dirents_used >= ctx->dirents_cap) {
        ctx->dirents_cap = ctx->dirents_cap * 2 + 256;
        ctx->dirents = realloc(ctx->dirents, ctx->dirents_cap * sizeof(*ctx->dirents));
        if (!ctx->dirents) {
            fprintf(stderr, "mkdaxfs: out of memory for dirents\n");
            exit(1);
        }
    }

    idx = ctx->dirents_used;
    de.ino = ino;
    de.parent_ino = parent_ino;
    de.name_len = strlen(name);
    if (de.name_len > 254) de.name_len = 254;
    de.file_type = file_type;
    de.flags = 0;
    memcpy(de.name, name, de.name_len);
    ctx->dirents[ctx->dirents_used++] = de;

    return idx;
}

/* Recursively scan a directory tree and populate inodes/data */
static uint32_t scan_dir(struct mkdaxfs_ctx *ctx, const char *path,
                          uint32_t parent_ino)
{
    DIR *d;
    struct dirent *ent;
    struct stat st;
    struct daxfs_inode di = {};
    uint32_t my_ino;
    char fullpath[4096];
    uint32_t first_dirent_idx;

    my_ino = alloc_ino(ctx);

    /* Create inode for this directory */
    di.ino = my_ino;
    di.mode = S_IFDIR | 0755;
    di.nlink = 2;
    di.uid = 0;
    di.gid = 0;
    di.size = 0;
    di.mtime_ns = time(NULL) * 1000000000ULL;
    di.ctime_ns = di.mtime_ns;
    di.dirent_count = 0;
    di.data_off = 0;  /* will be set later */

    /* Reserve inode slot */
    add_inode(ctx, &di);

    first_dirent_idx = ctx->dirents_used;

    d = opendir(path);
    if (!d) {
        fprintf(stderr, "mkdaxfs: cannot open directory %s: %s\n",
                path, strerror(errno));
        return my_ino;
    }

    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;

        snprintf(fullpath, sizeof(fullpath), "%s/%s", path, ent->d_name);

        if (lstat(fullpath, &st) < 0) {
            fprintf(stderr, "mkdaxfs: stat %s: %s\n", fullpath, strerror(errno));
            continue;
        }

        if (S_ISREG(st.st_mode)) {
            struct daxfs_inode fi = {};
            uint32_t file_ino = alloc_ino(ctx);
            int fd;
            uint8_t *buf;

            fi.ino = file_ino;
            fi.mode = S_IFREG | (st.st_mode & 0777);
            fi.nlink = 1;
            fi.uid = st.st_uid;
            fi.gid = st.st_gid;
            fi.size = st.st_size;
            fi.mtime_ns = st.st_mtim.tv_sec * 1000000000ULL + st.st_mtim.tv_nsec;
            fi.ctime_ns = st.st_ctim.tv_sec * 1000000000ULL + st.st_ctim.tv_nsec;

            /* Read file data */
            if (st.st_size > 0) {
                buf = malloc(st.st_size);
                if (!buf) {
                    fprintf(stderr, "mkdaxfs: oom reading %s\n", fullpath);
                    continue;
                }
                fd = open(fullpath, O_RDONLY);
                if (fd >= 0) {
                    ssize_t nr = read(fd, buf, st.st_size);
                    close(fd);
                    if (nr > 0)
                        fi.data_off = alloc_data(ctx, buf, nr);
                }
                free(buf);
            }

            add_inode(ctx, &fi);
            add_dirent(ctx, my_ino, file_ino, ent->d_name, 1 /* DT_REG */);

        } else if (S_ISDIR(st.st_mode)) {
            uint32_t child_ino = scan_dir(ctx, fullpath, my_ino);
            add_dirent(ctx, my_ino, child_ino, ent->d_name, 2 /* DT_DIR */);

        } else if (S_ISLNK(st.st_mode)) {
            struct daxfs_inode li = {};
            uint32_t link_ino = alloc_ino(ctx);
            char target[4096];
            ssize_t len;

            len = readlink(fullpath, target, sizeof(target) - 1);
            if (len < 0) continue;
            target[len] = '\0';

            li.ino = link_ino;
            li.mode = S_IFLNK | 0777;
            li.nlink = 1;
            li.size = len;
            li.data_off = alloc_data(ctx, target, len + 1);
            li.mtime_ns = st.st_mtim.tv_sec * 1000000000ULL;
            li.ctime_ns = li.mtime_ns;

            add_inode(ctx, &li);
            add_dirent(ctx, my_ino, link_ino, ent->d_name, 7 /* DT_LNK */);
        }
    }

    closedir(d);

    /* Update directory inode with dirent info */
    ctx->inodes[my_ino].dirent_count = ctx->dirents_used - first_dirent_idx;
    /* dirent_off_lo will be set during layout phase */
    ctx->inodes[my_ino].dirent_off_lo = first_dirent_idx; /* temp: store index */

    return my_ino;
}

/* Safe memset for DAX memory - uses rep stosb to avoid AVX instructions.
 * gcc -mno-avx should suffice, but this is belt-and-suspenders. */
static void dax_memset(void *dst, int c, size_t n)
{
    __asm__ volatile("rep stosb"
                     : "+D"(dst), "+c"(n)
                     : "a"((unsigned char)c)
                     : "memory");
}

/* Safe memcpy for DAX memory */
static void dax_memcpy(void *dst, const void *src, size_t n)
{
    __asm__ volatile("rep movsb"
                     : "+D"(dst), "+S"(src), "+c"(n)
                     :
                     : "memory");
}

static void write_region(struct mkdaxfs_ctx *ctx)
{
    struct daxfs_super *sb;
    uint64_t off;
    uint64_t inode_table_off, data_area_off, dirent_area_off;
    uint64_t overlay_off = 0, pcache_off = 0;
    uint32_t i;

    /* ---- Layout calculation ---- */
    off = sizeof(struct daxfs_super);  /* 4KB superblock */
    off = align_up(off, 4096);

    /* Inode table */
    inode_table_off = off;
    off += (uint64_t)ctx->inode_count * DAXFS_INODE_SIZE;
    off = align_up(off, 4096);

    /* Data area: file data + dirents */
    data_area_off = off;

    /* First, place file data */
    uint64_t file_data_size = align_up(ctx->data_used, 4096);

    /* Then, place dirent arrays */
    dirent_area_off = file_data_size;  /* relative to data_area_off */
    uint64_t dirent_total = (uint64_t)ctx->dirents_used * DAXFS_DIRENT_SIZE;
    uint64_t data_area_size = file_data_size + align_up(dirent_total, 4096);

    off += data_area_size;
    off = align_up(off, 4096);

    /* Fix up directory inodes' dirent_off_lo (relative to data_area) */
    for (i = 0; i < ctx->inode_count; i++) {
        if (S_ISDIR(ctx->inodes[i].mode) && ctx->inodes[i].dirent_count > 0) {
            uint32_t first_idx = ctx->inodes[i].dirent_off_lo;
            ctx->inodes[i].dirent_off_lo =
                dirent_area_off + first_idx * DAXFS_DIRENT_SIZE;
        }
    }

    /* Overlay - calculate layout only */
    uint64_t ovl_pool_off_rel = 0, ovl_pool_size = 0;
    if (ctx->mode == 2 || ctx->mode == 1) {
        overlay_off = off;
        uint64_t bucket_area = sizeof(struct daxfs_ovl_header) +
            (uint64_t)ctx->overlay_buckets * DAXFS_OVL_BUCKET_SIZE;
        uint64_t remaining = ctx->region_size - off - bucket_area;
        ovl_pool_size = (uint64_t)(remaining * OVERLAY_POOL_RATIO);

        off += bucket_area;
        off = align_up(off, 4096);

        ovl_pool_off_rel = off - overlay_off;

        uint64_t overlay_total = ovl_pool_off_rel + ovl_pool_size;
        off = overlay_off + overlay_total;
        off = align_up(off, 4096);

        printf("  overlay: off=0x%lx, %u buckets, pool=%lu bytes\n",
               (unsigned long)overlay_off, ctx->overlay_buckets,
               (unsigned long)ovl_pool_size);
    }

    /* Page cache */
    if (ctx->mode == 1 && off + sizeof(struct daxfs_pcache_header) < ctx->region_size) {
        pcache_off = off;
        uint64_t slots_area = (uint64_t)ctx->pcache_slots * DAXFS_PCACHE_SLOT_SIZE;
        uint64_t data_area_pc = (uint64_t)ctx->pcache_slots * DAXFS_BLOCK_SIZE;
        uint64_t pcache_total = sizeof(struct daxfs_pcache_header) +
            align_up(slots_area, 4096) + data_area_pc;

        if (off + pcache_total <= ctx->region_size) {
            struct daxfs_pcache_header *pc = (struct daxfs_pcache_header *)
                ((uint8_t *)ctx->region + pcache_off);
            pc->magic = DAXFS_PCACHE_MAGIC;
            pc->slot_count = ctx->pcache_slots;
            pc->probe_length = DAXFS_PCACHE_DEFAULT_PROBE;
            pc->evict_hand = 0;
            pc->pending_count = 0;
            pc->slots_off = sizeof(struct daxfs_pcache_header);
            pc->data_off = sizeof(struct daxfs_pcache_header) +
                align_up(slots_area, 4096);

            off += pcache_total;
            printf("  pcache: off=0x%lx, %u slots\n",
                   (unsigned long)pcache_off, ctx->pcache_slots);
        } else {
            pcache_off = 0;
            printf("  pcache: not enough space, skipping\n");
        }
    }

    /* ---- Zero critical headers before writing ---- */
    dax_memset(ctx->region, 0, sizeof(struct daxfs_super));
    dax_memset((uint8_t *)ctx->region + inode_table_off, 0,
               (uint64_t)ctx->inode_count * DAXFS_INODE_SIZE);

    /* Zero overlay bucket area only (not header), buckets must be FREE=0.
     * Header sits at overlay_off; buckets start right after it. */
    if (overlay_off) {
        uint64_t bucket_start = overlay_off + sizeof(struct daxfs_ovl_header);
        uint64_t bucket_area_size =
            (uint64_t)ctx->overlay_buckets * DAXFS_OVL_BUCKET_SIZE;
        printf("  zeroing overlay buckets (%lu bytes)...\n",
               (unsigned long)bucket_area_size);
        dax_memset((uint8_t *)ctx->region + bucket_start, 0, bucket_area_size);
    }

    /* ---- Write overlay header (after zeroing buckets) ---- */
    if (overlay_off) {
        struct daxfs_ovl_header *ovl = (struct daxfs_ovl_header *)
            ((uint8_t *)ctx->region + overlay_off);
        dax_memset(ovl, 0, sizeof(*ovl));
        ovl->magic = DAXFS_OVL_MAGIC;
        ovl->bucket_count = ctx->overlay_buckets;
        ovl->flags = 0;
        ovl->pool_off = ovl_pool_off_rel;
        ovl->pool_size = ovl_pool_size;
        ovl->pool_alloc = 0;
        ovl->next_ino = ctx->inode_count;
        ovl->commit_seq = 0;
        ovl->coord_lock = 0;
    }

    /* ---- Write superblock ---- */
    sb = (struct daxfs_super *)ctx->region;
    sb->magic = DAXFS_SB_MAGIC;
    sb->version = DAXFS_VERSION;
    sb->flags = 0;
    sb->total_size = ctx->region_size;
    sb->inode_table_off = inode_table_off;
    sb->inode_count = ctx->inode_count;
    sb->inode_size = DAXFS_INODE_SIZE;
    sb->data_area_off = data_area_off;
    sb->data_area_size = data_area_size;
    sb->overlay_off = overlay_off;
    sb->overlay_size = overlay_off ?
        ((uint8_t *)ctx->region + off - (uint8_t *)ctx->region - overlay_off) : 0;
    sb->pcache_off = pcache_off;
    sb->pcache_size = 0; /* computed at mount */
    sb->overlay_buckets = ctx->overlay_buckets;
    sb->pcache_slots = pcache_off ? ctx->pcache_slots : 0;
    sb->mode = ctx->mode;
    sb->root_ino = 0;

    /* ---- Write inode table ---- */
    dax_memcpy((uint8_t *)ctx->region + inode_table_off,
               ctx->inodes, ctx->inode_count * DAXFS_INODE_SIZE);

    /* ---- Write data area ---- */
    if (ctx->data_used > 0) {
        dax_memcpy((uint8_t *)ctx->region + data_area_off,
                   ctx->data_buf, ctx->data_used);
    }

    /* ---- Write dirent arrays ---- */
    if (ctx->dirents_used > 0) {
        dax_memcpy((uint8_t *)ctx->region + data_area_off + dirent_area_off,
                   ctx->dirents, ctx->dirents_used * DAXFS_DIRENT_SIZE);
    }

    printf("  layout: super=0x0, inodes=0x%lx (%u), data=0x%lx (%lu bytes)\n",
           (unsigned long)inode_table_off, ctx->inode_count,
           (unsigned long)data_area_off, (unsigned long)data_area_size);
}

static size_t parse_size(const char *s)
{
    char *end;
    size_t val = strtoull(s, &end, 0);
    if (*end == 'K' || *end == 'k') val *= 1024;
    else if (*end == 'M' || *end == 'm') val *= 1024 * 1024;
    else if (*end == 'G' || *end == 'g') val *= 1024ULL * 1024 * 1024;
    return val;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  -d <device>     DAX device (e.g. /dev/dax0.0)\n"
        "  -f <file>       Output image file\n"
        "  -S <size>       Image size (e.g. 256M) - for file mode\n"
        "  -s <dir>        Source directory (static mode)\n"
        "  -b <count>      Overlay bucket count (default: %d)\n"
        "  -c <count>      Page cache slot count (default: %d)\n"
        "  -m <mode>       Mode: 0=static, 1=split, 2=empty (default: auto)\n"
        "  -h              Show help\n",
        prog, DEFAULT_OVERLAY_BUCKETS, DEFAULT_PCACHE_SLOTS);
}

int main(int argc, char *argv[])
{
    struct mkdaxfs_ctx ctx = {};
    char *device = NULL, *file = NULL;
    size_t file_size = 0;
    int opt;
    int explicit_mode = -1;
    struct stat st;

    ctx.overlay_buckets = DEFAULT_OVERLAY_BUCKETS;
    ctx.pcache_slots = DEFAULT_PCACHE_SLOTS;

    while ((opt = getopt(argc, argv, "d:f:S:s:b:c:m:h")) != -1) {
        switch (opt) {
        case 'd': device = optarg; break;
        case 'f': file = optarg; break;
        case 'S': file_size = parse_size(optarg); break;
        case 's': ctx.source_dir = optarg; break;
        case 'b': ctx.overlay_buckets = atoi(optarg); break;
        case 'c': ctx.pcache_slots = atoi(optarg); break;
        case 'm': explicit_mode = atoi(optarg); break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 1;
        }
    }

    if (!device && !file) {
        fprintf(stderr, "mkdaxfs: specify -d <device> or -f <file>\n");
        return 1;
    }

    /* Determine mode */
    if (explicit_mode >= 0) {
        ctx.mode = explicit_mode;
    } else if (ctx.source_dir) {
        ctx.mode = 0; /* static */
    } else {
        ctx.mode = 2; /* empty */
    }

    /* Open and map */
    if (device) {
        ctx.fd = open(device, O_RDWR);
        if (ctx.fd < 0) {
            fprintf(stderr, "mkdaxfs: open %s: %s\n", device, strerror(errno));
            return 1;
        }
        if (fstat(ctx.fd, &st) < 0) {
            fprintf(stderr, "mkdaxfs: fstat: %s\n", strerror(errno));
            return 1;
        }
        ctx.region_size = st.st_size;

        /* For character devices (DAX), fstat returns size 0.
         * Try to read from sysfs, or use -S option. */
        if (ctx.region_size == 0 && S_ISCHR(st.st_mode)) {
            /* Try sysfs: /sys/bus/dax/devices/daxX.Y/size */
            const char *devname = strrchr(device, '/');
            if (devname) devname++; else devname = device;
            char syspath[256];
            snprintf(syspath, sizeof(syspath),
                     "/sys/bus/dax/devices/%s/size", devname);
            FILE *sf = fopen(syspath, "r");
            if (sf) {
                if (fscanf(sf, "%zu", &ctx.region_size) != 1)
                    ctx.region_size = 0;
                fclose(sf);
            }
            if (ctx.region_size == 0 && file_size > 0)
                ctx.region_size = file_size;
            if (ctx.region_size == 0) {
                fprintf(stderr, "mkdaxfs: cannot determine device size. "
                        "Use -S <size>\n");
                return 1;
            }
        }

        ctx.region = mmap(NULL, ctx.region_size, PROT_READ | PROT_WRITE,
                          MAP_SHARED, ctx.fd, 0);
        if (ctx.region == MAP_FAILED) {
            fprintf(stderr, "mkdaxfs: mmap %s (size %zu): %s\n",
                    device, ctx.region_size, strerror(errno));
            return 1;
        }
        printf("mkdaxfs: device %s, size %zu bytes (%.1f MB)\n",
               device, ctx.region_size, ctx.region_size / (1024.0 * 1024.0));
    } else {
        if (!file_size) {
            fprintf(stderr, "mkdaxfs: -S <size> required with -f\n");
            return 1;
        }
        ctx.fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (ctx.fd < 0) {
            fprintf(stderr, "mkdaxfs: create %s: %s\n", file, strerror(errno));
            return 1;
        }
        if (ftruncate(ctx.fd, file_size) < 0) {
            fprintf(stderr, "mkdaxfs: ftruncate: %s\n", strerror(errno));
            return 1;
        }
        ctx.region_size = file_size;
        ctx.region = mmap(NULL, file_size, PROT_READ | PROT_WRITE,
                          MAP_SHARED, ctx.fd, 0);
        if (ctx.region == MAP_FAILED) {
            fprintf(stderr, "mkdaxfs: mmap: %s\n", strerror(errno));
            return 1;
        }
        printf("mkdaxfs: file %s, size %zu bytes (%.1f MB)\n",
               file, file_size, file_size / (1024.0 * 1024.0));
    }

    printf("mkdaxfs: mode=%d (%s)\n", ctx.mode,
           ctx.mode == 0 ? "static" : ctx.mode == 1 ? "split" : "empty");

    /* Build filesystem content */
    if (ctx.source_dir) {
        printf("mkdaxfs: scanning %s...\n", ctx.source_dir);
        scan_dir(&ctx, ctx.source_dir, 0);
        printf("mkdaxfs: %u inodes, %u dirents, %lu bytes data\n",
               ctx.inode_count, ctx.dirents_used, (unsigned long)ctx.data_used);
    } else {
        /* Empty mode: just a root directory */
        struct daxfs_inode root = {};
        root.ino = 0;
        root.mode = S_IFDIR | 0755;
        root.nlink = 2;
        root.uid = 0;
        root.gid = 0;
        root.size = 0;
        root.mtime_ns = time(NULL) * 1000000000ULL;
        root.ctime_ns = root.mtime_ns;
        root.dirent_count = 0;
        root.dirent_off_lo = 0;

        add_inode(&ctx, &root);
        ctx.next_ino = 1;
    }

    /* Write everything */
    write_region(&ctx);

    /* Sync */
    if (msync(ctx.region, ctx.region_size, MS_SYNC) < 0)
        fprintf(stderr, "mkdaxfs: msync warning: %s\n", strerror(errno));

    munmap(ctx.region, ctx.region_size);
    close(ctx.fd);

    free(ctx.inodes);
    free(ctx.data_buf);
    free(ctx.dirents);

    printf("mkdaxfs: done.\n");
    return 0;
}
