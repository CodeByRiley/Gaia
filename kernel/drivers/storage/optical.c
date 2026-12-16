/* ATAPI drives as read-only 512-byte block devices. See optical.h. */
#include <arch/syscall_abi.h>
#include <drivers/storage/blockdev.h>
#include <drivers/storage/optical.h>
#include <memory/hhdm.h>
#include <memory/pmm.h>
#include <sync/spinlock.h>
#include <utilities/errno.h>
#include <utilities/log.h>
#include <utilities/string.h>

#define SCSI_TEST_UNIT_READY 0x00
#define SCSI_REQUEST_SENSE 0x03
#define SCSI_READ_CAPACITY 0x25
#define SCSI_READ_10 0x28

#define SENSE_NOT_READY 0x2
#define SENSE_UNIT_ATTENTION 0x6
#define ASC_MEDIUM_CHANGED 0x28
#define ASC_NO_MEDIUM 0x3A

/* A drive GRUB has just read from is spinning, but a freshly attached one may
 * need a moment, and the first command after reset always answers UNIT
 * ATTENTION. The scheduler is not running yet, so the wait is a bounded spin. */
#define READY_ATTEMPTS 40
#define READY_SPIN 2000000u

#define WINDOW_BYTES (OPTICAL_WINDOW_FRAMES * 4096u)

struct optical_drive {
  struct block_device device; /* Published; .context is this record. */
  struct optical_transport transport;
  struct spinlock lock;
  u64 frames[OPTICAL_WINDOW_FRAMES];
  u32 block_bytes;
  u64 blocks;
  /* Device blocks [window_first, window_first + window_count) are in frames. */
  u64 window_first;
  u32 window_count;
  /* Set once the drive reports its disc changed or gone; reads fail after. */
  int detached;
  char name[BLOCKDEV_NAME_MAX];
};

/* Static: a mount borrows the published device for as long as it is mounted,
 * and drives are never unpublished. */
static struct optical_drive drives[OPTICAL_MAX_DRIVES];
static unsigned drive_count;

static void spin(u32 count) {
  for (u32 i = 0; i < count; i++)
    __asm__ volatile("pause");
}

static void put_be32(u8 *at, u32 value) {
  at[0] = (u8)(value >> 24);
  at[1] = (u8)(value >> 16);
  at[2] = (u8)(value >> 8);
  at[3] = (u8)value;
}

static u32 get_be32(const u8 *at) {
  return ((u32)at[0] << 24) | ((u32)at[1] << 16) | ((u32)at[2] << 8) | at[3];
}

static int send(struct optical_drive *drive, const u8 *cdb, u32 frames, u32 length) {
  return drive->transport.packet(drive->transport.context, cdb, drive->frames, frames, length);
}

/* After a failed command: what does the drive say went wrong? Returns the
 * sense key and stores the additional sense code, or -1 when even REQUEST
 * SENSE fails. Asking also clears a pending UNIT ATTENTION. */
static int request_sense(struct optical_drive *drive, u8 *asc) {
  u8 cdb[OPTICAL_PACKET_BYTES] = {SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0};
  if (send(drive, cdb, 1, 18) != 0)
    return -1;
  const u8 *sense = phys_to_virt(drive->frames[0]);
  *asc            = sense[12];
  return sense[2] & 0xF;
}

/* Wait for a readable disc. 0 when ready, -ENOMEDIUM when the drive is
 * empty, -EIO when it never settles. */
static int wait_ready(struct optical_drive *drive) {
  for (int attempt = 0; attempt < READY_ATTEMPTS; attempt++) {
    u8 cdb[OPTICAL_PACKET_BYTES] = {SCSI_TEST_UNIT_READY};
    if (send(drive, cdb, 0, 0) == 0)
      return 0;
    u8 asc  = 0;
    int key = request_sense(drive, &asc);
    if (key == SENSE_NOT_READY && asc == ASC_NO_MEDIUM)
      return -ENOMEDIUM;
    if (key != SENSE_UNIT_ATTENTION)
      spin(READY_SPIN);
  }
  return -EIO;
}

static int read_capacity(struct optical_drive *drive) {
  u8 cdb[OPTICAL_PACKET_BYTES] = {SCSI_READ_CAPACITY};
  if (send(drive, cdb, 1, 8) != 0)
    return -EIO;
  const u8 *reply = phys_to_virt(drive->frames[0]);
  u64 last        = get_be32(reply);
  u32 block       = get_be32(reply + 4);
  /* Data discs use 2048; accept any whole number of sectors that fits a
   * frame, so a window always holds whole blocks. */
  if (!block || block % BLOCK_SECTOR_SIZE || block > 4096u || last == 0xFFFFFFFFu)
    return -EIO;
  drive->block_bytes = block;
  drive->blocks      = last + 1;
  return 0;
}

/* Read blocks starting at `first` into the window. A failure that the drive
 * explains as a changed or missing disc detaches the device for good. */
