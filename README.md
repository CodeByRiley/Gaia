# Gaia

Gaia is an experimental x86_64 operating system written from scratch. It boots through GRUB using Multiboot2, runs applications in ring 3, and includes a graphical desktop, its own system libraries, and a growing subset of the Linux syscall ABI.

Most userspace programs are statically linked with musl. Gaia-specific services such as windowing, graphics, audio, IPC and process inspection are exposed through `libgaia`.

Development and testing are primarily done in QEMU. Gaia is not a general-purpose or security-hardened operating system, and bare-metal support is experimental.

## Features

- **Kernel:** SMP, ACPI and LAPIC, preemptive scheduling, isolated address spaces, demand paging, native threads, futexes, IPC and shared memory.
- **Executables:** ELF64 and PE32+ loading, with statically linked musl applications and a separate PE startup layer.
- **Storage:** a virtual filesystem with writable FAT16, FAT32 and ext2, VFAT long filenames, AHCI storage and USB storage support.
- **Graphics:** the Heimdall desktop, movable and resizable windows, TTF text rendering, VBE/GOP framebuffer support, virtio-gpu and VirtualBox VMSVGA display and resizing. NVIDIA GSP display support is still experimental.
- **Devices:** PCI discovery, e1000 networking, Sound Blaster 16 audio, and UHCI/EHCI USB.
- **Networking:** Ethernet, ARP, IPv4, ICMP, UDP sockets, interface statistics and packet capture.
- **Applications:** the Skald shell, command-line utilities, graphical tools, HolyD, an optional Doom port and an experimental NetSurf port.
- **Boot:** BIOS and UEFI support through a hybrid GRUB ISO, with a streamed live filesystem that keeps the essential system in RAM and reads larger resources from the boot medium.

## Getting started

Native Linux is the primary development environment. The build no longer requires WSL when running on Linux.

### Requirements

Install the following tools on the host:

| Tool | Purpose |
| --- | --- |
| GCC and G++, GNU Make, Bash | Host tools and builds |
| `x86_64-elf-gcc` and binutils | Kernel and ELF userspace; GCC 14 or newer is required |
| `x86_64-w64-mingw32-gcc` and binutils | PE32+ compatibility programs |
| NASM | x86_64 assembly |
| Python 3 (available as `python` and `python3`) | Generated assembly offsets, symbols and tests |
| GRUB BIOS and x86_64 EFI modules, xorriso, mtools | Bootable ISO creation |
| dosfstools, e2fsprogs | FAT and ext2 disk images |
| QEMU with OVMF, SDL and virtio graphics | Running Gaia |

On Fedora and Fedora-based distributions, most host dependencies can be installed with:

```bash
sudo dnf install git gcc gcc-c++ make nasm python3 python-unversioned-command \
    mingw64-gcc mingw64-binutils grub2-tools grub2-tools-extra \
    grub2-pc-modules grub2-efi-x64-modules xorriso mtools dosfstools e2fsprogs \
    qemu-system-x86 edk2-ovmf qemu-ui-sdl qemu-audio-sdl \
    qemu-device-display-virtio-vga-gl
```

Install the bare-metal `x86_64-elf` toolchain separately. Gaia uses two distinct cross-toolchains:

- `x86_64-elf`: builds the kernel and freestanding ELF userspace.
- `x86_64-unknown-gaia`: targets Gaia's own hosted ABI and SDK. It requires Gaia-specific GCC and binutils patches.

The Linux-hosted Gaia cross-compiler can be rebuilt using [`tools/build-gaia-cross.sh`](tools/build-gaia-cross.sh) with patched source trees and an existing Gaia sysroot. It does not build or replace the separate `x86_64-elf` toolchain.

For toolchains installed under `~/opt/gaia`, add their binaries to your shell's PATH:

```bash
export PATH="$HOME/opt/gaia/bin:$PATH"
```

### Clone

```bash
git clone --recursive https://github.com/CodeByRiley/Gaia.git
cd Gaia
```

For an existing checkout, initialise the submodules with:

```bash
git submodule update --init --recursive
```

Use a repository path without spaces. Some Make and toolchain build rules do not handle spaces in source paths.

### Build and run

```bash
bash tools/build.sh
bash tools/run.sh
```

The build script uses all available CPU cores by default and builds both the bootable ISO and a separate full disk image. The run script boots the ISO in QEMU with UEFI firmware.

To build the same system with an ext2 root filesystem:

