/* kernel/drivers/storage/ide.c , legacy IDE channels, for ATAPI drives only.
 *
 * QEMU's default "-cdrom" and VirtualBox's default optical drive both sit on a
 * PIIX IDE channel, not on AHCI, so without this the disc GRUB booted from is
 * unreachable once the kernel is running. Hard disks on IDE are deliberately
 * not driven: every disk path in Gaia is AHCI or USB, and a second disk driver
 * would be a second write path to keep correct. A disk answers IDENTIFY PACKET
 * DEVICE with an abort, which is how it is told apart and skipped.
 *
 * Transfers are polled PIO with the channel's interrupt masked (nIEN): the
 * probe runs before interrupts are enabled, a drive reads at most a 32 KiB
 * window per command (see optical.h), and PIO needs no DMA bookkeeping. Every
 * wait is a bounded spin on the alternate status register, so a drive that
 * stops answering fails a command instead of hanging the boot.
 */
#include <devices/io.h>
#include <drivers/driver.h>
#include <drivers/storage/optical.h>
#include <memory/hhdm.h>
#include <pci/pci.h>
#include <utilities/log.h>
#include <utilities/string.h>

#define ATA_REG_DATA 0
#define ATA_REG_FEATURES 1
#define ATA_REG_LBA1 4
#define ATA_REG_LBA2 5
#define ATA_REG_DRIVE 6
#define ATA_REG_STATUS 7
#define ATA_REG_COMMAND 7

#define ATA_STATUS_ERR 0x01
#define ATA_STATUS_DRQ 0x08
#define ATA_STATUS_DF 0x20
#define ATA_STATUS_BSY 0x80

#define ATA_CMD_PACKET 0xA0
#define ATA_CMD_IDENTIFY_PACKET 0xA1

#define ATA_CONTROL_NIEN 0x02

/* PIO byte-count limit per DRQ block; even, and below 64 KiB. */
#define PIO_BYTE_LIMIT 0xF800u
#define IDE_SPIN_LIMIT 10000000u

struct ide_drive {
  u16 base, control;
  u8 slave;
};

/* Two channels of two drives; static because a published drive borrows it. */
static struct ide_drive ide_drives[4];
static unsigned ide_drive_count;

static u8 alt_status(const struct ide_drive *drive) { return inb(drive->control); }

/* The 400 ns a device needs after selection before its status means anything. */
static void settle(const struct ide_drive *drive) {
  for (int i = 0; i < 4; i++)
    alt_status(drive);
}

static int wait_not_busy(const struct ide_drive *drive, u8 *status) {
  for (u32 i = 0; i < IDE_SPIN_LIMIT; i++) {
    u8 value = alt_status(drive);
    if (!(value & ATA_STATUS_BSY)) {
      *status = inb(drive->base + ATA_REG_STATUS);
      return 0;
    }
    __asm__ volatile("pause");
  }
  return -1;
}

static void select_drive(const struct ide_drive *drive) {
  outb(drive->base + ATA_REG_DRIVE, (u8)(0xA0 | (drive->slave << 4)));
  settle(drive);
}

/* Store the word at byte `offset` of a transfer into the frame list, or drop
 * it past `length` (a drive may send more than asked, e.g. a full sense block). */
static void store_word(const u64 *frames, u32 length, u32 offset, u16 word) {
  if (offset >= length)
    return;
  u8 *at = (u8 *)phys_to_virt(frames[offset / 4096u]) + offset % 4096u;
  at[0]  = (u8)word;
  if (offset + 1 < length)
    at[1] = (u8)(word >> 8);
}

