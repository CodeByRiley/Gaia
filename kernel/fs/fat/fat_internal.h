/* FAT-private layouts and shared helpers. Kernel callers use the VFS. */
#ifndef FS_FAT_INTERNAL_H
#define FS_FAT_INTERNAL_H

#include "fat.h"
#include <drivers/storage/block.h>
#include <utilities/types.h>

/* Private directory-entry flags. */
#define FAT_ATTR_LFN 0x0F
#define FAT_CASE_BASE_LOWER 0x08
#define FAT_CASE_EXT_LOWER 0x10
#define FAT_LFN_CHARS_PER_SLOT 13
#define FAT_LFN_MAX_SLOTS ((FAT_LFN_MAX + FAT_LFN_CHARS_PER_SLOT - 1) / FAT_LFN_CHARS_PER_SLOT)
#define FAT_LFN_BUFFER (FAT_LFN_MAX_SLOTS * FAT_LFN_CHARS_PER_SLOT + 1)
#define FAT_MAX_ENTRY_SLOTS (FAT_LFN_MAX_SLOTS + 1)
#define FAT_ENTRY_SIZE 32u

/* On-disk 32-byte directory entry. */
struct PACKED dir_entry {
  char name[8];
  char ext[3];
  u8 attr;
  u8 nt_case;
  u8 create_time_tenth;
  u16 create_time;
  u16 create_date;
  u16 access_date;
  u16 first_cluster_high;
  u16 write_time;
  u16 write_date;
  u16 first_cluster_low;
  u32 size;
};
_Static_assert(sizeof(struct dir_entry) == 32, "FAT directory entries must be 32 bytes");

/* Long-filename accumulator. */
struct lfn_state {
  char name[FAT_LFN_BUFFER];
  u32 length;
  u32 start_index;
  u8 checksum;
  u8 expect;
  u8 valid;
};

/* Mounted FAT format. */
enum fat_type {
  FAT_TYPE_NONE = 0,
  FAT_TYPE_16   = 16,
  FAT_TYPE_32   = 32,
};

/* Directory location within the volume. */
struct fat_dir {
  u32 first_cluster;
  int is_root;
};

/* Backend-private result returned by directory lookup and creation. `offset`
 * is the volume byte offset of the short entry: the file's identity, and
 * where its size and first cluster are rewritten. */
struct found_entry {
  u32 first_cluster;
  u64 size;
  u8 attr;
  u32 index;
  u32 index_end;
  u64 offset;
};

/* --- Sector cache --------------------------------------------------------
 *
 * Metadata (FAT entries, directory entries) is read and written in pieces far
 * smaller than a device sector, so it goes through a small per-volume cache
 * of aligned FAT_CACHE_CHUNK-byte windows. Bulk file data that covers whole
 * device sectors bypasses it. The cache is write-through: a write reaches the
 * device before it returns, so the cache never holds data the disk lacks and
 * eviction never writes. Its size is fixed at mount, independent of the
 * volume's. */
#define FAT_CACHE_CHUNK 4096u
#define FAT_CACHE_ENTRIES 16u

struct fat_cache_entry {
  u64 chunk;   /* chunk index: volume offset / FAT_CACHE_CHUNK */
  u32 stamp;   /* last use, for LRU eviction */
  u32 sectors; /* device sectors held; short only for the volume's last chunk */
  int valid;
  u8 *data;
};

/* Where a recent transfer left a file in its cluster chain. The VFS rebuilds
 * a fat_file for every read, and seeking walks the chain from its first
 * cluster: without this, reading a file sequentially costs O(n^2) FAT
 * lookups, and once the FAT outgrows the sector cache every read() streams
 * it from the device again (a 1.5 GiB file off a CD read the FAT for ~20 GB).
 * fat_seek resumes from the nearest hint at or before its target instead.
 * Keyed by directory entry and first cluster; any FAT entry write (fat_set)
 * empties the table, so a hint never names a cluster the chain has lost. */
