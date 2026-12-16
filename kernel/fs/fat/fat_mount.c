/* Volume geometry, FAT table access and cluster allocation. Every access goes
 * through the volume's bounded byte I/O (fat_block.c); nothing here assumes
 * the volume, or even its FAT, is resident. */
#include "fat_internal.h"
#include <utilities/string.h>

#include <fs/probe.h>
#include <utilities/log.h>

/* BIOS parameter block shared by FAT16 and FAT32. */
struct PACKED bpb {
  u8 jmp[3];
  char oem[8];
  u16 bytes_per_sector;
  u8 sectors_per_cluster;
  u16 reserved_sectors;
  u8 num_fats;
  u16 root_entries;
  u16 total_sectors_16;
  u8 media;
  u16 sectors_per_fat_16;
  u16 sectors_per_track;
  u16 heads;
  u32 hidden_sectors;
  u32 total_sectors_32;
  u32 sectors_per_fat_32;
  u16 ext_flags;
  u16 fs_version;
  u32 root_cluster;
  u16 fs_info_sector;
  u16 backup_boot_sector;
};
_Static_assert(sizeof(struct bpb) == 52, "BPB layout must match on-disk");

/* Cluster helpers shared by both formats. */
u32 cluster_bytes(const struct fat_volume *v) {
  return (u32)v->sectors_per_cluster * v->bytes_per_sector;
}

u64 sector_offset(const struct fat_volume *v, u32 lba) { return (u64)lba * v->bytes_per_sector; }

int cluster_is_valid(const struct fat_volume *v, u32 cluster) {
  return cluster >= 2 && cluster < v->cluster_limit;
}

u64 cluster_offset(const struct fat_volume *v, u32 cluster) {
  return sector_offset(v, v->data_start_sector) + (u64)(cluster - 2) * cluster_bytes(v);
}

u32 cluster_eoc(const struct fat_volume *v) {
  return v->type == FAT_TYPE_32 ? 0x0FFFFFFFu : 0xFFFFu;
}

int cluster_is_eoc(const struct fat_volume *v, u32 value) {
  return v->type == FAT_TYPE_32 ? value >= 0x0FFFFFF8u : value >= 0xFFF8u;
}

static int fsinfo_store(struct fat_volume *v, u32 count, u32 hint);
static u32 read_le32(const u8 *bytes);

static u32 entry_width(const struct fat_volume *v) { return v->type == FAT_TYPE_32 ? 4u : 2u; }

static u64 fat_entry_offset(const struct fat_volume *v, u32 copy, u32 cluster) {
  return sector_offset(v, v->fat_start_sector + copy * v->sectors_per_fat) +
         (u64)cluster * entry_width(v);
}

static u32 decode(const struct fat_volume *v, const u8 *bytes) {
  if (v->type == FAT_TYPE_32)
    return ((u32)bytes[0] | ((u32)bytes[1] << 8) | ((u32)bytes[2] << 16) | ((u32)bytes[3] << 24)) &
           0x0FFFFFFFu;
  return (u32)bytes[0] | ((u32)bytes[1] << 8);
}

/* FAT32 entries keep their top four bits; the rest of the entry is ours. */
static u32 raw_entry(const u8 *bytes, u32 width) {
  u32 value = 0;
  for (u32 i = 0; i < width; i++)
    value |= (u32)bytes[i] << (8 * i);
  return value;
}

int fat_get(struct fat_volume *v, u32 cluster, u32 *value) {
  u8 bytes[4];
  if (cluster >= v->cluster_limit ||
      fat_io_read(v, fat_entry_offset(v, 0, cluster), bytes, entry_width(v)) != 0)
    return -1;
  *value = decode(v, bytes);
  return 0;
}

/* Write one entry into every FAT copy. The free count, once known, follows
 * the first copy's transitions between free and used. */