static int ide_packet(void *context, const u8 cdb[OPTICAL_PACKET_BYTES], const u64 *frames,
                      u32 frame_count, u32 length) {
  const struct ide_drive *drive = context;
  u8 status;
  if ((u64)frame_count * 4096u < length)
    return -1;
  select_drive(drive);
  if (wait_not_busy(drive, &status))
    return -1;
  outb(drive->base + ATA_REG_FEATURES, 0); /* PIO, not DMA */
  outb(drive->base + ATA_REG_LBA1, (u8)PIO_BYTE_LIMIT);
  outb(drive->base + ATA_REG_LBA2, (u8)(PIO_BYTE_LIMIT >> 8));
  outb(drive->base + ATA_REG_COMMAND, ATA_CMD_PACKET);
  settle(drive);
  if (wait_not_busy(drive, &status) || (status & (ATA_STATUS_ERR | ATA_STATUS_DF)) ||
      !(status & ATA_STATUS_DRQ))
    return -1;
  for (int i = 0; i < OPTICAL_PACKET_BYTES; i += 2)
    outw(drive->base + ATA_REG_DATA, (u16)(cdb[i] | (cdb[i + 1] << 8)));
  u32 offset = 0;
  for (;;) {
    settle(drive);
    if (wait_not_busy(drive, &status))
      return -1;
    if (status & (ATA_STATUS_ERR | ATA_STATUS_DF))
      return -1;
    if (!(status & ATA_STATUS_DRQ))
      break;
    u32 bytes = inb(drive->base + ATA_REG_LBA1) | ((u32)inb(drive->base + ATA_REG_LBA2) << 8);
    if (!bytes)
      return -1;
    for (u32 i = 0; i < bytes; i += 2, offset += 2)
      store_word(frames, length, offset, inw(drive->base + ATA_REG_DATA));
  }
  return offset >= length ? 0 : -1;
}

/* An ATAPI device answers IDENTIFY PACKET DEVICE with 256 words whose top
 * two bits of word 0 are 10b; a disk aborts it, an empty slot floats. */
static int is_atapi(const struct ide_drive *drive) {
  select_drive(drive);
  u8 status = inb(drive->base + ATA_REG_STATUS);
  if (status == 0xFF || status == 0x00)
    return 0;
  outb(drive->base + ATA_REG_COMMAND, ATA_CMD_IDENTIFY_PACKET);
  settle(drive);
  if (wait_not_busy(drive, &status) || (status & ATA_STATUS_ERR) || !(status & ATA_STATUS_DRQ))
    return 0;
  u16 word0 = inw(drive->base + ATA_REG_DATA);
  for (int i = 1; i < 256; i++)
    inw(drive->base + ATA_REG_DATA);
  return (word0 >> 14) == 2;
}

static void probe_channel(u16 base, u16 control, unsigned channel) {
  outb(control, ATA_CONTROL_NIEN);
  for (u8 slave = 0; slave < 2 && ide_drive_count < 4; slave++) {
    struct ide_drive *drive = &ide_drives[ide_drive_count];
    *drive = (struct ide_drive){.base = base, .control = control, .slave = slave};
    if (!is_atapi(drive))
      continue;
    char label[16];
    snprintf(label, sizeof(label), "ide%u.%u", channel, slave);
    struct optical_transport transport = {.context = drive, .packet = ide_packet};
    if (optical_publish(&transport, label) == 0)
      ide_drive_count++;
  }
}

static int ide_match(const struct device *dev) {
  return dev->bus == DEVICE_BUS_PCI && dev->bus_info.pci.class_code == 0x01 &&
         dev->bus_info.pci.subclass == 0x01;
}

/* prog_if bit 0 (primary) and bit 2 (secondary) select native mode, where
 * the channel's ports come from BARs; otherwise the ISA-compatible ports. */
static int ide_probe(struct device *dev) {
  struct pci_device *pci = &dev->bus_info.pci;
  pci_enable(pci);
  for (unsigned channel = 0; channel < 2; channel++) {
    u16 base    = channel ? 0x170 : 0x1F0;
    u16 control = channel ? 0x376 : 0x3F6;
    if (pci->prog_if & (1u << (channel * 2))) {
      const struct pci_bar *command = &pci->bar[channel * 2];
      const struct pci_bar *alt     = &pci->bar[channel * 2 + 1];
      if (!command->valid || !command->is_io || !alt->valid || !alt->is_io)
        continue;
      base    = (u16)command->base;
      control = (u16)(alt->base + 2);
    }
    probe_channel(base, control, channel);
  }
  return 0;
}

const struct driver ide_driver = {
    .name  = "IDE (ATAPI)",
    .bus   = DEVICE_BUS_PCI,
    .match = ide_match,
    .probe = ide_probe,
};
