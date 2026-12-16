/* The live layout: a writable FAT root with a read-only FAT volume layered
 * under it (vfs_set_underlay), the way kernel/fs/livemedia.c stacks the RAM
 * root over the extended image on the boot medium.
 *
 * What matters: names the root lacks resolve from the lower volume at the
 * same path, the root's own names win, listings merge without duplicates,
 * nothing can be created, removed or written on the lower volume, and the
 * lower device never sees a single write.
 */
#include "drivers/storage/block.h"
#include "fs/fat/fat_vfs.h"
#include "fs/vfs/vfs.h"
#include "utilities/errno.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SECTOR_SIZE 512
#define TOTAL_SECTORS 70000
#define RESERVED_SECTORS 32
#define FAT_SECTORS 600
#define ROOT_CLUSTER 2

struct __attribute__((packed)) bpb32 {
  uint8_t jump[3];
  char oem[8];
  uint16_t bytes_per_sector;
  uint8_t sectors_per_cluster;
  uint16_t reserved_sectors;
  uint8_t fat_count;
  uint16_t root_entries;
  uint16_t total_sectors_16;
  uint8_t media;
  uint16_t sectors_per_fat_16;
  uint16_t sectors_per_track;
  uint16_t heads;
  uint32_t hidden_sectors;
  uint32_t total_sectors_32;
  uint32_t sectors_per_fat_32;
  uint16_t ext_flags;
  uint16_t version;
  uint32_t root_cluster;
};

struct test_disk {
  unsigned char *bytes;
  size_t size;
  unsigned writes;
};

static int failures;
static int check(int condition, const char *message) {
  if (!condition) {
    printf("FAIL: %s\n", message);
    failures++;
  }
  return !condition;
}

static int read_sectors(void *context, uint64_t lba, uint32_t count, void *out) {
  struct test_disk *disk = context;
  if (lba * SECTOR_SIZE + (uint64_t)count * SECTOR_SIZE > disk->size)
    return -1;
  memcpy(out, disk->bytes + lba * SECTOR_SIZE, (size_t)count * SECTOR_SIZE);
  return 0;
}

static int write_sectors(void *context, uint64_t lba, uint32_t count, const void *in) {
  struct test_disk *disk = context;
  disk->writes++;
  if (lba * SECTOR_SIZE + (uint64_t)count * SECTOR_SIZE > disk->size)
    return -1;
  memcpy(disk->bytes + lba * SECTOR_SIZE, in, (size_t)count * SECTOR_SIZE);
  return 0;
}

static int flush_device(void *context) {
  (void)context;
  return 0;
}

static void format(struct test_disk *disk) {
  disk->size  = (size_t)TOTAL_SECTORS * SECTOR_SIZE;
  disk->bytes = calloc(1, disk->size);
  if (!disk->bytes)
    exit(1);
  struct bpb32 *bpb       = (struct bpb32 *)disk->bytes;
  bpb->bytes_per_sector    = SECTOR_SIZE;
  bpb->sectors_per_cluster = 1;
  bpb->reserved_sectors    = RESERVED_SECTORS;
  bpb->fat_count           = 1;
  bpb->media               = 0xF8;
  bpb->total_sectors_32    = TOTAL_SECTORS;
  bpb->sectors_per_fat_32  = FAT_SECTORS;
  bpb->root_cluster        = ROOT_CLUSTER;
  uint32_t *fat = (uint32_t *)(disk->bytes + (size_t)RESERVED_SECTORS * SECTOR_SIZE);
  fat[0]        = 0x0FFFFFF8u;
  fat[1]        = 0x0FFFFFFFu;
  fat[ROOT_CLUSTER] = 0x0FFFFFFFu;
}

static struct block_device writable(struct test_disk *disk) {
  return (struct block_device){.context = disk,
                               .sectors = disk->size / SECTOR_SIZE,
                               .read    = read_sectors,
                               .write   = write_sectors,
                               .flush   = flush_device};
}

static void put(const char *path, const char *text) {
  struct vfs_file file = {0};
  int ok = vfs_create(path, &file) == 0;
  ok     = ok && vfs_write(&file, text, strlen(text)) == strlen(text);
  vfs_close(&file);
  if (!ok) {
    printf("FAIL: setup could not write %s\n", path);
    failures++;
  }
}

static int reads_as(const char *path, const char *text) {
  struct vfs_file file = {0};
  char buffer[64]      = {0};
  if (vfs_open(path, &file) != 0)
    return 0;
  size_t got = vfs_read(&file, buffer, sizeof(buffer) - 1);
  vfs_close(&file);
  return got == strlen(text) && !memcmp(buffer, text, got);
}

/* How many times `name` appears in the listing of `dir`; -1 on error. */
static int listed(const char *dir, const char *name) {
  uint32_t index = 0;
  int count      = 0;
  struct vfs_dirent entry;
  for (int guard = 0; guard < 1000; guard++) {
    long rc = vfs_read_dir_one(dir, &index, &entry);
    if (rc < 0)
      return -1;
    if (rc == 0)
      return count;
    if (!strcmp(entry.name, name))
      count++;
  }
  return -1;
}