#define FAT_CHAIN_HINTS 8u

struct fat_chain_hint {
  u64 dir_offset;    /* the file's directory entry; 0 when the slot is empty */
  u32 first_cluster; /* the chain the hint belongs to */
  u32 index;         /* cluster number within the chain, from 0 */
  u32 cluster;       /* the cluster at that index */
  u32 stamp;         /* last use, for LRU replacement */
};

/* Memory-backed device for a volume that already sits in RAM (a Multiboot
 * module, a test image). The bytes stay the caller's; nothing is copied. */
struct fat_memory_device {
  u8 *base;
  u64 size;
  struct fat_volume *volume; /* for the legacy per-sector write hook */
};

/* One mounted FAT volume: geometry, transport and cache. Each mount, and the
 * legacy facade, owns one, so mounts never share mutable state. */
struct fat_volume {
  struct block_device device; /* Borrowed transport context. */
  u64 device_bytes;
  u16 bytes_per_sector;
  u8 sectors_per_cluster, fat_count;
  u32 total_sectors;
  u32 sectors_per_fat, fat_start_sector, root_start_sector, data_start_sector;
  u16 root_entries;
  u32 root_cluster, cluster_limit;
  enum fat_type type;
  /* Next cluster the allocator tries first. A hint, never trusted. */
  u32 alloc_hint;
  /* Free clusters, or -1 until statfs first counts them. */
  i64 free_clusters;
  u16 fs_info_sector; /* FAT32 FSInfo sector, 0 if absent */
  int fsinfo_dirty;   /* allocation changed since FSInfo was written */
  /* Set when a device write failed. Mutations are refused until a sync has
   * reported it, as ext2 refuses them until its dirty blocks are retried. */
  int io_failed;
  u32 clock;
  struct fat_cache_entry cache[FAT_CACHE_ENTRIES];
  u8 *cache_memory;
  struct fat_chain_hint hints[FAT_CHAIN_HINTS];
  u32 hint_clock;
  struct fat_memory_device *memory; /* owned, for RAM-image volumes only */
  fat_sector_writer write_hook;     /* legacy test hook, FAT-sector LBAs */
};

/* Volume lifetime (fat_block.c). Open returns 0 or a negative errno: EIO for
 * an unreadable device, ENOMEM for no cache memory, EINVAL for anything that
 * is not a FAT16/32 volume. Close accepts a partially opened volume. */
int fat_volume_open(const struct block_device *device, struct fat_volume **out);
int fat_volume_open_image(void *image, usize size, struct fat_volume **out);
void fat_volume_close(struct fat_volume *volume);
int fat_volume_sync(struct fat_volume *volume);

/* Bounded byte I/O on the volume. 0 or -1; a failed write marks the volume. */
int fat_io_read(struct fat_volume *volume, u64 offset, void *buffer, usize length);
int fat_io_write(struct fat_volume *volume, u64 offset, const void *buffer, usize length);
int fat_io_zero(struct fat_volume *volume, u64 offset, usize length);
/* Pointer to one cached chunk, valid until the next cache operation. */
const u8 *fat_cache_chunk(struct fat_volume *volume, u64 chunk);

/* Geometry parsing (fat_mount.c): fills `volume` from a boot sector. */
int fat_parse_geometry(struct fat_volume *volume, const u8 *boot, u64 device_bytes);

/* Component operations shared by the VFS and legacy FAT test facade. */
int fat_create_at(struct fat_volume *v, struct fat_dir parent, const char *name,
                  struct found_entry *out);
int fat_mkdir_at(struct fat_volume *v, struct fat_dir parent, const char *name);
int fat_remove_at(struct fat_volume *v, struct fat_dir parent, const char *name, int is_directory);
int fat_file_from_entry(struct fat_volume *v, u64 entry_offset, struct fat_file *file);