int fat_set(struct fat_volume *v, u32 cluster, u32 value) {
  if (cluster >= v->cluster_limit)
    return -1;
  /* Some chain is changing: no remembered position can be trusted. */
  memset(v->hints, 0, sizeof(v->hints));
  u32 width = entry_width(v);
  for (u32 copy = 0; copy < v->fat_count; copy++) {
    u64 at = fat_entry_offset(v, copy, cluster);
    u8 bytes[4];
    if (fat_io_read(v, at, bytes, width) != 0)
      return -1;
    u32 old  = raw_entry(bytes, width);
    u32 next = v->type == FAT_TYPE_32 ? (old & 0xF0000000u) | (value & 0x0FFFFFFFu)
                                      : (value & 0xFFFFu);
    for (u32 i = 0; i < width; i++)
      bytes[i] = (u8)(next >> (8 * i));
    if (fat_io_write(v, at, bytes, width) != 0)
      return -1;
    u32 was_free = v->type == FAT_TYPE_32 ? !(old & 0x0FFFFFFFu) : !old;
    if (copy == 0 && was_free != !value) {
      if (v->free_clusters >= 0)
        v->free_clusters += value ? -1 : 1;
      if (!v->fsinfo_dirty && fsinfo_store(v, 0xFFFFFFFFu, 0xFFFFFFFFu) != 0)
        return -1;
      v->fsinfo_dirty = 1;
    }
  }
  return 0;
}

static u16 read_le16(const u8 *bytes) { return (u16)bytes[0] | ((u16)bytes[1] << 8); }

static u32 read_le32(const u8 *bytes) {
  return (u32)bytes[0] | ((u32)bytes[1] << 8) | ((u32)bytes[2] << 16) | ((u32)bytes[3] << 24);
}

usize fat_volume_size(const void *boot_sector, u32 *bytes_per_sector_out) {
  if (bytes_per_sector_out)
    *bytes_per_sector_out = 0;
  if (!boot_sector)
    return 0;

  /* exFAT has a different boot layout and must not be treated as FAT32. */
  if (fs_probe_is_exfat(boot_sector, FS_BOOT_SECTOR_SIZE))
    return 0;

  const u8 *boot = boot_sector;

  u32 bytes_per_sector = read_le16(boot + 11);
  u32 total_sectors    = read_le16(boot + 19);
  if (!total_sectors)
    total_sectors = read_le32(boot + 32);
  if (bytes_per_sector < 512 || bytes_per_sector > 4096 ||
      (bytes_per_sector & (bytes_per_sector - 1)) != 0 || !total_sectors)
    return 0;

  if (bytes_per_sector_out)
    *bytes_per_sector_out = bytes_per_sector;
  return (usize)total_sectors * bytes_per_sector;
}

int next_cluster(struct fat_volume *v, u32 cluster, u32 *next) {
  if (!cluster_is_valid(v, cluster))
    return -1;
  u32 value;
  if (fat_get(v, cluster, &value) != 0)
    return -1;
  if (cluster_is_eoc(v, value))
    return 1;
  if (!cluster_is_valid(v, value))
    return -1;
  *next = value;
  return 0;
}

struct fat_dir root_directory(const struct fat_volume *v) {
  struct fat_dir dir = {.is_root = 1, .first_cluster = 0};
  if (v->type != FAT_TYPE_16)
    dir.first_cluster = v->root_cluster;
  return dir;
}

int dir_is_fixed_root(const struct fat_volume *v, struct fat_dir dir) {
  return dir.is_root && v->type == FAT_TYPE_16;
}

