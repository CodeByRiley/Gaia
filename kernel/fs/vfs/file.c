/* Open-file lifetime, byte transfers and directory enumeration. */
#include "internal.h"

static void close_locked(struct vfs_file *file);

static int file_stat_locked(struct vfs_file *file, struct vfs_stat *out) {
  if (!file || !file->node || !out)
    return -EINVAL;
  if (vfs_getattr(file->node, out))
    return -EIO;
  file->size       = out->size;
  file->inode      = out->inode;
  file->type       = out->type;
  file->attributes = out->attributes;
  return 0;
}

static void refresh_file(struct vfs_file *file) {
  struct vfs_stat metadata;
  file_stat_locked(file, &metadata);
}

int vfs_file_stat(struct vfs_file *file, struct vfs_stat *out) {
  VFS_GUARD();
  return file_stat_locked(file, out);
}

/* Consumes an inode reference, including on a failed open. */
static int open_inode(struct vfs_inode *inode, const struct vfs_mount *mount,
                      struct vfs_file *file) {
  file->node  = inode;
  file->mount = mount;
  inode->super->open_files++;
  const struct vfs_file_operations *ops = inode->file_operations;
  struct vfs_stat metadata;
  if ((ops && ops->open && ops->open(file)) || file_stat_locked(file, &metadata)) {
    close_locked(file);
    return -EIO;
  }
  return 0;
}

int vfs_open(const char *path, struct vfs_file *file) {
  VFS_GUARD();
  if (!file)
    return -EINVAL;
  memset(file, 0, sizeof(*file));
  struct vfs_path found;
  int result = vfs_lookup(path, &found);
  if (result)
    return result;
  result = open_inode(vfs_inode_ref(found.entry->inode), found.entry->mount, file);
  vfs_path_put(&found);
  return result;
}

int vfs_create(const char *path, struct vfs_file *file) {
  VFS_GUARD();
  if (!file)
    return -EINVAL;
  memset(file, 0, sizeof(*file));
  struct vfs_path parent;
  char name[VFS_NAME_MAX + 1];
  int trailing;
  int result = vfs_lookup_parent(path, &parent, name, &trailing);
  if (result)
    return result;
  struct vfs_inode *dir   = parent.entry->inode;
  struct vfs_inode *inode = 0;
  result                  = trailing ? -ENOTDIR : -EROFS;
  /* Only the read-only layer has this name; a root copy would shadow it. */
  struct vfs_inode *existing = 0;
  int upper_has              = dir->operations->lookup && !dir->operations->lookup(dir, name, &existing);
  vfs_inode_put(existing);
  if (!trailing && !upper_has && vfs_path_in_underlay(&parent))
    result = -EROFS;
  else if (!trailing && dir->operations->create && !dir->operations->create(dir, name, &inode)) {
    result = open_inode(inode, parent.entry->mount, file);
    /* create's directory entry is new: roll it back if opening fails. */
    if (result && dir->operations->unlink)
      dir->operations->unlink(dir, name);
  }
  vfs_path_put(&parent);
  return result;
}

static void close_locked(struct vfs_file *file) {
  if (!file)
    return;
  if (file->node) {
    const struct vfs_file_operations *ops = file->node->file_operations;
    if (ops && ops->release)
      ops->release(file);
    file->node->super->open_files--;
    vfs_inode_put(file->node);
  }
  memset(file, 0, sizeof(*file));
}

void vfs_close(struct vfs_file *file) {
  VFS_GUARD();
  close_locked(file);
}

static const struct vfs_file_operations *regular_ops(struct vfs_file *file) {
  return file && file->node && file->node->type == VFS_NODE_FILE ? file->node->file_operations : 0;
}

size_t vfs_read(struct vfs_file *file, void *buffer, size_t length) {
  VFS_GUARD();
  if (file)
    file->error = 0;
  const struct vfs_file_operations *ops = regular_ops(file);
  if (!ops || !ops->read || !buffer || !length)
    return 0;
  size_t result = ops->read(file, buffer, length);
  refresh_file(file);
  return result;
}