/* Cluster and volume helpers shared by the format backends. */
u32 cluster_bytes(const struct fat_volume *v);
u64 sector_offset(const struct fat_volume *v, u32 lba);
u64 cluster_offset(const struct fat_volume *v, u32 cluster);
int cluster_is_valid(const struct fat_volume *v, u32 cluster);
u32 cluster_eoc(const struct fat_volume *v);
int cluster_is_eoc(const struct fat_volume *v, u32 value);
int fat_get(struct fat_volume *v, u32 cluster, u32 *value);
int fat_set(struct fat_volume *v, u32 cluster, u32 value);
/* Record where `file` stands in its chain, for a later fat_seek. */
void fat_chain_remember(const struct fat_file *file);
int next_cluster(struct fat_volume *v, u32 cluster, u32 *next);
struct fat_dir root_directory(const struct fat_volume *v);
int dir_is_fixed_root(const struct fat_volume *v, struct fat_dir dir);
int fat_count_free(struct fat_volume *v, u64 *free_out);
int fat_write_fsinfo(struct fat_volume *v);

/* Shared directory and allocation primitives for both FAT layouts. */
u32 fat_impl_alloc_cluster(struct fat_volume *v, int zero);
int fat_impl_free_chain(struct fat_volume *v, u32 first);
int fat_impl_find_entry(struct fat_volume *v, struct fat_dir dir, const char *name,
                        struct found_entry *out);
int fat_impl_create_entry(struct fat_volume *v, struct fat_dir parent, const char *name, u8 attr,
                          u32 cluster, struct found_entry *out);
int fat_impl_erase_entry(struct fat_volume *v, struct fat_dir dir, struct found_entry *entry);
int fat_impl_init_dir_cluster(struct fat_volume *v, u32 cluster, struct fat_dir parent);
int fat_impl_dir_is_empty(struct fat_volume *v, u32 cluster);
int fat_impl_read_dir(struct fat_volume *v, struct fat_dir dir, u32 *index, char *buffer,
                      usize length);
long fat_impl_read_dir_one(struct fat_volume *v, struct fat_dir dir, u32 *index, char *buffer,
                           usize length, int *is_dir, u64 *offset_out);
int fat_entry_load(struct fat_volume *v, u64 offset, struct dir_entry *out);
int fat_entry_store(struct fat_volume *v, u64 offset, const struct dir_entry *entry);
u32 fat_impl_entry_get_cluster(const struct fat_volume *v, const struct dir_entry *entry);
void fat_impl_entry_set_cluster(const struct fat_volume *v, struct dir_entry *entry, u32 cluster);
void fat_impl_set_timestamp(struct dir_entry *entry);

/* Shared VFAT name codec; collision scanning remains in the directory engine. */
u8 lfn_checksum(const char *name);
void lfn_reset(struct lfn_state *state);
void lfn_feed(struct lfn_state *state, const struct dir_entry *entry, u32 index);
const char *lfn_take(struct lfn_state *state, const struct dir_entry *entry);
void write_lfn_slot(struct dir_entry *slot, const char *name, u32 length, u8 seq, int last,
                    u8 checksum);
int short_name_exact(const char *name, u32 length, char out[11], u8 *nt_case);
int short_name_alias(struct fat_volume *v, struct fat_dir dir, const char *name, u32 length,
                     char out[11]);
u32 entry_short_name(const struct dir_entry *entry, char *out);
int short_name_taken(struct fat_volume *v, struct fat_dir dir, const char name[11]);

/* Split between fat_vfs.c (VFS objects) and fat_block.c (transport).
 *
 * fat_vfs_mount_image is the RAM-image VFS `mount` hook and fat_mount_block
 * the device `attach` hook. Both build a volume the superblock owns. */
struct vfs_superblock;
int fat_vfs_mount_image(struct vfs_superblock *super, void *image, usize size);
int fat_mount_block(struct vfs_superblock *super, void *context);
int fat_vfs_publish(struct vfs_superblock *super, struct fat_volume *volume);
int fat_block_sync(struct vfs_superblock *super);
#endif
