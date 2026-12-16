# Split Boot Filesystem and Streamed Live Environment

## Objective

After completing and validating the FAT32 block-based I/O migration, redesign Gaia's live ISO boot architecture to separate essential resident system files from nonessential disk-backed content.

The goal is to significantly reduce baseline physical memory consumption without sacrificing the functionality of the full Gaia distribution, including its native development toolchain.

This is an incremental extension of Gaia's existing boot, VFS and storage architecture, not a rewrite.

## 1. Background

Currently, GRUB loads the entire `disk.img` filesystem into physical memory using Multiboot2:

```cfg
multiboot2 /boot/kernel.bin
module2 /boot/disk.img "rootfs"
boot
```

The PMM reserves the entire module, and Gaia subsequently mounts it as a RAM-backed filesystem.

This means that every packaged file, filesystem metadata structure and unused portion of the image consumes physical memory for the entire session.

Recent testing with a 256 MiB VirtualBox configuration showed approximately 11 MiB of available physical memory immediately following PMM initialization.

The native development toolchain, optional applications, firmware, games and media should not need to remain resident in physical memory merely because they are included in the distribution.

## 2. Prerequisites

Complete and validate the FAT32 block-based I/O migration before starting this task.

Read the project instructions and inspect the current implementations of:

- Multiboot2 initialization.
- PMM and module reservation.
- VFS and mountpoint resolution.
- Block device infrastructure.
- AHCI and ATAPI capabilities.
- FAT and ext2 filesystems.
- Root filesystem discovery.
- Process loading.
- ISO and filesystem image generation.
- Native development toolchain packaging.

Reuse existing implementations wherever possible.

## 3. Split the live filesystem

Separate the distribution into two logical filesystem components.

### Essential root filesystem

A small RAM-backed filesystem loaded by GRUB as the Multiboot2 rootfs module.

Include everything required to boot Gaia into a functional desktop and recovery shell without accessing the secondary filesystem.

This should include:

- Heimdall.
- Shell and essential command-line utilities.
- Networking services.
- Required runtime libraries.
- System configuration.
- Required fonts, icons and desktop assets.
- Essential storage, mounting and installation utilities.
- Any firmware required during early initialization.

Determine the actual dependency requirements from the existing code rather than relying exclusively on this list.

### Extended filesystem

A disk-backed filesystem containing nonessential content accessed on demand.

This should include:

- Native GCC and G++ toolchains.
- Binutils.
- Development headers.
- Static libraries and compiler support files.
- Optional applications.
- Games.
- Music and other media.
- Firmware not required during early initialization.
- Optional resources and development utilities.

The extended filesystem must not be loaded into physical memory in its entirety.

## 4. ISO layout and boot configuration

Consider the following logical ISO layout:

```text
gaia.iso
├── boot/
│   ├── kernel.bin
│   ├── rootfs.img
│   └── grub/
├── EFI/
└── packages/
    └── ...
```

Alternatively, package the extended filesystem as a separate filesystem image within the ISO.

Evaluate which approach best fits Gaia's existing architecture:

1. Store extended files directly in ISO9660.
2. Store a block-backed FAT or ext2 image within ISO9660.

Prefer the simpler implementation that preserves existing functionality and avoids unnecessary filesystem layering.

GRUB must only load the kernel and essential root filesystem into RAM.

Do not register the extended filesystem as a Multiboot2 module.

Preserve both legacy BIOS and UEFI boot support.

## 5. Boot-medium access

Implement or extend the required storage support so Gaia can access the medium from which it was booted after GRUB has transferred control.

Investigate existing support before introducing new drivers.

Where necessary, implement:

- ATAPI optical device support.
- Read-only ISO9660 filesystem support.
- Boot-medium discovery and identification.
- File-backed block devices if using a nested filesystem image.

Ensure the architecture can accommodate virtual optical drives, physical optical drives and USB-based installation media where supported by Gaia's storage drivers.

Do not assume GRUB's internal filesystem or device handles remain available after the bootloader handoff.

Do not identify the boot medium solely by selecting the first available optical drive or storage device.

Handle missing, inaccessible or removed boot media gracefully.

## 6. VFS integration and namespace preservation

Extended filesystem content should remain accessible through Gaia's existing filesystem namespace wherever practical.

For example:

| Path | Intended backing |
|---|---|
| `/system/bin` | Essential and extended content |
| `/system/fonts` | RAM |
| `/system/icons` | RAM |
| `/etc` | RAM |
| `/system/libexec` | Disk |
| `/system/include` | Disk |
| `/system/lib` | Essential and extended content |
| `/usr/bin` | Essential and extended content |
| `/games` | Disk |
| `/music` | Disk |

The native toolchain must continue to work without requiring unnecessary changes to its configured installation prefixes.

Investigate mixed directories carefully. Mounting a secondary filesystem over an existing directory must not inadvertently hide essential files.

Evaluate existing VFS capabilities and determine whether separate mountpoints, path restructuring, merged directory resolution or a lightweight overlay mechanism are appropriate.

