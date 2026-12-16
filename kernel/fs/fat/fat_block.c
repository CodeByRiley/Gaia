/* kernel/fs/fat/fat_block.c , FAT volumes over struct block_device.
 *
 * Every FAT volume, on a disk or in RAM, is reached through the block layer
 * (drivers/storage/block.h), the way ext2 reaches its devices. Nothing here
 * knows about DMA, controller ports or which transport it is talking to, and
 * nothing holds the volume in memory: the FAT engine asks for byte ranges and
 * this file turns them into bounded sector transfers.
 *
 * A volume that already sits in RAM , the Multiboot root module, a host test
 * image , is wrapped in a memory-backed block device over the caller's bytes,
 * so it runs the same code without being copied.
 *
 * Caching. FAT and directory entries are tiny and are touched over and over,
 * so they go through FAT_CACHE_ENTRIES aligned FAT_CACHE_CHUNK windows per
 * volume, evicted least recently used. Anything covering whole device sectors
 * that is not already cached , file data, almost always , is transferred
 * directly between the device and the caller's buffer. Writes are
 * write-through, matching FAT's persistence model before this file existed:
 * the device has the data before the call returns, so the cache is never
 * ahead of the disk and evicting an entry costs nothing. The memory the cache
 * uses is fixed when the volume opens and does not depend on the volume's
 * size.
 *
 * Failure. A refused write invalidates any cached copy (the disk may hold
 * either version now), marks the volume, and fails the operation. Further
 * writes are refused until fat_volume_sync has reported the failure to
 * somebody, which is how ext2 treats a failed writeback too.
 */
#include <drivers/storage/block.h>
#include <fs/fat/fat.h>
#include <fs/fat/fat_internal.h>
#include <fs/fat/fat_vfs.h>
#include <fs/vfs/vfs.h>
#include <memory/heap.h>
#include <utilities/errno.h>
#include <utilities/log.h>
#include <utilities/string.h>

#define CHUNK_SECTORS (FAT_CACHE_CHUNK / BLOCK_SECTOR_SIZE)
/* Most sectors moved by one direct transfer. The block layer bounces through
 * one frame anyway, so this bounds a single request, not a DMA buffer. */
#define DIRECT_MAX_SECTORS 128u

_Static_assert(FAT_CACHE_CHUNK % BLOCK_SECTOR_SIZE == 0, "cache chunks hold whole sectors");
_Static_assert(FAT_CACHE_CHUNK >= 4096, "a chunk must hold the largest FAT sector");

/* --- Cache ------------------------------------------------------------- */

static struct fat_cache_entry *cache_find(struct fat_volume *v, u64 chunk) {
  for (u32 i = 0; i < FAT_CACHE_ENTRIES; i++) {
    struct fat_cache_entry *entry = &v->cache[i];
    if (entry->valid && entry->chunk == chunk) {
      entry->stamp = ++v->clock;
      return entry;
    }
  }
  return 0;
}

static struct fat_cache_entry *cache_victim(struct fat_volume *v) {
  struct fat_cache_entry *victim = &v->cache[0];
  for (u32 i = 0; i < FAT_CACHE_ENTRIES; i++) {
    struct fat_cache_entry *entry = &v->cache[i];
    if (!entry->valid)
      return entry;
    if (entry->stamp < victim->stamp)
      victim = entry;
  }
  return victim;
}

/* Read one chunk into the cache. Write-through means no entry is ever newer
 * than the disk, so the victim is simply overwritten. */
static struct fat_cache_entry *cache_load(struct fat_volume *v, u64 chunk) {
  struct fat_cache_entry *entry = cache_find(v, chunk);
  if (entry)
    return entry;
  u64 first = chunk * CHUNK_SECTORS;
  if (first >= v->device.sectors)
    return 0;
  u64 left    = v->device.sectors - first;
  u32 sectors = left < CHUNK_SECTORS ? (u32)left : CHUNK_SECTORS;
  entry       = cache_victim(v);
  entry->valid = 0;
  if (block_read(&v->device, first, sectors, entry->data) != 0)
    return 0;
  entry->chunk   = chunk;
  entry->sectors = sectors;
  entry->valid   = 1;
  entry->stamp   = ++v->clock;
  return entry;
}

