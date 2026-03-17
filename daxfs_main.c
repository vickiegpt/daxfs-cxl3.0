// SPDX-License-Identifier: GPL-2.0
/*
 * DaxFS: A Lock-Free Shared Filesystem for CXL Disaggregated Memory
 *
 * Main kernel module: superblock, VFS registration, mount/unmount.
 */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/io.h>
#include <linux/statfs.h>
#include <linux/seq_file.h>
#include <linux/parser.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/xarray.h>
#include <linux/atomic.h>
#include <linux/time64.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/pagemap.h>

#include "daxfs.h"
#include "daxfs_internal.h"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("DaxFS Authors");
MODULE_DESCRIPTION("DaxFS: Lock-free shared filesystem for CXL disaggregated memory");

static struct kmem_cache *daxfs_inode_cachep;

/* Forward declarations */
static const struct file_operations daxfs_file_operations;
static const struct file_operations daxfs_dir_operations;
static const struct inode_operations daxfs_file_inode_operations;
static const struct inode_operations daxfs_dir_inode_operations_val;
static const struct inode_operations daxfs_symlink_inode_operations_val;
static const struct address_space_operations daxfs_aops_val;

/* ================================================================
 * Mount options
 * ================================================================ */
enum {
    Opt_phys,
    Opt_size,
    Opt_validate,
    Opt_hostid,
};

static const struct fs_parameter_spec daxfs_fs_parameters[] = {
    fsparam_u64("phys",     Opt_phys),
    fsparam_u64("size",     Opt_size),
    fsparam_flag("validate", Opt_validate),
    fsparam_u64("hostid",   Opt_hostid),
    {}
};

struct daxfs_fs_context {
    phys_addr_t phys_addr;
    size_t      size;
    bool        validate;
    u64         host_id;
};

/* ================================================================
 * Inode time helpers (kernel 6.x uses accessor functions)
 * ================================================================ */
static inline void daxfs_set_inode_times(struct inode *inode, u64 mtime_ns, u64 ctime_ns)
{
    struct timespec64 mts, cts;

    mts.tv_sec  = mtime_ns / NSEC_PER_SEC;
    mts.tv_nsec = mtime_ns % NSEC_PER_SEC;
    cts.tv_sec  = ctime_ns / NSEC_PER_SEC;
    cts.tv_nsec = ctime_ns % NSEC_PER_SEC;

    inode_set_mtime_to_ts(inode, mts);
    inode_set_ctime_to_ts(inode, cts);
    inode_set_atime_to_ts(inode, mts);
}