int main(void) {
  struct test_disk lower_disk = {0}, upper_disk = {0};
  format(&lower_disk);
  format(&upper_disk);
  struct block_device lower_rw = writable(&lower_disk);
  struct block_device upper_rw = writable(&upper_disk);

  vfs_init();
  fat_vfs_register();

  /* Populate the extended volume while it is still writable. */
  check(fat_mount_device("/", &lower_rw) == 0, "mount the lower volume to fill it");
  vfs_mkdir("/system");
  vfs_mkdir("/system/bin");
  vfs_mkdir("/system/libexec");
  vfs_mkdir("/games");
  put("/system/bin/gcc", "GCC");
  put("/system/bin/sh.elf", "LOWER-SH");
  put("/system/libexec/cc1", "CC1");
  put("/games/doom.wad", "WAD");
  check(vfs_unmount("/") == 0, "unmount the filled lower volume");

  check(fat_mount_device("/", &upper_rw) == 0, "mount the RAM-like root");
  vfs_mkdir("/system");
  vfs_mkdir("/system/bin");
  put("/system/bin/sh.elf", "UPPER-SH");

  /* The medium has no write path, so FAT mounts it read-only. */
  struct block_device lower_ro = {.context = &lower_disk,
                                  .sectors = lower_disk.size / SECTOR_SIZE,
                                  .read    = read_sectors};
  lower_disk.writes = 0;
  check(fat_mount_device("/live", &lower_ro) == 0, "mount the lower volume read-only");

  struct vfs_stat st;
  check(vfs_stat("/system/bin/gcc", &st) == -ENOENT, "no fallthrough before the underlay is set");
  check(vfs_set_underlay("/") == -EINVAL, "the root cannot underlay itself");
  check(vfs_set_underlay("/nowhere") == -ENOENT, "an underlay must be a mount");
  check(vfs_set_underlay("/live") == 0, "layer /live under the root");

  check(reads_as("/system/bin/gcc", "GCC"), "a lower-only file in a mixed directory");
  check(reads_as("/system/libexec/cc1", "CC1"), "a file in a lower-only directory");
  check(reads_as("/games/doom.wad", "WAD"), "a lower-only top-level directory");
  check(reads_as("/system/bin/sh.elf", "UPPER-SH"), "the root's own name wins");
  check(reads_as("/live/system/bin/sh.elf", "LOWER-SH"), "the lower copy stays reachable at /live");
  check(reads_as("/system/libexec/../bin/gcc", "GCC"), "'..' out of a lower-only directory");
  check(vfs_stat("/system/bin/missing", &st) == -ENOENT, "a name neither layer has");

  check(listed("/system/bin", "sh.elf") == 1, "a shadowed name is listed once");
  check(listed("/system/bin", "gcc") == 1, "a lower-only name is listed");
  check(listed("/system", "libexec") == 1, "a lower-only directory is listed");
  check(listed("/system", "bin") == 1, "a directory both layers have is listed once");
  check(listed("/", "games") == 1, "lower top-level entries are listed in /");
  check(listed("/", "live") == 1, "the mountpoint is still listed once");
  check(listed("/system/libexec", "cc1") == 1, "a lower-only directory lists its own entries");

  /* Nothing on the lower volume changes, and the errors say why. */
  struct vfs_file file = {0};
  check(vfs_create("/system/bin/gcc", &file) == -EROFS, "no root copy shadows a lower file");
  check(vfs_unlink("/system/bin/gcc") == -EROFS, "a lower file cannot be removed");
  check(vfs_rmdir("/games") == -EROFS, "a lower directory cannot be removed");
  check(vfs_mkdir("/games") == -EEXIST, "a lower directory already exists");
  check(vfs_mkdir("/system/libexec/new") == -EROFS, "no directory inside a lower one");
  check(vfs_create("/games/new.sav", &file) == -EROFS, "no file inside a lower directory");
  check(vfs_open("/system/bin/gcc", &file) == 0, "open a lower file");
  check(vfs_file_writable(&file) == -EROFS, "a lower file is not writable");
  check(vfs_write(&file, "x", 1) == 0, "writing a lower file moves nothing");
  check(vfs_truncate(&file) == -EROFS, "truncating a lower file is EROFS");
  check(vfs_unmount("/live") == -EBUSY, "an open lower file pins the underlay");
  vfs_close(&file);
  check(lower_disk.writes == 0, "the read-only device never saw a write");

  /* The root itself is still an ordinary writable volume. */
  check(vfs_create("/system/bin/new.txt", &file) == 0, "create a new name in a mixed directory");
  check(vfs_file_writable(&file) == 0, "a root file is writable");
  vfs_close(&file);
  check(vfs_unlink("/system/bin/new.txt") == 0, "and remove it again");
  check(vfs_sync_all() == 0, "sync both layers");
  check(lower_disk.writes == 0, "sync does not write the read-only device");

  check(vfs_unmount("/live") == 0, "unmount the lower volume");
  check(vfs_stat("/system/bin/gcc", &st) == -ENOENT, "unmounting it ends the fallthrough");
  check(reads_as("/system/bin/sh.elf", "UPPER-SH"), "the root is untouched");
  check(vfs_unmount("/") == 0, "unmount the root");

  free(lower_disk.bytes);
  free(upper_disk.bytes);
  if (failures) {
    printf("vfs_underlay_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("vfs_underlay_test: all checks passed\n");
  return 0;
}