```bash
bash tools/build.sh FS=EXT2
bash tools/run.sh
```

To attach the full disk image as an additional writable disk:

```bash
bash tools/run.sh FS=EXT2 ATTACH_DISK=1
```

The attached disk does not replace the ISO's live root; QEMU still boots from the ISO.

Optional QEMU settings include:

```bash
QEMU_ACCEL=kvm bash tools/run.sh
QEMU_XRES=1920 QEMU_YRES=1080 bash tools/run.sh
QEMU_GL=0 bash tools/run.sh
```

KVM requires access to `/dev/kvm`. TCG is the default for emulation and is useful for testing a wider range of CPU configurations. Disable GL if the host's graphics driver or virgl backend causes issues.

The launcher uses a fresh copy of the OVMF variable store on each boot. It also configures four virtual CPUs, 2 GiB of RAM, virtio graphics, an e1000 interface, SB16 audio, a USB tablet and Gaia's clipboard channel.

## Building

The Bash wrapper accepts the following options:

| Option | Meaning |
| --- | --- |
| `FS=FAT32` / `FS=EXT2` | Select the root filesystem format (FAT by default) |
| `BUILD_DOOM=1` | Include Doom |
| `BUILD_NETSURF=1` | Include NetSurf |
| `BUILD_ALL=1` | Enable both optional ports |
| `CLEAN=1` | Rebuild userspace from scratch |
| `JOBS=4` | Set the parallel job count as an environment variable |

For example:

```bash
bash tools/build.sh FS=EXT2 BUILD_ALL=1 CLEAN=1
```

You can also invoke individual Make targets directly:

| Target | Description |
| --- | --- |
| `make kernel` | Compile and link the kernel |
| `make userspace` | Build musl, userspace libraries and applications |
| `make build-x86_64` | Build the kernel, live filesystem images and bootable ISO |
| `make disk-image` | Build the full standalone root filesystem image |
| `make clangd` | Generate `compile_commands.json` |
| `make clean` | Remove generated kernel, userspace and image outputs |

To build the full disk and ISO directly with Make:

```bash
make -j$(nproc) build-x86_64 disk-image ROOTFS_TYPE=ext2
```

The raw Makefile accepts `ROOTFS_TYPE=fat|ext2`, `BUILD_DOOM=1`, `BUILD_NETSURF=1` and `USERSPACE_CLEAN=1`. Unlike the wrapper, the ISO target does not automatically create a separate standalone disk in the default streamed layout.