int fat_parse_geometry(struct fat_volume *v, const u8 *image, u64 device_bytes) {
  if (!v || !image)
    return -1;

  const struct bpb *b = (const struct bpb *)image;
  u32 total_sectors   = b->total_sectors_16 ? b->total_sectors_16 : b->total_sectors_32;
  u32 fat_sectors     = b->sectors_per_fat_16 ? b->sectors_per_fat_16 : b->sectors_per_fat_32;

  if (b->bytes_per_sector < 512 || b->bytes_per_sector > 4096 ||
      (b->bytes_per_sector & (b->bytes_per_sector - 1)) != 0 || b->sectors_per_cluster == 0 ||
      (b->sectors_per_cluster & (b->sectors_per_cluster - 1)) != 0 || b->reserved_sectors == 0 ||
      b->num_fats == 0 || fat_sectors == 0 || total_sectors == 0 ||
      (u64)total_sectors * b->bytes_per_sector > device_bytes)
    return -1;

  u32 root_sectors = ((u32)b->root_entries * 32 + b->bytes_per_sector - 1) / b->bytes_per_sector;
  u64 fat_start    = b->reserved_sectors;
  u64 root_start   = fat_start + (u64)b->num_fats * fat_sectors;
  u64 data_start   = root_start + root_sectors;
  if (data_start >= total_sectors)
    return -1;

  u32 data_clusters = (u32)((total_sectors - data_start) / b->sectors_per_cluster);

  enum fat_type type;
  if (data_clusters < 4085)
    return -1;
  else if (data_clusters < 65525)
    type = FAT_TYPE_16;
  else
    type = FAT_TYPE_32;

  u32 entry_bytes = type == FAT_TYPE_32 ? 4 : 2;
  u64 fat_entries = (u64)fat_sectors * b->bytes_per_sector / entry_bytes;
  u64 limit       = (u64)data_clusters + 2;
  if (limit > fat_entries)
    limit = fat_entries;
  if (limit <= 2)
    return -1;
  if (type == FAT_TYPE_16 && limit >= 0xFFF0)
    return -1;
  if (type == FAT_TYPE_32 && limit > 0x0FFFFFF0u)
    return -1;

  if (type == FAT_TYPE_16) {
    if (b->root_entries == 0 || root_sectors == 0)
      return -1;
  } else {
    if (b->root_entries != 0 || root_sectors != 0)
      return -1;
    if (b->root_cluster < 2 || b->root_cluster >= limit)
      return -1;
  }

  v->bytes_per_sector    = b->bytes_per_sector;
  v->sectors_per_cluster = b->sectors_per_cluster;
  v->fat_count           = b->num_fats;
  v->total_sectors       = total_sectors;
  v->sectors_per_fat     = fat_sectors;
  v->fat_start_sector    = (u32)fat_start;
  v->root_start_sector   = (u32)root_start;
  v->data_start_sector   = (u32)data_start;
  v->root_entries        = b->root_entries;
  v->type                = type;
  v->cluster_limit       = (u32)limit;
  v->root_cluster        = type == FAT_TYPE_32 ? b->root_cluster : 0;
  v->fs_info_sector      = type == FAT_TYPE_32 && b->fs_info_sector &&
                              b->fs_info_sector < b->reserved_sectors
                                  ? b->fs_info_sector
                                  : 0;

  log_write_fmt(FILESYS,
                LOG_INFO,
                "FAT: FAT%u, %u-byte sectors, %u sectors/cluster, %u clusters",
                (unsigned)type,
                (unsigned)v->bytes_per_sector,
                (unsigned)v->sectors_per_cluster,
                (unsigned)v->cluster_limit);
  return 0;
}

/* Scan FAT entries [from, to) a cached chunk at a time, for the first free
 * one (find) or for how many are free (count). 0 found/done, 1 none, -1 I/O. */
static int scan_free(struct fat_volume *v, u32 from, u32 to, u32 *found, u64 *count) {
  u32 width = entry_width(v);
  for (u32 cluster = from; cluster < to;) {
    u64 at          = fat_entry_offset(v, 0, cluster);
    const u8 *chunk = fat_cache_chunk(v, at / FAT_CACHE_CHUNK);
    if (!chunk)
      return -1;
    u32 in = (u32)(at % FAT_CACHE_CHUNK);
    for (; in + width <= FAT_CACHE_CHUNK && cluster < to; in += width, cluster++) {
      if (decode(v, chunk + in))
        continue;
      if (count) {
        ++*count;
      } else {
        *found = cluster;
        return 0;
      }
    }
  }
  return count ? 0 : 1;
}