static inline u64 daxfs_get_mtime_ns(struct inode *inode)
{
    struct timespec64 ts = inode_get_mtime(inode);
    return (u64)ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

/* ================================================================
 * Overlay operations
 * ================================================================ */

void *daxfs_ovl_pool_ptr(struct daxfs_sb_info *sbi, u64 off)
{
    if (!sbi->ovl_pool || off == 0)
        return NULL;
    return (u8 *)sbi->ovl_pool + off;
}

u64 daxfs_ovl_pool_alloc(struct daxfs_sb_info *sbi, u32 size)
{
    u64 off;
    u64 pool_end;

    if (!sbi->has_overlay)
        return 0;

    pool_end = sbi->ovl_hdr->pool_size;
    off = daxfs_pool_alloc(sbi->ovl_hdr, size);

    if (off + size > pool_end) {
        pr_err("daxfs: overlay pool exhausted (alloc %u at %llu, limit %llu)\n",
               size, off, pool_end);
        return 0;
    }

    atomic64_inc(&sbi->cas_ops);
    return off;
}

/* Lookup a key in the hash overlay. Returns pool pointer or NULL. */
void *daxfs_ovl_lookup(struct daxfs_sb_info *sbi, u64 key, u64 *found_key)
{
    u32 idx, i;
    u64 sk, pool_off;

    if (!sbi->has_overlay)
        return NULL;

    idx = (u32)(key % sbi->ovl_bucket_count);

    for (i = 0; i < sbi->ovl_bucket_count; i++) {
        u32 probe = (idx + i) % sbi->ovl_bucket_count;
        struct daxfs_ovl_bucket *b = &sbi->ovl_buckets[probe];

        sk = READ_ONCE(b->state_key);
        if (!daxfs_ovl_is_used(sk))
            return NULL; /* empty slot = key not present */

        if (daxfs_ovl_decode_key(sk) == key) {
            smp_rmb();
            pool_off = READ_ONCE(b->pool_off);
            if (found_key)
                *found_key = key;
            return daxfs_ovl_pool_ptr(sbi, pool_off);
        }
    }
    return NULL;
}

/* Insert a key into the hash overlay. Returns 0 on success, -ENOSPC/-EEXIST. */
int daxfs_ovl_insert(struct daxfs_sb_info *sbi, u64 key, u64 pool_off)
{
    u32 idx, i;
    u64 desired;

    if (!sbi->has_overlay)
        return -ENODEV;

    desired = daxfs_ovl_encode(key, 1);
    idx = (u32)(key % sbi->ovl_bucket_count);

    for (i = 0; i < sbi->ovl_bucket_count; i++) {
        u32 probe = (idx + i) % sbi->ovl_bucket_count;
        struct daxfs_ovl_bucket *b = &sbi->ovl_buckets[probe];
        u64 sk = READ_ONCE(b->state_key);

        if (!daxfs_ovl_is_used(sk)) {
            /* Try to claim this slot */
            if (daxfs_cas64((u64 *)&b->state_key, sk, desired)) {
                smp_wmb();
                WRITE_ONCE(b->pool_off, pool_off);
                atomic64_inc(&sbi->cas_ops);
                return 0;
            }
            /* Lost race, re-read and retry this slot */
            i--;
            continue;
        }

        if (daxfs_ovl_decode_key(sk) == key)
            return -EEXIST;
    }

    return -ENOSPC;
}

/* ================================================================
 * Data resolution
 * ================================================================ */

/* Get a data page pointer for (ino, pgoff). Zero-copy: returns DAX pointer. */
void *daxfs_get_data_page(struct daxfs_sb_info *sbi, u32 ino, u32 pgoff)
{
    u64 key = DAXFS_DATA_KEY(ino, pgoff);
    void *ptr;
    struct daxfs_pool_data *pd;

    /* 1. Check overlay */
    ptr = daxfs_ovl_lookup(sbi, key, NULL);
    if (ptr) {
        pd = (struct daxfs_pool_data *)ptr;
        return pd->data;
    }

    /* 2. Check base image */
    if (sbi->inode_table && ino < sbi->dsb->inode_count) {
        struct daxfs_inode *di = &sbi->inode_table[ino];
        u64 off = di->data_off + (u64)pgoff * DAXFS_BLOCK_SIZE;

        if (off + DAXFS_BLOCK_SIZE <= sbi->data_area_size)
            return (u8 *)sbi->data_area + off;
    }

    return NULL;
}

/* Get or allocate a data page for writing */
void *daxfs_get_or_alloc_data_page(struct daxfs_sb_info *sbi, u32 ino, u32 pgoff)
{
    u64 key = DAXFS_DATA_KEY(ino, pgoff);
    void *ptr;
    struct daxfs_pool_data *pd;
    u64 pool_off;
    int ret;

    /* Check overlay first */
    ptr = daxfs_ovl_lookup(sbi, key, NULL);
    if (ptr) {
        pd = (struct daxfs_pool_data *)ptr;
        return pd->data;
    }

    /* Allocate new data page in overlay pool */
    pool_off = daxfs_ovl_pool_alloc(sbi, DAXFS_POOL_DATA_SIZE);
    if (!pool_off)
        return ERR_PTR(-ENOSPC);

    pd = daxfs_ovl_pool_ptr(sbi, pool_off);
    pd->hdr.type = DAXFS_POOL_TYPE_DATA;
    pd->hdr.next_free = 0;
    memset(pd->data, 0, DAXFS_BLOCK_SIZE);

    /* Copy from base image if exists (COW) */
    ptr = daxfs_get_data_page(sbi, ino, pgoff);
    if (ptr)
        memcpy(pd->data, ptr, DAXFS_BLOCK_SIZE);

    ret = daxfs_ovl_insert(sbi, key, pool_off);
    if (ret == -EEXIST) {
        /* Race: someone else inserted it. Use theirs. */
        ptr = daxfs_ovl_lookup(sbi, key, NULL);
        if (ptr) {
            pd = (struct daxfs_pool_data *)ptr;
            return pd->data;
        }
    } else if (ret < 0) {
        return ERR_PTR(ret);
    }

    return pd->data;
}

/* ================================================================
 * Inode operations
 * ================================================================ */

static struct inode *daxfs_alloc_inode(struct super_block *sb)
{
    struct daxfs_inode_info *di;

    di = alloc_inode_sb(sb, daxfs_inode_cachep, GFP_KERNEL);
    if (!di)
        return NULL;

    xa_init(&di->page_cache);
    di->ovl_inode = NULL;
    di->data_off = 0;
    di->in_overlay = false;

    return &di->vfs_inode;
}

static void daxfs_free_inode(struct inode *inode)
{
    struct daxfs_inode_info *di = DAXFS_I(inode);
    xa_destroy(&di->page_cache);
    kmem_cache_free(daxfs_inode_cachep, di);
}

static void daxfs_set_inode_ops(struct inode *inode)
{
    if (S_ISDIR(inode->i_mode)) {
        inode->i_op = &daxfs_dir_inode_operations_val;
        inode->i_fop = &daxfs_dir_operations;
    } else if (S_ISREG(inode->i_mode)) {
        inode->i_op = &daxfs_file_inode_operations;
        inode->i_fop = &daxfs_file_operations;
        inode->i_mapping->a_ops = &daxfs_aops_val;
    } else if (S_ISLNK(inode->i_mode)) {
        inode->i_op = &daxfs_symlink_inode_operations_val;
    }
}

/* Load or create inode */
struct inode *daxfs_iget(struct super_block *sb, u32 ino)
{
    struct daxfs_sb_info *sbi = DAXFS_SB(sb);
    struct inode *inode;
    struct daxfs_inode_info *di;
    struct daxfs_pool_inode *oi;

    inode = iget_locked(sb, ino);
    if (!inode)
        return ERR_PTR(-ENOMEM);
    if (!(inode->i_state & I_NEW))
        return inode;

    di = DAXFS_I(inode);
    di->daxfs_ino = ino;

    /* Check overlay for inode metadata */
    oi = daxfs_ovl_lookup(sbi, DAXFS_INODE_KEY(ino), NULL);
    if (oi) {
        di->ovl_inode = oi;
        di->in_overlay = true;
        inode->i_mode = oi->mode;
        set_nlink(inode, oi->nlink);
        i_uid_write(inode, oi->uid);
        i_gid_write(inode, oi->gid);
        i_size_write(inode, oi->size);
        daxfs_set_inode_times(inode, oi->mtime_ns, oi->mtime_ns);
    } else if (sbi->inode_table && ino < sbi->dsb->inode_count) {
        /* Load from base image */
        struct daxfs_inode *di_disk = &sbi->inode_table[ino];

        inode->i_ino = di_disk->ino;
        di->daxfs_ino = di_disk->ino;
        inode->i_mode = di_disk->mode;
        set_nlink(inode, di_disk->nlink);
        i_uid_write(inode, di_disk->uid);
        i_gid_write(inode, di_disk->gid);
        i_size_write(inode, di_disk->size);
        di->data_off = di_disk->data_off;
        daxfs_set_inode_times(inode, di_disk->mtime_ns, di_disk->ctime_ns);
    } else {
        iget_failed(inode);
        return ERR_PTR(-ENOENT);
    }

    daxfs_set_inode_ops(inode);
    unlock_new_inode(inode);
    return inode;
}

/* ================================================================
 * File operations
 * ================================================================ */

static ssize_t daxfs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
    struct inode *inode = file_inode(iocb->ki_filp);
    struct daxfs_sb_info *sbi = DAXFS_SB(inode->i_sb);
    struct daxfs_inode_info *di = DAXFS_I(inode);
    loff_t pos = iocb->ki_pos;
    loff_t isize;
    size_t count, copied;
    void *data;
    u32 pgoff, pg_off_in_page;
    size_t to_copy;

    /* Refresh i_size from overlay (cross-host coherency) */
    daxfs_refresh_isize(inode);
    isize = i_size_read(inode);

    if (pos >= isize)
        return 0;

    count = iov_iter_count(to);
    if (pos + count > isize)
        count = isize - pos;

    copied = 0;
    while (count > 0) {
        pgoff = pos / DAXFS_BLOCK_SIZE;
        pg_off_in_page = pos % DAXFS_BLOCK_SIZE;
        to_copy = min_t(size_t, count, DAXFS_BLOCK_SIZE - pg_off_in_page);

        data = daxfs_get_data_page(sbi, di->daxfs_ino, pgoff);
        if (!data) {
            if (iov_iter_zero(to_copy, to) != to_copy)
                break;
        } else {
            if (copy_to_iter((u8 *)data + pg_off_in_page, to_copy, to) != to_copy)
                break;
        }

        pos += to_copy;
        count -= to_copy;
        copied += to_copy;
    }

    iocb->ki_pos = pos;
    atomic64_inc(&sbi->read_ops);
    return copied ? copied : -EFAULT;
}