Do not implement a general-purpose overlay filesystem unless it is genuinely warranted.

Respect the read-only nature of optical media. Provide clear and appropriate behaviour when userspace attempts to modify disk-backed live content.

## 7. On-demand file access

Extended filesystem files must be accessed through bounded block-based I/O.

Ensure that:

- Mounting does not allocate memory proportional to filesystem capacity.
- Directory enumeration does not require reading the entire filesystem.
- File contents are fetched as required.
- Executables can be launched directly from the extended filesystem.
- Existing process loading and executable mapping behaviour remains compatible.
- Temporary buffers and caches have bounded memory consumption.
- Resources are released when no longer required.

Demand-paged executable loading is not a prerequisite for this task unless existing architecture makes it necessary.

Reuse the block-based infrastructure established by ext2 and the FAT32 migration.

## 8. Build and packaging changes

Extend the existing build scripts to generate the essential and extended filesystem components.

Inspect and preserve the existing functionality of:

- `tools/create_disk.sh`
- `tools/build_iso.sh`
- `tools/update_disk.py`
- Userspace target manifests.
- Toolchain packaging.
- Existing filesystem selection options.
- Existing ELF stripping behaviour.

Support explicit build configurations for:

- Minimal recovery/live ISO.
- Full streamed live ISO.
- Full disk installation image.

Keep the existing build graph authoritative when selecting executables. Stale or disabled userspace binaries must not be included accidentally.

Avoid duplicating files between the essential and extended filesystems unless required for correctness.

Report the resulting sizes of both filesystem components and the total ISO.

## 9. Installed system compatibility

Preserve the ability to boot Gaia from an installed FAT or ext2 root filesystem.

An installed system must not depend on the original ISO remaining attached.

The split live filesystem architecture should provide a foundation for a future installer that transfers both filesystem components onto a persistent root filesystem.

Do not implement a complete installer as part of this task.

Investigate whether unused Multiboot2 rootfs modules can be safely reclaimed when booting from an installed physical root filesystem.

Only release module frames after confirming that no VFS mount, driver or other subsystem retains references to them.

## 10. Failure handling

Gaia must remain capable of booting into its essential environment if the extended filesystem cannot be mounted.

Failures accessing optional files should produce appropriate filesystem errors rather than:

- Kernel panics.
- Indefinite blocking.
- Physical memory exhaustion.
- Failed essential userspace initialization.
- Silent corruption.

Provide useful diagnostics identifying the boot medium, extended filesystem location, mount status and failure reason.

## 11. Memory diagnostics

Improve PMM initialization diagnostics to report:

- Total physical memory.
- Usable physical memory.
- Reserved physical memory.
- Kernel image size.
- Multiboot2 module sizes.
- Available physical frames.
- Available general-purpose physical memory.

Distinguish bitmap address-space coverage from actual usable physical RAM.

Measure physical memory consumption before and after mounting the extended filesystem.

## 12. Validation

Build and test the resulting architecture using the existing validation infrastructure.

Validate:

- Minimal ISO boot.
- Full streamed ISO boot.
- Legacy BIOS boot.
- UEFI boot.
- VirtualBox and QEMU compatibility.
- Booting with 256 MiB RAM.
- Booting with larger memory configurations.
- Booting with an empty attached FAT32 drive.
- Booting from installed FAT and ext2 root filesystems.
- Booting when the extended filesystem is unavailable.
- Running Heimdall and the fallback shell.
- Launching applications from the extended filesystem.
- Native GCC and G++ compilation.
- Linking against packaged development libraries.
- Reading large optional files without excessive memory consumption.
- Read-only filesystem error handling.
- Multiple attached storage devices.

Where practical, increase the extended filesystem size substantially and confirm that baseline physical memory consumption remains approximately constant.

Report actual measured memory consumption and boot-image sizes before and after the implementation.

Explicitly report any tests that cannot be executed.

## 13. Implementation constraints

- Complete the FAT32 migration first.
- Follow existing Gaia coding conventions.
- Preserve the existing BIOS and UEFI boot architecture.
- Reuse the existing VFS and block device infrastructure.
- Avoid unnecessary abstractions and duplicated implementations.
- Do not regress FAT, ext2 or existing ramdisk functionality.
- Do not require increased VM memory.
- Do not solve the problem by removing the native development toolchain from the full distribution.
- Do not load the extended filesystem into RAM as a workaround.
- Do not commit changes unless explicitly requested.

## Completion criteria

Gaia should be capable of booting its full live distribution with substantially less resident memory than the total size of the packaged filesystem.

The essential environment must remain independently bootable, while optional applications, development tools and resources are accessed directly from the boot medium as required.

Provide a final implementation report describing:

- Architectural decisions and rationale.
- Files modified.
- Storage and filesystem capabilities implemented.
- Build and packaging changes.
- VFS namespace changes.
- Memory consumption improvements.
- Validation results.
- Remaining limitations.