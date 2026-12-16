/* Legacy path API and component mutations shared with the VFS adapter.
 *
 * The path functions act on one volume opened by fat_init over a RAM image.
 * It is private to this facade: VFS mounts each own their volume and never
 * see it, so the facade cannot redirect or invalidate a mount. */
#include "fat_internal.h"
#include <memory/heap.h>
#include <utilities/string.h>

static struct fat_volume *legacy;
static fat_sector_writer legacy_writer;

int fat_init(u8 *image, usize size) {
  struct fat_volume *volume = 0;
  if (fat_volume_open_image(image, size, &volume) != 0)
    return -1;
  fat_volume_close(legacy);
  legacy             = volume;
  legacy->write_hook = legacy_writer;
  return 0;
}

int fat_type_bits(void) { return legacy ? (int)legacy->type : 0; }

void fat_set_sector_writer(fat_sector_writer writer) {
  legacy_writer = writer;
  if (legacy)
    legacy->write_hook = writer;
}

int fat_write_through_enabled(void) { return legacy_writer != 0; }

/* Parsed path components. */
struct path_parts {
  const char *component[16];
  u8 length[16];
  u8 count;
};
static int split_path(const char *path, struct path_parts *parts);
static int walk_directories(const struct path_parts *parts, u32 count, struct fat_dir *out);
static int resolve_parent(const char *path, struct fat_dir *parent, char leaf[FAT_LFN_MAX + 1]);

long fat_read_root_dir(u32 *index, char *buffer, usize length) {
  return fat_read_dir("/", index, buffer, length);
}

int fat_stat(const char *path, struct fat_stat *out) {
  if (!out || !legacy)
    return -1;

  /* The root directory has no on-disk directory entry. */
  struct path_parts parts;
  if (split_path(path, &parts) == 0 && parts.count == 0) {
    out->size          = 0;
    out->first_cluster = legacy->root_cluster;
    out->attr          = FAT_ATTR_DIRECTORY;
    out->is_dir        = 1;
    return 0;
  }

  struct fat_dir parent;
  char leaf[FAT_LFN_MAX + 1];
  if (resolve_parent(path, &parent, leaf) != 0)
    return -1;

  struct found_entry found;
  if (fat_impl_find_entry(legacy, parent, leaf, &found) != 0)
    return -1;

  out->first_cluster = found.first_cluster;
  out->size          = found.size;
  out->attr          = found.attr;
  out->is_dir        = (found.attr & FAT_ATTR_DIRECTORY) ? 1 : 0;
  return 0;
}

static int path_ends_with_dot_component(const char *path) {
  if (!path)
    return 1;
  u32 length = 0;
  while (length < FAT_PATH_MAX && path[length])
    length++;
  if (length == FAT_PATH_MAX)
    return 1;
  while (length > 0 && (path[length - 1] == '/' || path[length - 1] == '\\'))
    length--;
  u32 start = length;
  while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\')
    start--;
  u32 component_length = length - start;
  return (component_length == 1 && path[start] == '.') ||
         (component_length == 2 && path[start] == '.' && path[start + 1] == '.');
}

int fat_rmdir(const char *path) {
  struct fat_dir parent;
  char name[FAT_LFN_MAX + 1];
  if (path_ends_with_dot_component(path) || resolve_parent(path, &parent, name))
    return -1;
  return fat_remove_at(legacy, parent, name, 1);
}

long fat_read_dir_one(const char *path, u32 *index, char *buffer, usize length, int *is_dir) {
  struct fat_dir dir;
  struct path_parts parts;
  if (split_path(path, &parts) != 0)
    return -1;
  if (walk_directories(&parts, parts.count, &dir) != 0)
    return -1;

  return fat_impl_read_dir_one(legacy, dir, index, buffer, length, is_dir, 0);
}

/* Path parsing shared by FAT16 and FAT32. */
static int is_separator(char c) { return c == '/' || c == '\\'; }

static int split_path(const char *path, struct path_parts *parts) {
  if (!path || !parts)
    return -1;
  parts->count = 0;

  u32 pos = 0;
  for (;;) {
    while (pos < FAT_PATH_MAX && is_separator(path[pos]))
      pos++;
    if (pos >= FAT_PATH_MAX)
      return -1;
    if (path[pos] == '\0')
      return 0;

    u32 start = pos;
    while (pos < FAT_PATH_MAX && path[pos] && !is_separator(path[pos]))
      pos++;
    if (pos >= FAT_PATH_MAX)
      return -1;

    u32 length = pos - start;
    if (length == 1 && path[start] == '.')
      continue;
    if (length == 2 && path[start] == '.' && path[start + 1] == '.') {
      if (parts->count > 0)
        parts->count--;
      continue;
    }
    if (length == 0 || length > FAT_LFN_MAX || parts->count >= 16)
      return -1;

    parts->component[parts->count] = path + start;
    parts->length[parts->count]    = (u8)length;
    parts->count++;
  }
}