static ssize_t daxfs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
    struct inode *inode = file_inode(iocb->ki_filp);
    struct daxfs_sb_info *sbi = DAXFS_SB(inode->i_sb);
    struct daxfs_inode_info *di = DAXFS_I(inode);
    struct daxfs_pool_inode *oi;
    loff_t pos = iocb->ki_pos;
    size_t count, written;
    void *data;
    u32 pgoff, pg_off_in_page;
    size_t to_copy;

    if (!sbi->has_overlay)
        return -EROFS;

    count = iov_iter_count(from);
    if (!count)
        return 0;

    /* Ensure overlay inode exists */
    if (!di->ovl_inode) {
        u64 pool_off = daxfs_ovl_pool_alloc(sbi, DAXFS_POOL_INODE_SIZE);
        if (!pool_off)
            return -ENOSPC;

        oi = daxfs_ovl_pool_ptr(sbi, pool_off);
        oi->hdr.type = DAXFS_POOL_TYPE_INODE;
        oi->mode = inode->i_mode;
        oi->nlink = inode->i_nlink;
        oi->uid = i_uid_read(inode);
        oi->gid = i_gid_read(inode);
        oi->size = i_size_read(inode);
        oi->mtime_ns = daxfs_get_mtime_ns(inode);

        if (daxfs_ovl_insert(sbi, DAXFS_INODE_KEY(di->daxfs_ino), pool_off) == 0) {
            di->ovl_inode = oi;
            di->in_overlay = true;
        } else {
            di->ovl_inode = daxfs_ovl_lookup(sbi, DAXFS_INODE_KEY(di->daxfs_ino), NULL);
            di->in_overlay = (di->ovl_inode != NULL);
        }
    }

    written = 0;
    while (count > 0) {
        pgoff = pos / DAXFS_BLOCK_SIZE;
        pg_off_in_page = pos % DAXFS_BLOCK_SIZE;
        to_copy = min_t(size_t, count, DAXFS_BLOCK_SIZE - pg_off_in_page);

        data = daxfs_get_or_alloc_data_page(sbi, di->daxfs_ino, pgoff);
        if (IS_ERR(data))
            return written ? written : PTR_ERR(data);

        if (copy_from_iter((u8 *)data + pg_off_in_page, to_copy, from) != to_copy)
            break;

        pos += to_copy;
        count -= to_copy;
        written += to_copy;
    }

    /* Update size atomically in overlay */
    oi = di->ovl_inode;
    if (oi && pos > (loff_t)oi->size) {
        WRITE_ONCE(oi->size, pos);
        smp_wmb();
    }

    iocb->ki_pos = pos;
    i_size_write(inode, max_t(loff_t, i_size_read(inode), pos));

    {
        struct timespec64 now = current_time(inode);
        inode_set_mtime_to_ts(inode, now);
        inode_set_ctime_to_ts(inode, now);
        if (oi)
            oi->mtime_ns = (u64)now.tv_sec * NSEC_PER_SEC + now.tv_nsec;
    }

    daxfs_inc_commit_seq(sbi->ovl_hdr);
    atomic64_inc(&sbi->write_ops);
    return written;
}

static int daxfs_file_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct inode *inode = file_inode(file);
    struct daxfs_sb_info *sbi = DAXFS_SB(inode->i_sb);

    if (!sbi->region_phys)
        return -ENODEV;

    /* Direct PFN mapping to DAX memory */
    vm_flags_set(vma, VM_PFNMAP | VM_DONTEXPAND);

    return 0;
}

static vm_fault_t daxfs_mmap_fault(struct vm_fault *vmf)
{
    struct inode *inode = file_inode(vmf->vma->vm_file);
    struct daxfs_sb_info *sbi = DAXFS_SB(inode->i_sb);
    struct daxfs_inode_info *di = DAXFS_I(inode);
    void *data;
    phys_addr_t paddr;
    unsigned long pfn;

    data = daxfs_get_data_page(sbi, di->daxfs_ino, vmf->pgoff);
    if (!data)
        return VM_FAULT_SIGBUS;

    paddr = sbi->region_phys + ((u8 *)data - (u8 *)sbi->region);
    pfn = paddr >> PAGE_SHIFT;

    return vmf_insert_pfn(vmf->vma, vmf->address, pfn);
}

static const struct vm_operations_struct daxfs_vm_ops = {
    .fault = daxfs_mmap_fault,
};

