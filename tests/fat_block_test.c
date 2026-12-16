/* FAT over a file-backed block device, checked against a reference model.
 *
 *   fat_block_test IMAGE [SECOND_IMAGE]
 *
 * IMAGE (and SECOND_IMAGE) must be freshly formatted FAT16/FAT32 volumes, for
 * instance from mkfs.fat; run fsck.fat -n on them afterwards. The images can
 * be far larger than this process's memory: the point of the test is that
 * the FAT engine never needs the volume, or its FAT, resident.
 *
 * Covers mount-time and steady-state heap use, sector and cluster boundaries,
 * unaligned and partial-sector writes, holes, truncation, deletion, long
 * names, directory growth, persistence across remounts, two volumes mounted
 * at once, free-space accounting, and clean failure of a mount that runs out
 * of memory or cannot read its device.
 */
#define _FILE_OFFSET_BITS 64
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "drivers/storage/block.h"
#include "fs/fat/fat.h"
#include "fs/fat/fat_vfs.h"
#include "fs/vfs/vfs.h"

#include <devices/rtc.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#define O_FLAGS (O_RDWR | O_BINARY)
static long long pread_at(int fd, void *buf, size_t n, long long off) {
  if (_lseeki64(fd, off, SEEK_SET) < 0)
    return -1;
  return read(fd, buf, (unsigned)n);
}
static long long pwrite_at(int fd, const void *buf, size_t n, long long off) {
  if (_lseeki64(fd, off, SEEK_SET) < 0)
    return -1;
  return write(fd, buf, (unsigned)n);
}
#else
#define O_FLAGS O_RDWR
#define pread_at(fd, b, n, o) pread(fd, b, n, o)
#define pwrite_at(fd, b, n, o) pwrite(fd, b, n, o)
#endif

/* --- Counting allocator -------------------------------------------------- */

static size_t live_bytes, peak_bytes;
static long fail_after = -1; /* fail the Nth allocation from now; -1 never */

void *kmalloc(size_t n) {
  if (fail_after == 0) {
    fail_after = -1;
    return NULL;
  }
  if (fail_after > 0)
    fail_after--;
  size_t *block = malloc(n + sizeof(size_t) * 2);
  if (!block)
    return NULL;
  block[0] = n;
  live_bytes += n;
  if (live_bytes > peak_bytes)
    peak_bytes = live_bytes;
  return block + 2;
}

void kfree(void *p) {
  if (!p)
    return;
  size_t *block = (size_t *)p - 2;
  live_bytes -= block[0];
  free(block);
}

void log_write(const char *message, uint8_t type, uint8_t level) {
  (void)type;
  (void)level;
  if (getenv("FAT_TEST_LOG"))
    printf("  log: %s\n", message);
}
void log_write_hex(const char *message, uint64_t value, uint8_t type, uint8_t level) {
  (void)type;
  (void)level;
  if (getenv("FAT_TEST_LOG"))
    printf("  log: %s %llx\n", message, (unsigned long long)value);
}
void log_write_fmt(uint8_t type, uint8_t level, const char *fmt, ...) {
  (void)type;
  (void)level;
  (void)fmt;
}
void rtc_read(struct rtc_time *out) {
  if (out)
    memset(out, 0, sizeof(*out));
}

/* --- File-backed device -------------------------------------------------- */

struct file_disk {
  int fd;
  uint64_t reads, writes, bytes_read, bytes_written;
  int fail_reads;
};