/* Invalidate every cached chunk overlapping [offset, offset + length). */
static void cache_drop(struct fat_volume *v, u64 offset, u64 length) {
  u64 first = offset / FAT_CACHE_CHUNK;
  u64 last  = (offset + length - 1) / FAT_CACHE_CHUNK;
  for (u32 i = 0; i < FAT_CACHE_ENTRIES; i++)
    if (v->cache[i].valid && v->cache[i].chunk >= first && v->cache[i].chunk <= last)
      v->cache[i].valid = 0;
}

/* Copy freshly written bytes into any cached chunk they overlap, so a direct
 * transfer never leaves a stale cached copy behind. */
static void cache_update(struct fat_volume *v, u64 offset, const u8 *bytes, u64 length) {
  for (u32 i = 0; i < FAT_CACHE_ENTRIES; i++) {
    struct fat_cache_entry *entry = &v->cache[i];
    if (!entry->valid)
      continue;
    u64 start = entry->chunk * FAT_CACHE_CHUNK;
    u64 end   = start + (u64)entry->sectors * BLOCK_SECTOR_SIZE;
    u64 from  = offset > start ? offset : start;
    u64 to    = offset + length < end ? offset + length : end;
    if (from < to)
      memcpy(entry->data + (from - start), bytes + (from - offset), (usize)(to - from));
  }
}

const u8 *fat_cache_chunk(struct fat_volume *v, u64 chunk) {
  struct fat_cache_entry *entry = v ? cache_load(v, chunk) : 0;
  return entry ? entry->data : 0;
}

/* --- Byte I/O ----------------------------------------------------------- */

static int range_ok(const struct fat_volume *v, u64 offset, usize length) {
  return v && offset <= v->device_bytes && length <= v->device_bytes - offset;
}

/* Bytes from `offset` that can move directly: whole sectors, no cached chunk
 * in the way, at most DIRECT_MAX_SECTORS. `offset` must be sector aligned. */
static usize direct_run(struct fat_volume *v, u64 offset, usize length) {
  usize run = 0;
  while (run < length && run < DIRECT_MAX_SECTORS * BLOCK_SECTOR_SIZE) {
    u64 at = offset + run;
    if (cache_find(v, at / FAT_CACHE_CHUNK))
      break;
    usize piece = FAT_CACHE_CHUNK - (usize)(at % FAT_CACHE_CHUNK);
    run += piece < length - run ? piece : length - run;
  }
  if (run > DIRECT_MAX_SECTORS * BLOCK_SECTOR_SIZE)
    run = DIRECT_MAX_SECTORS * BLOCK_SECTOR_SIZE;
  return run - run % BLOCK_SECTOR_SIZE;
}

int fat_io_read(struct fat_volume *v, u64 offset, void *buffer, usize length) {
  if (!buffer || !range_ok(v, offset, length))
    return -1;
  u8 *out = buffer;
  while (length) {
    usize run = offset % BLOCK_SECTOR_SIZE ? 0 : direct_run(v, offset, length);
    if (run) {
      if (block_read(&v->device, offset / BLOCK_SECTOR_SIZE, (u32)(run / BLOCK_SECTOR_SIZE),
                     out) != 0)
        return -1;
    } else {
      struct fat_cache_entry *entry = cache_load(v, offset / FAT_CACHE_CHUNK);
      if (!entry)
        return -1;
      usize in    = (usize)(offset % FAT_CACHE_CHUNK);
      usize valid = (usize)entry->sectors * BLOCK_SECTOR_SIZE;
      if (in >= valid)
        return -1;
      run = valid - in < length ? valid - in : length;
      memcpy(out, entry->data + in, run);
    }
    out += run;
    offset += run;
    length -= run;
  }
  return 0;
}

static int write_failed(struct fat_volume *v, u64 offset, u64 length) {
  cache_drop(v, offset, length);
  if (!v->io_failed)
    log_write_hex("FAT: device write failed at byte", offset, FILESYS, LOG_ERROR);
  v->io_failed = 1;
  return -1;
}