static long daxfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct inode *inode = file_inode(file);
    struct daxfs_sb_info *sbi = DAXFS_SB(inode->i_sb);

    switch (cmd) {
    case DAXFS_IOC_GET_GPU_INFO: {
        struct daxfs_gpu_info info = {};

        info.region_phys_addr = sbi->region_phys;
        info.region_size = sbi->region_size;

        if (sbi->has_overlay) {
            info.overlay_off = (u8 *)sbi->ovl_hdr - (u8 *)sbi->region;
            info.overlay_bucket_count = sbi->ovl_bucket_count;
            info.coord_lock_off = info.overlay_off +
                offsetof(struct daxfs_ovl_header, coord_lock);
            info.commit_seq_off = info.overlay_off +
                offsetof(struct daxfs_ovl_header, commit_seq);
        }

        if (sbi->has_pcache) {
            info.pcache_off = (u8 *)sbi->pcache_hdr - (u8 *)sbi->region;
            info.pcache_slots_off = info.pcache_off + sbi->pcache_hdr->slots_off;
            info.pcache_data_off = info.pcache_off + sbi->pcache_hdr->data_off;
            info.pcache_slot_count = sbi->pcache_slot_count;
        }

        if (copy_to_user((void __user *)arg, &info, sizeof(info)))
            return -EFAULT;
        return 0;
    }

    case DAXFS_IOC_SYNC_OVERLAY:
        if (sbi->has_overlay)
            daxfs_inc_commit_seq(sbi->ovl_hdr);
        return 0;

    default:
        return -ENOTTY;
    }
}

static const struct file_operations daxfs_file_operations = {
    .read_iter      = daxfs_read_iter,
    .write_iter     = daxfs_write_iter,
    .mmap           = daxfs_file_mmap,
    .unlocked_ioctl = daxfs_ioctl,
    .llseek         = generic_file_llseek,
    .splice_read    = filemap_splice_read,
};

static const struct inode_operations daxfs_file_inode_operations = {
    .setattr = simple_setattr,
    .getattr = simple_getattr,
};

/* ================================================================
 * Directory operations
 * ================================================================ */

static int daxfs_readdir(struct file *file, struct dir_context *ctx)
{
    struct inode *dir = file_inode(file);
    struct daxfs_sb_info *sbi = DAXFS_SB(dir->i_sb);
    struct daxfs_inode_info *ddi = DAXFS_I(dir);
    struct daxfs_inode *di_disk;
    int i;

    if (!dir_emit_dots(file, ctx))
        return 0;

    /* Emit base image dirents */
    if (sbi->inode_table && ddi->daxfs_ino < sbi->dsb->inode_count) {
        di_disk = &sbi->inode_table[ddi->daxfs_ino];

        if (di_disk->dirent_count > 0 && sbi->data_area) {
            struct daxfs_dirent *de;
            u64 de_off = di_disk->dirent_off_lo;

            for (i = 0; i < di_disk->dirent_count; i++) {
                de = (struct daxfs_dirent *)((u8 *)sbi->data_area +
                     de_off + (u64)i * DAXFS_DIRENT_SIZE);

                if (ctx->pos > i + 2)
                    continue;

                if (de->ino == 0 || (de->flags & 1))
                    continue;

                if (!dir_emit(ctx, (char *)de->name, de->name_len,
                              de->ino,
                              de->file_type == 2 ? DT_DIR : DT_REG))
                    return 0;
                ctx->pos = i + 3;
            }
        }
    }

    /* Emit overlay dirents */
    if (sbi->has_overlay) {
        struct daxfs_pool_dirlist *dl;
        u64 dirlist_key = DAXFS_DIRLIST_KEY(ddi->daxfs_ino);

        dl = daxfs_ovl_lookup(sbi, dirlist_key, NULL);
        if (dl) {
            u64 dirent_off = dl->first_dirent_off;
            int ovl_idx = 0;

            while (dirent_off) {
                struct daxfs_pool_dirent *pde;

                pde = daxfs_ovl_pool_ptr(sbi, dirent_off);
                if (!pde)
                    break;

                if (!pde->tombstone && pde->ino) {
                    if (!dir_emit(ctx, (char *)pde->name, pde->name_len,
                                  pde->ino,
                                  S_ISDIR(pde->mode) ? DT_DIR : DT_REG))
                        return 0;
                }

                dirent_off = pde->hdr.next_free;
                ovl_idx++;
                if (ovl_idx > 100000)
                    break;
            }
        }
    }

    return 0;
}

static struct dentry *daxfs_lookup(struct inode *dir, struct dentry *dentry,
                                    unsigned int flags)
{
    struct daxfs_sb_info *sbi = DAXFS_SB(dir->i_sb);
    struct daxfs_inode_info *ddi = DAXFS_I(dir);
    struct inode *inode = NULL;
    const char *name = dentry->d_name.name;
    unsigned int name_len = dentry->d_name.len;
    u32 target_ino = 0;

    /* Search overlay first */
    if (sbi->has_overlay) {
        u64 dkey = daxfs_dirent_hash(ddi->daxfs_ino, name, name_len);
        struct daxfs_pool_dirent *pde;
        struct daxfs_pool_dirlist *dl;
        u64 dirlist_key;

        pde = daxfs_ovl_lookup(sbi, dkey, NULL);
        if (pde && !pde->tombstone && pde->name_len == name_len &&
            memcmp(pde->name, name, name_len) == 0) {
            target_ino = pde->ino;
            goto found;
        }

        /* Check dirlist chain */
        dirlist_key = DAXFS_DIRLIST_KEY(ddi->daxfs_ino);
        dl = daxfs_ovl_lookup(sbi, dirlist_key, NULL);
        if (dl) {
            u64 de_off = dl->first_dirent_off;
            int cnt = 0;
            while (de_off && cnt < 100000) {
                pde = daxfs_ovl_pool_ptr(sbi, de_off);
                if (!pde) break;
                if (!pde->tombstone && pde->name_len == name_len &&
                    memcmp(pde->name, name, name_len) == 0) {
                    target_ino = pde->ino;
                    goto found;
                }
                de_off = pde->hdr.next_free;
                cnt++;
            }
        }
    }

    /* Search base image dirents */
    if (sbi->inode_table && ddi->daxfs_ino < sbi->dsb->inode_count) {
        struct daxfs_inode *di_disk = &sbi->inode_table[ddi->daxfs_ino];
        int i;

        if (di_disk->dirent_count > 0 && sbi->data_area) {
            for (i = 0; i < di_disk->dirent_count; i++) {
                struct daxfs_dirent *de;
                de = (struct daxfs_dirent *)((u8 *)sbi->data_area +
                     di_disk->dirent_off_lo + (u64)i * DAXFS_DIRENT_SIZE);

                if (de->ino && de->name_len == name_len &&
                    memcmp(de->name, name, name_len) == 0) {
                    target_ino = de->ino;
                    goto found;
                }
            }
        }
    }

found:
    if (target_ino) {
        inode = daxfs_iget(dir->i_sb, target_ino);
        if (IS_ERR(inode))
            return ERR_CAST(inode);
    }

    return d_splice_alias(inode, dentry);
}