static int disk_read(void *context, uint64_t lba, uint32_t count, void *buffer) {
  struct file_disk *disk = context;
  if (disk->fail_reads)
    return -1;
  size_t n = (size_t)count * 512;
  disk->reads++;
  disk->bytes_read += n;
  long long got = pread_at(disk->fd, buffer, n, (long long)(lba * 512));
  if (got < 0)
    return -1;
  if ((size_t)got < n) /* sparse tail of an image file reads as zeroes */
    memset((char *)buffer + got, 0, n - (size_t)got);
  return 0;
}
static int disk_write(void *context, uint64_t lba, uint32_t count, const void *buffer) {
  struct file_disk *disk = context;
  size_t n               = (size_t)count * 512;
  disk->writes++;
  disk->bytes_written += n;
  return pwrite_at(disk->fd, buffer, n, (long long)(lba * 512)) == (long long)n ? 0 : -1;
}
static int disk_flush(void *context) {
  (void)context;
  return 0;
}

static int open_disk(const char *path, struct file_disk *disk, struct block_device *device) {
  memset(disk, 0, sizeof(*disk));
  disk->fd = open(path, O_FLAGS);
  if (disk->fd < 0) {
    perror(path);
    return -1;
  }
  struct stat st;
  if (fstat(disk->fd, &st) != 0)
    return -1;
  *device = (struct block_device){.context = disk,
                                  .sectors = (uint64_t)st.st_size / 512,
                                  .read    = disk_read,
                                  .write   = disk_write,
                                  .flush   = disk_flush};
  return 0;
}

/* --- Reference model --------------------------------------------------- */

static int failures;
static void check(int condition, const char *message) {
  if (!condition) {
    printf("FAIL: %s\n", message);
    failures++;
  }
}

/* prefix + path into out, truncating safely (and without format warnings). */
static void join(char *out, size_t size, const char *prefix, const char *path) {
  size_t at = 0;
  for (const char *p = prefix; *p && at + 1 < size; p++)
    out[at++] = *p;
  for (const char *p = path; *p && at + 1 < size; p++)
    out[at++] = *p;
  out[at] = 0;
}

#define MAX_FILES 64
struct model_file {
  char path[300];
  unsigned char *data;
  size_t size;
  int live;
};
static struct model_file model[MAX_FILES];

static struct model_file *model_add(const char *path) {
  for (int i = 0; i < MAX_FILES; i++)
    if (!model[i].live) {
      memset(&model[i], 0, sizeof(model[i]));
      snprintf(model[i].path, sizeof(model[i].path), "%s", path);
      model[i].live = 1;
      return &model[i];
    }
  return NULL;
}

static void model_write(struct model_file *f, size_t at, const void *bytes, size_t n) {
  if (at + n > f->size) {
    f->data = realloc(f->data, at + n);
    memset(f->data + f->size, 0, at + n - f->size); /* holes read as zero */
    f->size = at + n;
  }
  memcpy(f->data + at, bytes, n);
}

static unsigned rng_state = 12345;
static unsigned rng(void) {
  rng_state = rng_state * 1103515245u + 12345u;
  return rng_state >> 8;
}
static void fill(unsigned char *buffer, size_t n) {
  for (size_t i = 0; i < n; i++)
    buffer[i] = (unsigned char)rng();
}

/* Write through the VFS at `at` and mirror into the model. */
static void do_write(const char *prefix, struct model_file *f, size_t at, size_t n) {
  char path[400];
  join(path, sizeof(path), prefix, f->path);
  unsigned char *bytes = malloc(n ? n : 1);
  fill(bytes, n);
  struct vfs_file file = {0};
  int opened           = vfs_open(path, &file) == 0;
  check(opened, "open model file for writing");
  if (!opened) {
    free(bytes);
    return;
  }
  check(vfs_seek(&file, at) == 0, "seek for write");
  size_t wrote = vfs_write(&file, bytes, n);
  check(wrote == n, "write full length");
  vfs_close(&file);
  model_write(f, at, bytes, wrote);
  free(bytes);
}

