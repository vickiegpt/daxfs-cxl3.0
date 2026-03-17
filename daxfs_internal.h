/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DaxFS: Kernel-internal definitions
 */
#ifndef _DAXFS_INTERNAL_H
#define _DAXFS_INTERNAL_H

#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/xarray.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include "daxfs.h"

/* In-memory superblock info */
struct daxfs_sb_info {
    void                       *region;        /* kernel virtual mapping of DAX region */
    phys_addr_t                 region_phys;   /* physical address */
    size_t                      region_size;   /* total mapped size */

    struct daxfs_super         *dsb;           /* pointer into region */
    struct daxfs_inode         *inode_table;   /* base image inode table */
    void                       *data_area;     /* base image data area */
    size_t                      data_area_size;

    /* Overlay */
    struct daxfs_ovl_header    *ovl_hdr;       /* overlay header */
    struct daxfs_ovl_bucket    *ovl_buckets;   /* bucket array */
    void                       *ovl_pool;      /* pool base */
    u32                         ovl_bucket_count;
    bool                        has_overlay;

    /* Page cache */
    struct daxfs_pcache_header *pcache_hdr;    /* page cache header */
    struct daxfs_pcache_slot   *pcache_slots;  /* slot metadata */
    void                       *pcache_data;   /* slot data pages */
    u32                         pcache_slot_count;
    bool                        has_pcache;

    /* Mode */
    u32                         mode;          /* 0=static, 1=split, 2=empty */
    u32                         root_ino;

    /* Stats */
    atomic64_t                  read_ops;
    atomic64_t                  write_ops;
    atomic64_t                  cas_ops;
};

/* In-memory inode info */
struct daxfs_inode_info {
    struct inode        vfs_inode;
    u32                 daxfs_ino;     /* DaxFS inode number */
    struct xarray       page_cache;    /* per-inode cached page pointers */
    void               *ovl_inode;     /* pointer to overlay inode entry, if any */
    u64                 data_off;      /* base image data offset */
    bool                in_overlay;    /* has overlay inode entry */
};

static inline struct daxfs_sb_info *DAXFS_SB(struct super_block *sb)
{
    return sb->s_fs_info;
}

static inline struct daxfs_inode_info *DAXFS_I(struct inode *inode)
{
    return container_of(inode, struct daxfs_inode_info, vfs_inode);
}

/* ---- Overlay operations ---- */

/*
 * Encode state_key word: bit 0 = USED, bits 63:1 = key
 */
static inline u64 daxfs_ovl_encode(u64 key, int used)
{
    return (key << 1) | (used & 1);
}

static inline u64 daxfs_ovl_decode_key(u64 state_key)
{
    return state_key >> 1;
}

static inline int daxfs_ovl_is_used(u64 state_key)
{
    return state_key & 1;
}

/* CAS wrapper for overlay buckets */
static inline bool daxfs_cas64(u64 *addr, u64 old, u64 new)
{
    return cmpxchg(addr, old, new) == old;
}

/* Atomic fetch-add for pool allocator */
static inline u64 daxfs_pool_alloc(struct daxfs_ovl_header *hdr, u64 size)
{
    return (u64)atomic64_fetch_add(size, (atomic64_t *)&hdr->pool_alloc);
}

/* Allocate next inode number */
static inline u32 daxfs_alloc_ino(struct daxfs_ovl_header *hdr)
{
    return (u32)atomic64_fetch_add(1, (atomic64_t *)&hdr->next_ino);
}

/* Increment commit sequence */
static inline u64 daxfs_inc_commit_seq(struct daxfs_ovl_header *hdr)
{
    return (u64)atomic64_fetch_add(1, (atomic64_t *)&hdr->commit_seq);
}

/* ---- Overlay lookup/insert ---- */
void *daxfs_ovl_lookup(struct daxfs_sb_info *sbi, u64 key, u64 *found_key);
int daxfs_ovl_insert(struct daxfs_sb_info *sbi, u64 key, u64 pool_off);
u64 daxfs_ovl_pool_alloc(struct daxfs_sb_info *sbi, u32 size);
void *daxfs_ovl_pool_ptr(struct daxfs_sb_info *sbi, u64 off);

/* ---- Inode operations ---- */
struct inode *daxfs_iget(struct super_block *sb, u32 ino);
int daxfs_create_inode(struct inode *dir, struct dentry *dentry,
                       umode_t mode, bool excl);
int daxfs_mkdir_inode(struct inode *dir, struct dentry *dentry, umode_t mode);

/* ---- Data resolution ---- */
void *daxfs_get_data_page(struct daxfs_sb_info *sbi, u32 ino, u32 pgoff);
void *daxfs_get_or_alloc_data_page(struct daxfs_sb_info *sbi, u32 ino, u32 pgoff);

/* ---- i_size refresh ---- */
static inline void daxfs_refresh_isize(struct inode *inode)
{
    struct daxfs_inode_info *di = DAXFS_I(inode);
    struct daxfs_pool_inode *oi;

    if (di->ovl_inode) {
        oi = (struct daxfs_pool_inode *)di->ovl_inode;
        i_size_write(inode, READ_ONCE(oi->size));
    }
}

/* ---- Page cache operations ---- */
void *daxfs_pcache_get_page(struct daxfs_sb_info *sbi, u64 tag);
int daxfs_pcache_fill_pending(struct daxfs_sb_info *sbi);

/* ---- Coordination lock (for rare global ops) ---- */
static inline void daxfs_coord_lock(struct daxfs_ovl_header *hdr)
{
    while (!daxfs_cas64((u64 *)&hdr->coord_lock, 0, 1))
        cpu_relax();
}

static inline void daxfs_coord_unlock(struct daxfs_ovl_header *hdr)
{
    smp_store_release((u64 *)&hdr->coord_lock, 0);
}

#endif /* _DAXFS_INTERNAL_H */