int fat_io_write(struct fat_volume *v, u64 offset, const void *buffer, usize length) {
  if (!buffer || !range_ok(v, offset, length) || !v->device.write || v->io_failed)
    return -1;
  const u8 *in = buffer;
  while (length) {
    usize run;
    if (offset % BLOCK_SECTOR_SIZE == 0 && length >= BLOCK_SECTOR_SIZE) {
      /* Whole sectors: straight from the caller, then mirror into the cache. */
      run = length - length % BLOCK_SECTOR_SIZE;
      if (run > DIRECT_MAX_SECTORS * BLOCK_SECTOR_SIZE)
        run = DIRECT_MAX_SECTORS * BLOCK_SECTOR_SIZE;
      if (block_write(&v->device, offset / BLOCK_SECTOR_SIZE, (u32)(run / BLOCK_SECTOR_SIZE),
                      in) != 0)
        return write_failed(v, offset, run);
      cache_update(v, offset, in, run);
    } else {
      /* Part of one sector: read-modify-write that sector through the cache. */
      u64 sector                    = offset / BLOCK_SECTOR_SIZE;
      struct fat_cache_entry *entry = cache_load(v, offset / FAT_CACHE_CHUNK);
      if (!entry)
        return -1;
      usize in_sector = (usize)(offset % BLOCK_SECTOR_SIZE);
      run = BLOCK_SECTOR_SIZE - in_sector < length ? BLOCK_SECTOR_SIZE - in_sector : length;
      usize at = (usize)(sector * BLOCK_SECTOR_SIZE - entry->chunk * FAT_CACHE_CHUNK);
      if (at >= (usize)entry->sectors * BLOCK_SECTOR_SIZE)
        return -1;
      memcpy(entry->data + at + in_sector, in, run);
      if (block_write(&v->device, sector, 1, entry->data + at) != 0)
        return write_failed(v, sector * BLOCK_SECTOR_SIZE, BLOCK_SECTOR_SIZE);
    }
    in += run;
    offset += run;
    length -= run;
  }
  return 0;
}

int fat_io_zero(struct fat_volume *v, u64 offset, usize length) {
  static const u8 zeros[FAT_CACHE_CHUNK];
  while (length) {
    usize piece = length < sizeof(zeros) ? length : sizeof(zeros);
    if (fat_io_write(v, offset, zeros, piece) != 0)
      return -1;
    offset += piece;
    length -= piece;
  }
  return 0;
}

/* --- Memory-backed device ---------------------------------------------- */

static int memory_read(void *context, u64 lba, u32 count, void *buffer) {
  struct fat_memory_device *memory = context;
  u64 at = lba * BLOCK_SECTOR_SIZE, bytes = (u64)count * BLOCK_SECTOR_SIZE;
  if (at > memory->size || bytes > memory->size - at)
    return -1;
  memcpy(buffer, memory->base + at, (usize)bytes);
  return 0;
}

static int memory_write(void *context, u64 lba, u32 count, const void *buffer) {
  struct fat_memory_device *memory = context;
  u64 at = lba * BLOCK_SECTOR_SIZE, bytes = (u64)count * BLOCK_SECTOR_SIZE;
  if (at > memory->size || bytes > memory->size - at)
    return -1;
  memcpy(memory->base + at, buffer, (usize)bytes);
  /* The legacy facade reports every changed FAT sector to a hook of its own;
   * its tests use that to mirror the volume into a second image. */
  struct fat_volume *v = memory->volume;
  if (v && v->write_hook && v->bytes_per_sector) {
    u32 first = (u32)(at / v->bytes_per_sector);
    u32 last  = (u32)((at + bytes - 1) / v->bytes_per_sector);
    for (u32 lba_fat = first; lba_fat <= last; lba_fat++)
      v->write_hook(lba_fat, memory->base + (u64)lba_fat * v->bytes_per_sector);
  }
  return 0;
}

static int memory_flush(void *context) {
  (void)context;
  return 0;
}

/* --- Volume lifetime ------------------------------------------------------ */

void fat_volume_close(struct fat_volume *v) {
  if (!v)
    return;
  if (v->cache_memory)
    kfree(v->cache_memory);
  if (v->memory)
    kfree(v->memory);
  kfree(v);
}