static void verify_all(const char *prefix, const char *phase) {
  for (int i = 0; i < MAX_FILES; i++) {
    if (!model[i].live)
      continue;
    char path[400];
    join(path, sizeof(path), prefix, model[i].path);
    struct vfs_file file = {0};
    if (vfs_open(path, &file) != 0) {
      printf("FAIL: %s: cannot open %s\n", phase, path);
      failures++;
      continue;
    }
    unsigned char *got = malloc(model[i].size + 16);
    /* Read in odd-sized pieces so reads cross sector and cluster edges. */
    size_t total = 0;
    for (;;) {
      size_t piece = 1 + rng() % 7000;
      size_t n     = vfs_read(&file, got + total, piece);
      if (!n)
        break;
      total += n;
      if (total > model[i].size)
        break;
    }
    vfs_close(&file);
    if (total != model[i].size || memcmp(got, model[i].data, model[i].size)) {
      printf("FAIL: %s: %s differs (size %zu, expected %zu)\n",
             phase,
             path,
             total,
             model[i].size);
      failures++;
    }
    free(got);
  }
}

/* --- Scenario ------------------------------------------------------------ */

static void exercise(const char *prefix, uint32_t cluster) {
  char path[400];
#define P(s) (join(path, sizeof(path), prefix, s), path)
  check(vfs_mkdir(P("/tree")) == 0, "mkdir /tree");
  check(vfs_mkdir(P("/tree/A directory with a long name")) == 0, "mkdir long-named directory");

  /* Sizes straddling sector and cluster edges. */
  size_t sizes[] = {0, 1, 511, 512, 513, 4095, 4096, 4097,
                    cluster - 1, cluster, cluster + 1, 3 * (size_t)cluster + 7, 200000};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    char name[300];
    snprintf(name, sizeof(name), "/tree/A directory with a long name/file number %02zu.bin", i);
    struct vfs_file file = {0};
    check(vfs_create(P(name), &file) == 0, "create boundary file");
    vfs_close(&file);
    struct model_file *f = model_add(name);
    if (sizes[i])
      do_write(prefix, f, 0, sizes[i]);
  }

  /* Unaligned overwrites inside, across and past the end of a file. */
  struct model_file *target = &model[11];
  do_write(prefix, target, 3, 10);
  do_write(prefix, target, cluster - 5, 10);
  do_write(prefix, target, 511, 2);
  do_write(prefix, target, target->size - 1, 600);
  /* A hole: seek past EOF and write; the gap must read as zeroes. */
  do_write(prefix, &model[2], 3 * (size_t)cluster + 100, 50);

  /* Long and maximal names. */
  /* At the root, so the path stays inside VFS_PATH_MAX. */
  char longest[300] = "/";
  for (int i = 0; i < 255; i++)
    longest[1 + i] = (char)('a' + i % 26);
  longest[1 + 255] = 0;
  struct vfs_file file = {0};
  check(vfs_create(P(longest), &file) == 0, "create a 255-character name");
  vfs_close(&file);
  do_write(prefix, model_add(longest), 0, 1234);

  /* Many entries force the directory across several clusters. */
  check(vfs_mkdir(P("/many")) == 0, "mkdir /many");
  for (int i = 0; i < 40; i++) {
    char name[300];
    snprintf(name, sizeof(name), "/many/entry with a fairly long file name %03d.txt", i);
    check(vfs_create(P(name), &file) == 0, "create directory-growth entry");
    vfs_close(&file);
    if (i % 3 == 0)
      do_write(prefix, model_add(name), 0, 1 + i * 37);
  }
  /* Remove every other one, then reuse the slots. */
  for (int i = 1; i < 40; i += 2) {
    char name[300];
    snprintf(name, sizeof(name), "/many/entry with a fairly long file name %03d.txt", i);
    if (i % 3 != 0)
      check(vfs_unlink(P(name)) == 0, "unlink directory-growth entry");
  }
  for (int i = 0; i < 6; i++) {
    char name[300];
    snprintf(name, sizeof(name), "/many/reused %d", i);
    check(vfs_create(P(name), &file) == 0, "reuse freed directory slots");
    vfs_close(&file);
  }

  /* Truncate and delete with model updates. */
  join(path, sizeof(path), prefix, model[12].path);
  check(vfs_open(path, &file) == 0 && vfs_truncate(&file) == 0, "truncate large file");
  vfs_close(&file);
  free(model[12].data);
  model[12].data = NULL;
  model[12].size = 0;
  do_write(prefix, &model[12], 0, 7777);

  join(path, sizeof(path), prefix, model[10].path);
  check(vfs_unlink(path) == 0, "delete a file");
  model[10].live = 0;

  check(vfs_mkdir(P("/tree/empty")) == 0 && vfs_rmdir(P("/tree/empty")) == 0,
        "create and remove an empty directory");
  check(vfs_rmdir(P("/tree")) < 0, "non-empty directory is not removed");
