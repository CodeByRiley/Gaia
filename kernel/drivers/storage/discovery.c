#include <drivers/storage/ahci.h>
#include <drivers/storage/ahci_block.h>
#include <drivers/storage/blockdev.h>
#include <drivers/storage/discovery.h>
#include <drivers/storage/optical.h>
#include <drivers/storage/partition.h>
#include <drivers/usb/storage/usb_storage.h>

#include <utilities/log.h>
#include <utilities/string.h>

static struct ahci_block_device ahci_disks[AHCI_MAX_PORTS];

/* An ATAPI port, as the optical layer's transport. */
struct ahci_atapi {
  struct AHCI_DEVICE_DATA *controller;
  int port;
};
static struct ahci_atapi ahci_drives[AHCI_MAX_PORTS];

static int ahci_atapi_packet(void *context, const u8 cdb[OPTICAL_PACKET_BYTES], const u64 *frames,
                             u32 frame_count, u32 length) {
  struct ahci_atapi *drive = context;
  u8 packet[AHCI_PACKET_BYTES] = {0};
  memcpy(packet, cdb, OPTICAL_PACKET_BYTES);
  struct ahci_segment segments[OPTICAL_WINDOW_FRAMES];
  if (frame_count > OPTICAL_WINDOW_FRAMES || (u64)frame_count * 4096u < length)
    return -1;
  u32 count = 0;
  for (u32 left = length; left; count++) {
    u32 run         = left < 4096u ? left : 4096u;
    segments[count] = (struct ahci_segment){.physical = frames[count], .bytes = run};
    left -= run;
  }
  return ahci_packet(drive->controller, drive->port, packet, segments, count);
}

static int publish_ahci_optical(struct AHCI_DEVICE_DATA *controller, int port) {
  struct ahci_atapi *drive = &ahci_drives[port];
  if (drive->controller)
    return 0;
  drive->controller = controller;
  drive->port       = port;
  char label[BLOCKDEV_NAME_MAX];
  snprintf(label, sizeof(label), "ahci%d", port);
  struct optical_transport transport = {.context = drive, .packet = ahci_atapi_packet};
  int result = optical_publish(&transport, label);
  if (result != 0)
    drive->controller = 0;
  return result;
}

int storage_publish_ahci_port(struct AHCI_DEVICE_DATA *controller, int port) {
  if (!controller || port < 0 || port >= AHCI_MAX_PORTS)
    return -1;
  if (controller->ports[port].is_active && controller->ports[port].signature == AHCI_SIG_ATAPI)
    return publish_ahci_optical(controller, port);

  struct ahci_block_device *disk = &ahci_disks[port];

  // Already published.
  if (disk->device.context)
    return 0;

  // This initializes the block adapter and identifies disk capacity.
  if (ahci_block_open(disk, controller, port) != 0)
    return -1;

  char name[BLOCKDEV_NAME_MAX];

  // Keep Gaia's existing port-based naming.
  snprintf(name, sizeof(name), "ahci%d", port);

  if (blockdev_register(name, &disk->device, 0, 0) != 0) {
    ahci_block_close(disk);
    return -1;
  }

  if (partition_scan(&disk->device, name, 0) > 0)
    blockdev_set_flags(name, BLOCKDEV_PARTITIONED);

  return 0;
}

int storage_publish_usb(size_t index) {
  const struct block_device *disk = usb_storage_device(index);

  if (!disk)
    return -1;

  char name[BLOCKDEV_NAME_MAX];
  snprintf(name, sizeof(name), "usb%u", (unsigned)index);

  struct block_device existing;

  // Already registered, don't publish twice.
  if (blockdev_lookup(name, &existing) == 0)
    return 0;

  int result = blockdev_register(name, disk, 0, BLOCKDEV_REMOVABLE);
  if (result != 0)
    return result;

  if (partition_scan(disk, name, BLOCKDEV_REMOVABLE) > 0)
    blockdev_set_flags(name, BLOCKDEV_PARTITIONED);

  return 0;
}
