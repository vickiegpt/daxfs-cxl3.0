/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DaxFS: A Lock-Free Shared Filesystem for CXL Disaggregated Memory
 *
 * On-disk/in-memory format definitions shared between kernel module,
 * mkdaxfs, and userspace tools.
 */
#ifndef _DAXFS_H
#define _DAXFS_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t  __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int64_t  __s64;
typedef __u8  __le8;
typedef __u16 __le16;
typedef __u32 __le32;
typedef __u64 __le64;
#endif

/* ---- Magic numbers and version ---- */
/* Use DAXFS_SB_MAGIC to avoid conflict with uapi/linux/magic.h DAXFS_MAGIC */
#define DAXFS_SB_MAGIC       0x44415846534653ULL  /* "DAXFSFS" */
#define DAXFS_SUPER_MAGIC    0x64617866           /* "daxf" for VFS */
#define DAXFS_VERSION        1
#define DAXFS_BLOCK_SIZE     4096
#define DAXFS_NAME_MAX       254

/* ---- Superblock (4 KB) ---- */
struct daxfs_super {
    __le64 magic;              /* DAXFS_SB_MAGIC */
    __le32 version;
    __le32 flags;
    __le64 total_size;         /* total region size in bytes */
    __le64 inode_table_off;    /* offset to inode table */
    __le32 inode_count;        /* number of inodes in base image */
    __le32 inode_size;         /* sizeof(daxfs_inode) = 64 */
    __le64 data_area_off;      /* offset to data area (base image) */
    __le64 data_area_size;
    __le64 overlay_off;        /* offset to hash overlay (0 = none) */
    __le64 overlay_size;
    __le64 pcache_off;         /* offset to page cache (0 = none) */
    __le64 pcache_size;
    __le32 overlay_buckets;    /* number of hash buckets */
    __le32 pcache_slots;       /* number of cache slots */
    __le64 backing_file_size;  /* backing file size (split mode) */
    __le32 mode;               /* 0=static, 1=split, 2=empty */
    __le32 root_ino;           /* root inode number */
    __le64 host_id;            /* this host's ID (for debugging) */
    __u8   uuid[16];           /* filesystem UUID */
    __u8   reserved[4096 - 128]; /* pad to 4KB */
} __attribute__((packed));

/* ---- Inode (64 bytes, fixed-size) ---- */
#define DAXFS_INODE_SIZE     64

struct daxfs_inode {
    __le32 ino;
    __le16 mode;               /* S_IFREG, S_IFDIR, S_IFLNK */
    __le16 nlink;
    __le32 uid;
    __le32 gid;
    __le64 size;               /* file size in bytes */
    __le64 data_off;           /* offset into data area (base image) */
    __le64 mtime_ns;           /* nanosecond timestamp */
    __le64 ctime_ns;
    __le32 dirent_count;       /* for directories: number of dirents */
    __le32 dirent_off_lo;      /* offset to dirent array (low 32 bits, relative to data_area) */
} __attribute__((packed));

/* ---- Directory entry (271 bytes, fixed-size in base image) ---- */
#define DAXFS_DIRENT_SIZE    271

struct daxfs_dirent {
    __le32 ino;                /* target inode number, 0 = unused */
    __le32 parent_ino;
    __u8   name_len;
    __u8   file_type;          /* DT_REG, DT_DIR, DT_LNK */
    __u8   flags;              /* bit 0: tombstone */
    __u8   reserved;
    __u8   name[254];          /* null-terminated, max 254 chars */
    __u8   padding[1];         /* align to 271 */
} __attribute__((packed));

/* ---- Hash Overlay ---- */
#define DAXFS_OVL_BUCKET_SIZE    16
#define DAXFS_OVL_STATE_FREE     0
#define DAXFS_OVL_STATE_USED     1

/* Key encoding */
#define DAXFS_KEY_PGOFF_BITS     20
#define DAXFS_KEY_PGOFF_MASK     ((1ULL << DAXFS_KEY_PGOFF_BITS) - 1)
#define DAXFS_KEY_INODE_SENTINEL 0xFFFFF   /* inode metadata */
#define DAXFS_KEY_DIRLIST_SENTINEL 0xFFFFE /* directory list head */

/* Encode a data page key: (ino << 20) | pgoff */
#define DAXFS_DATA_KEY(ino, pgoff) \
    (((__u64)(ino) << DAXFS_KEY_PGOFF_BITS) | ((pgoff) & DAXFS_KEY_PGOFF_MASK))