#undef P
}

/* Repeated rewrites of the same files: integrity after many cycles. */
static void churn(const char *prefix, int rounds) {
  for (int r = 0; r < rounds; r++)
    for (int i = 0; i < MAX_FILES; i++)
      if (model[i].live && model[i].size && rng() % 3 == 0) {
        size_t at = rng() % (model[i].size + 1);
        do_write(prefix, &model[i], at, 1 + rng() % 9000);
      }
}

static uint64_t free_bytes(const char *mount_path) {
  for (size_t slot = 0; slot < VFS_MAX_MOUNTS; slot++) {
    struct vfs_mount_info info;
    if (vfs_mount_describe(slot, &info) == 0 && !strcmp(info.path, mount_path))
      return info.free_bytes;
  }
  return 0;
}

/* Reading a long file front to back moves each byte once. The VFS rebuilds
 * its FAT cursor on every read call; if that meant re-walking the chain from
 * the first cluster, device traffic would grow with the square of the file
 * once the FAT outgrows the sector cache, as it does here on the small-
 * cluster geometries (20000 clusters of 512 bytes need 80 KiB of FAT32). */
static void stream(const char *prefix, uint32_t cluster, struct file_disk *disk) {
  char path[400];
  join(path, sizeof(path), prefix, "/stream.bin");
  uint64_t size = (uint64_t)cluster * 20000;
  uint64_t room = free_bytes(prefix[0] ? prefix : "/") / 2;
  if (size > room)
    size = room;
  if (size > 64ull << 20)
    size = 64ull << 20;
  size -= size % 4096;
  static unsigned char chunk[65536], back[4096];
  struct vfs_file file = {0};
  check(vfs_create(path, &file) == 0, "create stream file");
  for (uint64_t at = 0; at < size; at += sizeof(chunk)) {
    size_t n = size - at < sizeof(chunk) ? (size_t)(size - at) : sizeof(chunk);
    for (size_t i = 0; i < n; i += 4)
      memcpy(chunk + i, &(uint32_t){(uint32_t)((at + i) / 4)}, 4);
    check(vfs_write(&file, chunk, n) == n, "write stream file");
  }
  vfs_close(&file);

  check(vfs_open(path, &file) == 0, "open stream file");
  disk->bytes_read = 0;
  int same         = 1;
  for (uint64_t at = 0; at < size; at += sizeof(back)) {
    if (vfs_read(&file, back, sizeof(back)) != sizeof(back)) {
      same = 0;
      break;
    }
    for (size_t i = 0; i < sizeof(back); i += 4)
      same &= *(uint32_t *)(back + i) == (uint32_t)((at + i) / 4);
  }
  vfs_close(&file);
  printf("stream: %llu KiB file read in 4 KiB calls, %llu KiB from the device\n",
         (unsigned long long)(size >> 10), (unsigned long long)(disk->bytes_read >> 10));
  check(same, "stream file reads back intact");
  check(disk->bytes_read <= 2 * size + (1 << 20), "sequential read traffic is linear in size");
  check(vfs_unlink(path) == 0, "remove stream file");
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s IMAGE [SECOND_IMAGE]\n", argv[0]);
    return 2;
  }
  setvbuf(stdout, NULL, _IONBF, 0);
  struct file_disk disk, disk2;
  struct block_device device, device2;
  if (open_disk(argv[1], &disk, &device))
    return 2;

  vfs_init();
  fat_vfs_register();

  /* Failed mounts leave nothing behind. */
  size_t baseline = live_bytes;
  disk.fail_reads = 1;
  check(fat_mount_device("/", &device) == -5 /* -EIO */, "unreadable device reports EIO");
  disk.fail_reads = 0;
  check(live_bytes == baseline, "failed read mount releases everything");
  for (long n = 0; n < 3; n++) {
    fail_after = n;
    int result = fat_mount_device("/", &device);
    fail_after = -1;
    check(result == -12 /* -ENOMEM */, "allocation failure during mount reports ENOMEM");
    check(live_bytes == baseline, "failed allocation mount releases everything");
  }

  /* Mount cost does not depend on volume size. */
  disk.reads = disk.bytes_read = 0;
  check(fat_mount_device("/", &device) == 0, "mount the image");
  size_t mount_bytes = live_bytes - baseline;
  printf("volume: %llu MiB, mount heap: %zu bytes, mount device reads: %llu (%llu bytes)\n",
         (unsigned long long)(device.sectors / 2048),
         mount_bytes,
         (unsigned long long)disk.reads,
         (unsigned long long)disk.bytes_read);
  check(mount_bytes < 96 * 1024, "mount allocates under 96 KiB whatever the volume size");

  struct vfs_stat root;
  check(vfs_stat("/", &root) == 0, "stat the root");
  uint32_t cluster = root.block_size;
  printf("cluster size: %u\n", cluster);

  uint64_t free_before = free_bytes("/");
  exercise("", cluster);
  verify_all("", "after writes");
  churn("", 4);
  verify_all("", "after churn");
  check(free_bytes("/") < free_before, "free space shrinks after writing");
  stream("", cluster, &disk);
  printf("heap after workload: %zu bytes live, %zu peak\n", live_bytes - baseline, peak_bytes);
  check(live_bytes - baseline < 128 * 1024, "steady-state heap stays bounded");

  /* Two FAT volumes at once. */
  if (argc > 2) {
    if (open_disk(argv[2], &disk2, &device2))
      return 2;
    check(fat_mount_device("/second", &device2) == 0, "mount a second FAT volume");
    struct vfs_stat second_root;
    check(vfs_stat("/second", &second_root) == 0, "stat the second root");
    struct vfs_file file = {0};
    check(vfs_create("/second/only-here.txt", &file) == 0 && vfs_write(&file, "2nd", 3) == 3,
          "write on the second volume");
    vfs_close(&file);
    struct vfs_stat st;
    check(vfs_stat("/only-here.txt", &st) < 0, "first volume does not see second's file");
    verify_all("", "first volume while second is mounted");
    check(vfs_unmount("/second") == 0, "unmount the second volume");
    check(fat_mount_device("/second", &device2) == 0 &&
              vfs_stat("/second/only-here.txt", &st) == 0 && st.size == 3,
          "second volume persists independently");
    check(vfs_unmount("/second") == 0, "unmount the second volume again");
  }

  check(vfs_sync_all() == 0, "sync");
  uint64_t free_after = free_bytes("/");
  check(vfs_unmount("/") == 0, "unmount");
  check(live_bytes == baseline, "unmount releases every allocation");

  /* Remount: everything persisted, free count agrees with a fresh scan. */
  check(fat_mount_device("/", &device) == 0, "remount");
  verify_all("", "after remount");
  check(free_bytes("/") == free_after, "fresh free-space count matches the tracked one");
  check(vfs_unmount("/") == 0, "final unmount");
  close(disk.fd);

  if (failures) {
    printf("fat_block_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("fat_block_test: all checks passed\n");
  return 0;
}