static int walk_directories(const struct path_parts *parts, u32 count, struct fat_dir *out) {
  if (!legacy)
    return -1;
  struct fat_dir current = root_directory(legacy);
  for (u32 i = 0; i < count; i++) {
    char component[FAT_LFN_MAX + 1];
    memcpy(component, parts->component[i], parts->length[i]);
    component[parts->length[i]] = '\0';

    struct found_entry found;
    if (fat_impl_find_entry(legacy, current, component, &found) != 0)
      return -1;
    if (!(found.attr & FAT_ATTR_DIRECTORY))
      return -1;

    if (found.first_cluster == 0) {
      current = root_directory(legacy);
    } else if (cluster_is_valid(legacy, found.first_cluster)) {
      current = (struct fat_dir){.first_cluster = found.first_cluster, .is_root = 0};
    } else {
      return -1;
    }
  }
  *out = current;
  return 0;
}

static int resolve_parent(const char *path, struct fat_dir *parent, char leaf[FAT_LFN_MAX + 1]) {
  struct path_parts parts;
  if (split_path(path, &parts) != 0 || parts.count == 0)
    return -1;
  u32 last = parts.count - 1;
  memcpy(leaf, parts.component[last], parts.length[last]);
  leaf[parts.length[last]] = '\0';
  return walk_directories(&parts, last, parent);
}

/* Format-neutral public file API. */

int fat_open(const char *path, struct fat_file *file) {
  if (!file)
    return -1;
  struct fat_dir parent;
  char leaf[FAT_LFN_MAX + 1];
  if (resolve_parent(path, &parent, leaf) != 0)
    return -1;

  struct found_entry found;
  if (fat_impl_find_entry(legacy, parent, leaf, &found) != 0)
    return -1;
  if (found.attr & FAT_ATTR_DIRECTORY)
    return -1;
  if (found.size != 0 && !cluster_is_valid(legacy, found.first_cluster))
    return -1;

  return fat_file_from_entry(legacy, found.offset, file);
}

int fat_create(const char *path, struct fat_file *file) {
  struct fat_dir parent;
  char name[FAT_LFN_MAX + 1];
  struct found_entry entry;
  if (!file || resolve_parent(path, &parent, name) ||
      fat_create_at(legacy, parent, name, &entry))
    return -1;
  return fat_file_from_entry(legacy, entry.offset, file);
}

int fat_create_at(struct fat_volume *v, struct fat_dir parent, const char *name,
                  struct found_entry *out) {
  struct found_entry existing;
  if (!fat_impl_find_entry(v, parent, name, &existing))
    return -1;
  return fat_impl_create_entry(v, parent, name, FAT_ATTR_ARCHIVE, 0, out);
}

int fat_file_from_entry(struct fat_volume *v, u64 entry_offset, struct fat_file *file) {
  struct dir_entry entry;
  if (!v || !file || fat_entry_load(v, entry_offset, &entry) != 0)
    return -1;
  u32 cluster = fat_impl_entry_get_cluster(v, &entry);
  *file       = (struct fat_file){.first_cluster = cluster,
                                  .cur_cluster   = cluster,
                                  .size          = entry.size,
                                  .dir_offset    = entry_offset,
                                  .volume        = v};
  return 0;
}

int fat_unlink(const char *path) {
  struct fat_dir parent;
  char name[FAT_LFN_MAX + 1];
  if (resolve_parent(path, &parent, name))
    return -1;
  return fat_remove_at(legacy, parent, name, 0);
}

/* Erase the name before freeing its clusters, so an interruption leaks
 * clusters rather than leaving a name that points into free space. */
int fat_remove_at(struct fat_volume *v, struct fat_dir parent, const char *name, int is_directory) {
  struct found_entry entry;
  if (fat_impl_find_entry(v, parent, name, &entry) ||
      !!(entry.attr & FAT_ATTR_DIRECTORY) != !!is_directory)
    return -1;
  if (is_directory && fat_impl_dir_is_empty(v, entry.first_cluster))
    return -1;
  if (fat_impl_erase_entry(v, parent, &entry) != 0)
    return -1;
  if (entry.first_cluster && fat_impl_free_chain(v, entry.first_cluster) != 0)
    return -1;
  return 0;
}

int fat_mkdir(const char *path) {
  struct fat_dir parent;
  char name[FAT_LFN_MAX + 1];
  if (resolve_parent(path, &parent, name))
    return -1;
  return fat_mkdir_at(legacy, parent, name);
}

int fat_mkdir_at(struct fat_volume *v, struct fat_dir parent, const char *name) {
  struct found_entry entry;
  if (!fat_impl_find_entry(v, parent, name, &entry))
    return -1;
  u32 cluster = fat_impl_alloc_cluster(v, 1);
  if (!cluster)
    return -1;
  if (fat_impl_init_dir_cluster(v, cluster, parent) ||
      fat_impl_create_entry(v, parent, name, FAT_ATTR_DIRECTORY, cluster, &entry)) {
    fat_impl_free_chain(v, cluster);
    return -1;
  }
  return 0;
}

long fat_read_dir(const char *path, u32 *index, char *buffer, usize length) {
  struct fat_dir dir;
  struct path_parts parts;
  if (split_path(path, &parts) != 0)
    return -1;
  if (walk_directories(&parts, parts.count, &dir) != 0)
    return -1;
  return fat_impl_read_dir(legacy, dir, index, buffer, length);
}
