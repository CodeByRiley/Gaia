/* kernel/drivers/storage/optical.h , read-only block devices over ATAPI.
 *
 * A CD or DVD drive speaks SCSI commands in ATAPI packets and stores 2048-byte
 * blocks, while every filesystem in this kernel reads 512-byte sectors through
 * struct block_device. This adapter bridges the two for any transport that can
 * deliver a packet (AHCI ATAPI ports, legacy IDE channels), so the boot medium
 * is readable after GRUB has gone, whichever controller the drive hangs off.
 *
 * Each drive owns a fixed read-ahead window of OPTICAL_WINDOW_FRAMES frames:
 * a read fetches up to that many device blocks in one command and later reads
 * inside the window are served from it. That bounds the drive's memory at
 * 32 KiB whatever the disc holds, and keeps the sector-sized reads a
 * filesystem issues from becoming one slow drive command each.
 *
 * Media change is fatal to the published device, not to the kernel: once the
 * drive reports that its disc may have changed (or is gone), every later read
 * fails, so a filesystem mounted from the old disc returns EIO instead of
 * reading another disc's blocks as its own.
 *
 * Implementation: kernel/drivers/storage/optical.c.
 */
#ifndef STORAGE_OPTICAL_H
#define STORAGE_OPTICAL_H

#include <drivers/storage/block.h>
#include <utilities/types.h>

#define OPTICAL_PACKET_BYTES 12
#define OPTICAL_WINDOW_FRAMES 8
#define OPTICAL_MAX_DRIVES 4

/* A transport delivers one packet. Data moves device-to-host into `frames`
 * (physical 4 KiB frames, all directly mapped) up to `length` bytes; none for
 * a command without data. 0 on success, -1 on any failure, after which the
 * drive must still accept the next packet. */
struct optical_transport {
  void *context;
  int (*packet)(void *context, const u8 cdb[OPTICAL_PACKET_BYTES], const u64 *frames,
                u32 frame_count, u32 length);
};

/* Bring up the drive behind `transport` and publish it as "cd<N>", read-only
 * and flagged BLOCKDEV_OPTICAL. `label` names the transport in the log
 * ("ahci1", "ide0.1"). 0 on success; -ENOMEDIUM with no disc in the drive,
 * which is not an error worth more than a log line; another negative errno
 * when the drive does not answer. */
int optical_publish(const struct optical_transport *transport, const char *label);

#endif
