/* FAT directory entries are inode identities; clusters are NOT identities
 * (empty files have no cluster, and truncation changes their first cluster). */
#include "fat_vfs.h"
#include "fat_internal.h"
#include <fs/vfs/vfs.h>
#include <utilities/errno.h>
#include <utilities/string.h>

static const struct vfs_inode_operations inode_ops, read_only_inode_ops;
static const struct vfs_file_operations file_ops, read_only_file_ops;

/* Inode numbers: 1 is the root, which has no directory entry; every other
 * inode is its short entry's volume byte offset plus 2. Each superblock owns
 * its volume, so nothing here is shared between mounts. */
#define ROOT_NUMBER 1u

static struct fat_volume *volume_of(const struct vfs_inode *inode) {
  return inode->super->private_data;
}
static int is_root(const struct vfs_inode *inode) { return inode->number == ROOT_NUMBER; }
static u64 entry_offset(const struct vfs_inode *inode) { return inode->number - 2; }

static int load(const struct vfs_inode *inode, struct dir_entry *out) {
  return fat_entry_load(volume_of(inode), entry_offset(inode), out);
}

/* Attributes, or 0 with *ok cleared when the entry cannot be read. */
static u8 attributes(const struct vfs_inode *inode, int *ok) {
  *ok = 1;
  if (is_root(inode))
    return FAT_ATTR_DIRECTORY;
  struct dir_entry entry;
  if (load(inode, &entry) != 0) {
    *ok = 0;
    return 0;
  }
  return entry.attr;
}

static int directory(const struct vfs_inode *inode, struct fat_dir *out) {
  struct fat_volume *v = volume_of(inode);
  if (is_root(inode)) {
    *out = root_directory(v);
    return 0;
  }
  struct dir_entry entry;
  if (load(inode, &entry) != 0)
    return -1;
  *out = (struct fat_dir){.first_cluster = fat_impl_entry_get_cluster(v, &entry)};
  return 0;
}

/* A volume on a device without a write path (an image on the boot CD) gets
 * operation tables without the mutating entries, so the VFS answers EROFS
 * itself instead of each backend call failing as a bare EIO. */
static const struct vfs_inode_operations *inode_ops_of(const struct vfs_superblock *super) {
  return super->read_only ? &read_only_inode_ops : &inode_ops;
}
static const struct vfs_file_operations *file_ops_of(const struct vfs_superblock *super) {
  return super->read_only ? &read_only_file_ops : &file_ops;
}

static struct vfs_inode *entry_inode(struct vfs_superblock *super, u64 offset, u8 attr) {
  return vfs_inode_get(super,
                       offset + 2,
                       attr & FAT_ATTR_DIRECTORY ? VFS_NODE_DIRECTORY : VFS_NODE_FILE,
                       0,
                       inode_ops_of(super),
                       file_ops_of(super));
}

static int lookup(struct vfs_inode *dir, const char *name, struct vfs_inode **out) {
  struct fat_dir parent;
  struct found_entry entry;
  if (directory(dir, &parent) || fat_impl_find_entry(volume_of(dir), parent, name, &entry))
    return -1;
  *out = entry_inode(dir->super, entry.offset, entry.attr);
  return *out ? 0 : -1;
}

static int getattr(struct vfs_inode *inode, struct vfs_stat *out) {
  u8 attr  = FAT_ATTR_DIRECTORY;
  u64 size = 0;
  if (!is_root(inode)) {
    struct dir_entry entry;
    if (load(inode, &entry) != 0)
      return -1;
    attr = entry.attr;
    size = entry.size;
  }
  /* FAT stores no permission bits. Execute is granted to everything, as
   * Linux's vfat does by default (no showexec), so access(X_OK) and execve
   * accept programs stored here; read-only entries lose only write. */
  u32 mode = attr & FAT_ATTR_READ_ONLY ? 0555u : 0777u;
  mode |= inode->type == VFS_NODE_DIRECTORY ? 0040000u : 0100000u;
  *out = (struct vfs_stat){.inode      = inode->number,
                           .size       = size,
                           .blocks     = (size + 511u) / 512u,
                           .block_size = cluster_bytes(volume_of(inode)),
                           .mode       = mode,
                           .type       = inode->type,
                           .attributes = attr};
  return 0;
}

