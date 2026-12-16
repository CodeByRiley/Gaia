/* Filesystem-neutral objects and API. See ../README.md for ownership rules. */
#ifndef KERNEL_VFS_H
#define KERNEL_VFS_H
#include <drivers/storage/block.h>
#include <stddef.h>
#include <stdint.h>

#define VFS_PATH_MAX 260
#define VFS_NAME_MAX 255
#define VFS_MAX_FILESYSTEMS 8
#define VFS_MAX_MOUNTS 8

enum vfs_node_type { VFS_NODE_NONE, VFS_NODE_FILE, VFS_NODE_DIRECTORY };
struct vfs_stat {
  uint64_t size, inode, blocks;
  uint32_t block_size, mode;
  uint8_t type, attributes;
};
struct vfs_dirent {
  uint64_t inode;
  uint8_t type;
  char name[VFS_NAME_MAX + 1];
};
struct vfs_inode;
struct vfs_file;
struct vfs_superblock;
struct vfs_mount;

/* Name operations receive ONE name in a known directory, never a path.
 * lookup/create return one owned inode reference; failures return none. */
struct vfs_inode_operations {
  int (*lookup)(struct vfs_inode *dir, const char *name, struct vfs_inode **out);
  int (*create)(struct vfs_inode *dir, const char *name, struct vfs_inode **out);
  int (*mkdir)(struct vfs_inode *dir, const char *name);
  int (*unlink)(struct vfs_inode *dir, const char *name);
  int (*rmdir)(struct vfs_inode *dir, const char *name);
  int (*getattr)(struct vfs_inode *inode, struct vfs_stat *out);
  int (*truncate)(struct vfs_inode *inode);
  /* Replace the permission bits (07777) and keep the file type. Optional: a
   * backend that cannot store modes leaves it NULL and chmod is EPERM. */
  int (*setmode)(struct vfs_inode *inode, uint32_t permissions);
};
/* release must tolerate a partially failed open. iterate returns >0 for an
 * entry, 0 at EOF, -1 on failure; index is a backend-owned cookie. */
struct vfs_file_operations {
  int (*open)(struct vfs_file *file);
  void (*release)(struct vfs_file *file);
  size_t (*read)(struct vfs_file *file, void *buffer, size_t length);
  size_t (*write)(struct vfs_file *file, const void *buffer, size_t length);
  int (*seek)(struct vfs_file *file, uint64_t position);
  long (*iterate)(struct vfs_inode *dir, uint32_t *index, struct vfs_dirent *out);
};
/* Live inodes are shared by (superblock, number), not pathname.
 * private_data borrows backend/image state; it must outlive the inode. */
struct vfs_inode {
  struct vfs_superblock *super;
  uint64_t number;
  uint8_t type;
  void *private_data;
  const struct vfs_inode_operations *operations;
  const struct vfs_file_operations *file_operations;
  unsigned references;
  struct vfs_inode *next;
};
struct vfs_filesystem {
  const char *name;
  int (*probe)(const void *image, size_t size);
  int (*mount)(struct vfs_superblock *super, void *image, size_t size);
  int (*attach)(struct vfs_superblock *super, void *context);
  void (*unmount)(struct vfs_superblock *super);
  int (*sync)(struct vfs_superblock *super);
  /* Capacity and free space in bytes, from the backend's in-memory state so
   * it reflects writes not yet synced. Optional: NULL reports 0/0. */
  int (*statfs)(struct vfs_superblock *super, uint64_t *total_bytes, uint64_t *free_bytes);
};
/* Mount supplies private_data and an owned root reference. unmount frees
 * backend state, never the caller-owned image; it also handles failed mounts. */
struct vfs_superblock {
  const struct vfs_filesystem *filesystem;
  void *private_data;
  struct vfs_inode *root, *inodes;
  unsigned open_files;
  /* Raw maintenance I/O uses this stable transport identity to refuse
   * writes below a mounted filesystem. */
  void *device_context;
  /* Set by the backend at mount: nothing on this volume can change, so an
   * open for writing fails with EROFS up front (vfs_file_writable). */
  int read_only;
};
struct vfs_file {
  const struct vfs_mount *mount;
  struct vfs_inode *node;
  void *private_data;
  uint64_t position;
  /* Compatibility snapshots; vfs_file_stat refreshes from the inode. */
  uint64_t size, inode;
  uint8_t type, attributes;
  /* Descriptors sharing this file after dup() or stdio inheritance. The
   * fd layer owns it: the last release closes the file. Zero for files
   * the kernel opens for itself. */
  uint32_t fd_refs;
  /* Why the last vfs_read stopped short of EOF: a negative errno set by the
   * backend when a device failure ended the transfer early, 0 otherwise.
   * vfs_read clears it first, so a short read followed by a read that
   * returns 0 with this set is an I/O error, not end of file. */
  int error;
};
/* Backend-only reference helpers: caller must already hold the VFS gate. */
struct vfs_inode *vfs_inode_get(struct vfs_superblock *super, uint64_t number, uint8_t type,
                                void *private_data, const struct vfs_inode_operations *operations,
                                const struct vfs_file_operations *file_operations);