/* Create a new file or directory */
static int daxfs_create_inode_common(struct inode *dir, struct dentry *dentry,
                                      umode_t mode)
{
    struct daxfs_sb_info *sbi = DAXFS_SB(dir->i_sb);
    struct daxfs_inode_info *ddi = DAXFS_I(dir);
    struct daxfs_pool_inode *oi;
    struct daxfs_pool_dirent *pde;
    struct daxfs_pool_dirlist *dl;
    struct inode *inode;
    u32 new_ino;
    u64 pool_off, de_pool_off, dl_off;
    u64 dkey, dirlist_key;
    int ret;

    if (!sbi->has_overlay)
        return -EROFS;

    new_ino = daxfs_alloc_ino(sbi->ovl_hdr);

    /* Allocate overlay inode */
    pool_off = daxfs_ovl_pool_alloc(sbi, DAXFS_POOL_INODE_SIZE);
    if (!pool_off)
        return -ENOSPC;

    oi = daxfs_ovl_pool_ptr(sbi, pool_off);
    oi->hdr.type = DAXFS_POOL_TYPE_INODE;
    oi->mode = mode;
    oi->nlink = S_ISDIR(mode) ? 2 : 1;
    oi->uid = i_uid_read(dir);
    oi->gid = i_gid_read(dir);
    oi->size = 0;
    oi->mtime_ns = ktime_get_real_ns();

    ret = daxfs_ovl_insert(sbi, DAXFS_INODE_KEY(new_ino), pool_off);
    if (ret < 0)
        return ret;

    /* Create directory entry */
    de_pool_off = daxfs_ovl_pool_alloc(sbi, DAXFS_POOL_DIRENT_SIZE);
    if (!de_pool_off)
        return -ENOSPC;

    pde = daxfs_ovl_pool_ptr(sbi, de_pool_off);
    pde->hdr.type = DAXFS_POOL_TYPE_DIRENT;
    pde->hdr.next_free = 0;
    pde->ino = new_ino;
    pde->parent_ino = ddi->daxfs_ino;
    pde->name_len = dentry->d_name.len;
    pde->file_type = S_ISDIR(mode) ? 2 : 1;
    pde->tombstone = 0;
    pde->mode = mode;
    memcpy(pde->name, dentry->d_name.name, dentry->d_name.len);
    pde->name[dentry->d_name.len] = 0;

    /* Insert dirent into hash table by name */
    dkey = daxfs_dirent_hash(ddi->daxfs_ino,
                              dentry->d_name.name, dentry->d_name.len);
    daxfs_ovl_insert(sbi, dkey, de_pool_off);

    /* Add to directory's overlay dirent list */
    dirlist_key = DAXFS_DIRLIST_KEY(ddi->daxfs_ino);
    dl = daxfs_ovl_lookup(sbi, dirlist_key, NULL);
    if (!dl) {
        dl_off = daxfs_ovl_pool_alloc(sbi, DAXFS_POOL_DIRLIST_SIZE);
        if (dl_off) {
            dl = daxfs_ovl_pool_ptr(sbi, dl_off);
            dl->hdr.type = DAXFS_POOL_TYPE_DIRLIST;
            dl->first_dirent_off = de_pool_off;
            dl->next_dirent_off = 0;
            daxfs_ovl_insert(sbi, dirlist_key, dl_off);
        }
    } else {
        pde->hdr.next_free = dl->first_dirent_off;
        smp_wmb();
        WRITE_ONCE(dl->first_dirent_off, de_pool_off);
    }

    /* Create VFS inode */
    inode = daxfs_iget(dir->i_sb, new_ino);
    if (IS_ERR(inode))
        return PTR_ERR(inode);

    d_instantiate(dentry, inode);
    daxfs_inc_commit_seq(sbi->ovl_hdr);
    return 0;
}

static int daxfs_create(struct mnt_idmap *idmap, struct inode *dir,
                        struct dentry *dentry, umode_t mode, bool excl)
{
    return daxfs_create_inode_common(dir, dentry, mode | S_IFREG);
}

static struct dentry *daxfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
                                   struct dentry *dentry, umode_t mode)
{
    int err = daxfs_create_inode_common(dir, dentry, mode | S_IFDIR);
    return ERR_PTR(err);
}