static int create(struct vfs_inode *dir, const char *name, struct vfs_inode **out) {
  struct fat_volume *v = volume_of(dir);
  struct found_entry entry;
  struct fat_dir parent;
  if (directory(dir, &parent) || fat_create_at(v, parent, name, &entry))
    return -1;
  *out = entry_inode(dir->super, entry.offset, entry.attr);
  if (*out)
    return 0;
  fat_remove_at(v, parent, name, 0);
  return -1;
}

static int mkdir(struct vfs_inode *dir, const char *name) {
  struct fat_dir parent;
  return directory(dir, &parent) ? -1 : fat_mkdir_at(volume_of(dir), parent, name);
}
static int unlink(struct vfs_inode *dir, const char *name) {
  struct fat_dir parent;
  return directory(dir, &parent) ? -1 : fat_remove_at(volume_of(dir), parent, name, 0);
}
static int rmdir(struct vfs_inode *dir, const char *name) {
  struct fat_dir parent;
  return directory(dir, &parent) ? -1 : fat_remove_at(volume_of(dir), parent, name, 1);
}

/* Rebuild the cluster cursor from current directory-entry metadata so
 * independent opens observe writes/truncation through the same inode. */
static int cursor(struct vfs_inode *inode, u64 position, struct fat_file *out) {
  if (is_root(inode) || position > UINT32_MAX)
    return -1;
  if (fat_file_from_entry(volume_of(inode), entry_offset(inode), out))
    return -1;
  return fat_seek(out, (u32)position);
}

/* -1 when the size cannot be read. */
static i64 entry_size(struct vfs_inode *inode) {
  struct dir_entry entry;
  if (is_root(inode))
    return 0;
  return load(inode, &entry) ? -1 : (i64)entry.size;
}

static size_t read(struct vfs_file *file, void *buffer, size_t length) {
  struct fat_file fat;
  /* At or past EOF: nothing to read, and the position stays put. */
  i64 size = entry_size(file->node);
  if (size < 0 || (file->position < (u64)size && cursor(file->node, file->position, &fat))) {
    file->error = -EIO;
    return 0;
  }
  if (file->position >= (u64)size)
    return 0;
  size_t count   = fat_read(&fat, buffer, length);
  file->position = fat.pos;
  /* fat_read stops early only when the device or the chain failed. */
  if (count < length && fat.pos < fat.size)
    file->error = -EIO;
  return count;
}
/* Zero-fill from EOF up to `position`: a write after a seek past the end
 * must leave the gap reading as zeroes, as POSIX has it. FAT cannot store a
 * hole, so the zeroes are written out. */
static int fill_gap(struct vfs_inode *inode, u64 position) {
  static const u8 zeros[4096];
  i64 size = entry_size(inode);
  if (size < 0)
    return -1;
  if (position <= (u64)size)
    return 0;
  struct fat_file fat;
  if (cursor(inode, (u64)size, &fat))
    return -1;
  for (u64 gap = position - (u64)size; gap;) {
    size_t n = gap < sizeof(zeros) ? (size_t)gap : sizeof(zeros);
    if (fat_write(&fat, zeros, n) != n)
      return -1;
    gap -= n;
  }
  return 0;
}

static size_t write(struct vfs_file *file, const void *buffer, size_t length) {
  struct fat_file fat;
  int ok;
  u8 attr = attributes(file->node, &ok);
  if (!ok || (attr & FAT_ATTR_READ_ONLY) || fill_gap(file->node, file->position) ||
      cursor(file->node, file->position, &fat))
    return 0;
  if (length > UINT32_MAX - fat.pos)
    length = UINT32_MAX - fat.pos;
  size_t count   = fat_write(&fat, buffer, length);
  file->position = fat.pos;
  return count;
}
/* Any position a FAT size can describe is legal, including past EOF; the
 * cluster cursor is rebuilt on each read and write, so nothing is walked
 * here. Clamping instead made lseek report one offset and the next write
 * land at another , BFD writes its section headers that way, and every
 * object file the assembler produced came out truncated. */
