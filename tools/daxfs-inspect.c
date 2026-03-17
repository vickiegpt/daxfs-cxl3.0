/*
 * daxfs-inspect - Read-only inspection of a DaxFS image
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>

#include "../daxfs.h"

static void dump_super(struct daxfs_super *sb)
{
    printf("=== DaxFS Superblock ===\n");
    printf("  magic:           0x%llx %s\n", (unsigned long long)sb->magic,
           sb->magic == DAXFS_SB_MAGIC ? "(valid)" : "(INVALID)");
    printf("  version:         %u\n", sb->version);
    printf("  total_size:      %llu bytes (%.1f MB)\n",
           (unsigned long long)sb->total_size,
           sb->total_size / (1024.0 * 1024.0));
    printf("  mode:            %u (%s)\n", sb->mode,
           sb->mode == 0 ? "static" : sb->mode == 1 ? "split" : "empty");
    printf("  root_ino:        %u\n", sb->root_ino);
    printf("  inode_table_off: 0x%llx\n", (unsigned long long)sb->inode_table_off);
    printf("  inode_count:     %u\n", sb->inode_count);
    printf("  data_area_off:   0x%llx\n", (unsigned long long)sb->data_area_off);
    printf("  data_area_size:  %llu\n", (unsigned long long)sb->data_area_size);
    printf("  overlay_off:     0x%llx\n", (unsigned long long)sb->overlay_off);
    printf("  overlay_size:    %llu\n", (unsigned long long)sb->overlay_size);
    printf("  overlay_buckets: %u\n", sb->overlay_buckets);
    printf("  pcache_off:      0x%llx\n", (unsigned long long)sb->pcache_off);
    printf("  pcache_slots:    %u\n", sb->pcache_slots);
}

static const char *mode_str(uint16_t mode)
{
    if ((mode & 0xF000) == 0x4000) return "DIR";
    if ((mode & 0xF000) == 0x8000) return "REG";
    if ((mode & 0xF000) == 0xA000) return "LNK";
    return "???";
}

static void dump_inodes(void *region, struct daxfs_super *sb)
{
    struct daxfs_inode *table;
    uint32_t i;

    if (!sb->inode_table_off || !sb->inode_count)
        return;

    table = (struct daxfs_inode *)((uint8_t *)region + sb->inode_table_off);

    printf("\n=== Inode Table (%u entries) ===\n", sb->inode_count);
    printf("  %5s  %4s  %8s  %10s  %8s\n",
           "INO", "TYPE", "MODE", "SIZE", "DATA_OFF");

    for (i = 0; i < sb->inode_count && i < 100; i++) {
        struct daxfs_inode *di = &table[i];
        printf("  %5u  %4s  %04o      %10llu  0x%06llx",
               di->ino, mode_str(di->mode), di->mode & 0777,
               (unsigned long long)di->size,
               (unsigned long long)di->data_off);

        if ((di->mode & 0xF000) == 0x4000)
            printf("  dirents=%u @0x%x", di->dirent_count, di->dirent_off_lo);

        printf("\n");
    }
    if (sb->inode_count > 100)
        printf("  ... (%u more)\n", sb->inode_count - 100);
}

static void dump_overlay(void *region, struct daxfs_super *sb)
{
    struct daxfs_ovl_header *ovl;
    struct daxfs_ovl_bucket *buckets;
    uint32_t i, used = 0;

    if (!sb->overlay_off)
        return;

    ovl = (struct daxfs_ovl_header *)((uint8_t *)region + sb->overlay_off);

    printf("\n=== Hash Overlay ===\n");
    printf("  magic:       0x%llx %s\n", (unsigned long long)ovl->magic,
           ovl->magic == DAXFS_OVL_MAGIC ? "(valid)" : "(INVALID)");
    printf("  buckets:     %u\n", ovl->bucket_count);
    printf("  pool_off:    %llu\n", (unsigned long long)ovl->pool_off);
    printf("  pool_size:   %llu bytes (%.1f MB)\n",
           (unsigned long long)ovl->pool_size,
           ovl->pool_size / (1024.0 * 1024.0));
    printf("  pool_alloc:  %llu (%.1f%% used)\n",
           (unsigned long long)ovl->pool_alloc,
           ovl->pool_size ? 100.0 * ovl->pool_alloc / ovl->pool_size : 0);
    printf("  next_ino:    %llu\n", (unsigned long long)ovl->next_ino);
    printf("  commit_seq:  %llu\n", (unsigned long long)ovl->commit_seq);
    printf("  coord_lock:  %llu\n", (unsigned long long)ovl->coord_lock);

    buckets = (struct daxfs_ovl_bucket *)
        ((uint8_t *)ovl + sizeof(struct daxfs_ovl_header));

    for (i = 0; i < ovl->bucket_count; i++) {
        if (buckets[i].state_key & 1)
            used++;
    }
    printf("  used_buckets: %u / %u (%.1f%% load)\n",
           used, ovl->bucket_count,
           100.0 * used / ovl->bucket_count);

    /* Show first few used buckets */
    if (used > 0) {
        uint32_t shown = 0;
        printf("  first entries:\n");
        for (i = 0; i < ovl->bucket_count && shown < 10; i++) {
            if (buckets[i].state_key & 1) {
                uint64_t key = buckets[i].state_key >> 1;
                printf("    [%u] key=0x%llx pool_off=%llu\n",
                       i, (unsigned long long)key,
                       (unsigned long long)buckets[i].pool_off);
                shown++;
            }
        }
        if (used > 10)
            printf("    ... (%u more)\n", used - 10);
    }
}