/* Encode an inode metadata key */
#define DAXFS_INODE_KEY(ino) \
    DAXFS_DATA_KEY(ino, DAXFS_KEY_INODE_SENTINEL)
/* Encode a directory list head key */
#define DAXFS_DIRLIST_KEY(ino) \
    DAXFS_DATA_KEY(ino, DAXFS_KEY_DIRLIST_SENTINEL)

struct daxfs_ovl_bucket {
    __le64 state_key;          /* bit 0: USED/FREE, bits 63:1: key */
    __le64 pool_off;           /* offset into overlay pool */
} __attribute__((packed));

/* Overlay header (at the start of the overlay region) */
struct daxfs_ovl_header {
    __le64 magic;              /* 0x4441584F564C4159 "DAXOVLAY" */
    __le32 bucket_count;
    __le32 flags;
    __le64 pool_off;           /* start of pool area, relative to overlay */
    __le64 pool_size;
    __le64 pool_alloc;         /* atomic bump pointer (bytes used) */
    __le64 free_list_inode;    /* head of inode free list */
    __le64 free_list_data;     /* head of data page free list */
    __le64 free_list_dirent;   /* head of dirent free list */
    __le64 free_list_dirlist;  /* head of dirlist free list */
    __le64 next_ino;           /* atomic: next inode number to allocate */
    __le64 commit_seq;         /* atomic: commit sequence counter */
    __le64 coord_lock;         /* atomic: coordination lock */
    __u8   reserved[4096 - 112]; /* pad header to 4KB */
} __attribute__((packed));

#define DAXFS_OVL_MAGIC  0x4441584F564C4159ULL

/* Overlay pool entry types */
#define DAXFS_POOL_TYPE_INODE    1
#define DAXFS_POOL_TYPE_DATA     2
#define DAXFS_POOL_TYPE_DIRENT   3
#define DAXFS_POOL_TYPE_DIRLIST  4

/* Pool entry header (8 bytes) */
struct daxfs_pool_entry_hdr {
    __le32 type;
    __le32 next_free;          /* offset to next free entry (free list) */
} __attribute__((packed));

/* Pool inode entry (40 bytes: 8 hdr + 32 data) */
struct daxfs_pool_inode {
    struct daxfs_pool_entry_hdr hdr;
    __le16 mode;
    __le16 nlink;
    __le32 uid;
    __le32 gid;
    __le32 reserved;
    __le64 size;               /* authoritative i_size for cross-host */
    __le64 mtime_ns;
} __attribute__((packed));

#define DAXFS_POOL_INODE_SIZE  40

/* Pool data entry (4104 bytes: 8 hdr + 4096 data) */
struct daxfs_pool_data {
    struct daxfs_pool_entry_hdr hdr;
    __u8   data[DAXFS_BLOCK_SIZE];
} __attribute__((packed));

#define DAXFS_POOL_DATA_SIZE   (8 + DAXFS_BLOCK_SIZE)

/* Pool dirent entry (280 bytes: 8 hdr + 272 data) */
struct daxfs_pool_dirent {
    struct daxfs_pool_entry_hdr hdr;
    __le32 ino;
    __le32 parent_ino;
    __u8   name_len;
    __u8   file_type;
    __u8   tombstone;
    __u8   reserved;
    __u8   name[254];
    __le16 mode;               /* cached mode for DT_xxx */
    __le16 pad;
} __attribute__((packed));

#define DAXFS_POOL_DIRENT_SIZE 280

/* Pool dirlist entry (24 bytes: 8 hdr + 16 data) */
struct daxfs_pool_dirlist {
    struct daxfs_pool_entry_hdr hdr;
    __le64 first_dirent_off;   /* offset to first dirent in chain */
    __le64 next_dirent_off;    /* for chaining dirents */
} __attribute__((packed));

#define DAXFS_POOL_DIRLIST_SIZE 24

/* ---- Shared Page Cache ---- */
#define DAXFS_PCACHE_STATE_FREE    0
#define DAXFS_PCACHE_STATE_PENDING 1
#define DAXFS_PCACHE_STATE_VALID   2

#define DAXFS_PCACHE_STATE_BITS    2
#define DAXFS_PCACHE_STATE_MASK    3ULL
#define DAXFS_PCACHE_REF_BITS      4
#define DAXFS_PCACHE_REF_SHIFT     2
#define DAXFS_PCACHE_REF_MASK      (0xFULL << DAXFS_PCACHE_REF_SHIFT)
#define DAXFS_PCACHE_TAG_SHIFT     6
#define DAXFS_PCACHE_TAG_MASK      (~0ULL << DAXFS_PCACHE_TAG_SHIFT)