static size_t write_locked(struct vfs_file *file, const void *buffer, size_t length) {
  const struct vfs_file_operations *ops = regular_ops(file);
  if (!ops || !ops->write || !buffer || !length)
    return 0;
  size_t result = ops->write(file, buffer, length);
  refresh_file(file);
  return result;
}

size_t vfs_write(struct vfs_file *file, const void *buffer, size_t length) {
  VFS_GUARD();
  return write_locked(file, buffer, length);
}

size_t vfs_append(struct vfs_file *file, const void *buffer, size_t length) {
  VFS_GUARD();
  const struct vfs_file_operations *ops = regular_ops(file);
  struct vfs_stat metadata;
  if (!buffer || !length || !ops || !ops->write || !ops->seek ||
      file_stat_locked(file, &metadata) || ops->seek(file, metadata.size))
    return 0;
  return write_locked(file, buffer, length);
}

int vfs_seek(struct vfs_file *file, uint64_t position) {
  VFS_GUARD();
  const struct vfs_file_operations *ops = regular_ops(file);
  if (!ops || !ops->seek)
    return -ESPIPE;
  int result = ops->seek(file, position);
  refresh_file(file);
  return result ? -EIO : 0;
}

int vfs_truncate(struct vfs_file *file) {
  VFS_GUARD();
  if (!regular_ops(file))
    return -EISDIR;
  if (!file->node->operations || !file->node->operations->truncate)
    return -EROFS;
  int result = file->node->operations->truncate(file->node);
  if (!result)
    file->position = 0;
  refresh_file(file);
  return result ? -EIO : 0;
}

static long iterate(struct vfs_inode *dir, uint32_t *index, struct vfs_dirent *out) {
  const struct vfs_file_operations *ops = dir->file_operations;
  if (dir->type != VFS_NODE_DIRECTORY)
    return -ENOTDIR;
  if (!ops || !ops->iterate)
    return -EIO;
  memset(out, 0, sizeof(*out));
  long result = ops->iterate(dir, index, out);
  return result < 0 ? -EIO : result;
}

/* The backend owns the normal directory cookie. Once it reaches EOF, reserve
 * the high bit for a short VFS-only pass that adds direct child mountpoints.
 * Backends in Gaia have bounded directories, so none can reach 2^31 entries.
 * This makes a mounted /mnt/ahci1p1 visible in `ls /mnt` even though it is a
 * namespace overlay, not a directory entry written into the parent disk. */
#define VFS_READDIR_MOUNT_PHASE 0x80000000u

static int backing_has_child(struct vfs_inode *dir, const char *name) {
  struct vfs_inode *inode = 0;
  int exists              = dir && dir->operations && dir->operations->lookup &&
                            !dir->operations->lookup(dir, name, &inode);
  vfs_inode_put(inode);
  return exists;
}

static long virtual_mount_entry(const struct vfs_path *path, uint32_t *index,
                                struct vfs_dirent *out) {
  uint32_t mount_index = *index & ~VFS_READDIR_MOUNT_PHASE;
  while (vfs_mount_child(path->name, &mount_index, out) > 0) {
    /* A real entry at the mountpoint has already been yielded by the
     * backend. It is still a mountpoint, but must not be listed twice. */
    if (!backing_has_child(path->entry->inode, out->name)) {
      *index = VFS_READDIR_MOUNT_PHASE | mount_index;
      return 1;
    }
  }
  *index = VFS_READDIR_MOUNT_PHASE | mount_index;
  return 0;
}

/* Second phase for a root directory with an underlay: the entries of the
 * same directory in the read-only layer, minus the names the root already
 * listed and the mountpoints the last phase will. The lower backend's cookie
 * lives in the low 30 bits, which every Gaia backend's directory fits. */
#define VFS_READDIR_LOWER_PHASE 0x40000000u
#define VFS_READDIR_COOKIE_MASK 0x3FFFFFFFu