static int daxfs_unlink(struct inode *dir, struct dentry *dentry)
{
    struct daxfs_sb_info *sbi = DAXFS_SB(dir->i_sb);
    struct daxfs_inode_info *ddi = DAXFS_I(dir);
    struct inode *inode = d_inode(dentry);
    struct daxfs_pool_dirent *pde;
    u64 dkey;

    if (!sbi->has_overlay)
        return -EROFS;

    dkey = daxfs_dirent_hash(ddi->daxfs_ino,
                              dentry->d_name.name, dentry->d_name.len);
    pde = daxfs_ovl_lookup(sbi, dkey, NULL);
    if (pde && pde->name_len == dentry->d_name.len &&
        memcmp(pde->name, dentry->d_name.name, dentry->d_name.len) == 0) {
        WRITE_ONCE(pde->tombstone, 1);
    }

    drop_nlink(inode);
    daxfs_inc_commit_seq(sbi->ovl_hdr);
    return 0;
}

static int daxfs_rmdir(struct inode *dir, struct dentry *dentry)
{
    return daxfs_unlink(dir, dentry);
}

static int daxfs_rename(struct mnt_idmap *idmap,
                        struct inode *old_dir, struct dentry *old_dentry,
                        struct inode *new_dir, struct dentry *new_dentry,
                        unsigned int flags)
{
    struct inode *inode;
    struct daxfs_sb_info *sbi;
    struct daxfs_inode_info *old_ddi, *new_ddi;
    struct daxfs_pool_dirent *pde;
    struct daxfs_pool_dirlist *dl;
    u64 dkey, de_pool_off, dl_off, dirlist_key;

    if (flags & ~RENAME_NOREPLACE)
        return -EINVAL;

    inode = d_inode(old_dentry);
    sbi = DAXFS_SB(old_dir->i_sb);
    old_ddi = DAXFS_I(old_dir);
    new_ddi = DAXFS_I(new_dir);

    if (!sbi->has_overlay)
        return -EROFS;

    /* Tombstone old entry */
    dkey = daxfs_dirent_hash(old_ddi->daxfs_ino,
                              old_dentry->d_name.name, old_dentry->d_name.len);
    pde = daxfs_ovl_lookup(sbi, dkey, NULL);
    if (pde)
        WRITE_ONCE(pde->tombstone, 1);

    /* Create new entry */
    de_pool_off = daxfs_ovl_pool_alloc(sbi, DAXFS_POOL_DIRENT_SIZE);
    if (!de_pool_off)
        return -ENOSPC;

    pde = daxfs_ovl_pool_ptr(sbi, de_pool_off);
    pde->hdr.type = DAXFS_POOL_TYPE_DIRENT;
    pde->hdr.next_free = 0;
    pde->ino = DAXFS_I(inode)->daxfs_ino;
    pde->parent_ino = new_ddi->daxfs_ino;
    pde->name_len = new_dentry->d_name.len;
    pde->file_type = S_ISDIR(inode->i_mode) ? 2 : 1;
    pde->tombstone = 0;
    pde->mode = inode->i_mode;
    memcpy(pde->name, new_dentry->d_name.name, new_dentry->d_name.len);
    pde->name[new_dentry->d_name.len] = 0;

    dkey = daxfs_dirent_hash(new_ddi->daxfs_ino,
                              new_dentry->d_name.name, new_dentry->d_name.len);
    daxfs_ovl_insert(sbi, dkey, de_pool_off);

    /* Add to new dir's dirlist */
    dirlist_key = DAXFS_DIRLIST_KEY(new_ddi->daxfs_ino);
    dl = daxfs_ovl_lookup(sbi, dirlist_key, NULL);
    if (dl) {
        pde->hdr.next_free = dl->first_dirent_off;
        smp_wmb();
        WRITE_ONCE(dl->first_dirent_off, de_pool_off);
    } else {
        dl_off = daxfs_ovl_pool_alloc(sbi, DAXFS_POOL_DIRLIST_SIZE);
        if (dl_off) {
            dl = daxfs_ovl_pool_ptr(sbi, dl_off);
            dl->hdr.type = DAXFS_POOL_TYPE_DIRLIST;
            dl->first_dirent_off = de_pool_off;
            daxfs_ovl_insert(sbi, dirlist_key, dl_off);
        }
    }

    daxfs_inc_commit_seq(sbi->ovl_hdr);
    return 0;
}

static const struct file_operations daxfs_dir_operations = {
    .iterate_shared = daxfs_readdir,
    .llseek         = generic_file_llseek,
};

static const struct inode_operations daxfs_dir_inode_operations_val = {
    .lookup  = daxfs_lookup,
    .create  = daxfs_create,
    .mkdir   = daxfs_mkdir,
    .unlink  = daxfs_unlink,
    .rmdir   = daxfs_rmdir,
    .rename  = daxfs_rename,
};

/* ================================================================
 * Symlink operations
 * ================================================================ */

static const char *daxfs_get_link(struct dentry *dentry, struct inode *inode,
                                   struct delayed_call *done)
{
    struct daxfs_sb_info *sbi;
    struct daxfs_inode_info *di;
    void *data;

    if (!inode)
        return ERR_PTR(-ECHILD);

    sbi = DAXFS_SB(inode->i_sb);
    di = DAXFS_I(inode);
    data = daxfs_get_data_page(sbi, di->daxfs_ino, 0);
    if (!data)
        return ERR_PTR(-EIO);

    return (const char *)data;
}

static const struct inode_operations daxfs_symlink_inode_operations_val = {
    .get_link = daxfs_get_link,
};

/* ================================================================
 * Address space operations (non-DAX fallback)
 * ================================================================ */

static int daxfs_read_folio(struct file *file, struct folio *folio)
{
    struct inode *inode = folio->mapping->host;
    struct daxfs_sb_info *sbi = DAXFS_SB(inode->i_sb);
    struct daxfs_inode_info *di = DAXFS_I(inode);
    void *data, *kaddr;
    pgoff_t index = folio_pgoff(folio);

    data = daxfs_get_data_page(sbi, di->daxfs_ino, index);

    kaddr = kmap_local_folio(folio, 0);
    if (data)
        memcpy(kaddr, data, DAXFS_BLOCK_SIZE);
    else
        memset(kaddr, 0, DAXFS_BLOCK_SIZE);
    kunmap_local(kaddr);

    folio_mark_uptodate(folio);
    folio_unlock(folio);
    return 0;
}