Doom and NetSurf are optional. A normal build does not require their source and resource files, music, or NVIDIA firmware. [DoomGeneric](https://github.com/ozkl/doomgeneric) does not include game assets; provide a compatible WAD separately if you want to run Doom.

### Images and boot layouts

`ISO_LAYOUT` selects how the root filesystem is distributed:

| Layout | Loaded into RAM | Stored on the ISO |
| --- | --- | --- |
| `streamed` (default) | Essential system | Extended read-only image |
| `minimal` | Essential system only | No extended payload |
| `monolithic` | Entire distribution | No separate extended image |

The main build outputs are:

```text
dist/x86_64/kernel.bin  Linked kernel
dist/x86_64/kernel.iso  Bootable BIOS/UEFI ISO
build/rootfs-fat.img    Essential FAT image
build/rootfs-ext2.img   Essential ext2 image
build/extended.img      Extended read-only FAT image
build/disk-fat.img      Full standalone FAT image
build/disk-ext2.img     Full standalone ext2 image
```

The kernel is linked in two passes, with the second pass embedding a generated symbol table. The build also generates assembly offsets from C definitions so shared structure layouts stay consistent.

The image builder separates the essential system (applications, configuration, fonts and desktop resources) from the extended payload (toolchain, libraries, headers, media and optional assets). In a streamed ISO, the essential image is loaded by GRUB as `/boot/rootfs.img`. Gaia locates the boot medium using a unique media ID and mounts `/boot/extended.img` read-only under the root filesystem. If that image is unavailable, the essential environment still boots.

`tools/build_iso.sh` assembles the ISO in a temporary directory. It generates a legacy BIOS boot image and a compact EFI loader with the required GRUB modules, then sizes the EFI FAT image dynamically. GRUB's tools and module directories must come from the same installation.

### Editor integration

The repository includes [Zed tasks](.zed/tasks.json) for building FAT/ext2 images, creating standalone disks and running QEMU.

The tasks currently use `~/gaia-src`. If your checkout is on a drive whose path contains spaces, a bind mount provides a space-free path without duplicating the repository. Run the following from the repository root:

```bash
mkdir -p "$HOME/gaia-src"
sudo mount --bind "$PWD" "$HOME/gaia-src"
```

Open `~/gaia-src` in Zed. The bind mount is temporary and must be recreated after a reboot. Alternatively, use a space-free checkout and update the task paths to match.

The Makefile retains its older Windows/MSYS2 and WSL support, but the Linux Bash workflow is the current development path.

## Using Gaia

Gaia starts Heimdall, the graphical desktop, and Skald, the interactive shell.

Some commands to try:

```text
help
ls /
tree /
hello
btop
notepad &
uidemo &
netmon &
ping 10.0.2.2
holyd holyd/samples/gui.hd
```

Programs can be invoked without the `.elf` suffix. Append `&` to start a background job. Skald supports tab completion, built-ins, working directories and executable lookup using PATH.

The default search path is:

```text
/bin:/usr/bin:/usr/local/bin:/system/bin
```

Core applications and system utilities live in `/system/bin`. Programs in `/usr/bin` include normal applications and development tools.

### Userspace and HolyD

Gaia uses musl 1.2.6 for its regular ELF applications. The kernel implements the subset of Linux x86_64 syscall ABI required by supported static programs, including file operations, directory iteration, memory mapping, time, polling, TLS, process exit and UDP sockets.

`libgaia` provides the platform-specific interfaces for graphics, Heimdall IPC, console operations, fonts, audio, input and system inspection.

The original hand-written libc is still used by programs that cannot yet use musl, including the native thread test and Doom port. PE applications use a separate MinGW-compatible startup and syscall layer.

[HolyD](https://github.com/CodeByRiley/HolyD) is a separate language project included as a submodule under `userspace/bin/holyd`. Its compiler, VM and native windowing and UDP interfaces run inside Gaia. HolyD also has standalone Windows and Linux builds.

To build and run its Linux desktop sample, install SDL3 development headers and libraries, then:

```bash
cd userspace/bin/holyd
make
./holyd samples/gui.hd
```

### Networking

The default QEMU environment uses a static IPv4 configuration:

| Setting | Value |
| --- | --- |
| Guest address | `10.0.2.30/24` |
| Gateway | `10.0.2.2` |
| UDP forwarding | `127.0.0.1:5000` to guest port 5000 |
| TCP forwarding | `127.0.0.1:2222` to guest port 22 |

The TCP forwarding rule is configured by QEMU; it does not imply that Gaia currently implements TCP or runs an SSH service.

Use `ping 10.0.2.2` to test the network path, `netmon` to inspect interface counters and packet captures, and `udpecho` to exercise the userspace socket API. The kernel also provides a UDP echo service on port 5000.

## Testing

Run host-side regression tests with:

```bash
make test-host
```

The host suite covers memory management, VFS and filesystem behavior, stdio, BMP decoding, graphics helpers, framebuffer damage and the HolyD compiler. `make test` is an alias for `test-host`. Set `HOST_CC` to override the host compiler.

The heavier QEMU suite exercises SMP, process and window lifetime, storage and partitioning, Muse, Hermes, graphics resizing, networking, USB, path lookup and kernel panics. The `test-qemu-heavy` target still uses its legacy WSL invocation; native Linux integration for that target remains to be migrated. Individual test scripts live in `tests/` and have their own configuration and timeout options.

## Repository layout

```text
kernel/       Kernel, drivers, memory, scheduling, filesystems and networking
userspace/    Applications, compatibility layers, libgaia and musl
boot/         Linker scripts and GRUB configuration
rootfs/       System resources, icons, fonts, and optional assets
tools/        Cross-toolchain, build, image, QEMU and development utilities
tests/        Host regression tests and QEMU integration tests
build/        Generated intermediate files and disk images
dist/         Linked kernel and bootable ISO
```

## Current limitations

Gaia's Linux syscall compatibility is incomplete. Signals, clone-based pthreads, pipes, terminal behavior and several filesystem operations are unfinished. Networking currently supports one statically configured IPv4 interface with UDP and ICMP; TCP, DNS, DHCP and IPv6 are not implemented.

USB host-controller coverage and physical hardware graphics support are also incomplete.

## Further reading

- [Development roadmap](TODO.txt)
- [Kernel filesystem and live media design](kernel/fs/README.md)
- [Musl port](userspace/libc/README.md)
- [HolyD language and runtime](userspace/bin/holyd/README.md)