static long lower_entry(const struct vfs_path *path, uint32_t *index, struct vfs_dirent *out) {
  const struct vfs_mount *lower = vfs_underlay_of(path->entry->mount);
  struct vfs_inode *dir         = 0;
  if (!lower || vfs_lower_lookup(lower, path->name, &dir))
    return 0;
  long result = 0;
  if (dir->type == VFS_NODE_DIRECTORY) {
    uint32_t cookie = *index & VFS_READDIR_COOKIE_MASK;
    for (;;) {
      result = iterate(dir, &cookie, out);
      if (result <= 0 || cookie > VFS_READDIR_COOKIE_MASK) {
        if (result > 0)
          result = 0; /* a cookie this layout cannot carry ends the phase */
        break;
      }
      if (!strcmp(out->name, ".") || !strcmp(out->name, "..") ||
          backing_has_child(path->entry->inode, out->name) ||
          vfs_mount_child_named(path->name, out->name))
        continue;
      break;
    }
    if (result >= 0)
      *index = VFS_READDIR_LOWER_PHASE | cookie;
  }
  vfs_inode_put(dir);
  return result;
}

static long read_dir_one_locked(const struct vfs_path *path, uint32_t *index,
                                struct vfs_dirent *out) {
  if (*index & VFS_READDIR_MOUNT_PHASE)
    return virtual_mount_entry(path, index, out);

  long result;
  if (*index & VFS_READDIR_LOWER_PHASE) {
    result = lower_entry(path, index, out);
    if (result != 0)
      return result;
    *index = VFS_READDIR_MOUNT_PHASE;
    return virtual_mount_entry(path, index, out);
  }

  result = iterate(path->entry->inode, index, out);
  if (result > 0) {
    /* A mount hides an entry of the same name, including an unusual file
     * used as a mountpoint, so report the mounted root as a directory. */
    if (vfs_mount_child_named(path->name, out->name))
      out->type = VFS_NODE_DIRECTORY;
    return result;
  }
  if (result == 0) {
    /* Preserve a backend-only EOF cookie when this directory has no lower
     * layer or mount overlay. Existing callers then observe exactly the same
     * cookie sequence they did before either existed. */
    uint32_t backend_eof = *index;
    *index               = VFS_READDIR_LOWER_PHASE;
    result               = lower_entry(path, index, out);
    if (result != 0)
      return result;
    *index = VFS_READDIR_MOUNT_PHASE;
    result = virtual_mount_entry(path, index, out);
    if (result == 0)
      *index = backend_eof;
    return result;
  }
  return result;
}

long vfs_read_dir_one(const char *path, uint32_t *index, struct vfs_dirent *out) {
  VFS_GUARD();
  struct vfs_path found;
  if (!index || !out)
    return -EINVAL;
  int lookup_result = vfs_lookup(path, &found);
  if (lookup_result)
    return lookup_result;
  uint32_t before = *index;
  long result     = read_dir_one_locked(&found, index, out);
  if (result < 0)
    *index = before;
  vfs_path_put(&found);
  return result;
}

long vfs_read_dir(const char *path, uint32_t *index, char *buffer, size_t length) {
  VFS_GUARD();
  struct vfs_path found;
  if (!index || !buffer || !length)
    return -EINVAL;
  int lookup_result = vfs_lookup(path, &found);
  if (lookup_result)
    return lookup_result;
  size_t written = 0;
  long result;
  for (;;) {
    uint32_t before = *index;
    struct vfs_dirent entry;
    long status = read_dir_one_locked(&found, index, &entry);
    if (status <= 0) {
      if (status < 0)
        *index = before;
      result = status < 0 && !written ? status : (long)written;
      break;
    }
    size_t count    = strlen(entry.name);
    size_t required = count + 1 + (entry.type == VFS_NODE_DIRECTORY);
    if (required > length - written) {
      *index = before;
      result = written ? (long)written : -EINVAL;
      break;
    }
    memcpy(buffer + written, entry.name, count);
    written += count;
    if (entry.type == VFS_NODE_DIRECTORY)
      buffer[written++] = '/';
    buffer[written++] = 0;
  }
  vfs_path_put(&found);
  return result;
}