static const struct address_space_operations daxfs_aops_val = {
    .read_folio = daxfs_read_folio,
};

/* ================================================================
 * Superblock operations
 * ================================================================ */

static int daxfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
    struct daxfs_sb_info *sbi = DAXFS_SB(dentry->d_sb);

    buf->f_type = DAXFS_SUPER_MAGIC;
    buf->f_bsize = DAXFS_BLOCK_SIZE;
    buf->f_blocks = sbi->region_size / DAXFS_BLOCK_SIZE;
    buf->f_bfree = 0;
    buf->f_bavail = 0;
    buf->f_files = sbi->dsb ? sbi->dsb->inode_count : 0;
    buf->f_ffree = 0;
    buf->f_namelen = DAXFS_NAME_MAX;

    if (sbi->has_overlay) {
        u64 used = READ_ONCE(sbi->ovl_hdr->pool_alloc);
        u64 total = sbi->ovl_hdr->pool_size;
        buf->f_bfree = (total - used) / DAXFS_BLOCK_SIZE;
        buf->f_bavail = buf->f_bfree;
    }

    return 0;
}

static int daxfs_show_options(struct seq_file *m, struct dentry *root)
{
    struct daxfs_sb_info *sbi = DAXFS_SB(root->d_sb);

    if (sbi->region_phys)
        seq_printf(m, ",phys=0x%llx", (unsigned long long)sbi->region_phys);
    seq_printf(m, ",size=%zu", sbi->region_size);

    return 0;
}

static const struct super_operations daxfs_super_ops = {
    .alloc_inode    = daxfs_alloc_inode,
    .free_inode     = daxfs_free_inode,
    .statfs         = daxfs_statfs,
    .show_options   = daxfs_show_options,
};

/* ================================================================
 * Mount / fill_super
 * ================================================================ */

static int daxfs_validate(struct daxfs_sb_info *sbi)
{
    struct daxfs_super *dsb = sbi->dsb;
    u32 i;

    if (dsb->magic != DAXFS_SB_MAGIC) {
        pr_err("daxfs: bad magic: 0x%llx (expected 0x%llx)\n",
               (unsigned long long)dsb->magic, (unsigned long long)DAXFS_SB_MAGIC);
        return -EINVAL;
    }

    if (dsb->version != DAXFS_VERSION) {
        pr_err("daxfs: unsupported version: %u\n", dsb->version);
        return -EINVAL;
    }

    /* Validate inode table bounds */
    if (dsb->inode_table_off + (u64)dsb->inode_count * DAXFS_INODE_SIZE >
        sbi->region_size) {
        pr_err("daxfs: inode table exceeds region\n");
        return -EINVAL;
    }

    /* Validate overlay if present */
    if (dsb->overlay_off) {
        if (dsb->overlay_off + dsb->overlay_size > sbi->region_size) {
            pr_err("daxfs: overlay exceeds region\n");
            return -EINVAL;
        }
    }

    /* Validate base image inodes */
    if (sbi->inode_table) {
        for (i = 0; i < dsb->inode_count; i++) {
            struct daxfs_inode *di = &sbi->inode_table[i];
            if (di->ino != i) {
                pr_err("daxfs: inode %u has wrong ino %u\n", i, di->ino);
                return -EINVAL;
            }
        }
    }

    return 0;
}

static int daxfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
    struct daxfs_fs_context *ctx = fc->fs_private;
    struct daxfs_sb_info *sbi;
    struct inode *root_inode;
    struct daxfs_super *dsb;
    int ret;

    sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
    if (!sbi)
        return -ENOMEM;

    sb->s_fs_info = sbi;
    sb->s_magic = DAXFS_SUPER_MAGIC;
    sb->s_op = &daxfs_super_ops;
    sb->s_blocksize = DAXFS_BLOCK_SIZE;
    sb->s_blocksize_bits = 12;
    sb->s_maxbytes = MAX_LFS_FILESIZE;
    sb->s_time_gran = 1;

    atomic64_set(&sbi->read_ops, 0);
    atomic64_set(&sbi->write_ops, 0);
    atomic64_set(&sbi->cas_ops, 0);

    /* Map the DAX region */
    if (ctx->phys_addr && ctx->size) {
        sbi->region_phys = ctx->phys_addr;
        sbi->region_size = ctx->size;
        sbi->region = memremap(ctx->phys_addr, ctx->size, MEMREMAP_WB);
        if (!sbi->region) {
            pr_err("daxfs: memremap failed for phys=0x%llx size=%zu\n",
                   (unsigned long long)ctx->phys_addr, ctx->size);
            ret = -ENOMEM;
            goto err_free;
        }
    } else {
        pr_err("daxfs: phys= and size= mount options required\n");
        ret = -EINVAL;
        goto err_free;
    }

    /* Parse superblock */
    dsb = (struct daxfs_super *)sbi->region;
    sbi->dsb = dsb;

    ret = daxfs_validate(sbi);
    if (ret)
        goto err_unmap;

    sbi->mode = dsb->mode;
    sbi->root_ino = dsb->root_ino;

    /* Set up inode table */
    if (dsb->inode_table_off && dsb->inode_count) {
        sbi->inode_table = (struct daxfs_inode *)
            ((u8 *)sbi->region + dsb->inode_table_off);
    }

    /* Set up data area */
    if (dsb->data_area_off) {
        sbi->data_area = (u8 *)sbi->region + dsb->data_area_off;
        sbi->data_area_size = dsb->data_area_size;
    }

    /* Set up overlay */
    if (dsb->overlay_off) {
        sbi->ovl_hdr = (struct daxfs_ovl_header *)
            ((u8 *)sbi->region + dsb->overlay_off);

        if (sbi->ovl_hdr->magic != DAXFS_OVL_MAGIC) {
            pr_err("daxfs: bad overlay magic\n");
            ret = -EINVAL;
            goto err_unmap;
        }

        sbi->ovl_bucket_count = sbi->ovl_hdr->bucket_count;
        sbi->ovl_buckets = (struct daxfs_ovl_bucket *)
            ((u8 *)sbi->ovl_hdr + sizeof(struct daxfs_ovl_header));
        sbi->ovl_pool = (u8 *)sbi->ovl_hdr + sbi->ovl_hdr->pool_off;
        sbi->has_overlay = true;

        pr_info("daxfs: overlay: %u buckets, pool at +%llu, %llu/%llu used\n",
                sbi->ovl_bucket_count,
                (unsigned long long)sbi->ovl_hdr->pool_off,
                (unsigned long long)READ_ONCE(sbi->ovl_hdr->pool_alloc),
                (unsigned long long)sbi->ovl_hdr->pool_size);
    }

    /* Set up page cache */
    if (dsb->pcache_off) {
        sbi->pcache_hdr = (struct daxfs_pcache_header *)
            ((u8 *)sbi->region + dsb->pcache_off);

        if (sbi->pcache_hdr->magic != DAXFS_PCACHE_MAGIC) {
            pr_err("daxfs: bad pcache magic\n");
            ret = -EINVAL;
            goto err_unmap;
        }

        sbi->pcache_slot_count = sbi->pcache_hdr->slot_count;
        sbi->pcache_slots = (struct daxfs_pcache_slot *)
            ((u8 *)sbi->pcache_hdr + sbi->pcache_hdr->slots_off);
        sbi->pcache_data = (u8 *)sbi->pcache_hdr + sbi->pcache_hdr->data_off;
        sbi->has_pcache = true;

        pr_info("daxfs: pcache: %u slots\n", sbi->pcache_slot_count);
    }

    /* Create root inode */
    root_inode = daxfs_iget(sb, sbi->root_ino);
    if (IS_ERR(root_inode)) {
        ret = PTR_ERR(root_inode);
        goto err_unmap;
    }

    sb->s_root = d_make_root(root_inode);
    if (!sb->s_root) {
        ret = -ENOMEM;
        goto err_unmap;
    }

    pr_info("daxfs: mounted at phys=0x%llx size=%zu mode=%u root_ino=%u\n",
            (unsigned long long)sbi->region_phys, sbi->region_size,
            sbi->mode, sbi->root_ino);

    return 0;