static int fill_window(struct optical_drive *drive, u64 first) {
  u32 per_window = WINDOW_BYTES / drive->block_bytes;
  u64 left       = drive->blocks - first;
  u32 count      = left < per_window ? (u32)left : per_window;
  drive->window_count = 0;
  for (int attempt = 0; attempt < 2; attempt++) {
    u8 cdb[OPTICAL_PACKET_BYTES] = {SCSI_READ_10};
    put_be32(cdb + 2, (u32)first);
    cdb[7]    = (u8)(count >> 8);
    cdb[8]    = (u8)count;
    u32 bytes = count * drive->block_bytes;
    if (send(drive, cdb, (bytes + 4095u) / 4096u, bytes) == 0) {
      drive->window_first = first;
      drive->window_count = count;
      return 0;
    }
    u8 asc  = 0;
    int key = request_sense(drive, &asc);
    if ((key == SENSE_UNIT_ATTENTION && asc == ASC_MEDIUM_CHANGED) ||
        (key == SENSE_NOT_READY && asc == ASC_NO_MEDIUM)) {
      log_write_string("optical: disc changed or removed, detaching", drive->name, KERNEL,
                       LOG_WARN);
      drive->detached = 1;
      return -1;
    }
  }
  log_write_hex("optical: read failed at block", first, KERNEL, LOG_ERROR);
  return -1;
}

/* Copy `length` bytes at `offset` inside the window out to `out`. */
static void copy_window(const struct optical_drive *drive, u64 offset, u8 *out, usize length) {
  while (length) {
    u64 frame = offset / 4096u, within = offset % 4096u;
    usize run = 4096u - within;
    if (run > length)
      run = length;
    memcpy(out, (const u8 *)phys_to_virt(drive->frames[frame]) + within, run);
    out += run;
    offset += run;
    length -= run;
  }
}

static int read_sectors(void *context, u64 lba, u32 count, void *buffer) {
  struct optical_drive *drive = context;
  u8 *out                     = buffer;
  u64 offset                  = lba * BLOCK_SECTOR_SIZE;
  u64 length                  = (u64)count * BLOCK_SECTOR_SIZE;
  int result                  = 0;
  spin_lock(&drive->lock);
  while (length && !result) {
    if (drive->detached) {
      result = -1;
      break;
    }
    u64 block = offset / drive->block_bytes;
    if (block < drive->window_first || block >= drive->window_first + drive->window_count) {
      if (fill_window(drive, block) != 0) {
        result = -1;
        break;
      }
    }
    u64 start = offset - drive->window_first * drive->block_bytes;
    u64 avail = (u64)drive->window_count * drive->block_bytes - start;
    usize run = (usize)(length < avail ? length : avail);
    copy_window(drive, start, out, run);
    out += run;
    offset += run;
    length -= run;
  }
  spin_unlock(&drive->lock);
  return result;
}

int optical_publish(const struct optical_transport *transport, const char *label) {
  if (!transport || !transport->packet || !label)
    return -EINVAL;
  if (drive_count >= OPTICAL_MAX_DRIVES) {
    log_write_string("optical: too many drives, ignoring", label, KERNEL, LOG_WARN);
    return -ENOSPC;
  }
  struct optical_drive *drive = &drives[drive_count];
  memset(drive, 0, sizeof(*drive));
  drive->transport = *transport;
  snprintf(drive->name, sizeof(drive->name), "cd%u", drive_count);

  /* The window doubles as the DMA target, so it comes from frames that
   * every transport can reach, not from the heap. */
  int result = -ENOMEM;
  for (u32 i = 0; i < OPTICAL_WINDOW_FRAMES; i++) {
    drive->frames[i] = pmm_alloc_frame_below(1ull << 32);
    if (!drive->frames[i])
      goto fail;
  }
  result = wait_ready(drive);
  if (result == 0)
    result = read_capacity(drive);
  if (result != 0) {
    log_write_string(result == -ENOMEDIUM ? "optical: no disc in" : "optical: drive not ready",
                     label, KERNEL, result == -ENOMEDIUM ? LOG_INFO : LOG_WARN);
    goto fail;
  }
  drive->device = (struct block_device){
      .context = drive,
      .sectors = drive->blocks * (drive->block_bytes / BLOCK_SECTOR_SIZE),
      .read    = read_sectors,
  };
  result = blockdev_register(drive->name, &drive->device, 0, BLOCKDEV_OPTICAL | BLOCKDEV_REMOVABLE);
  if (result != 0)
    goto fail;
  log_write_fmt(KERNEL, LOG_INFO, "optical: %s is %s, %u blocks of %u bytes (%u MiB)", label,
                drive->name, (unsigned)drive->blocks, (unsigned)drive->block_bytes,
                (unsigned)(drive->blocks * drive->block_bytes >> 20));
  drive_count++;
  return 0;
fail:
  for (u32 i = 0; i < OPTICAL_WINDOW_FRAMES; i++)
    if (drive->frames[i])
      pmm_free_frame(drive->frames[i]);
  memset(drive, 0, sizeof(*drive));
  return result;
}