/* Build a state_tag word */
#define DAXFS_PCACHE_PACK(tag, ref, state) \
    ((((__u64)(tag)) << DAXFS_PCACHE_TAG_SHIFT) | \
     (((__u64)(ref) & 0xF) << DAXFS_PCACHE_REF_SHIFT) | \
     ((__u64)(state) & DAXFS_PCACHE_STATE_MASK))

/* Extract fields */
#define DAXFS_PCACHE_GET_STATE(v)  ((v) & DAXFS_PCACHE_STATE_MASK)
#define DAXFS_PCACHE_GET_REF(v)    (((v) >> DAXFS_PCACHE_REF_SHIFT) & 0xF)
#define DAXFS_PCACHE_GET_TAG(v)    ((v) >> DAXFS_PCACHE_TAG_SHIFT)

struct daxfs_pcache_slot {
    __le64 state_tag;          /* bits[1:0]=state, [5:2]=refcount, [63:6]=tag */
    __le32 ref_bit;            /* clock: recently used */
    __le32 reserved;
} __attribute__((packed));

#define DAXFS_PCACHE_SLOT_SIZE  16

/* Page cache header */
struct daxfs_pcache_header {
    __le64 magic;              /* 0x4441585043414348 "DAXPCACH" */
    __le32 slot_count;
    __le32 probe_length;       /* max probe distance (default 8) */
    __le64 evict_hand;         /* atomic: clock hand position */
    __le64 pending_count;      /* atomic: pending fill count */
    __le64 slots_off;          /* offset to slot metadata array */
    __le64 data_off;           /* offset to slot data area */
    __u8   reserved[4096 - 56];
} __attribute__((packed));

#define DAXFS_PCACHE_MAGIC  0x4441585043414348ULL
#define DAXFS_PCACHE_DEFAULT_PROBE  8

/* ---- IOCTLs ---- */
#define DAXFS_IOC_MAGIC  0xDA

struct daxfs_gpu_info {
    __u64 region_phys_addr;    /* physical address of DAX region */
    __u64 region_size;         /* total region size */
    __u64 overlay_off;         /* overlay offset from region start */
    __u64 pcache_off;          /* page cache offset from region start */
    __u64 coord_lock_off;      /* coordination lock offset */
    __u64 commit_seq_off;      /* commit sequence counter offset */
    __u64 pcache_slots_off;    /* page cache slot metadata offset */
    __u64 pcache_data_off;     /* page cache data area offset */
    __u32 pcache_slot_count;
    __u32 overlay_bucket_count;
};

#define DAXFS_IOC_GET_GPU_INFO   _IOR(DAXFS_IOC_MAGIC, 1, struct daxfs_gpu_info)
#define DAXFS_IOC_GET_DMABUF     _IOR(DAXFS_IOC_MAGIC, 2, int)
#define DAXFS_IOC_SYNC_OVERLAY   _IO(DAXFS_IOC_MAGIC, 3)

/* ---- FNV-1a hash for directory entry keys ---- */
#define DAXFS_FNV_OFFSET  0xcbf29ce484222325ULL
#define DAXFS_FNV_PRIME   0x100000001b3ULL

static inline __u64 daxfs_fnv1a(const void *data, unsigned int len)
{
    const __u8 *p = (const __u8 *)data;
    __u64 hash = DAXFS_FNV_OFFSET;
    unsigned int i;
    for (i = 0; i < len; i++) {
        hash ^= p[i];
        hash *= DAXFS_FNV_PRIME;
    }
    return hash;
}

/* Hash a directory entry: FNV-1a(parent_ino, name) */
static inline __u64 daxfs_dirent_hash(__u32 parent_ino, const char *name,
                                       unsigned int name_len)
{
    __u64 hash = DAXFS_FNV_OFFSET;
    const __u8 *p;
    unsigned int i;

    /* Hash the parent ino */
    p = (const __u8 *)&parent_ino;
    for (i = 0; i < sizeof(parent_ino); i++) {
        hash ^= p[i];
        hash *= DAXFS_FNV_PRIME;
    }
    /* Hash the name */
    p = (const __u8 *)name;
    for (i = 0; i < name_len; i++) {
        hash ^= p[i];
        hash *= DAXFS_FNV_PRIME;
    }
    /* Fit in 63 bits (bit 0 reserved for USED flag) */
    return hash >> 1;
}

#endif /* _DAXFS_H */
