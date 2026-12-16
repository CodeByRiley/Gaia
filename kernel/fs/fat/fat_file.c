/* FAT byte transfers, cluster cursors and truncation.
 *
 * File data moves between the caller's buffer and the device a cluster piece
 * at a time through fat_io_read/fat_io_write, which transfer whole sectors
 * directly and only route partial sectors through the volume's small cache.
 * The directory entry is reloaded and stored back around each change rather
 * than edited in place, because nothing of the volume stays resident. */
#include "fat_internal.h"
#include <utilities/string.h>

static int update_entry(struct fat_file *file, int set_cluster, int set_size) {
  struct dir_entry entry;
  if (fat_entry_load(file->volume, file->dir_offset, &entry) != 0)
    return -1;
  if (set_cluster)
    fat_impl_entry_set_cluster(file->volume, &entry, file->first_cluster);
  if (set_size)
    entry.size = file->size;
  fat_impl_set_timestamp(&entry);
  return fat_entry_store(file->volume, file->dir_offset, &entry);
}

/* Detach the chain from the entry first, then free it: an interruption in
 * between leaks clusters (fsck reclaims them) instead of leaving an entry that
 * points at clusters some other file may already own. */
int fat_truncate(struct fat_file *file) {
  if (!file || !file->volume || !file->dir_offset)
    return -1;
  u32 chain           = file->first_cluster;
  file->first_cluster = 0;
  file->cur_cluster   = 0;
  file->size          = 0;
  file->pos           = 0;
  if (update_entry(file, 1, 1) != 0)
    return -1;
  return chain ? fat_impl_free_chain(file->volume, chain) : 0;
}

/* Read data from an open file. */
usize fat_read(struct fat_file *file, void *buffer, usize length) {
  if (!file || !file->volume || !buffer)
    return 0;
  struct fat_volume *v = file->volume;
  u8 *out              = (u8 *)buffer;
  usize total          = 0;
  u32 bytes            = cluster_bytes(v);

  while (length > 0 && file->pos < file->size) {
    if (!cluster_is_valid(v, file->cur_cluster))
      break;

    /* Limit the transfer to this cluster and the remaining file data. */
    u32 offset     = file->pos % bytes;
    u32 in_cluster = bytes - offset;
    u32 in_file    = file->size - file->pos;
    usize chunk    = length;
    if (chunk > in_cluster)
      chunk = in_cluster;
    if (chunk > in_file)
      chunk = in_file;

    if (fat_io_read(v, cluster_offset(v, file->cur_cluster) + offset, out, chunk) != 0)
      break;
    out += chunk;
    file->pos += (u32)chunk;
    length -= chunk;
    total += chunk;

    /* Advance after consuming a complete cluster. */
    if (file->pos % bytes == 0 && file->pos < file->size) {
      u32 next;
      if (next_cluster(v, file->cur_cluster, &next) != 0)
        break;
      file->cur_cluster = next;
    }
  }
  return total;
}

/* Seek to a position in a file. */
int fat_seek(struct fat_file *file, u32 position) {
  if (!file || !file->volume)
    return -1;
  if (position > file->size)
    position = file->size;
  file->cur_cluster = file->first_cluster;
  if (position == 0 || file->size == 0) {
    file->pos = position;
    return 0;
  }

  u32 bytes = cluster_bytes(file->volume);
  u32 skip  = position / bytes;
  /* At an exact-boundary EOF, retain the preceding cluster for appends. */
  if (position == file->size && position % bytes == 0)
    skip--;

  /* Walk the chain to the cluster containing the new position. */
  while (skip--) {
    u32 next;
    if (next_cluster(file->volume, file->cur_cluster, &next) != 0)
      return -1;
    file->cur_cluster = next;
  }
  file->pos = position;
  return 0;
}

/* The cluster after `cur_cluster`, allocating and linking one at the end of
 * the chain. 0 on failure. */
static u32 next_or_extend(struct fat_volume *v, u32 current) {
  u32 next;
  int status = next_cluster(v, current, &next);
  if (status == 0)
    return next;
  if (status < 0)
    return 0;
  next = fat_impl_alloc_cluster(v, 0);
  if (!next)
    return 0;
  if (fat_set(v, current, next) != 0) {
    fat_impl_free_chain(v, next);
    return 0;
  }
  return next;
}

usize fat_write(struct fat_file *file, const void *buffer, usize length) {
  if (!file || !file->volume || !file->dir_offset || !buffer)
    return 0;
  struct fat_volume *v = file->volume;
  const u8 *in         = (const u8 *)buffer;
  usize total          = 0;
  u32 bytes            = cluster_bytes(v);

  if (file->first_cluster == 0) {
    u32 cluster = fat_impl_alloc_cluster(v, 0);
    if (!cluster)
      return 0;
    file->first_cluster = cluster;
    file->cur_cluster   = cluster;
    /* Link the chain to the entry at once, so a failure below cannot leave
     * an allocated cluster nothing refers to. */
    if (update_entry(file, 1, 0) != 0) {
      fat_impl_free_chain(v, cluster);
      file->first_cluster = file->cur_cluster = 0;
      return 0;
    }
  }

  /* Allocate or select the next cluster for a boundary append. */
  if (length > 0 && file->pos > 0 && file->pos == file->size && file->pos % bytes == 0) {
    u32 next = next_or_extend(v, file->cur_cluster);
    if (!next)
      return 0;
    file->cur_cluster = next;
  }

  /* Write data one cluster at a time. */
  while (length > 0) {
    if (!cluster_is_valid(v, file->cur_cluster))
      break;
    u32 offset    = file->pos % bytes;
    u32 available = bytes - offset;
    usize chunk   = length < available ? length : available;
    if (fat_io_write(v, cluster_offset(v, file->cur_cluster) + offset, in, chunk) != 0)
      break;

    in += chunk;
    file->pos += (u32)chunk;
    length -= chunk;
    total += chunk;

    /* Advance or extend the chain when this cluster is full. */
    if (file->pos % bytes == 0 && length > 0) {
      u32 next = next_or_extend(v, file->cur_cluster);
      if (!next)
        break;
      file->cur_cluster = next;
    }
  }

  /* Publish the new size in the directory entry. A write the entry cannot
   * record did not happen as far as any later reader can tell. */
  u32 old_size = file->size;
  if (file->pos > file->size)
    file->size = file->pos;
  if (update_entry(file, 0, 1) != 0 && file->size != old_size) {
    u32 unrecorded = file->size - old_size; /* bytes written past the old EOF */
    total          = unrecorded < total ? total - unrecorded : 0;
    file->size     = old_size;
    file->pos      = old_size;
    fat_seek(file, old_size);
  }

  /* cur_cluster always contains the byte at pos while pos is inside the file. */
  if (file->pos > 0 && file->pos < file->size && file->pos % bytes == 0) {
    u32 next;
    if (next_cluster(v, file->cur_cluster, &next) == 0)
      file->cur_cluster = next;
  }
  return total;
}