int fat_volume_open(const struct block_device *device, struct fat_volume **out) {
  if (!out)
    return -EINVAL;
  *out = 0;
  if (!device || !device->read || !device->sectors)
    return -EINVAL;

  u8 boot[BLOCK_SECTOR_SIZE];
  if (block_read(device, 0, 1, boot) != 0) {
    log_write("FAT: cannot read the boot sector", FILESYS, LOG_WARN);
    return -EIO;
  }
  /* Cheap rejection before any allocation: most volumes offered here are
   * not FAT at all, and that is not worth a heap round trip. */
  if (!fat_volume_size(boot, 0))
    return -EINVAL;

  struct fat_volume *v = kmalloc(sizeof(*v));
  if (!v)
    return -ENOMEM;
  memset(v, 0, sizeof(*v));
  v->device       = *device;
  v->device_bytes = device->sectors * BLOCK_SECTOR_SIZE;
  if (fat_parse_geometry(v, boot, v->device_bytes) != 0) {
    fat_volume_close(v);
    return -EINVAL;
  }

  v->cache_memory = kmalloc((usize)FAT_CACHE_ENTRIES * FAT_CACHE_CHUNK);
  if (!v->cache_memory) {
    log_write("FAT: no memory for the sector cache", FILESYS, LOG_ERROR);
    fat_volume_close(v);
    return -ENOMEM;
  }
  for (u32 i = 0; i < FAT_CACHE_ENTRIES; i++)
    v->cache[i].data = v->cache_memory + (usize)i * FAT_CACHE_CHUNK;
  v->alloc_hint    = 2;
  v->free_clusters = -1;
  *out             = v;
  return 0;
}

int fat_volume_open_image(void *image, usize size, struct fat_volume **out) {
  if (!out)
    return -EINVAL;
  *out = 0;
  if (!image || size < BLOCK_SECTOR_SIZE)
    return -EINVAL;
  struct fat_memory_device *memory = kmalloc(sizeof(*memory));
  if (!memory)
    return -ENOMEM;
  *memory = (struct fat_memory_device){.base = image, .size = size - size % BLOCK_SECTOR_SIZE};
  struct block_device device = {.context = memory,
                                .sectors = memory->size / BLOCK_SECTOR_SIZE,
                                .read    = memory_read,
                                .write   = memory_write,
                                .flush   = memory_flush};
  int result = fat_volume_open(&device, out);
  if (result != 0) {
    kfree(memory);
    return result;
  }
  (*out)->memory = memory;
  memory->volume = *out;
  return 0;
}

/* Every write already reached the device, so syncing is one cache barrier ,
 * plus reporting a write that failed since the last sync. Reporting it once
 * is what lets the volume take writes again, and lets unmount proceed on a
 * second attempt instead of pinning a broken disk forever. */
int fat_volume_sync(struct fat_volume *v) {
  if (!v)
    return -1;
  int result = 0;
  if (!v->io_failed && v->device.write && fat_write_fsinfo(v) != 0)
    result = -1;
  if (v->io_failed) {
    log_write("FAT: sync reports an earlier failed write", FILESYS, LOG_ERROR);
    v->io_failed = 0;
    result       = -1;
  }
  if (v->device.write && block_flush(&v->device) != 0) {
    log_write("FAT: device flush failed", FILESYS, LOG_ERROR);
    result = -1;
  }
  return result;
}

/* --- VFS attach --------------------------------------------------------- */

int fat_mount_block(struct vfs_superblock *super, void *context) {
  const struct block_device *device = context;
  /* A device without a write path mounts read-only (fat_vfs_publish); one
   * that writes must also be able to flush, or sync could not keep its word. */
  if (!device || (device->write && !device->flush))
    return -EINVAL;
  struct fat_volume *v = 0;
  int result           = fat_volume_open(device, &v);
  if (result != 0)
    return result;
  return fat_vfs_publish(super, v);
}

int fat_mount_device(const char *mountpoint, const struct block_device *device) {
  return vfs_attach(mountpoint, FAT_VFS_NAME, (void *)device);
}

int fat_block_sync(struct vfs_superblock *super) { return fat_volume_sync(super->private_data); }