int fat_count_free(struct fat_volume *v, u64 *free_out) {
  if (v->free_clusters < 0) {
    u64 count = 0;
    if (scan_free(v, 2, v->cluster_limit, 0, &count) != 0)
      return -1;
    v->free_clusters = (i64)count;
  }
  *free_out = (u64)v->free_clusters;
  return 0;
}

/* Allocate one cluster, marked end-of-chain. The search starts where the
 * last one ended rather than at cluster 2, so filling a large volume does not
 * rescan its whole FAT per cluster. A directory cluster is zeroed BEFORE the
 * FAT claims it: freed clusters can hold old entries that must not come back,
 * and a failed clear then leaves nothing half-allocated. File data is not
 * cleared; reads stop at the file size and gaps are written as zeroes. */
u32 fat_impl_alloc_cluster(struct fat_volume *v, int zero) {
  u32 hint = cluster_is_valid(v, v->alloc_hint) ? v->alloc_hint : 2;
  u32 cluster;
  int status = scan_free(v, hint, v->cluster_limit, &cluster, 0);
  if (status == 1 && hint > 2)
    status = scan_free(v, 2, hint, &cluster, 0);
  if (status != 0)
    return 0;
  if (zero && fat_io_zero(v, cluster_offset(v, cluster), cluster_bytes(v)) != 0)
    return 0;
  if (fat_set(v, cluster, cluster_eoc(v)) != 0)
    return 0;
  v->alloc_hint = cluster + 1;
  return cluster;
}

int fat_impl_free_chain(struct fat_volume *v, u32 first) {
  u32 current = first;
  u32 visited = 0;
  while (cluster_is_valid(v, current) && visited++ < v->cluster_limit) {
    u32 next;
    if (fat_get(v, current, &next) != 0 || fat_set(v, current, 0) != 0)
      return -1;
    if (current < v->alloc_hint)
      v->alloc_hint = current;
    if (cluster_is_eoc(v, next) || !cluster_is_valid(v, next))
      break;
    current = next;
  }
  return 0;
}

/* FAT32's FSInfo sector carries a free-cluster count and a next-free hint.
 * Both are only hints, but fsck reports a stale count. The first allocation
 * change after a sync marks them unknown (0xFFFFFFFF), so a machine that dies
 * before the next sync leaves a volume fsck accepts; the sync then writes the
 * exact count if statfs has counted. That costs one small write per sync
 * cycle. A sector without both signatures is never touched. */
static int fsinfo_store(struct fat_volume *v, u32 count, u32 hint) {
  if (!v->fs_info_sector)
    return 0;
  u64 base = sector_offset(v, v->fs_info_sector);
  u8 lead[4], tail[12];
  if (fat_io_read(v, base, lead, sizeof(lead)) || fat_io_read(v, base + 484, tail, sizeof(tail)))
    return -1;
  if (read_le32(lead) != 0x41615252u || read_le32(tail) != 0x61417272u) {
    v->fs_info_sector = 0;
    return 0;
  }
  for (u32 i = 0; i < 4; i++) {
    tail[4 + i] = (u8)(count >> (8 * i));
    tail[8 + i] = (u8)(hint >> (8 * i));
  }
  return fat_io_write(v, base + 488, tail + 4, 8);
}

int fat_write_fsinfo(struct fat_volume *v) {
  if (!v->fsinfo_dirty)
    return 0;
  u32 count = v->free_clusters >= 0 ? (u32)v->free_clusters : 0xFFFFFFFFu;
  u32 hint  = cluster_is_valid(v, v->alloc_hint) ? v->alloc_hint : 0xFFFFFFFFu;
  if (fsinfo_store(v, count, hint) != 0)
    return -1;
  v->fsinfo_dirty = 0;
  return 0;
}