struct vfs_inode *vfs_inode_ref(struct vfs_inode *inode);
void vfs_inode_put(struct vfs_inode *inode);

/* Public operations serialize internally and may sleep. BSP task context only
 * (bootstrap allowed); never call from an IRQ, AP, or backend callback.
 * Init is boot-time only. Unmount before releasing a mounted image.
 * Callers own handle/buffer storage and must keep it alive until calls return;
 * separate calls (e.g. seek + write) are not one atomic operation. */
/* The mount and unmount calls return 0 or a NEGATIVE errno (see
 * utilities/errno.h), so a caller can report why rather than only that it
 * failed: ENODEV for no such filesystem, EBUSY for a taken mountpoint or a
 * volume still in use, EINVAL for a source nothing recognises, ENOMEM for a
 * full mount table, EIO when a final sync failed and the volume is therefore
 * still mounted. Path and handle operations below also return 0 or a
 * negative errno. Backends which have not yet adopted errno are translated at
 * this boundary, so syscall callers never mistake a bare -1 for -EPERM. */
void vfs_init(void);
int vfs_register(const struct vfs_filesystem *filesystem);
int vfs_mount_image(const char *mountpoint, const char *filesystem, void *image, size_t size);
int vfs_mount_auto(const char *mountpoint, void *image, size_t size, const char **mounted_type);
int vfs_attach(const char *mountpoint, const char *filesystem, void *context);
int vfs_attach_auto(const char *mountpoint, void *context, const char **mounted_type);
int vfs_unmount(const char *mountpoint);
/* Make the volume mounted at `mountpoint` a read-only layer UNDER the root
 * mount: a name the root does not have is looked up at the same absolute path
 * in that volume, and directory listings of the root merge its entries in.
 * This is how a live system keeps its essential files in RAM and the rest on
 * the boot medium under one namespace (kernel/fs/livemedia.c). It is not an
 * overlay filesystem: nothing is copied up, there are no whiteouts, and a
 * name that only the lower layer has cannot be created, removed or written
 * (EROFS / EEXIST). The root's own entries always win. NULL clears it;
 * unmounting either layer clears it too. 0, or -EINVAL for "/" or a bad
 * path, -ENOENT when nothing is mounted there, -ENODEV with no root. */
int vfs_set_underlay(const char *mountpoint);
int vfs_sync_all(void);
int vfs_device_mounted(const void *context);
/* Snapshot of one mount-table slot. `device_context` is the transport the
 * mount was attached from, NULL for a memory image. */
struct vfs_mount_info {
  char path[VFS_PATH_MAX];
  const char *filesystem;
  const void *device_context;
  uint64_t total_bytes, free_bytes;
};
/* 0 for a live slot, -ENOENT for an empty one, -EINVAL past the table, so a
 * walk visits slots 0..VFS_MAX_MOUNTS-1 and skips the holes. */
int vfs_mount_describe(size_t slot, struct vfs_mount_info *out);
int vfs_file_sync(struct vfs_file *file);
/* 0 when `file` may be written, -EROFS when its volume is read-only. */
int vfs_file_writable(struct vfs_file *file);
int vfs_open(const char *path, struct vfs_file *file);
int vfs_create(const char *path, struct vfs_file *file);
void vfs_close(struct vfs_file *file);
size_t vfs_read(struct vfs_file *file, void *buffer, size_t length);
size_t vfs_write(struct vfs_file *file, const void *buffer, size_t length);
/* Refresh EOF, seek and write under one lock; ignores a stale size snapshot. */
size_t vfs_append(struct vfs_file *file, const void *buffer, size_t length);
int vfs_seek(struct vfs_file *file, uint64_t position);
int vfs_truncate(struct vfs_file *file);
int vfs_stat(const char *path, struct vfs_stat *out);
int vfs_file_stat(struct vfs_file *file, struct vfs_stat *out);
/* chmod on a path / on an open file. Only the permission bits change.
 * EPERM when the filesystem stores no modes (FAT). */
int vfs_chmod(const char *path, uint32_t permissions);
int vfs_file_chmod(struct vfs_file *file, uint32_t permissions);
int vfs_unlink(const char *path);
int vfs_mkdir(const char *path);
int vfs_rmdir(const char *path);
long vfs_read_dir_one(const char *path, uint32_t *index, struct vfs_dirent *out);
long vfs_read_dir(const char *path, uint32_t *index, char *buffer, size_t length);
#endif
