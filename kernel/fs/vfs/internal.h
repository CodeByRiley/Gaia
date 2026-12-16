/* Shared VFS implementation details, not a second backend API. */
#ifndef VFS_INTERNAL_H
#define VFS_INTERNAL_H
#include "lock.h"
#include "vfs.h"
#include <memory/heap.h>
#include <utilities/errno.h>
#include <utilities/string.h>

struct vfs_mount {
  char path[VFS_PATH_MAX];
  struct vfs_superblock super;
};
/* Temporary name-to-inode association. The chain owns its inode references;
 * keeping parents makes '..' work across mounts without backend guesses. */
struct vfs_dentry {
  struct vfs_dentry *parent;
  struct vfs_inode *inode;
  const struct vfs_mount *mount;
  size_t path_length;
};
struct vfs_path {
  struct vfs_dentry *entry;
  char name[VFS_PATH_MAX];
};
int vfs_path_length(const char *path, size_t *length);
struct vfs_mount *vfs_find_mount(const char *path);
int vfs_mount_contains(const char *path);
/* Namespace entries contributed by mounts that sit directly below parent.
 * `index` is a VFS-owned enumeration cookie, independent of a backend's
 * directory cookie. */
int vfs_mount_child(const char *parent, uint32_t *index, struct vfs_dirent *out);
int vfs_mount_child_named(const char *parent, const char *name);
/* The underlay beneath `mount` (vfs_set_underlay), or NULL: only the root
 * mount has one, and only while one is set. */
struct vfs_mount *vfs_underlay_of(const struct vfs_mount *mount);
/* Resolve normalized absolute `path` inside `lower`, from its root, with the
 * backend's own lookups. 0 with one owned reference in *out, or a negative
 * errno; never crosses into another mount. */
int vfs_lower_lookup(const struct vfs_mount *lower, const char *path, struct vfs_inode **out);
int vfs_lookup(const char *path, struct vfs_path *out);
/* After vfs_lookup_parent: does the underlay hold the named child that the
 * parent's own (root) volume lacks? Mutations use it to say EROFS/EEXIST
 * rather than ENOENT, or creating a shadowing copy. */
int vfs_path_in_underlay(const struct vfs_path *parent);
int vfs_lookup_parent(const char *path, struct vfs_path *parent, char name[VFS_NAME_MAX + 1],
                      int *trailing_slash);
void vfs_path_put(struct vfs_path *path);
int vfs_getattr(struct vfs_inode *inode, struct vfs_stat *out);
#endif