static int seek(struct vfs_file *file, u64 position) {
  if (is_root(file->node) || file->node->type != VFS_NODE_FILE || position > UINT32_MAX)
    return -1;
  file->position = position;
  return 0;
}
static int truncate(struct vfs_inode *inode) {
  struct fat_file fat;
  int ok;
  u8 attr = attributes(inode, &ok);
  if (!ok || (attr & FAT_ATTR_READ_ONLY) || cursor(inode, 0, &fat))
    return -1;
  return fat_truncate(&fat);
}
static long iterate(struct vfs_inode *dir, u32 *index, struct vfs_dirent *out) {
  int is_dir;
  u64 offset = 0;
  struct fat_dir parent;
  if (directory(dir, &parent))
    return -1;
  long result = fat_impl_read_dir_one(
      volume_of(dir), parent, index, out->name, sizeof(out->name), &is_dir, &offset);
  if (result <= 0)
    return result;
  out->inode = offset + 2;
  out->type  = is_dir ? VFS_NODE_DIRECTORY : VFS_NODE_FILE;
  return 1;
}

static const struct vfs_inode_operations inode_ops = {
    .lookup   = lookup,
    .create   = create,
    .mkdir    = mkdir,
    .unlink   = unlink,
    .rmdir    = rmdir,
    .getattr  = getattr,
    .truncate = truncate,
};
static const struct vfs_file_operations file_ops = {
    .read    = read,
    .write   = write,
    .seek    = seek,
    .iterate = iterate,
};
static const struct vfs_inode_operations read_only_inode_ops = {
    .lookup  = lookup,
    .getattr = getattr,
};
static const struct vfs_file_operations read_only_file_ops = {
    .read    = read,
    .seek    = seek,
    .iterate = iterate,
};

static int probe(const void *image, size_t size) {
  if (!image || size < 512)
    return 0;
  size_t volume_size = fat_volume_size(image, 0);
  return volume_size && volume_size <= size;
}

/* Hand a freshly opened volume to the superblock, then make its root. The
 * superblock owns the volume from the first line on, so the VFS's failure
 * path (unmount on a partial mount) releases it if the root cannot be made. */
int fat_vfs_publish(struct vfs_superblock *super, struct fat_volume *volume) {
  super->private_data = volume;
  super->read_only    = !volume->device.write;
  super->root         = vfs_inode_get(
      super, ROOT_NUMBER, VFS_NODE_DIRECTORY, 0, inode_ops_of(super), file_ops_of(super));
  return super->root ? 0 : -ENOMEM;
}

/* Mount a volume already sitting in memory, through a memory-backed block
 * device over the caller's bytes. The bytes are not copied; the caller keeps
 * owning them and must unmount before freeing them. */
int fat_vfs_mount_image(struct vfs_superblock *super, void *image, usize size) {
  struct fat_volume *volume = 0;
  int result                = fat_volume_open_image(image, size, &volume);
  if (result != 0)
    return result;
  return fat_vfs_publish(super, volume);
}

static void unmount(struct vfs_superblock *super) {
  fat_volume_close(super->private_data);
  super->private_data = 0;
}

/* FAT keeps no trustworthy free count (FSInfo is a hint any OS may leave
 * stale), so the table is counted once, a cached chunk at a time, and the
 * count is then kept current by every allocation and free. */
static int statfs(struct vfs_superblock *super, u64 *total, u64 *free) {
  struct fat_volume *v = super->private_data;
  u64 unused;
  if (!v || v->cluster_limit < 2)
    return -1;
  /* Nothing can be allocated on a read-only volume, and counting would read
   * the whole FAT off a CD just to report it. */
  if (super->read_only)
    unused = 0;
  else if (fat_count_free(v, &unused))
    return -1;
  *total = (u64)(v->cluster_limit - 2) * cluster_bytes(v);
  *free  = unused * cluster_bytes(v);
  return 0;
}
static const struct vfs_filesystem fat_filesystem = {
    .name    = FAT_VFS_NAME,
    .probe   = probe,
    .mount   = fat_vfs_mount_image,
    .attach  = fat_mount_block,
    .sync    = fat_block_sync,
    .statfs  = statfs,
    .unmount = unmount,
};

void fat_vfs_register(void) { vfs_register(&fat_filesystem); }