static void dump_dirents(void *region, struct daxfs_super *sb)
{
    struct daxfs_inode *table;
    uint32_t i, j;

    if (!sb->inode_table_off || !sb->data_area_off)
        return;

    table = (struct daxfs_inode *)((uint8_t *)region + sb->inode_table_off);

    printf("\n=== Directory Entries ===\n");

    for (i = 0; i < sb->inode_count; i++) {
        struct daxfs_inode *di = &table[i];
        if ((di->mode & 0xF000) != 0x4000 || di->dirent_count == 0)
            continue;

        printf("  dir ino=%u (%u entries):\n", di->ino, di->dirent_count);

        for (j = 0; j < di->dirent_count && j < 50; j++) {
            struct daxfs_dirent *de = (struct daxfs_dirent *)
                ((uint8_t *)region + sb->data_area_off +
                 di->dirent_off_lo + j * DAXFS_DIRENT_SIZE);

            if (de->ino == 0) continue;

            printf("    [%u] ino=%u type=%u name=\"%.*s\"",
                   j, de->ino, de->file_type, de->name_len, de->name);
            if (de->flags & 1)
                printf(" (tombstone)");
            printf("\n");
        }
    }
}

int main(int argc, char *argv[])
{
    const char *path;
    int fd;
    void *region;
    struct stat st;
    struct daxfs_super *sb;

    if (argc < 2) {
        fprintf(stderr, "Usage: %s <device-or-file>\n", argv[0]);
        return 1;
    }

    path = argv[1];
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return 1;
    }

    if (fstat(fd, &st) < 0) {
        fprintf(stderr, "fstat: %s\n", strerror(errno));
        return 1;
    }

    /* For char devices (DAX), read size from sysfs */
    if (st.st_size == 0 && S_ISCHR(st.st_mode)) {
        const char *devname = strrchr(path, '/');
        if (devname) devname++; else devname = path;
        char syspath[256];
        snprintf(syspath, sizeof(syspath),
                 "/sys/bus/dax/devices/%s/size", devname);
        FILE *sf = fopen(syspath, "r");
        if (sf) {
            fscanf(sf, "%ld", &st.st_size);
            fclose(sf);
        }
        if (st.st_size == 0) {
            fprintf(stderr, "Cannot determine device size\n");
            return 1;
        }
    }

    region = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (region == MAP_FAILED) {
        fprintf(stderr, "mmap: %s\n", strerror(errno));
        return 1;
    }

    sb = (struct daxfs_super *)region;
    dump_super(sb);
    dump_inodes(region, sb);
    dump_overlay(region, sb);
    dump_dirents(region, sb);

    munmap(region, st.st_size);
    close(fd);
    return 0;
}