err_unmap:
    if (sbi->region)
        memunmap(sbi->region);
err_free:
    kfree(sbi);
    sb->s_fs_info = NULL;
    return ret;
}

static void daxfs_kill_sb(struct super_block *sb)
{
    struct daxfs_sb_info *sbi = DAXFS_SB(sb);

    if (sbi) {
        pr_info("daxfs: unmounting, stats: reads=%lld writes=%lld cas=%lld\n",
                atomic64_read(&sbi->read_ops),
                atomic64_read(&sbi->write_ops),
                atomic64_read(&sbi->cas_ops));

        if (sbi->region)
            memunmap(sbi->region);
        kfree(sbi);
    }

    kill_litter_super(sb);
}

/* ================================================================
 * fs_context operations (modern mount API)
 * ================================================================ */

static int daxfs_parse_param(struct fs_context *fc,
                              struct fs_parameter *param)
{
    struct daxfs_fs_context *ctx = fc->fs_private;
    struct fs_parse_result result;
    int opt;

    opt = fs_parse(fc, daxfs_fs_parameters, param, &result);
    if (opt < 0)
        return opt;

    switch (opt) {
    case Opt_phys:
        ctx->phys_addr = result.uint_64;
        break;
    case Opt_size:
        ctx->size = result.uint_64;
        break;
    case Opt_validate:
        ctx->validate = true;
        break;
    case Opt_hostid:
        ctx->host_id = result.uint_64;
        break;
    default:
        return -EINVAL;
    }

    return 0;
}

static int daxfs_get_tree(struct fs_context *fc)
{
    return get_tree_nodev(fc, daxfs_fill_super);
}

static void daxfs_free_fc(struct fs_context *fc)
{
    kfree(fc->fs_private);
}

static const struct fs_context_operations daxfs_context_ops = {
    .parse_param = daxfs_parse_param,
    .get_tree    = daxfs_get_tree,
    .free        = daxfs_free_fc,
};

static int daxfs_init_fs_context(struct fs_context *fc)
{
    struct daxfs_fs_context *ctx;

    ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
    if (!ctx)
        return -ENOMEM;

    fc->fs_private = ctx;
    fc->ops = &daxfs_context_ops;
    return 0;
}

/* ================================================================
 * Module init / exit
 * ================================================================ */

static struct file_system_type daxfs_fs_type = {
    .owner              = THIS_MODULE,
    .name               = "daxfs",
    .init_fs_context    = daxfs_init_fs_context,
    .parameters         = daxfs_fs_parameters,
    .kill_sb            = daxfs_kill_sb,
    .fs_flags           = FS_USERNS_MOUNT,
};

static void daxfs_inode_init_once(void *obj)
{
    struct daxfs_inode_info *di = obj;
    inode_init_once(&di->vfs_inode);
}

static int __init daxfs_init(void)
{
    int ret;

    daxfs_inode_cachep = kmem_cache_create("daxfs_inode_cache",
        sizeof(struct daxfs_inode_info), 0,
        SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT,
        daxfs_inode_init_once);
    if (!daxfs_inode_cachep)
        return -ENOMEM;

    ret = register_filesystem(&daxfs_fs_type);
    if (ret) {
        kmem_cache_destroy(daxfs_inode_cachep);
        return ret;
    }

    pr_info("daxfs: module loaded (version %d)\n", DAXFS_VERSION);
    return 0;
}

static void __exit daxfs_exit(void)
{
    unregister_filesystem(&daxfs_fs_type);
    kmem_cache_destroy(daxfs_inode_cachep);
    pr_info("daxfs: module unloaded\n");
}

module_init(daxfs_init);
module_exit(daxfs_exit);
