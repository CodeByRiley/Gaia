/* kernel/arch/syscall.c , SYSCALL entry + dispatcher.
 *
 * syscall_init programs LSTAR / STAR / SFMASK and enables SCE so the
 * SYSCALL instruction lands at the asm entry trampoline in
 * kernel/arch/x86_64/cpu/syscall.asm. The trampoline saves all GPRs into a
 * syscall_frame, swaps to the per-CPU kernel stack via gs:CPU_LOCAL_*,
 * and calls syscall_dispatch with a pointer to the frame.
 *
 * Dispatch is one giant switch over the SYS_* number in rax. Each arm
 * reads typed args from the frame's caller-saved register slots,
 * validates pointers against the caller's PML4 if needed, performs the
 * action, and writes the result into the frame's rax slot. The tail of the
 * frame is a complete, validated ring-3 iretq image.
 *
 * Failures are reported as a NEGATED errno (utilities/errno.h), which is the
 * Linux convention: musl's __syscall_ret turns a return in [-4095, -1] into
 * errno and -1, so a musl-linked caller gets working errno and strerror()
 * without either side knowing about the other. A handler that returns a bare
 * -1 is therefore claiming EPERM, which is why none of them do any more.
 *
 * Static helpers in this file (resolve_path, fd_alloc_for, fb_source_span and
 * friends) still signal with a plain 0/-1. They are not syscall returns; the
 * handler that calls one decides which code the failure deserves, and often
 * the same helper failure means different things to different callers.
 *
 * Pointer validation is best-effort: anything taken from userspace is
 * range-checked against [0, USER_LOW_LIMIT) and walked via
 * vmm_translate_in to confirm it's actually mapped USER+writable. The
 * trade-off is "trusted enough to not crash the kernel"; a real OS would
 * do per-page copy-in/copy-out into kernel buffers.
 */
#include <acpi/power.h>
#include <arch/gdt.h>
#include <arch/linux_syscall_names.h>
#include <arch/percpu.h>
#include <arch/syscall.h>
#include <devices/io.h>
#include <devices/pit.h>
#include <devices/rtc.h>
#include <devices/serial.h>
#include <display/framebuffer.h>
#include <display/tty.h>
#include <drivers/sound/sb16.h>
#include <drivers/storage/blockdev.h>
#include <fs/vfs/vfs.h>
#include <input/keyboard.h>
#include <input/mouse.h>
#include <loader/pe.h>
#include <loader/process.h>
#include <memory/heap.h>
#include <memory/hhdm.h>
#include <memory/pmm.h>
#include <memory/uvm.h>
#include <memory/vmm.h>
#include <msg/msg.h>
#include <msg/pipe.h>
#include <net/dhcp.h>
#include <net/icmp.h>
#include <net/ipv4.h>
#include <net/ksocket.h>
#include <net/netif.h>
#include <net/netmon.h>
#include <net/udp.h>
#include <sched/sched.h>
#include <sched/signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sync/waitqueue.h>
#include <utilities/errno.h>
#include <utilities/log.h>
#include <utilities/string.h>

/* User VA boundaries (USER_FB_BASE, USER_MMAP_BASE, USER_MMAP_LIMIT,
 * USER_VA_MIN/MAX, stack) all come from loader/process.h. */
#define MSR_EFER 0xC0000080
#define MSR_STAR 0xC0000081
#define MSR_LSTAR 0xC0000082
#define MSR_FMASK 0xC0000084

#define RFLAGS_CF (1ULL << 0)
#define RFLAGS_FIXED (1ULL << 1)
#define RFLAGS_PF (1ULL << 2)
#define RFLAGS_AF (1ULL << 4)
#define RFLAGS_ZF (1ULL << 6)
#define RFLAGS_SF (1ULL << 7)
#define RFLAGS_TF (1ULL << 8)
#define RFLAGS_IF (1ULL << 9)
#define RFLAGS_DF (1ULL << 10)
#define RFLAGS_OF (1ULL << 11)
#define RFLAGS_NT (1ULL << 14)
#define RFLAGS_AC (1ULL << 18)
#define RFLAGS_ID (1ULL << 21)

/* Flags that must never remain active while the SYSCALL entry stub executes.
 * R11 still retains the userspace image, which the return validator sanitizes
 * independently before iretq. */
#define SYSCALL_ENTRY_RFLAGS_MASK (RFLAGS_TF | RFLAGS_IF | RFLAGS_DF | RFLAGS_NT | RFLAGS_AC)

_Static_assert((SYSCALL_ENTRY_RFLAGS_MASK & RFLAGS_DF) != 0,
               "SYSCALL assembly relies on FMASK to clear DF before C entry");

/* Arithmetic/debug state belongs to userspace. Privileged and virtual-8086
 * controls are deliberately absent, reserved bits are cleared, and IF plus
 * the architecturally fixed bit are restored below. */
#define USER_RETURN_RFLAGS_ALLOWED                                                                 \
  (RFLAGS_CF | RFLAGS_PF | RFLAGS_AF | RFLAGS_ZF | RFLAGS_SF | RFLAGS_TF | RFLAGS_IF | RFLAGS_DF | \
   RFLAGS_OF | RFLAGS_ID)

#define GDT_RPL_USER 3
#define SYSRET_STAR_BASE ((GDT_USER_CODE | GDT_RPL_USER) - 16)

_Static_assert(SYSRET_STAR_BASE + 8 == (GDT_USER_DATA | GDT_RPL_USER),
               "SYSRET STAR base must produce the ring-3 data selector");
_Static_assert(SYSRET_STAR_BASE + 16 == (GDT_USER_CODE | GDT_RPL_USER),
               "SYSRET STAR base must produce the ring-3 code selector");

#define MAX_SHMEM_PAGES 4096 /* per-call cap; 16 MiB */
#define AUDIO_WRITE_MAX (1024 * 1024)

#define O_ACCMODE 03
#define O_WRONLY 01
#define O_RDWR 02
#define O_EXCL 0x80
#define O_CREAT 0x40
#define O_TRUNC 0x200
#define O_NONBLOCK 04000
#define O_DIRECTORY 0200000
#define O_CLOEXEC 02000000

#define FD_CLOEXEC 1

#define AT_FDCWD (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR 0x200
#define AT_EACCESS 0x200
#define AT_EMPTY_PATH 0x1000

/* access(2) modes. F_OK is zero: existence only. */
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

/* clone(2). The low byte is the signal the parent gets at exit. */
#define CLONE_CSIGNAL 0xff
#define CLONE_VM 0x00000100
#define CLONE_VFORK 0x00004000
#define LINUX_SIGCHLD 17

#define MADV_NORMAL 0
#define MADV_RANDOM 1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED 3
#define MADV_DONTNEED 4
#define MADV_FREE 8

/* execve copies the caller's vectors into the kernel before anything else.
 * Linux bounds the strings by a quarter of the stack rlimit; Gaia's stack is
 * fixed at USER_STACK_PAGES, so the same quarter of that is the budget. */
#define EXEC_STRINGS_MAX ((usize)USER_STACK_PAGES * 4096 / 4)
#define EXEC_VECTOR_MAX 4096

#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IRUSR 0400
#define S_IWUSR 0200
#define S_IXUSR 0100
#define S_IRGRP 0040
#define S_IWGRP 0020
#define S_IXGRP 0010
#define S_IROTH 0004
#define S_IWOTH 0002
#define S_IXOTH 0001

#define DT_DIR 4
#define DT_REG 8

#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4

/* task_fd.flags bits. Per-descriptor, like Linux's file status flags. */
#define TASK_FD_NONBLOCK 0x1

#define MSG_DONTWAIT 0x40
#define MSG_TRUNC 0x20
#define MSG_NOSIGNAL 0x4000

#define MSG_IOV_MAX 1024
#define UDP_DATA_MAX (IPV4_PAYLOAD_MAX - UDP_HEADER_SIZE)

#define TIOCGWINSZ 0x5413
#define TCGETS 0x5401
#define TCSETS 0x5402
#define TCSETSW 0x5403
#define TCSETSF 0x5404

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_CMD_MASK 0x7f

#define POLLIN 0x0001
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010
#define POLLNVAL 0x0020

#define F_DUPFD_CLOEXEC 1030
#define WNOHANG 1
#define S_IFIFO 0010000
#define S_IFCHR 0020000

struct linux_iovec {
  void *base;
  u64 len;
};

struct linux_dirent64 {
  u64 d_ino;
  int64_t d_off;
  u16 d_reclen;
  u8 d_type;
  char d_name[];
};

struct linux_kstat {
  u64 st_dev;
  u64 st_ino;
  u64 st_nlink;
  u32 st_mode;
  u32 st_uid;
  u32 st_gid;
  u32 __pad0;
  u64 st_rdev;
  int64_t st_size;
  int64_t st_blksize;
  int64_t st_blocks;
  int64_t st_atime_sec;
  int64_t st_atime_nsec;
  int64_t st_mtime_sec;
  int64_t st_mtime_nsec;
  int64_t st_ctime_sec;
  int64_t st_ctime_nsec;
  int64_t __unused[3];
};

/* TCGETS uses the kernel's 36-byte x86-64 layout, not libc's larger
 * termios structure. Writing 64 bytes overwrites glibc's stack guard. */
struct linux_termios {
  u32 iflag, oflag, cflag, lflag;
  u8 line, cc[19];
};
_Static_assert(sizeof(struct linux_termios) == 36, "Linux TCGETS ABI");

struct linux_timespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

struct linux_timeval {
  int64_t tv_sec;
  int64_t tv_usec;
};

struct linux_winsize {
  u16 ws_row;
  u16 ws_col;
  u16 ws_xpixel;
  u16 ws_ypixel;
};

struct linux_pollfd {
  int32_t fd;
  int16_t events;
  int16_t revents;
};

/* Linux's x86_64 new_utsname layout. musl conditionally renames the final
 * field, but both public forms use these same six 65-byte arrays. */
struct linux_utsname {
  char sysname[65];
  char nodename[65];
  char release[65];
  char version[65];
  char machine[65];
  char domainname[65];
};

struct linux_msghdr {
  void *msg_name;
  u32 msg_namelen;

  struct linux_iovec *msg_iov;
  usize msg_iovlen;

  void *msg_control;
  usize msg_controllen;

  int msg_flags;
};

_Static_assert(sizeof(struct linux_msghdr) == 56, "Invalid msghdr ABI");

_Static_assert(sizeof(struct linux_utsname) == 390, "Linux x86_64 utsname ABI size");

#define LINUX_SIGSET_BYTES 8
#define LINUX_SIGKILL 9
#define LINUX_SIGSTOP 19

extern void syscall_entry(void);

static int resolve_path(const char *path, char *out, usize max);
static long resolve_user_path_at(int dirfd, const char *user_path, int allow_empty, char *out,
                                 usize max);
static int copy_user_string(const char *user, char *out, usize max);
static int fd_is_known(struct task *t, int fd);
static int user_buffer_ok(const void *pointer, u64 bytes, int writable);
static long sys_futex_wait(u32 *addr, u32 expected);
static long sys_futex_wake(u32 *addr);

static void uts_field(char out[65], const char *value) {
  usize i = 0;
  while (i < 64 && value[i]) {
    out[i] = value[i];
    i++;
  }
  out[i] = 0;
}

static long sys_uname(struct linux_utsname *out) {
  if (!out || !user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;

  memset(out, 0, sizeof(*out));
  uts_field(out->sysname, "Gaia");
  uts_field(out->nodename, "gaia");
  uts_field(out->release, "development");
  uts_field(out->version, "Gaia x86_64");
  uts_field(out->machine, "x86_64");
  uts_field(out->domainname, "localdomain");
  return 0;
}

static long sys_rt_sigaction(int signal, const struct task_signal_action *action,
                             struct task_signal_action *old_action, usize sigset_bytes) {
  struct task *task = task_current();
  if (!task || !task->context || signal < 1 || signal > TASK_SIGNAL_COUNT ||
      sigset_bytes != LINUX_SIGSET_BYTES)
    return -EINVAL;
  if (action && (signal == LINUX_SIGKILL || signal == LINUX_SIGSTOP))
    return -EINVAL;
  if (action && !user_buffer_ok(action, sizeof(*action), 0))
    return -EFAULT;
  if (old_action && !user_buffer_ok(old_action, sizeof(*old_action), 1))
    return -EFAULT;

  /* Copy through locals so act == oldact consumes the new disposition before
   * returning the previous one, matching the Linux syscall contract. */
  struct task_signal_action next     = {0};
  struct task_signal_action previous = task->context->signal_actions[signal - 1];
  if (action)
    next = *action;
  if (action)
    task->context->signal_actions[signal - 1] = next;
  if (old_action)
    *old_action = previous;
  return 0;
}

static int fd_alloc_for(struct task *t, struct vfs_file *f) {
  if (!t || !t->files || !f)
    return -1;
  for (int i = 3; i < TASK_MAX_FDS; i++) {
    struct task_fd *slot = &t->files->fd[i];
    if (slot->type != TASK_FD_UNUSED)
      continue;
    task_fd_clear(slot); /* drops any directory path left by the last owner */
    slot->type = TASK_FD_FILE;
    slot->file = f;
    f->fd_refs = 1;
    return i;
  }
  return -1;
}

static long sys_fb_info(struct fb_info *out) {
  if (!out || !user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;
  out->width  = framebuffer_width();
  out->height = framebuffer_height();
  out->pitch  = framebuffer_pitch();
  out->bpp    = 32;
  return 0;
}

static long sys_fb_map(void) {
  struct task *t = task_current();
  if (task_pml4(t)) {
    int owner = msg_input_owner();
    if (owner != t->pid) {
      if (t->input_owner_restore_pid < 0) {
        t->input_owner_restore_pid = owner;
      }
      msg_input_owner_force(t->pid);
    }
  }

  /* Framebuffer mappings form a prefix at USER_FB_BASE. Find the first page
     that is absent or points at stale backing, then map only that suffix.
     This remains correct across process_exec (the first probe misses) while
     making a resize that merely exposes more rows proportional to the growth.
   */
  u32 pages         = framebuffer_num_pages();
  u32 first_missing = 0;
  if (task_pml4(t)) {
    u32 lo = 0, hi = pages;
    while (lo < hi) {
      u32 mid  = lo + (hi - lo) / 2;
      u64 va   = USER_FB_BASE + (u64)mid * 4096;
      u64 phys = framebuffer_phys_for_page(mid);
      if (phys && vmm_translate_in(t->vm->user_pml4, va) == phys)
        lo = mid + 1;
      else
        hi = mid;
    }
    first_missing = lo;
  }

  for (u32 i = first_missing; i < pages; i++) {
    u64 phys = framebuffer_phys_for_page(i);
    if (!phys)
      return -ENXIO;
    /* The framebuffer pool belongs to the display subsystem. Mark this as a
       borrowed mapping so munmap/task teardown removes the PTE without
       returning the still-live scanout frame to the PMM. */
    if (vmm_map(USER_FB_BASE + (u64)i * 4096,
                phys,
                VMM_PRESENT | VMM_WRITE | VMM_USER | VMM_SHARED) != 0) {
      return -ENOMEM;
    }
  }
  return USER_FB_BASE;
}

static int fb_source_span(u64 source_pitch, u64 *source_bytes) {
  u64 width  = framebuffer_width();
  u64 height = framebuffer_height();
  if (!source_bytes || width == 0 || height == 0 || source_pitch > UINT32_MAX ||
      source_pitch < width * 4ULL) {
    return -1;
  }

  u64 row_bytes = width * 4ULL;
  if (height > 1 && source_pitch > (UINT64_MAX - row_bytes) / (height - 1))
    return -1;
  *source_bytes = source_pitch * (height - 1) + row_bytes;
  return 0;
}

static long sys_fb_register(const void *pixels, u64 source_pitch) {
  struct task *task = task_current();
  u64 source_bytes;
  if (!task_pml4(task))
    return -EINVAL;
  /* Only the process holding the display may hand it a scanout buffer. */
  if (msg_input_owner() != task->pid)
    return -EPERM;
  if (!pixels || fb_source_span(source_pitch, &source_bytes) != 0)
    return -EINVAL;
  if (!user_buffer_ok(pixels, source_bytes, 0))
    return -EFAULT;

  return framebuffer_register_user(
      task->vm->user_pml4, task->pid, (u64)(uintptr_t)pixels, (u32)source_pitch, source_bytes);
}

static long sys_fb_unregister(void) {
  struct task *task = task_current();
  if (!task_pml4(task))
    return -EINVAL;
  return framebuffer_unregister_user(task->vm->user_pml4, task->pid);
}

static long sys_fb_present(const void *pixels, u64 source_pitch, const struct fb_rect *user_rects,
                           u64 rect_count) {
  struct task *task = task_current();
  u64 source_bytes;
  if (!task_pml4(task))
    return -EINVAL;
  if (msg_input_owner() != task->pid)
    return -EPERM;
  if (!pixels || !user_rects)
    return -EFAULT;
  if (rect_count == 0 || rect_count > FB_PRESENT_MAX_RECTS ||
      fb_source_span(source_pitch, &source_bytes) != 0)
    return -EINVAL;

  int registered = framebuffer_user_buffer_registered(
      task->vm->user_pml4, task->pid, (u64)(uintptr_t)pixels, (u32)source_pitch, source_bytes);
  if ((!registered && !user_buffer_ok(pixels, source_bytes, 0)) ||
      !user_buffer_ok(user_rects, rect_count * sizeof(*user_rects), 0)) {
    return -EFAULT;
  }

  /* Snapshot metadata before APs start. They never dereference the caller's
   * rectangle array, and the non-preemptible syscall keeps its address space
   * stable until the synchronous copy completes. */
  struct fb_rect rects[FB_PRESENT_MAX_RECTS];
  memcpy(rects, user_rects, rect_count * sizeof(*user_rects));
  return framebuffer_present_user(task->vm->user_pml4,
                                  task->pid,
                                  (u64)(uintptr_t)pixels,
                                  (u32)source_pitch,
                                  rects,
                                  (u32)rect_count);
}

/* Translate PROT_* into PTE bits. Returns 0 for a protection this VMM
 * cannot express, which callers must treat as an error , 0 is never a
 * legal user PTE flag set (VMM_USER is always required). */
static u64 prot_to_pte(int prot) {
  if (prot == PROT_NONE)
    return VMM_PRESENT | VMM_USER | VMM_NX;
  if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))
    return 0;
  if (!(prot & PROT_READ))
    return 0; /* x86 has no write-only or exec-only  */

  u64 flags = VMM_PRESENT | VMM_USER;
  if (prot & PROT_WRITE)
    flags |= VMM_WRITE;
  if (!(prot & PROT_EXEC))
    flags |= VMM_NX;
  return flags;
}

/* Validate a syscall buffer belonging to the running task and materialise
 * any lazy pages it covers, so a copy-in or copy-out cannot take a nested
 * supervisor-mode fault partway through. The address space itself lives in
 * memory/uvm.h; this only supplies the current task's. */
static int user_buffer_ok(const void *pointer, u64 bytes, int writable) {
  struct task *task = task_current();
  return task && uvm_buffer_ok(task->vm, pointer, bytes, writable);
}

/* Fill a fresh private mapping from `file` at `offset`. The file position
 * is put back afterwards, since mmap must not move it. Bytes past EOF stay
 * zero, which is what Linux gives for the tail of the last page. */
static long mmap_copy_file(struct vfs_file *file, u64 offset, u64 base, u64 bytes) {
  u64 saved = file->position;
  if (offset >= file->size)
    return 0;
  u64 want = file->size - offset;
  if (want > bytes)
    want = bytes;
  if (!user_buffer_ok((void *)(uintptr_t)base, want, 1))
    return -EFAULT;
  int rc = vfs_seek(file, offset);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;
  usize got = vfs_read(file, (void *)(uintptr_t)base, (usize)want);
  vfs_seek(file, saved);
  return got == want ? 0 : -EIO;
}

/* mmap(addr, len, prot, flags, fd, offset).
 *
 * Anonymous mappings are demand-backed: the reservation covers the address
 * range and pages receive zeroed frames on first access.
 *
 * A MAP_PRIVATE file mapping is a copy of the file taken at map time. That
 * is a legal MAP_PRIVATE: POSIX leaves unspecified whether later writes to
 * the file show through, and writes through the mapping never reach the
 * file. MAP_SHARED file mappings would need the page cache to back them and
 * report ENODEV, Linux's answer for a file that cannot be mapped. With no
 * fork there is never a second process to share anonymous MAP_SHARED pages
 * with, so those are served as private.
 *
 * Without MAP_FIXED, `addr` is ignored and the range comes from the arena.
 * With MAP_FIXED, `addr` must be page-aligned and entirely unmapped. */
static long sys_mmap(u64 addr, long len, int prot, int flags, int fd, long offset) {
  if (len <= 0)
    return -EINVAL;

  struct task *t = task_current();
  if (!task_pml4(t))
    return -EINVAL;

  u64 pte_flags = prot_to_pte(prot);
  if (!pte_flags)
    return -EINVAL;

  u64 bytes = ((u64)len + 4095) & ~4095ULL;
  if (bytes < (u64)len)
    return -EINVAL;

  struct vfs_file *file = 0;
  if (!(flags & MAP_ANONYMOUS)) {
    if (offset < 0 || (offset & 4095))
      return -EINVAL;
    if (fd < 0 || fd >= TASK_MAX_FDS)
      return -EBADF;
    file = task_fd_file(t, fd);
    if (!file) {
      struct task_fd *slot = task_fd_slot(t, fd);
      return slot && slot->type != TASK_FD_UNUSED ? -EACCES : -EBADF;
    }
    if (task_fd_is_dir(t, fd))
      return -ENODEV;
    if (!(flags & MAP_PRIVATE))
      return -ENODEV;
  }

  /* The copy needs write access to land; the final protection is applied
   * once it has. */
  u64 load_flags = file ? pte_flags | VMM_WRITE : pte_flags;
  u64 base       = uvm_reserve(t->vm, addr, bytes, load_flags, (flags & MAP_FIXED) != 0);
  if (!base)
    return -ENOMEM;
  if (!file)
    return (long)base;

  long rc = mmap_copy_file(file, (u64)offset, base, bytes);
  if (rc == 0 && load_flags != pte_flags && uvm_protect(t->vm, base, bytes, pte_flags) != 0)
    rc = -ENOMEM;
  if (rc != 0) {
    uvm_release(t->vm, base, bytes);
    return rc;
  }
  return (long)base;
}

/* madvise(addr, len, advice).
 *
 * The four pure hints change nothing here and succeed: there is no
 * readahead or reclaim policy for them to steer. MADV_DONTNEED and MADV_FREE
 * really do drop the pages , the next touch reads zeroes, which is the
 * contract for private anonymous memory , and are refused (EINVAL) for
 * ranges that are not anonymous reservations. Anything else is EINVAL, as
 * Linux reports advice it does not know. */
static long sys_madvise(u64 addr, long len, int advice) {
  if (addr & 4095 || len < 0)
    return -EINVAL;
  struct task *t = task_current();
  if (!task_pml4(t))
    return -EINVAL;
  u64 bytes = ((u64)len + 4095) & ~4095ULL;
  if (bytes < (u64)len)
    return -EINVAL;

  switch (advice) {
  case MADV_NORMAL:
  case MADV_RANDOM:
  case MADV_SEQUENTIAL:
  case MADV_WILLNEED:
    return 0;
  case MADV_DONTNEED:
  case MADV_FREE:
    if (bytes == 0)
      return 0;
    if (framebuffer_registered_range_overlaps(t->vm->user_pml4, addr, bytes))
      return -EBUSY;
    return uvm_discard(t->vm, addr, bytes) == 0 ? 0 : -EINVAL;
  default:
    return -EINVAL;
  }
}

/* mprotect(addr, len, prot).
 *
 * A range the framebuffer has registered is refused outright: its pages are
 * borrowed by the display, so re-permissioning them here is not this task's
 * to do. Everything after that is address-space work, and uvm_protect keeps
 * it all-or-nothing. */
static long sys_mprotect(u64 addr, long len, int prot) {
  if (len <= 0 || (addr & 4095))
    return -EINVAL;

  struct task *t = task_current();
  if (!task_pml4(t))
    return -EINVAL;

  u64 pte_flags = prot_to_pte(prot);
  if (!pte_flags)
    return -EINVAL;

  u64 bytes = ((u64)len + 4095) & ~4095ULL;
  if (bytes < (u64)len)
    return -EINVAL;
  if (framebuffer_registered_range_overlaps(t->vm->user_pml4, addr, bytes))
    return -EBUSY;

  return uvm_protect(t->vm, addr, bytes, pte_flags);
}

/* munmap(addr, len).
 *
 * Unmapping a range with holes in it is not an error , POSIX says the same
 * , so this reports success as long as the range itself is legal. */
static long sys_munmap(u64 addr, long len) {
  if (len <= 0 || (addr & 4095))
    return -EINVAL;

  struct task *t = task_current();
  if (!task_pml4(t))
    return -EINVAL;

  u64 bytes = ((u64)len + 4095) & ~4095ULL;
  if (bytes < (u64)len)
    return -EINVAL;

  return (long)uvm_release(t->vm, addr, bytes);
}

static long sys_kbd_poll(int *pressed, u16 *key) {
  if (!pressed || !key || !user_buffer_ok(pressed, sizeof(*pressed), 1) ||
      !user_buffer_ok(key, sizeof(*key), 1))
    return -EFAULT;
  return keyboard_poll(pressed, key);
}

static long sys_get_ticks(void) {
  u64 hz = pit_get_freq();
  if (hz == 0)
    hz = 100;
  /* Userspace names this get_ticks and uses millisecond thresholds.  Convert
   * the configured PIT rate instead of assuming the old 100 Hz default. */
  return (long)((pit_ticks() * 1000ULL) / hz);
}

// #endregion INPUT + TIME

// #region MSR + INIT

static void wrmsr(u32 msr, u64 value) {
  u32 lo = (u32)value;
  u32 hi = (u32)(value >> 32);
  __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static u64 rdmsr(u32 msr) {
  u32 lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return ((u64)hi << 32) | lo;
}

void syscall_init_this_cpu(u64 kernel_stack_top) {
  struct cpu_local *cpu = percpu_this();
  if (!cpu || cpu->self != cpu || !kernel_stack_top || (kernel_stack_top & 0xFULL)) {
    log_write("syscall: invalid CPU-local entry stack", KERNEL, LOG_ERROR);
    return;
  }

  cpu->kernel_rsp_top = kernel_stack_top;
  cpu->user_rsp_save  = 0;

  wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1); // SCE
  /* SYSRET forms SS as STAR[63:48] + 8 and CS as STAR[63:48] + 16.
   * Keep RPL=3 in the base itself: VirtualBox preserves those selector bits,
   * and a later interrupt return rejects an SS selector with RPL=0. */
  wrmsr(MSR_STAR, ((u64)SYSRET_STAR_BASE << 48) | ((u64)GDT_KERNEL_CODE << 32));
  wrmsr(MSR_LSTAR, (u64)syscall_entry);
  wrmsr(MSR_FMASK, SYSCALL_ENTRY_RFLAGS_MASK);

  log_write("syscalls enabled on CPU", KERNEL, LOG_INFO);
}

static int user_return_address_ok(u64 address, int allow_stack_top) {
  if (address < USER_VA_MIN)
    return 0;
  if (address < USER_VA_MAX)
    return 1;
  if (address >= USER_STACK_LOW && address < USER_STACK_TOP + (u64)allow_stack_top)
    return 1;
  return 0;
}

int syscall_prepare_return(struct syscall_frame *f) {
  struct task *task = task_current();
  const u64 user_cs = GDT_USER_CODE | GDT_RPL_USER;
  const u64 user_ss = GDT_USER_DATA | GDT_RPL_USER;

  if (!f || !task_pml4(task))
    return -1;
  if (f->cs != user_cs || f->ss != user_ss)
    return -1;
  if (!user_return_address_ok(f->rip, 0) || !user_return_address_ok(f->rsp, 1))
    return -1;

  u64 rip_entry = vmm_entry_in(task->vm->user_pml4, f->rip);
  if (!(rip_entry & VMM_PRESENT) || !(rip_entry & VMM_USER) || (rip_entry & VMM_NX))
    return -1;

  f->rflags &= USER_RETURN_RFLAGS_ALLOWED;
  f->rflags |= RFLAGS_FIXED | RFLAGS_IF;
  return 0;
}

/* The console a process talks to. Inherited from its parent at spawn, so a
 * shell and everything it launches share one terminal, and two shells never
 * share theirs. */
static int caller_tty(void) {
  struct task *t = task_current();
  return t ? t->tty : TTY_KERNEL;
}

static int fd_nonblocking(struct task *t, int fd);

/* fd 1 and 2 reach the console unless something was put there , a pipe a
 * shell set up, or one inherited from it , so the question is always what
 * the slot holds, never what the number is. */
static long sys_write(long fd, const void *buf, long n) {
  if (!buf || n < 0 || !user_buffer_ok(buf, (u64)n, 0))
    return -EFAULT;

  struct task *t = task_current();
  if (fd < 0 || fd >= TASK_MAX_FDS)
    return -EBADF;

  if (task_fd_is_console(t, (int)fd)) {
    tty_write_ch(caller_tty(), (const char *)buf, (usize)n);

    const char *p = (const char *)buf;
    for (long i = 0; i < n; i++)
      serial_write_char(p[i]);

    return n;
  }

  int write_end     = 0;
  struct pipe *pipe = task_fd_pipe(t, (int)fd, &write_end);
  if (pipe) {
    if (!write_end)
      return -EBADF;
    return pipe_write(pipe, buf, (usize)n, fd_nonblocking(t, (int)fd));
  }

  if (!task_fd_file(t, (int)fd) || task_fd_is_dir(t, (int)fd))
    return -EBADF;

  return (long)vfs_write(task_fd_file(t, (int)fd), buf, (usize)n);
}

// #endregion FILE I/O HANDLERS

// #region PROCESS HANDLERS

static long sys_exec(const char *path, char *const argv[]) {
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(AT_FDCWD, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;

  return process_exec(resolved, argv);
}

/* Fire-and-forget: returns child pid without blocking on its exit code.
 * Used by the shell to launch windowed apps that should keep running while
 * the user types more commands. */
static long sys_spawn(const char *path, char *const argv[]) {
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(AT_FDCWD, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;

  return process_spawn_async(resolved, argv);
}

static long sys_kill(long pid, int signal) {
  if (pid < 1)
    return -EINVAL;
  return process_kill(pid, signal);
}

static long sys_exit(long code) {
  log_write_hex("user exit code =", code, KERNEL, LOG_INFO);
  task_exit(code);
  return 0; /* unreachable */
}

static long sys_yield(void) {
  task_yield();
  return 0;
}

static long sys_msg_get(struct msg *out) {
  if (!out || !user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;
  return msg_get(out) ? 1 : 0;
}

static long sys_msg_peek(struct msg *out) {
  if (!out || !user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;
  return msg_peek(out) ? 1 : 0;
}

static long sys_mouse_pos(int32_t *x, int32_t *y, u8 *buttons) {
  if (x)
    *x = mouse_x();
  if (y)
    *y = mouse_y();
  if (buttons)
    *buttons = mouse_buttons();
  return 0;
}

static long sys_con_write(const char *buf, long n) {
  if (!buf)
    return -EFAULT;
  if (n < 0)
    return -EINVAL;
  tty_write_ch(caller_tty(), buf, (usize)n);
  return n;
}

static long sys_con_clear(void) {
  tty_clear_ch(caller_tty());
  return 0;
}

static long sys_con_push(void) { return tty_push_ch(caller_tty()); }

static long sys_con_pop(void) { return tty_pop_ch(caller_tty()); }

static long sys_con_zoom(long delta) { return tty_zoom_ch(caller_tty(), (int)delta); }

static long sys_sleep_ticks(long n) {
  if (n <= 0) {
    task_yield();
    return 0;
  }
  task_sleep_ticks((u64)n);
  return 0;
}

static long sys_get_pid(void) {
  struct task *t = task_current();
  return t ? t->pid : -ESRCH;
}

static int audio_caller_pid(void) {
  struct task *task = task_current();
  return task ? task->pid : -1;
}

static long sys_audio_open(long sample_rate, long channels, long format) {
  return sb16_stream_open(audio_caller_pid(), (u32)sample_rate, (u32)channels, (u32)format);
}

static long sys_audio_write(const void *pcm, long bytes) {
  if (bytes < 0 || bytes > (int)AUDIO_WRITE_MAX || !user_buffer_ok(pcm, (u64)bytes, 0))
    return SB16_STREAM_ERR_INVALID;
  return sb16_stream_write(audio_caller_pid(), pcm, (u32)bytes);
}

static long sys_audio_status(struct audio_status *out) {
  if (!user_buffer_ok(out, sizeof(*out), 1))
    return SB16_STREAM_ERR_INVALID;

  struct sb16_stream_status status;
  int result = sb16_stream_status(&status);
  if (result != 0)
    return result;

  *out = (struct audio_status){
      .available     = status.available,
      .playing       = status.playing,
      .paused        = status.paused,
      .sample_rate   = status.sample_rate,
      .channels      = status.channels,
      .format        = status.format,
      .ring_capacity = status.ring_capacity,
      .ring_queued   = status.ring_queued,
      .device_queued = status.device_queued,
      .underruns     = status.underruns,
      .volume        = status.volume,
      .owner_pid     = status.owner_pid,
  };
  return 0;
}

static long sys_audio_drain(void) {
  int pid    = audio_caller_pid();
  int result = sb16_stream_begin_drain(pid);
  if (result != 0)
    return result;

  while (sb16_stream_pending(pid) != 0)
    task_sleep_ticks(1);
  return sb16_stream_finish_drain(pid);
}

static long sys_audio_close(void) { return sb16_stream_close(audio_caller_pid()); }

static long sys_audio_set_volume(long percent) {
  return sb16_stream_set_volume(audio_caller_pid(), (int)percent);
}

static long sys_audio_pause(void) { return sb16_stream_pause(audio_caller_pid()); }

static long sys_audio_resume(void) { return sb16_stream_resume(audio_caller_pid()); }

// #endregion CONSOLE + SLEEP + PID

// #region IPC + SHMEM + HEIMDALL

static long sys_ipc_send(long target_pid, const struct ipc_msg *m) {
  if (!m)
    return -EFAULT;
  struct task *t = task_current();
  if (!t)
    return -ESRCH;
  return ipc_send((int)target_pid, m, t->pid);
}

static long sys_ipc_recv(struct ipc_msg *out) {
  if (!out)
    return -EFAULT;
  return ipc_recv(out) ? 1 : 0;
}

/* Share `npages` worth of the caller's pages starting at `in_va` (page-
 * aligned) into the target process's address space. Kernel picks the
 * target VA via the target task's bump allocator. */
static long sys_shmem_share(long target_pid, u64 in_va, long npages, u64 *out_target_va) {
  if (!out_target_va)
    return -EFAULT;
  if (target_pid <= 0 || npages <= 0)
    return -EINVAL;
  if (npages > MAX_SHMEM_PAGES)
    return -EINVAL;
  if (in_va & 0xFFFULL)
    return -EINVAL;

  struct task *me = task_current();
  if (!task_pml4(me))
    return -EINVAL;

  struct task *target = task_find((int)target_pid);
  if (!task_pml4(target))
    return -ESRCH;
  /* Validate the result slot before creating mappings or changing accounting.
   */
  if (!user_buffer_ok(out_target_va, sizeof(*out_target_va), 1))
    return -EFAULT;
  if (target->vm->shmem_next_va == 0)
    target->vm->shmem_next_va = 0x0000000080000000ULL; /* defensive */

  u64 target_va = target->vm->shmem_next_va;
  /* VMM_SHARED marks the PTE so the target's exit cleanup (free_user_pml4)
   * skips pmm_free_frame on these phys frames , the caller still owns them. */
  u64 flags = VMM_PRESENT | VMM_WRITE | VMM_USER | VMM_SHARED;

  for (long i = 0; i < npages; i++) {
    u64 phys = vmm_translate_in(me->vm->user_pml4, in_va + (u64)i * 4096);
    if (!phys)
      return -EFAULT;
    if (vmm_map_in(target->vm->user_pml4, target_va + (u64)i * 4096, phys, flags) != 0) {
      return -ENOMEM;
    }
  }

  target->vm->shmem_next_va = target_va + (u64)npages * 4096;
  /* These frames are now co-mapped by a task that will not free them.
   * Recording that keeps the automatic reaper from releasing our address
   * space underneath the receiver. */
  me->vm->shmem_shared_out += (int)npages;
  *out_target_va = target_va;
  return 0;
}

/* Unmap shared pages from the target process. `va` is an address in the
 * TARGET's address space , the value sys_shmem_share wrote back through
 * out_target_va, not the caller's own mapping of the same frames.
 *
 * The caller still owns the physical frames (they were marked VMM_SHARED
 * at map time), so this does NOT call pmm_free_frame. The caller is
 * responsible for freeing its own mapping via sys_munmap or
 * aligned_page_free.
 *
 * Pages in the range that are not currently shared are skipped rather
 * than treated as an error: a caller tearing down a surface should not
 * have to track exactly which pages survived. */
static long sys_shmem_unshare(long target_pid, u64 va, long npages) {
  if (target_pid <= 0 || npages <= 0 || npages > MAX_SHMEM_PAGES)
    return -EINVAL;
  if (va & 0xFFFULL)
    return -EINVAL;

  struct task *me = task_current();
  if (!task_pml4(me))
    return -EINVAL;

  struct task *target = task_find((int)target_pid);
  if (!task_pml4(target))
    return -ESRCH;

  /* Confine the range to the shmem arena, where sys_shmem_share places
   * every mapping it makes.
   *
   * This is not tidiness. process_pml4_create copies PML4[256..511] and
   * the low-1 GiB PDPT entry into every process by physical address, so
   * those page tables are the same memory in all of them. Unmapping an
   * address down there would clear a PTE the kernel and every other
   * process walk, not just this target's view of it. */
  u64 bytes = (u64)npages * 4096;
  if (va < USER_SHMEM_BASE || !uvm_range_ok(va, bytes))
    return -EINVAL;

  /* Only pages carrying VMM_SHARED arrived through a share, so only those
   * are ours to take away. Without this check any task could hand another
   * task's pid to unshare and unmap its stack or its text.
   *
   * It still does not prove *this* task was the one that shared them ,
   * that needs per-share ownership the kernel does not record yet , but
   * it keeps the blast radius inside genuinely shared pages. */
  long removed = 0;
  for (long i = 0; i < npages; i++) {
    u64 target_va = va + (u64)i * 4096;
    u64 entry     = vmm_entry_in(target->vm->user_pml4, target_va);
    if (!entry || !(entry & VMM_SHARED))
      continue;
    vmm_unmap_in(target->vm->user_pml4, target_va);
    removed++;
  }

  /* Decrement by what actually went away, and never past zero.
   * task_reap_unclaimed reads a positive count as "receivers still map my
   * frames" and declines to reap; a count driven negative would let this
   * task be reaped and free_user_pml4 hand those frames back to the PMM
   * while a receiver was still writing through them. */
  if (removed >= me->vm->shmem_shared_out)
    me->vm->shmem_shared_out = 0;
  else
    me->vm->shmem_shared_out -= (int)removed;

  return 0;
}

static long sys_wm_register(void) {
  struct task *t = task_current();
  if (!t)
    return -ESRCH;
  int rc = msg_input_owner_register(t->pid);
  if (rc == 0) {
    tty_set_active(0);
    /* The compositor is on every other process's path to the screen, so it
     * gets the display priority class. Only the first registrant wins the
     * WM role, so this is not a way for any process to promote itself. */
    sched_set_priority(t, SCHED_PRIO_HIGH);
  }
  return rc;
}

static long sys_wm_pid(void) { return msg_input_owner(); }

static long sys_tty_drain(long idx, char *out, long max) {
  if (!out || max <= 0)
    return 0;
  return (long)tty_drain_ch((int)idx, out, (usize)max);
}

/* Claim a spare console channel. Only the process holding the WM role gets
 * one: channels are a fixed, small resource and the window manager is the
 * only thing that can render one, so handing them to arbitrary callers just
 * lets any program exhaust the table. */
static long sys_tty_alloc(void) {
  struct task *t = task_current();
  if (!t || t->pid != msg_input_owner())
    return -EPERM;
  return tty_alloc();
}

static long sys_tty_free(long idx) {
  struct task *t = task_current();
  if (!t || t->pid != msg_input_owner())
    return -EPERM;
  if (idx <= TTY_KERNEL || idx >= TTY_MAX)
    return -EINVAL;
  tty_release((int)idx);
  return 0;
}

static long sys_tty_spawn(const char *path, char *const argv[], long idx) {
  struct task *t = task_current();
  if (!t || t->pid != msg_input_owner())
    return -EPERM;
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(AT_FDCWD, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;

  return process_spawn_async_tty(resolved, argv, (int)idx);
}

/* Drain the keystrokes heimdall has injected for whoever owns the console.
 * Non-blocking: returns 0 when nothing is queued.
 *
 * This is the counterpart to SYS_TTY_INJECT, and the reason the console
 * shell must not poll the raw keyboard ring , that ring receives every key
 * regardless of which window has focus, so a shell reading it also collects
 * everything typed into other applications. */
static long sys_tty_read_input(char *out, long max) {
  if (!out || max <= 0)
    return 0;
  return (long)tty_read_input_ch(caller_tty(), out, (usize)max);
}

/* Block-wait `seconds` using the configured PIT frequency. */
static void delay_seconds(long seconds) {
  if (seconds <= 0)
    return;
  u64 hz = pit_get_freq();
  if (hz == 0)
    hz = 100;
  u64 target = pit_ticks() + (u64)seconds * hz;
  while (pit_ticks() < target)
    __asm__ volatile("hlt");
}

/* No longer brute-force the correct poweroff mechanism. */
static int hw_shutdown(void) {
  log_write("powering off...", KERNEL, LOG_INFO);

  if (vfs_sync_all()) {
    log_write("shutdown: filesystem sync failed; refusing poweroff", KERNEL, LOG_ERROR);
    return -EIO;
  }

  return acpi_shutdown();
}

/* Reboot via 8042, then ACPI reset, then triple fault. */
static void hw_reboot(void) {
  log_write("rebooting...", KERNEL, LOG_INFO);

  if (vfs_sync_all()) {
    log_write("reboot: filesystem sync failed; refusing reset", KERNEL, LOG_ERROR);
    return;
  }

  if (acpi_reboot() != 0)
    log_write("ACPI: falling back to legacy reset", KERNEL, LOG_WARN);

  /* Wait for the 8042 input buffer to clear. */
  for (int i = 0; i < 100; i++) {
    if (!(inb(0x64) & 0x02))
      break;

    pit_delay_ms(1);
  }

  if (!(inb(0x64) & 0x02))
    outb(0x64, 0xFE);

  pit_delay_ms(100);

  /* Chipset reset. */
  outb(0xCF9, 0x06);

  pit_delay_ms(100);

  /* Triple fault as a last resort. */
  struct PACKED {
    u16 limit;
    u64 base;
  } idtr = {0, 0};

  __asm__ volatile("cli");
  __asm__ volatile("lidt %0" : : "m"(idtr));
  __asm__ volatile("int3");

  for (;;)
    __asm__ volatile("hlt");
}

static long sys_shutdown(long time, const char *reason) {
  log_write_hex("shutdown in (s) =", time, KERNEL, LOG_INFO);
  if (reason && *reason) {
    char buf[80];
    const usize prefix = 8;
    memcpy(buf, "reason: ", prefix);
    usize rl = strlen(reason);
    if (rl > sizeof(buf) - prefix - 1)
      rl = sizeof(buf) - prefix - 1;
    memcpy(buf + prefix, reason, rl);
    buf[prefix + rl] = 0;
    log_write(buf, KERNEL, LOG_INFO);
  }
  delay_seconds(time);
  return hw_shutdown(); // hw_shutdown returns exit code
}

static long sys_reboot(long time) {
  log_write_hex("reboot in (s) =", time, KERNEL, LOG_INFO);
  delay_seconds(time);
  hw_reboot();
  return -5; /* EIO: sync failed, so reset was refused. */
}

static int path_is_absolute(const char *path) { return path && path[0] == '/'; }

static int path_append_component(char *out, usize *len, usize max, const char *start, usize n) {
  if (n == 0 || (n == 1 && start[0] == '.'))
    return 0;

  if (n == 2 && start[0] == '.' && start[1] == '.') {
    if (*len <= 1) {
      out[0] = '/';
      out[1] = 0;
      *len   = 1;
      return 0;
    }

    while (*len > 1 && out[*len - 1] != '/')
      (*len)--;
    if (*len > 1)
      (*len)--;
    out[*len] = 0;
    return 0;
  }

  if (*len > 1) {
    if (*len + 1 >= max)
      return -1;
    out[(*len)++] = '/';
  }

  if (*len + n >= max)
    return -1;
  for (usize i = 0; i < n; i++)
    out[(*len)++] = start[i];
  out[*len] = 0;
  return 0;
}

/* Normalise `path` against `base` (an absolute, already normal path) into
 * `out`. "." and ".." are folded lexically; there are no symlinks for them
 * to disagree with. Returns -1 only when the result does not fit. */
static int resolve_path_from(const char *base, const char *path, char *out, usize max) {
  if (!path || !out || max < 2)
    return -1;

  usize len = 0;
  out[0]    = '/';
  out[1]    = 0;
  len       = 1;

  if (!path_is_absolute(path) && base) {
    len = 0;
    while (len < max - 1 && base[len]) {
      out[len] = base[len];
      len++;
    }
    out[len] = 0;
    if (len == 0) {
      out[0] = '/';
      out[1] = 0;
      len    = 1;
    }
  }

  const char *p = path;
  while (*p) {
    while (*p == '/' || *p == '\\')
      p++;

    const char *start = p;
    while (*p && *p != '/' && *p != '\\')
      p++;

    if (path_append_component(out, &len, max, start, (usize)(p - start)) != 0)
      return -1;
  }

  return 0;
}

static int resolve_path(const char *path, char *out, usize max) {
  struct task *t = task_current();
  if (!t || !t->files)
    return -1;
  return resolve_path_from(t->files->cwd, path, out, max);
}

/* Every path a syscall receives goes through here, the plain calls as
 * AT_FDCWD. The string is copied into the kernel first, so nothing walks
 * user memory that another thread could rewrite or unmap mid-walk, and a
 * bad pointer is EFAULT rather than a kernel fault.
 *
 * A relative path resolves against the cwd for AT_FDCWD and against the
 * directory `dirfd` names otherwise; an absolute one ignores dirfd, as
 * POSIX has it. An empty path is ENOENT unless the caller passed
 * AT_EMPTY_PATH (`allow_empty`), in which case it names dirfd itself , a
 * directory or the cwd; a non-directory dirfd is the caller's to handle,
 * since there is no path to give back for it.
 *
 * Returns 0 with the absolute path in `out`, or a negative errno. */
static long resolve_user_path_at(int dirfd, const char *user_path, int allow_empty, char *out,
                                 usize max) {
  char path[TASK_CWD_MAX];
  long error = copy_user_string(user_path, path, sizeof(path));
  if (error)
    return error;
  if (!path[0] && !allow_empty)
    return -ENOENT;

  struct task *t = task_current();
  if (!t || !t->files)
    return -ESRCH;

  const char *base = t->files->cwd;
  if (path[0] != '/' && dirfd != AT_FDCWD) {
    if (!fd_is_known(t, dirfd))
      return -EBADF;
    if (!task_fd_is_dir(t, dirfd))
      return -ENOTDIR;
    base = task_fd_slot(t, dirfd)->dir_path;
  }
  if (resolve_path_from(base, path, out, max) != 0)
    return -ENAMETOOLONG;
  return 0;
}

/* A mode a creating call asked for, after the caller's umask. */
static u32 creation_mode(u32 mode) {
  struct task *t = task_current();
  u32 mask       = t && t->files ? t->files->umask : TASK_DEFAULT_UMASK;
  return mode & 07777 & ~mask;
}

/* Give a just-created object the mode its creator asked for. A filesystem
 * that stores no modes (FAT, EPERM) keeps its own, which is what Linux's
 * vfat does with a creation mode too; any other failure is reported. */
static long apply_creation_mode(long rc) { return rc == -EPERM ? 0 : rc; }

static long open_resolved(const char *resolved, int flags, u32 mode) {
  struct task *t = task_current();
  if (!t)
    return -ESRCH;

  struct vfs_file *f = (struct vfs_file *)kmalloc(sizeof(*f));
  if (!f)
    return -ENOMEM;
  memset(f, 0, sizeof(*f));

  u8 fd_flags = (flags & O_CLOEXEC) ? TASK_FD_CLOEXEC : 0;
  if (flags & O_NONBLOCK)
    fd_flags |= TASK_FD_NONBLOCK;

  int rc = vfs_open(resolved, f);
  if (rc == 0 && (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
    vfs_close(f);
    kfree(f);
    return -EEXIST;
  }
  if (rc == 0 && f->type == VFS_NODE_DIRECTORY) {
    /* A directory opens read-only or not at all. */
    if ((flags & (O_CREAT | O_TRUNC)) != 0 || (flags & O_ACCMODE) != 0) {
      vfs_close(f);
      kfree(f);
      return -EISDIR;
    }
    int fd = fd_alloc_for(t, f);
    if (fd < 0) {
      vfs_close(f);
      kfree(f);
      return -EMFILE;
    }
    /* Directory fds carry their path so readdir and stat can re-walk it.
     * That path is now a per-slot allocation rather than a fixed 256-byte
     * array in every one of the 32 slots, so it can fail. */
    struct task_fd *slot = task_fd_slot(t, fd);
    if (task_fd_set_dir_path(slot, resolved) != 0) {
      task_fd_clear(slot);
      vfs_close(f);
      kfree(f);
      return -ENOMEM;
    }
    slot->type      = TASK_FD_DIRECTORY;
    slot->file      = f;
    slot->dir_index = 0;
    slot->flags     = fd_flags;
    return fd;
  }

  if (rc == 0 && (flags & O_DIRECTORY)) {
    vfs_close(f);
    kfree(f);
    return -ENOTDIR;
  }

  /* A file on a read-only volume (the live medium's extended layer) opens for
   * reading only; saying so now beats a write that quietly moves nothing. */
  if (rc == 0 && ((flags & O_ACCMODE) != 0 || (flags & O_TRUNC)))
    rc = vfs_file_writable(f);

  if (rc != 0 && rc != -EROFS && (flags & O_CREAT)) {
    rc = vfs_create(resolved, f);
    if (rc == 0)
      rc = (int)apply_creation_mode(vfs_file_chmod(f, creation_mode(mode)));
  } else if (rc == 0 && (flags & O_TRUNC)) {
    rc = vfs_truncate(f);
  }

  if (rc != 0) {
    vfs_close(f);
    kfree(f);
    return rc < 0 ? rc : -EIO;
  }

  int fd = fd_alloc_for(t, f);
  if (fd < 0) {
    vfs_close(f);
    kfree(f);
    return -EMFILE;
  }
  task_fd_slot(t, fd)->flags = fd_flags;
  return fd;
}

/* open and openat. A file this call creates gets `mode` less the umask,
 * where the filesystem can store it. */
static long sys_openat(int dirfd, const char *path, int flags, u32 mode) {
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(dirfd, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;
  return open_resolved(resolved, flags, mode);
}

/* unlinkat(dirfd, path, flags): AT_REMOVEDIR makes it rmdir. */
static long sys_unlinkat(int dirfd, const char *path, int flags) {
  if (flags & ~AT_REMOVEDIR)
    return -EINVAL;
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(dirfd, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;
  return (flags & AT_REMOVEDIR) ? vfs_rmdir(resolved) : vfs_unlink(resolved);
}

static long sys_read(int fd, void *buf, usize n) {
  struct task *t = task_current();
  if (fd < 0 || fd >= TASK_MAX_FDS)
    return -EBADF;

  /* The console, when nothing has been put in the slot. */
  if (task_fd_is_console(t, fd)) {
    if (n == 0)
      return 0;
    if (!t || !buf || !user_buffer_ok(buf, n, 1))
      return -EFAULT;
    return sys_tty_read_input((char *)buf, (long)n);
  }

  int write_end     = 0;
  struct pipe *pipe = task_fd_pipe(t, fd, &write_end);
  if (pipe) {
    if (write_end)
      return -EBADF;
    if (!buf || !user_buffer_ok(buf, n, 1))
      return -EFAULT;
    return pipe_read(pipe, buf, n, fd_nonblocking(t, fd));
  }

  struct socket *sock = task_fd_socket(t, fd);
  if (sock) {
    if (!buf || !user_buffer_ok(buf, n, 1))
      return -EFAULT;
    return socket_recvfrom(sock, buf, n, NULL, fd_nonblocking(t, fd) ? SOCKET_RECV_NONBLOCK : 0);
  }

  if (!t || !task_fd_file(t, fd) || task_fd_is_dir(t, fd))
    return -EBADF;

  struct vfs_file *file = task_fd_file(t, fd);
  usize available       = file->position < file->size ? (usize)(file->size - file->position) : 0;
  usize transfer        = n < available ? n : available;
  if (!user_buffer_ok(buf, transfer, 1))
    return -EFAULT;
  /* Data read before a failure is returned as a short read; the call
   * after it reports the failure instead of a false end of file. */
  usize got = vfs_read(file, buf, n);
  return got == 0 && file->error ? file->error : (long)got;
}

// static long sys_read(int fd, void *buf, usize n) {
//   struct task *t = task_current();
//   if (!t || fd < 3 || fd >= TASK_MAX_FDS || !task_fd_file(t, fd) ||
//   task_fd_is_dir(t, fd))
//     return -1;

//   struct fat_file *file = task_fd_file(t, fd);
//   usize available = file->pos < file->size ? file->size - file->pos : 0;
//   usize transfer = n < available ? n : available;
//     return -1;
//   return (long)fat_read(file, buf, n);
// }

static void stat_from_vfs(const struct vfs_stat *fs, struct stat_user *out) {
  out->size          = fs->size;
  out->first_cluster = (u32)fs->inode;
  out->type          = fs->type == VFS_NODE_DIRECTORY ? STAT_TYPE_DIR : STAT_TYPE_FILE;
  out->attr          = fs->attributes;
}

static void linux_stat_from_vfs(const struct vfs_stat *fs, struct linux_kstat *out) {
  memset(out, 0, sizeof(*out));
  out->st_ino     = fs->inode ? fs->inode : 1;
  out->st_nlink   = 1;
  out->st_mode    = fs->mode;
  out->st_size    = fs->type == VFS_NODE_DIRECTORY ? 0 : (i64)fs->size;
  out->st_blksize = fs->block_size ? fs->block_size : 4096;
  out->st_blocks  = (i64)fs->blocks;
}

static long sys_stat_raw(const char *path, struct stat_user *out) {
  if (!out || !user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;

  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(AT_FDCWD, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;

  struct vfs_stat fs;
  int rc = vfs_stat(resolved, &fs);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;

  stat_from_vfs(&fs, out);
  return 0;
}

static long stat_resolved(const char *resolved, struct linux_kstat *out) {
  struct vfs_stat fs;
  int rc = vfs_stat(resolved, &fs);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;

  if (!out || !user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;
  linux_stat_from_vfs(&fs, out);
  return 0;
}

static long sys_stat(const char *path, struct linux_kstat *out) {
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(AT_FDCWD, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;
  return stat_resolved(resolved, out);
}

/* Access policy.
 *
 * Gaia has one credential: every process is uid 0 / gid 0 (see the getuid
 * family), so access(2) answers the way Linux answers root. Existence is
 * checked for real; R_OK and W_OK are then granted, because the superuser
 * bypasses read/write permission bits and no Gaia filesystem is mounted
 * read-only; X_OK is granted only when some execute bit is set, which is the
 * one check Linux still applies to root, so a data file is never reported
 * executable. AT_EACCESS changes nothing when real and effective ids are the
 * same id.
 *
 * Mode bits come from the filesystem: ext2 stores them, FAT synthesises them
 * (see fat_vfs.c getattr). */
static long access_resolved(const char *resolved, int mode) {
  struct vfs_stat fs;
  int rc = vfs_stat(resolved, &fs);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;
  if ((mode & X_OK) && !(fs.mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
    return -EACCES;
  return 0;
}

/* faccessat2(dirfd, path, mode, flags); access and faccessat are this with
 * no flags. faccessat (269) has no flags argument at all , musl only reaches
 * for 439 when it has flags to pass , so the two numbers must not be merged
 * into one handler that reads a fourth register for 269. */
static long sys_faccessat2(int dirfd, const char *path, int mode, int flags) {
  if (mode & ~(R_OK | W_OK | X_OK))
    return -EINVAL;
  if (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
    return -EINVAL;

  char resolved[TASK_CWD_MAX];
  long error =
      resolve_user_path_at(dirfd, path, (flags & AT_EMPTY_PATH) != 0, resolved, sizeof(resolved));
  if (error == -ENOTDIR && (flags & AT_EMPTY_PATH)) {
    /* The empty path names dirfd itself, which may be any open file. */
    struct task *t = task_current();
    struct vfs_stat fs;
    char probe;
    if (copy_user_string(path, &probe, 1) != 0 || probe)
      return error;
    if (!task_fd_file(t, dirfd))
      return (mode & X_OK) ? -EACCES : 0; /* pipe or console: never executable */
    int rc = vfs_file_stat(task_fd_file(t, dirfd), &fs);
    if (rc != 0)
      return rc < 0 ? rc : -EIO;
    if ((mode & X_OK) && !(fs.mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
      return -EACCES;
    return 0;
  }
  if (error)
    return error;
  return access_resolved(resolved, mode);
}

/* readlinkat(dirfd, path, buf, size), and readlink as its AT_FDCWD form.
 *
 * No Gaia filesystem stores symbolic links, so every existing path is a
 * non-link and gets EINVAL , the real Linux answer for readlink on a
 * regular file or directory, and the one musl's realpath() and similar
 * loops treat as "not a link, keep going". A missing path is still ENOENT. */
static long sys_readlinkat(int dirfd, const char *path, char *buf, long size) {
  if (size <= 0)
    return -EINVAL;
  if (!buf || !user_buffer_ok(buf, (u64)size, 1))
    return -EFAULT;

  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(dirfd, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;

  struct vfs_stat fs;
  int rc = vfs_stat(resolved, &fs);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;
  return -EINVAL;
}

/* fstat works off the open handle rather than re-resolving a path, so it
 * still reports the right size for a file that has been written through
 * this fd , and keeps working if the name is unlinked while open. */
static long sys_fstat_raw(int fd, struct stat_user *out) {
  struct task *t = task_current();
  if (!out)
    return -EFAULT;
  if (!t || fd < 3 || fd >= TASK_MAX_FDS || !task_fd_file(t, fd))
    return -EBADF;

  if (task_fd_is_dir(t, fd)) {
    struct vfs_stat fs;
    int rc = vfs_stat(task_fd_slot(t, fd)->dir_path, &fs);
    if (rc != 0)
      return rc < 0 ? rc : -EIO;
    stat_from_vfs(&fs, out);
  } else {
    struct vfs_stat fs;
    int rc = vfs_file_stat(task_fd_file(t, fd), &fs);
    if (rc != 0)
      return rc < 0 ? rc : -EIO;
    stat_from_vfs(&fs, out);
  }
  return 0;
}

static long sys_fstat(int fd, struct linux_kstat *out) {
  struct task *t = task_current();
  if (!out)
    return -EFAULT;
  if (!t || fd < 0 || fd >= TASK_MAX_FDS)
    return -EBADF;
  if (!user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;

  /* Pipes and the console have no inode; report the type so isatty-style
   * probes and S_ISFIFO answer correctly. */
  if (task_fd_is_console(t, fd) || task_fd_pipe(t, fd, NULL)) {
    int console = task_fd_is_console(t, fd);
    memset(out, 0, sizeof(*out));
    out->st_nlink   = 1;
    out->st_mode    = console ? (S_IFCHR | 0620) : (S_IFIFO | 0600);
    out->st_blksize = console ? 1024 : PIPE_CAPACITY;
    return 0;
  }
  if (!task_fd_file(t, fd))
    return -EBADF;

  struct vfs_stat fs;
  if (task_fd_is_dir(t, fd)) {
    int rc = vfs_stat(task_fd_slot(t, fd)->dir_path, &fs);
    if (rc != 0)
      return rc < 0 ? rc : -EIO;
  } else {
    int rc = vfs_file_stat(task_fd_file(t, fd), &fs);
    if (rc != 0)
      return rc < 0 ? rc : -EIO;
  }
  linux_stat_from_vfs(&fs, out);
  return 0;
}

static long sys_lseek(int fd, long off, int whence) {
  struct task *t = task_current();
  if (task_fd_is_console(t, fd) || task_fd_pipe(t, fd, NULL) || task_fd_socket(t, fd))
    return -ESPIPE;
  if (!t || fd < 0 || fd >= TASK_MAX_FDS || !task_fd_file(t, fd) || task_fd_is_dir(t, fd))
    return -EBADF;
  struct vfs_file *f = task_fd_file(t, fd);
  u64 base;
  if (whence == 0)
    base = 0;
  else if (whence == 1)
    base = f->position;
  else if (whence == 2)
    base = f->size;
  else
    return -EINVAL;
  u64 target;
  if (off < 0) {
    u64 distance = (u64)(-(off + 1)) + 1;
    if (distance > base)
      return -EINVAL;
    target = base - distance;
  } else {
    if ((u64)off > UINT64_MAX - base)
      return -EINVAL;
    target = base + (u64)off;
  }
  int rc = vfs_seek(f, target);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;
  return (long)target;
}

/* Closing a standard fd that still means the console succeeds and changes
 * nothing: the slot was already "unused", which is how the console is
 * spelled. Every allocation starts at fd 3, so it could not be reused by
 * open() anyway. */
static long sys_close(int fd) {
  struct task *t       = task_current();
  struct task_fd *slot = task_fd_slot(t, fd);
  if (!slot)
    return -EBADF;
  if (slot->type == TASK_FD_UNUSED)
    return fd < 3 ? 0 : -EBADF;
  task_fd_release(slot);
  return 0;
}

static int fd_is_known(struct task *t, int fd);

/* Lowest unused slot at or above `from`. Standard slots are never handed
 * out: unused there already means the console. */
static int fd_lowest_free(struct task *t, int from) {
  if (from < 3)
    from = 3;
  for (int fd = from; fd < TASK_MAX_FDS; fd++) {
    struct task_fd *slot = task_fd_slot(t, fd);
    if (slot && slot->type == TASK_FD_UNUSED)
      return fd;
  }
  return -1;
}

static long fd_dup_into(struct task *t, int oldfd, int newfd) {
  struct task_fd *src = task_fd_slot(t, oldfd);
  struct task_fd *dst = task_fd_slot(t, newfd);
  if (!src || !dst)
    return -EBADF;
  if (oldfd == newfd)
    return newfd;
  /* Take the new reference before dropping the old one, so dup2 onto a
   * slot that holds the same object never closes it in between. */
  struct task_fd copy = {0};
  if (task_fd_dup(&copy, src, task_fd_is_console(t, oldfd)) != 0)
    return -ENOMEM;
  task_fd_release(dst);
  *dst = copy;
  return newfd;
}

static long sys_dup(int oldfd) {
  struct task *t = task_current();
  if (!fd_is_known(t, oldfd))
    return -EBADF;
  int fd = fd_lowest_free(t, 0);
  if (fd < 0)
    return -EMFILE;
  return fd_dup_into(t, oldfd, fd);
}

static long sys_dup3(int oldfd, int newfd, int flags) {
  struct task *t = task_current();
  if (!fd_is_known(t, oldfd))
    return -EBADF;
  if (newfd < 0 || newfd >= TASK_MAX_FDS)
    return -EBADF;
  if (oldfd == newfd || (flags & ~O_CLOEXEC))
    return -EINVAL;
  long rc = fd_dup_into(t, oldfd, newfd);
  if (rc >= 0 && (flags & O_CLOEXEC))
    task_fd_slot(t, newfd)->flags |= TASK_FD_CLOEXEC;
  return rc;
}

static long sys_dup2(int oldfd, int newfd) {
  struct task *t = task_current();
  if (oldfd == newfd)
    return fd_is_known(t, oldfd) ? newfd : -EBADF;
  if (!fd_is_known(t, oldfd))
    return -EBADF;
  if (newfd < 0 || newfd >= TASK_MAX_FDS)
    return -EBADF;
  return fd_dup_into(t, oldfd, newfd);
}

static long sys_pipe2(int *fds, int flags) {
  struct task *t = task_current();
  if (flags & ~(O_NONBLOCK | O_CLOEXEC))
    return -EINVAL;
  if (!fds || !user_buffer_ok(fds, 2 * sizeof(int), 1))
    return -EFAULT;
  if (!t || !t->files)
    return -EBADF;

  int rfd = fd_lowest_free(t, 0);
  if (rfd < 0)
    return -EMFILE;
  int wfd = fd_lowest_free(t, rfd + 1);
  if (wfd < 0)
    return -EMFILE;

  struct pipe *p = pipe_create();
  if (!p)
    return -ENOMEM;

  struct task_fd *r = task_fd_slot(t, rfd);
  struct task_fd *w = task_fd_slot(t, wfd);
  task_fd_clear(r);
  task_fd_clear(w);
  r->type = TASK_FD_PIPE_READ;
  r->pipe = p;
  w->type = TASK_FD_PIPE_WRITE;
  w->pipe = p;
  if (flags & O_NONBLOCK) {
    r->flags |= TASK_FD_NONBLOCK;
    w->flags |= TASK_FD_NONBLOCK;
  }
  if (flags & O_CLOEXEC) {
    r->flags |= TASK_FD_CLOEXEC;
    w->flags |= TASK_FD_CLOEXEC;
  }

  fds[0] = rfd;
  fds[1] = wfd;
  return 0;
}

/* Linux wait4 status word: exit code in bits 8-15. A negative code means
 * the task died by that signal , a default-action kill exits with -sig,
 * and the #PF path with -11 , and is reported as WIFSIGNALED. */
#define LINUX_RUSAGE_BYTES 144

static long sys_wait4(int pid, int *status, int options, void *rusage) {
  if (status && !user_buffer_ok(status, sizeof(*status), 1))
    return -EFAULT;
  if (rusage && !user_buffer_ok(rusage, LINUX_RUSAGE_BYTES, 1))
    return -EFAULT;
  if (options & ~WNOHANG)
    return -EINVAL;

  long code = 0;
  long rc   = task_wait_child(pid, &code, (options & WNOHANG) != 0);
  if (rc > 0) {
    if (status) {
      if (code < 0 && code > -64)
        *status = (int)(-code) & 0x7f;
      else
        *status = (int)((code & 0xff) << 8);
    }
    if (rusage)
      memset(rusage, 0, LINUX_RUSAGE_BYTES);
  }
  return rc;
}

static long sys_readdir(u32 *index, char *buf, usize n) {
  struct task *t = task_current();
  if (!t || !t->files)
    return -ESRCH;
  return vfs_read_dir(t->files->cwd, index, buf, n);
}

static long sys_readdir_path(const char *path, u32 *index, char *buf, usize n) {
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(AT_FDCWD, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;
  return vfs_read_dir(resolved, index, buf, n);
}

static usize align_up_size(usize value, usize alignment) {
  return (value + alignment - 1) & ~(alignment - 1);
}

static long sys_getdents64(int fd, void *user_buf, usize len) {
  struct task *t = task_current();
  if (!t || fd < 3 || fd >= TASK_MAX_FDS)
    return -EBADF;
  if (!task_fd_is_dir(t, fd))
    return -ENOTDIR;
  if (!user_buf)
    return -EFAULT;
  /* One entry plus a one-character name and its terminator is the smallest
   * buffer that can make progress; anything less would spin returning 0. */
  if (len < sizeof(struct linux_dirent64) + 2)
    return -EINVAL;
  if (!user_buffer_ok(user_buf, len, 1))
    return -EFAULT;

  char *out     = (char *)user_buf;
  usize written = 0;
  for (;;) {
    u32 before = task_fd_slot(t, fd)->dir_index;
    struct vfs_dirent entry;
    long rc =
        vfs_read_dir_one(task_fd_slot(t, fd)->dir_path, &task_fd_slot(t, fd)->dir_index, &entry);
    if (rc == 0)
      break;
    if (rc < 0)
      return written ? (long)written : rc;

    usize name_len = strlen(entry.name);
    usize reclen   = align_up_size(offsetof(struct linux_dirent64, d_name) + name_len + 1, 8);
    if (reclen > len - written) {
      task_fd_slot(t, fd)->dir_index = before;
      break;
    }

    struct linux_dirent64 *de = (struct linux_dirent64 *)(out + written);
    memset(de, 0, reclen);
    de->d_ino    = entry.inode ? entry.inode : 1;
    de->d_off    = (int64_t)task_fd_slot(t, fd)->dir_index;
    de->d_reclen = (u16)reclen;
    de->d_type   = entry.type == VFS_NODE_DIRECTORY ? DT_DIR : DT_REG;
    memcpy(de->d_name, entry.name, name_len + 1);
    written += reclen;
  }

  return (long)written;
}

static long sys_brk(u64 addr) {
  struct task *t = task_current();
  if (!t || !t->vm || !t->vm->brk_base)
    return -ENOSYS;
  struct task_vm *vm = t->vm;
  if (!addr)
    return vm->brk_current;
  if (addr < vm->brk_base || addr >= USER_FB_BASE)
    return vm->brk_current;
  u64 old = (vm->brk_current + 4095) & ~4095ULL, new_end = (addr + 4095) & ~4095ULL;
  if (new_end > old &&
      !uvm_reserve(vm, old, new_end - old, VMM_PRESENT | VMM_USER | VMM_WRITE | VMM_NX, 1))
    return vm->brk_current;
  if (new_end < old && uvm_release(vm, new_end, old - new_end))
    return vm->brk_current;
  vm->brk_current = addr;
  return addr;
}

static long sys_readv(int fd, const struct linux_iovec *iov, long iovcnt) {
  if (iovcnt < 0 || iovcnt > 1024)
    return -EINVAL;
  if (iovcnt == 0)
    return 0;
  if (!user_buffer_ok(iov, (u64)iovcnt * sizeof(*iov), 0))
    return -EFAULT;

  long total = 0;
  for (long i = 0; i < iovcnt; i++) {
    if (iov[i].len == 0)
      continue;
    if (iov[i].len > (u64)INT64_MAX)
      return total ? total : -EINVAL;
    long rc = sys_read(fd, iov[i].base, (usize)iov[i].len);
    if (rc < 0)
      return total ? total : rc;
    total += rc;
    if (rc == 0 || (u64)rc != iov[i].len)
      break;
  }
  return total;
}

static long sys_writev(int fd, const struct linux_iovec *iov, long iovcnt) {
  if (iovcnt < 0 || iovcnt > 1024)
    return -EINVAL;
  if (iovcnt == 0)
    return 0;
  if (!user_buffer_ok(iov, (u64)iovcnt * sizeof(*iov), 0))
    return -EFAULT;

  long total = 0;
  for (long i = 0; i < iovcnt; i++) {
    if (iov[i].len == 0)
      continue;
    if (iov[i].len > (u64)INT64_MAX)
      return total ? total : -EINVAL;
    long rc = sys_write(fd, iov[i].base, (long)iov[i].len);
    if (rc < 0)
      return total ? total : rc;
    total += rc;
    if ((u64)rc != iov[i].len)
      break;
  }
  return total;
}

static int fd_is_known(struct task *t, int fd) {
  if (!t || fd < 0 || fd >= TASK_MAX_FDS)
    return 0;
  if (task_fd_is_console(t, fd))
    return 1;
  struct task_fd *slot = task_fd_slot(t, fd);
  return slot != NULL && slot->type != TASK_FD_UNUSED;
}

static int fd_nonblocking(struct task *t, int fd) {
  struct task_fd *slot = task_fd_slot(t, fd);
  return slot != NULL && (slot->flags & TASK_FD_NONBLOCK);
}

static long sys_fcntl(int fd, int cmd, long arg) {
  struct task *t = task_current();
  if (!fd_is_known(t, fd))
    return -EBADF;

  switch (cmd) {
  case F_GETFD: {
    struct task_fd *slot = task_fd_slot(t, fd);
    return (slot && (slot->flags & TASK_FD_CLOEXEC)) ? FD_CLOEXEC : 0;
  }
  case F_SETFD: {
    /* An unused standard slot is the console with no slot state to hold a
     * flag. Materialise it as an explicit TTY descriptor so the flag sticks
     * and exec can honour it. */
    struct task_fd *slot = task_fd_slot(t, fd);
    if (!slot)
      return -EBADF;
    if (slot->type == TASK_FD_UNUSED)
      slot->type = TASK_FD_TTY;
    if (arg & FD_CLOEXEC)
      slot->flags |= TASK_FD_CLOEXEC;
    else
      slot->flags &= (u8)~TASK_FD_CLOEXEC;
    return 0;
  }
  case F_SETFL: {
    /* O_NONBLOCK is the only status flag anything here honours. The rest
     * are accepted and dropped, as before. */
    struct task_fd *slot = task_fd_slot(t, fd);
    if (!slot)
      return -EBADF;
    if (arg & O_NONBLOCK)
      slot->flags |= TASK_FD_NONBLOCK;
    else
      slot->flags &= (u8)~TASK_FD_NONBLOCK;
    return 0;
  }
  case F_GETFL:
    return ((fd >= 3 && task_fd_is_dir(t, fd)) ? O_DIRECTORY : 0) |
           (fd_nonblocking(t, fd) ? O_NONBLOCK : 0);
  case F_DUPFD:
  case F_DUPFD_CLOEXEC: {
    if (arg < 0 || arg >= TASK_MAX_FDS)
      return -EINVAL;
    int newfd = fd_lowest_free(t, (int)arg);
    if (newfd < 0)
      return -EMFILE;
    long rc = fd_dup_into(t, fd, newfd);
    if (rc >= 0 && cmd == F_DUPFD_CLOEXEC)
      task_fd_slot(t, newfd)->flags |= TASK_FD_CLOEXEC;
    return rc;
  }
  default:
    return -EINVAL;
  }
}

static u64 ms_to_ticks(long ms) {
  u64 freq = pit_get_freq();
  if (!freq)
    freq = 100;
  return ((u64)ms * freq + 999) / 1000;
}

/* One pass over the set, filling revents. Returns the ready count.
 *
 * Sockets report POLLIN only when a datagram is queued, pipes when bytes
 * are buffered; a pipe whose far end is gone reports POLLHUP (read end) or
 * POLLERR (write end) whatever was asked, as POSIX has it. Files and
 * directories are always ready. The console is writable but never
 * readable here: it has no wait queue yet, so reporting input would be a
 * guess either way, and this keeps the old answer. */
static long poll_scan(struct task *t, struct linux_pollfd *fds, long nfds) {
  long ready = 0;
  for (long i = 0; i < nfds; i++) {
    int fd         = fds[i].fd;
    fds[i].revents = 0;
    if (fd < 0)
      continue; /* POSIX: negative fds are skipped, not invalid. */
    if (!fd_is_known(t, fd)) {
      fds[i].revents = POLLNVAL;
      ready++;
      continue;
    }
    short want          = fds[i].events;
    short got           = 0;
    int write_end       = 0;
    struct pipe *pipe   = task_fd_pipe(t, fd, &write_end);
    struct socket *sock = task_fd_socket(t, fd);
    if (pipe && !write_end) {
      if ((want & POLLIN) && pipe->count)
        got |= POLLIN;
      if (pipe->writers == 0)
        got |= POLLHUP;
    } else if (pipe) {
      if ((want & POLLOUT) && pipe->count < PIPE_CAPACITY && pipe->readers)
        got |= POLLOUT;
      if (pipe->readers == 0)
        got |= POLLERR;
    } else if (task_fd_is_console(t, fd)) {
      if (want & POLLOUT)
        got |= POLLOUT;
    } else {
      if (want & POLLOUT)
        got |= POLLOUT;
      if ((want & POLLIN) && (!sock || socket_readable(sock)))
        got |= POLLIN;
    }
    fds[i].revents = got;
    if (fds[i].revents)
      ready++;
  }
  return ready;
}

static long sys_poll(struct linux_pollfd *fds, long nfds, long timeout_ms) {
  if (nfds < 0 || nfds > 64)
    return -EINVAL;
  if (nfds > 0 && !user_buffer_ok(fds, (u64)nfds * sizeof(*fds), 1))
    return -EFAULT;

  struct task *t = task_current();
  u64 deadline   = 0;
  if (timeout_ms > 0) {
    deadline = pit_ticks() + ms_to_ticks(timeout_ms);
    if (deadline == 0)
      deadline = 1; /* 0 means "no deadline" to the scheduler. */
  }

  /* One entry per socket descriptor, on this kernel stack. 64 * 40 bytes
   * is well inside KSTACK_BYTES, and nfds is capped above. */
  struct wq_entry entries[64];

  /* IRQs stay off from each scan until the block, so a datagram that lands
   * after the scan finds us already linked on its socket's queue. See
   * sync/waitqueue.h. */
  u64 irq_flags = irq_save();
  long ready;
  for (;;) {
    ready = poll_scan(t, fds, nfds);
    if (ready || timeout_ms == 0)
      break;

    int waiting = 0;
    for (long i = 0; i < nfds; i++) {
      int fd = fds[i].fd;
      if (fd < 0)
        continue;
      int write_end       = 0;
      struct pipe *pipe   = task_fd_pipe(t, fd, &write_end);
      struct socket *sock = task_fd_socket(t, fd);
      if (pipe && !write_end && (fds[i].events & POLLIN))
        wq_add(&pipe->readable, &entries[waiting++]);
      else if (pipe && write_end && (fds[i].events & POLLOUT))
        wq_add(&pipe->writable, &entries[waiting++]);
      else if (sock && (fds[i].events & POLLIN))
        wq_add(&sock->readers, &entries[waiting++]);
    }

    int rc;
    if (waiting) {
      rc = task_block_until(deadline);
      wq_remove_all(t);
    } else if (deadline) {
      /* Nothing in the set can wake us, so the timeout is all there is. */
      u64 now = pit_ticks();
      if (now < deadline)
        task_sleep_ticks(deadline - now);
      rc = -ETIMEDOUT;
    } else {
      /* Blocking forever on a set nothing can wake would hang the caller;
       * report nothing ready, which is what poll always did here. */
      rc = -ETIMEDOUT;
    }

    if (rc == -ETIMEDOUT) {
      ready = poll_scan(t, fds, nfds);
      break;
    }
    if (rc == -EINTR) {
      ready = -EINTR;
      break;
    }
  }
  irq_restore(irq_flags);
  return ready;
}

static long sys_ioctl(int fd, long request, void *arg) {
  struct task *t = task_current();
  if (!fd_is_known(t, fd))
    return -EBADF;

  if (request == TIOCGWINSZ) {
    if (!task_fd_is_console(t, fd))
      return -ENOTTY;
    if (!user_buffer_ok(arg, sizeof(struct linux_winsize), 1))
      return -EFAULT;
    struct linux_winsize *ws = (struct linux_winsize *)arg;
    ws->ws_row               = 25;
    ws->ws_col               = 80;
    ws->ws_xpixel            = (u16)framebuffer_width();
    ws->ws_ypixel            = (u16)framebuffer_height();
    return 0;
  }

  if (request == TCGETS) {
    if (!task_fd_is_console(t, fd))
      return -ENOTTY;
    if (!user_buffer_ok(arg, sizeof(struct linux_termios), 1))
      return -EFAULT;
    memset(arg, 0, sizeof(struct linux_termios));
    return 0;
  }

  if (request == TCSETS || request == TCSETSW || request == TCSETSF)
    return task_fd_is_console(t, fd) ? 0 : -ENOTTY;

  return -ENOTTY;
}

/* Uptime. This is what CLOCK_MONOTONIC means and all it should ever mean. */
static void monotonic_timespec(struct linux_timespec *ts) {
  u64 freq  = pit_get_freq();
  u64 ticks = pit_ticks();
  if (!freq)
    freq = 100;
  ts->tv_sec  = (int64_t)(ticks / freq);
  ts->tv_nsec = (int64_t)(((ticks % freq) * 1000000000ULL) / freq);
}

/* Wall clock, from the CMOS. Sub-second precision comes from the PIT: the
 * RTC only resolves to a second, and a clock that reported .000000000 every
 * time would break anything measuring short intervals with it.
 *
 * Falls back to uptime when the RTC is unreadable, which is the old
 * behaviour , wrong, but wrong in a way callers already tolerate, and better
 * than reporting 1970 with a straight face. */
static void realtime_timespec(struct linux_timespec *ts) {
  u64 epoch = rtc_unix_epoch();
  if (!epoch) {
    monotonic_timespec(ts);
    return;
  }

  u64 freq = pit_get_freq();
  if (!freq)
    freq = 100;
  ts->tv_sec  = (int64_t)epoch;
  ts->tv_nsec = (int64_t)(((pit_ticks() % freq) * 1000000000ULL) / freq);
}

#define CLOCK_ID_REALTIME 0
#define CLOCK_ID_MONOTONIC 1

static long sys_clock_gettime(long clock_id, struct linux_timespec *ts) {
  if (!ts || !user_buffer_ok(ts, sizeof(*ts), 1))
    return -EFAULT;
  if (clock_id != CLOCK_ID_REALTIME && clock_id != CLOCK_ID_MONOTONIC)
    return -EINVAL;

  /* These were the same clock until now, which meant CLOCK_REALTIME reported
   * seconds since boot and every program believed it was 1970. */
  if (clock_id == CLOCK_ID_MONOTONIC)
    monotonic_timespec(ts);
  else
    realtime_timespec(ts);
  return 0;
}

static long sys_gettimeofday(struct linux_timeval *tv, void *tz) {
  (void)tz;
  if (!tv)
    return 0;
  if (!user_buffer_ok(tv, sizeof(*tv), 1))
    return -EFAULT;
  /* gettimeofday is wall clock by definition, never uptime. */
  struct linux_timespec ts;
  realtime_timespec(&ts);
  tv->tv_sec  = ts.tv_sec;
  tv->tv_usec = ts.tv_nsec / 1000;
  return 0;
}

static long sys_nanosleep(const struct linux_timespec *req, struct linux_timespec *rem) {
  if (!req || !user_buffer_ok(req, sizeof(*req), 0))
    return -EFAULT;
  if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000LL)
    return -EINVAL;
  if (rem && !user_buffer_ok(rem, sizeof(*rem), 1))
    return -EFAULT;

  u64 freq = pit_get_freq();
  if (!freq)
    freq = 100;
  u64 ticks = (u64)req->tv_sec * freq;
  ticks += ((u64)req->tv_nsec * freq + 999999999ULL) / 1000000000ULL;
  if (ticks == 0 && (req->tv_sec || req->tv_nsec))
    ticks = 1;
  if (ticks)
    task_sleep_ticks(ticks);
  if (rem) {
    rem->tv_sec  = 0;
    rem->tv_nsec = 0;
  }
  return 0;
}

/* newfstatat. AT_SYMLINK_NOFOLLOW is accepted and changes nothing, since
 * no path here is ever a link; that also makes lstat exactly stat. */
static long sys_fstatat(int dirfd, const char *path, struct linux_kstat *out, int flags) {
  if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
    return -EINVAL;

  char resolved[TASK_CWD_MAX];
  long error =
      resolve_user_path_at(dirfd, path, (flags & AT_EMPTY_PATH) != 0, resolved, sizeof(resolved));
  if (error == -ENOTDIR && (flags & AT_EMPTY_PATH)) {
    char probe;
    if (copy_user_string(path, &probe, 1) == 0 && !probe)
      return sys_fstat(dirfd, out); /* empty path, non-directory dirfd */
  }
  if (error)
    return error;
  return stat_resolved(resolved, out);
}

static long sys_set_tid_address(u64 clear_tid_addr) {
  (void)clear_tid_addr;
  struct task *t = task_current();
  return t ? t->pid : -ESRCH;
}

static long sys_linux_futex(u32 *addr, int op, u32 val, const struct linux_timespec *timeout) {
  if (timeout && (op & FUTEX_CMD_MASK) == FUTEX_WAIT)
    return -ENOSYS;
  switch (op & FUTEX_CMD_MASK) {
  case FUTEX_WAIT:
    return sys_futex_wait(addr, val);
  case FUTEX_WAKE:
    return sys_futex_wake(addr);
  default:
    return -ENOSYS;
  }
}

/* mkdir and mkdirat. The new directory gets `mode` less the umask, as
 * open's created files do. */
static long sys_mkdirat(int dirfd, const char *path, u32 mode) {
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(dirfd, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;
  error = vfs_mkdir(resolved);
  if (error)
    return error;
  return apply_creation_mode(vfs_chmod(resolved, creation_mode(mode) & 0777));
}

/* chmod, fchmodat and fchmod. Only the permission bits move; there are no
 * owners, so nothing restricts who may change them. EPERM on a filesystem
 * that stores no modes (FAT), and for a descriptor with no inode behind it
 * (pipe, console, socket). fchmodat has no flags argument; Linux's flags
 * form is fchmodat2, which this does not provide. */
static long sys_fchmodat(int dirfd, const char *path, u32 mode) {
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(dirfd, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;
  return vfs_chmod(resolved, mode & 07777);
}

static long sys_fchmod(int fd, u32 mode) {
  struct task *t = task_current();
  if (!fd_is_known(t, fd))
    return -EBADF;
  struct vfs_file *file = task_fd_file(t, fd);
  if (!file)
    return -EPERM;
  return vfs_file_chmod(file, mode & 07777);
}

/* umask(mask): set the creation mask, return the previous one. */
static long sys_umask(u32 mask) {
  struct task *t = task_current();
  if (!t || !t->files)
    return -ESRCH;
  u32 old         = t->files->umask;
  t->files->umask = mask & 0777;
  return old;
}

/* ---------------- Mounting --------------------------------------------
 *
 * mount() and umount() take Linux's numbers and argument order, but a Gaia
 * `source` is a published volume name rather than a device node: the storage
 * drivers publish what they found (see drivers/storage/blockdev.h) and
 * SYS_BLKDEV_LIST is how userspace learns the names. A leading "/dev/" is
 * accepted and stripped so the spelling a Linux tool would use still resolves.
 *
 * There is no privilege model yet, so any process can mount and unmount. That
 * is the same latitude every other filesystem syscall here already grants,
 * and it is what a uid check should gate first when one exists.
 */

/* Copy a NUL-terminated user string into kernel storage. Validated one byte
 * at a time because the terminator, not a caller-supplied length, decides how
 * far the read goes , checking `max` bytes up front would reject a short
 * string sitting at the end of a mapping. A string with no terminator inside
 * the bound is a failure, never a truncation. */
static int copy_user_string(const char *user, char *out, usize max) {
  if (!user || !max)
    return -EFAULT;
  for (usize i = 0; i < max; i++) {
    if (!user_buffer_ok(user + i, 1, 0))
      return -EFAULT;
    out[i] = user[i];
    if (!out[i])
      return 0;
  }
  return -ENAMETOOLONG;
}

#define DEV_PREFIX "/dev/"

static long sys_mount(const char *source, const char *target, const char *fstype, u64 flags,
                      const void *data) {
  /* No mount flag and no option string is honoured yet, and no filesystem
   * here parses one. Refusing beats accepting an MS_RDONLY that silently
   * mounts read-write, or an option string that silently does nothing. */
  if (flags || data)
    return -EINVAL;

  char device[BLOCKDEV_NAME_MAX + sizeof(DEV_PREFIX)];
  long error = copy_user_string(source, device, sizeof(device));
  if (error)
    return error;
  const char *name = device;
  if (!strncmp(name, DEV_PREFIX, sizeof(DEV_PREFIX) - 1))
    name += sizeof(DEV_PREFIX) - 1;

  /* Copy the target before resolving it. resolve_path walks the string it is
   * given, so handing it user memory directly means another thread in the
   * same process can rewrite the path partway through the walk, and an
   * unmapped tail faults in the kernel instead of returning an error. */
  char wanted[TASK_CWD_MAX];
  error = copy_user_string(target, wanted, sizeof(wanted));
  if (error)
    return error;

  char resolved[TASK_CWD_MAX];
  if (resolve_path(wanted, resolved, sizeof(resolved)) != 0)
    return -ENAMETOOLONG;

  /* An empty or absent type means "work it out", matching how the boot-time
   * root is chosen. A named type must match a registered one exactly, so a
   * name too long to be one of those is reported as ENODEV , there is no such
   * filesystem , rather than as a buffer complaint about a name the caller
   * could never have got right. */
  char type[16];
  type[0] = 0;
  if (fstype) {
    error = copy_user_string(fstype, type, sizeof(type));
    if (error)
      return error == -ENAMETOOLONG ? -ENODEV : error;
  }

  /* ENOENT, not ENODEV: the caller named a volume that does not exist, which
   * is the same thing Linux reports for a /dev entry that is not there.
   * ENODEV stays reserved for a filesystem type we do not have. */
  struct block_device transport;
  int lookup_result = blockdev_lookup(name, &transport);
  if (lookup_result != 0)
    return lookup_result < 0 ? lookup_result : -EIO;

  /* transport is a copy on this stack, which is fine only because every
   * backend copies the descriptor during attach rather than retaining the
   * pointer. It borrows the adapter behind .context, which is static. */
  const char *mounted = 0;
  long result         = type[0] ? vfs_attach(resolved, type, &transport)
                                : vfs_attach_auto(resolved, &transport, &mounted);
  if (result != 0)
    return result;

  log_write_fmt(
      FILESYS, LOG_INFO, "mount: %s (%s) at %s", name, type[0] ? type : mounted, resolved);
  return 0;
}

static long sys_umount(const char *target, u64 flags) {
  /* MNT_FORCE and friends would have to break live handles; vfs_unmount
   * refuses while any are open and there is nothing here to force. */
  if (flags)
    return -EINVAL;

  char wanted[TASK_CWD_MAX];
  long error = copy_user_string(target, wanted, sizeof(wanted));
  if (error)
    return error;

  char resolved[TASK_CWD_MAX];
  if (resolve_path(wanted, resolved, sizeof(resolved)) != 0)
    return -ENAMETOOLONG;

  /* Unmounting "/" would leave nothing to exec from, and no pivot_root exists
   * to replace it. vfs_unmount would usually refuse anyway because mounts nest
   * under it, but a machine whose only mount is the root is exactly the case
   * that would succeed and then be unrecoverable. EBUSY because the root is
   * in use by definition, not because the path is wrong. */
  if (!strcmp(resolved, "/"))
    return -EBUSY;

  long result = vfs_unmount(resolved);
  if (result == 0)
    log_write_string("umount: released", resolved, FILESYS, LOG_INFO);
  return result;
}

/* Fill `out` with up to `max` published volumes and return how many were
 * written. The list only grows and entries never move, so a caller that gets
 * back `max` rows can ask again with a bigger buffer. */
static long sys_blockdev_list(struct blockdev_info *out, long max) {
  if (max <= 0)
    return -EINVAL;
  /* Clamp before sizing the buffer check: there can never be more entries
   * than the registry holds, and a huge `max` would overflow the byte count
   * into something user_buffer_ok would wave through. */
  if (max > BLOCKDEV_MAX)
    max = BLOCKDEV_MAX;
  if (!user_buffer_ok(out, (u64)max * sizeof(*out), 1))
    return -EFAULT;

  long written = 0;
  for (usize i = 0; written < max; i++) {
    if (blockdev_describe(i, &out[written]) != 0)
      break;
    written++;
  }
  return written;
}

static void copy_bounded(char *out, usize cap, const char *in) {
  usize i = 0;
  while (in && in[i] && i + 1 < cap) {
    out[i] = in[i];
    i++;
  }
  out[i] = 0;
}

/* Fill `out` with up to `max` live mounts and return how many were written.
 * Built on the stack and copied out per entry, so the VFS gate is never held
 * across a touch of user memory. */
static long sys_mount_list(struct mount_info *out, long max) {
  if (max <= 0)
    return -EINVAL;
  if (max > VFS_MAX_MOUNTS)
    max = VFS_MAX_MOUNTS;
  if (!user_buffer_ok(out, (u64)max * sizeof(*out), 1))
    return -EFAULT;

  long written = 0;
  for (usize slot = 0; slot < VFS_MAX_MOUNTS && written < max; slot++) {
    struct vfs_mount_info info;
    if (vfs_mount_describe(slot, &info) != 0)
      continue;

    struct mount_info row;
    memset(&row, 0, sizeof(row));
    row.total_bytes = info.total_bytes;
    row.free_bytes  = info.free_bytes;
    copy_bounded(row.target, sizeof(row.target), info.path);
    copy_bounded(row.fstype, sizeof(row.fstype), info.filesystem);
    if (blockdev_name_of(info.device_context, row.source) != 0)
      row.source[0] = 0;
    memcpy(&out[written++], &row, sizeof(row));
  }
  return written;
}

/* Raw maintenance I/O is deliberately synchronous and bounded.  A writer
 * cannot alter a volume whose filesystem cache is currently mounted. */
#define RAW_BLOCK_MAX_SECTORS 64u
static int raw_block_device(const char *source, struct block_device *out) {
  char device[BLOCKDEV_NAME_MAX + sizeof(DEV_PREFIX)];
  if (!source)
    return -EFAULT;
  long result = copy_user_string(source, device, sizeof(device));
  if (result)
    return result < 0 ? (int)result : -EIO;
  const char *name = !strncmp(device, DEV_PREFIX, sizeof(DEV_PREFIX) - 1)
                         ? device + sizeof(DEV_PREFIX) - 1
                         : device;
  return blockdev_lookup(name, out);
}
static long sys_blockdev_read(const char *source, u64 lba, u64 count, void *out) {
  struct block_device device;
  if (!out)
    return -EFAULT;
  if (count == 0 || count > RAW_BLOCK_MAX_SECTORS)
    return -EINVAL;
  if (!user_buffer_ok(out, count * BLOCK_SECTOR_SIZE, 1))
    return -EFAULT;
  int lookup_result = raw_block_device(source, &device);
  if (lookup_result)
    return lookup_result < 0 ? lookup_result : -EIO;
  return block_read(&device, lba, (u32)count, out) ? -EIO : (long)count;
}
static long sys_blockdev_write(const char *source, u64 lba, u64 count, const void *in) {
  struct block_device device;
  if (!in)
    return -EFAULT;
  if (count == 0 || count > RAW_BLOCK_MAX_SECTORS)
    return -EINVAL;
  if (!user_buffer_ok(in, count * BLOCK_SECTOR_SIZE, 0))
    return -EFAULT;
  int lookup_result = raw_block_device(source, &device);
  if (lookup_result)
    return lookup_result < 0 ? lookup_result : -EIO;
  /* Writing under a live filesystem would corrupt whatever its cache still
   * intends to flush, so a mounted volume is busy, not invalid. */
  if (vfs_device_mounted(device.context))
    return -EBUSY;
  return block_write(&device, lba, (u32)count, in) ? -EIO : (long)count;
}
static long sys_blockdev_flush(const char *source) {
  struct block_device device;
  int lookup_result = raw_block_device(source, &device);
  if (lookup_result)
    return lookup_result < 0 ? lookup_result : -EIO;
  return block_flush(&device) ? -EIO : 0;
}

static long chdir_resolved(const char *resolved);

static long sys_chdir(const char *path) {
  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(AT_FDCWD, path, 0, resolved, sizeof(resolved));
  if (error)
    return error;
  return chdir_resolved(resolved);
}

/* A directory fd remembers the path it was opened by, which is what makes
 * this possible without inode-to-path lookups. */
static long sys_fchdir(int fd) {
  struct task *t = task_current();
  if (!fd_is_known(t, fd))
    return -EBADF;
  if (!task_fd_is_dir(t, fd))
    return -ENOTDIR;
  return chdir_resolved(task_fd_slot(t, fd)->dir_path);
}

static long chdir_resolved(const char *resolved) {
  struct task *t = task_current();
  if (!t || !t->files)
    return -ESRCH;

  /* Existence check by stat rather than by reading an entry: a directory
   * whose first name is long would not fit in a probe buffer, and an
   * empty directory has no entry to read at all. */
  struct vfs_stat st;
  int rc = vfs_stat(resolved, &st);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;
  if (st.type != VFS_NODE_DIRECTORY)
    return -ENOTDIR;

  usize i = 0;
  while (i < TASK_CWD_MAX - 1 && resolved[i]) {
    t->files->cwd[i] = resolved[i];
    i++;
  }
  t->files->cwd[i] = 0;
  return 0;
}

static long sys_getcwd(char *buf, usize size) {
  struct task *t = task_current();
  if (!t || !t->files || !buf || size == 0)
    return -EINVAL;
  if (!user_buffer_ok(buf, size, 1))
    return -EFAULT;

  usize i = 0;
  while (i + 1 < size && t->files->cwd[i]) {
    buf[i] = t->files->cwd[i];
    i++;
  }
  buf[i] = 0;

  if (t->files->cwd[i])
    return -ERANGE;

  return (long)(uintptr_t)buf;
}

static long sys_proc_list(struct proc_info *out, long max) {
  if (!out)
    return -EFAULT;
  if (max <= 0)
    return -EINVAL;
  if (max > 64)
    max = 64; /* hard cap to bound stack snap below */
  /* Checked after the clamp and before a single row is written: the loop
   * below copies straight into the caller's array. */
  if (!user_buffer_ok(out, (u64)max * sizeof(*out), 1))
    return -EFAULT;
  struct task_snap snap[64];
  int n = sched_snapshot(snap, (int)max);
  for (int i = 0; i < n; i++) {
    out[i].ticks_run  = snap[i].ticks_run;
    out[i].pid        = snap[i].pid;
    out[i].parent_pid = snap[i].parent_pid;
    out[i].state      = snap[i].state;
    for (usize k = 0; k < sizeof(out[i].name); k++) {
      out[i].name[k] = snap[i].name[k];
    }
  }
  return n;
}

static long sys_mem_stats(struct mem_stats *out) {
  if (!out || !user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;

  u64 usable = pmm_usable_frames();
  u64 total  = pmm_total_frames();
  u64 used   = pmm_used_frames();

  u64 free_frames = total >= used ? total - used : 0;

  if (free_frames > usable)
    free_frames = usable;

  out->total_frames = usable;
  out->used_frames  = usable - free_frames;
  out->frame_size   = FRAME_SIZE;

  return 0;
}

/* Both of these write into user memory, so validate before the netmon
 * layer copies: it runs with the ring lock held and interrupts off, which
 * is no place to take a page fault. user_buffer_ok() faults the pages in
 * up front, so the copy underneath the lock only touches present pages. */
static long sys_net_stats(struct net_stats *out) {
  if (!user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;
  return netmon_read_stats(out);
}

static long sys_net_capture(u64 *cursor, struct net_frame *out, long max) {
  if (max <= 0)
    return -EINVAL;
  if (max > NETMON_CAPTURE_BATCH)
    max = NETMON_CAPTURE_BATCH;
  if (!user_buffer_ok(cursor, sizeof(*cursor), 1))
    return -EFAULT;
  if (!user_buffer_ok(out, (u64)max * sizeof(*out), 1))
    return -EFAULT;
  return netmon_read_frames(cursor, out, max);
}

/* One echo request, one reply, one round trip. The arguments are copied
 * out of user memory before icmp_ping runs because it yields while it
 * waits: leaving the request struct mapped and re-read across a yield
 * would let another thread in the same process change the destination
 * after the packet had already gone. */
/* ---------------- BSD sockets, at the Linux numbers --------------------
 *
 * musl's socket(), bind(), sendto() and recvfrom() issue syscalls 41, 49,
 * 44 and 45 directly. Answering on those numbers is the whole point: it
 * means ported code and musl's own socket API work untouched, rather than
 * every caller needing a Gaia-specific shim.
 *
 * Sockets live in the same fd table as files so close() needs no special
 * case. A slot holds one or the other, never both. */

static int sock_fd_alloc(struct task *t, struct socket *sock) {
  for (int fd = 3; fd < TASK_MAX_FDS; fd++) {
    struct task_fd *slot = task_fd_slot(t, fd);
    if (!slot || slot->type != TASK_FD_UNUSED)
      continue;
    task_fd_clear(slot);
    slot->type    = TASK_FD_SOCKET;
    slot->socket  = sock;
    sock->fd_refs = 1;
    return fd;
  }
  return -1;
}

static struct socket *sock_from_fd(struct task *t, int fd) {
  if (!t || fd < 3 || fd >= TASK_MAX_FDS)
    return NULL;
  return task_fd_socket(t, fd);
}

static long sys_socket(int domain, int type, int protocol) {
  struct task *t = task_current();
  if (!t)
    return -ESRCH;
  if (domain != AF_INET)
    return -EAFNOSUPPORT;
  /* UDP only for now. Reporting failure beats handing back an fd that
   * silently drops everything written to it. */
  if (type != SOCK_DGRAM)
    return -EPROTONOSUPPORT;
  if (protocol != 0 && protocol != (int)IPPROTO_UDP)
    return -EPROTONOSUPPORT;

  struct socket *sock = socket_create(type, IPPROTO_UDP);
  if (!sock)
    return -ENOMEM;

  int fd = sock_fd_alloc(t, sock);
  if (fd < 0) {
    socket_close(sock);
    return -EMFILE;
  }
  return fd;
}

static long sys_bind(int fd, const struct sockaddr_in *addr, u32 addrlen) {
  struct task *t      = task_current();
  struct socket *sock = sock_from_fd(t, fd);
  if (!sock)
    return -ENOTSOCK;
  if (!addr)
    return -EFAULT;
  if (addrlen < sizeof(*addr))
    return -EINVAL;
  if (!user_buffer_ok(addr, sizeof(*addr), 0))
    return -EFAULT;

  struct sockaddr_in local;
  memcpy(&local, addr, sizeof(local));
  if (local.family != AF_INET)
    return -EAFNOSUPPORT;

  /* Port 0 means "pick one", which is what a client that only ever sends
   * asks for. Without it the reply has no port to come back to. */
  if (local.port == 0) {
    local.port = socket_alloc_ephemeral_port();
    if (local.port == 0)
      return -EADDRINUSE;
  }

  return socket_bind(sock, &local);
}

static long sys_sendto(int fd, const void *buf, usize len, int flags,
                       const struct sockaddr_in *dest, u32 addrlen) {
  (void)flags;
  struct task *t      = task_current();
  struct socket *sock = sock_from_fd(t, fd);
  if (!sock)
    return -ENOTSOCK;
  if (!buf || !dest)
    return -EFAULT;
  if (addrlen < sizeof(*dest))
    return -EINVAL;
  if (!user_buffer_ok(buf, len, 0) || !user_buffer_ok(dest, sizeof(*dest), 0))
    return -EFAULT;

  struct sockaddr_in remote;
  memcpy(&remote, dest, sizeof(remote));
  if (remote.family != AF_INET)
    return -EAFNOSUPPORT;

  /* An unbound sender still needs a source port for the reply. Binding
   * lazily here is what makes the send-then-receive pattern work. */
  if (sock->local.port == 0) {
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.family = AF_INET;
    local.port   = socket_alloc_ephemeral_port();
    if (local.port == 0 || socket_bind(sock, &local) != 0)
      return -EADDRINUSE;
  }

  return socket_sendto(sock, buf, len, &remote);
}

static long sys_recvfrom(int fd, void *buf, usize len, int flags, struct sockaddr_in *src,
                         u32 *addrlen) {

  struct task *t      = task_current();
  struct socket *sock = sock_from_fd(t, fd);
  if (!sock)
    return -ENOTSOCK;
  if (!buf)
    return -EFAULT;
  if (!user_buffer_ok(buf, len, 1))
    return -EFAULT;
  if (src && !user_buffer_ok(src, sizeof(*src), 1))
    return -EFAULT;
  if (addrlen && !user_buffer_ok(addrlen, sizeof(*addrlen), 1))
    return -EFAULT;

  int nonblock = (flags & MSG_DONTWAIT) || fd_nonblocking(t, fd);
  long n       = socket_recvfrom(sock, buf, len, src, nonblock ? SOCKET_RECV_NONBLOCK : 0);
  if (n >= 0 && addrlen)
    *addrlen = sizeof(*src);
  return n;
}

static long msg_import_iov(const struct linux_msghdr *msg, struct linux_iovec **out, usize *total,
                           int writable) {
  *out   = NULL;
  *total = 0;

  if (msg->msg_iovlen > MSG_IOV_MAX)
    return -EMSGSIZE;

  if (msg->msg_iovlen == 0)
    return 0;

  usize bytes = msg->msg_iovlen * sizeof(struct linux_iovec);

  if (!user_buffer_ok(msg->msg_iov, bytes, 0))
    return -EFAULT;

  struct linux_iovec *iov = kmalloc(bytes);

  if (!iov)
    return -ENOMEM;

  memcpy(iov, msg->msg_iov, bytes);

  for (usize i = 0; i < msg->msg_iovlen; i++) {
    if (iov[i].len == 0)
      continue;

    if (iov[i].len > (u64)INT64_MAX - *total) {
      kfree(iov);
      return -EINVAL;
    }

    if (!user_buffer_ok(iov[i].base, iov[i].len, writable)) {
      kfree(iov);
      return -EFAULT;
    }

    *total += iov[i].len;
  }

  *out = iov;
  return 0;
}

static long sys_recvmsg(int fd, struct linux_msghdr *msg, int flags) {
  log_write_fmt(KERNEL, LOG_DEBUG, "recvmsg: fd=%d flags=%x", fd, flags);
  struct task *t      = task_current();
  struct socket *sock = sock_from_fd(t, fd);

  if (!sock)
    return -ENOTSOCK;

  if (sock->type != SOCK_DGRAM)
    return -EPROTONOSUPPORT;

  if (!msg || !user_buffer_ok(msg, sizeof(*msg), 1))
    return -EFAULT;

  if (flags & ~(MSG_DONTWAIT | MSG_TRUNC))
    return -EINVAL;

  struct linux_msghdr local;
  memcpy(&local, msg, sizeof(local));

  usize name_len = local.msg_namelen;

  if (name_len > sizeof(struct sockaddr_in))
    name_len = sizeof(struct sockaddr_in);

  if (local.msg_name && name_len && !user_buffer_ok(local.msg_name, name_len, 1))
    return -EFAULT;

  struct linux_iovec *iov;
  usize capacity;

  long rc = msg_import_iov(&local, &iov, &capacity, 1);

  if (rc < 0)
    return rc;

  u8 *buffer = kmalloc(UDP_DATA_MAX);

  if (!buffer) {
    if (iov)
      kfree(iov);

    return -ENOMEM;
  }

  struct sockaddr_in src = {0};

  int nonblock = (flags & MSG_DONTWAIT) || fd_nonblocking(t, fd);

  long received =
      socket_recvfrom(sock, buffer, UDP_DATA_MAX, &src, nonblock ? SOCKET_RECV_NONBLOCK : 0);
  log_write_fmt(KERNEL, LOG_DEBUG, "recvmsg: received=%ld", received);

  if (received < 0) {
    kfree(buffer);

    if (iov)
      kfree(iov);

    return received;
  }

  if (received >= 12) {
    log_write_fmt(KERNEL,
                  LOG_DEBUG,
                  "dns: ID=%04x flags=%04x rcode=%u answers=%u",
                  (buffer[0] << 8) | buffer[1],
                  (buffer[2] << 8) | buffer[3],
                  buffer[3] & 0x0f,
                  (buffer[6] << 8) | buffer[7]);
  }

  usize datagram_len = (usize)received;

  usize copied    = 0;
  usize remaining = datagram_len;

  for (usize i = 0; i < local.msg_iovlen && remaining; i++) {

    usize count = iov[i].len;

    if (count > remaining)
      count = remaining;

    if (!count)
      continue;

    memcpy(iov[i].base, buffer + copied, count);

    copied += count;
    remaining -= count;
  }

  local.msg_flags = 0;

  if (datagram_len > capacity)
    local.msg_flags |= MSG_TRUNC;

  if (local.msg_name) {
    if (name_len)
      memcpy(local.msg_name, &src, name_len);

    local.msg_namelen = sizeof(src);
  } else {
    local.msg_namelen = 0;
  }

  // Ancillary data is not implemented.
  local.msg_controllen = 0;

  memcpy(msg, &local, sizeof(local));

  kfree(buffer);

  if (iov)
    kfree(iov);

  if (flags & MSG_TRUNC)
    return (long)datagram_len;

  return (long)copied;
}

static long sys_sendmsg(int fd, const struct linux_msghdr *msg, int flags) {
  struct task *t      = task_current();
  struct socket *sock = sock_from_fd(t, fd);

  if (!sock)
    return -ENOTSOCK;

  if (sock->type != SOCK_DGRAM)
    return -EPROTONOSUPPORT;

  if (!msg || !user_buffer_ok(msg, sizeof(*msg), 0))
    return -EFAULT;

  if (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL))
    return -EINVAL;

  struct linux_msghdr local;
  memcpy(&local, msg, sizeof(local));

  if (local.msg_controllen)
    return -EINVAL;

  if (!local.msg_name)
    return -EDESTADDRREQ;

  if (local.msg_namelen < sizeof(struct sockaddr_in))
    return -EINVAL;

  if (!user_buffer_ok(local.msg_name, sizeof(struct sockaddr_in), 0))
    return -EFAULT;

  struct sockaddr_in remote;
  memcpy(&remote, local.msg_name, sizeof(remote));

  if (remote.family != AF_INET)
    return -EAFNOSUPPORT;

  struct linux_iovec *iov;
  usize total;

  long rc = msg_import_iov(&local, &iov, &total, 0);

  if (rc < 0)
    return rc;

  if (total > UDP_DATA_MAX) {
    if (iov)
      kfree(iov);

    return -EMSGSIZE;
  }

  u8 *buffer = kmalloc(total ? total : 1);

  if (!buffer) {
    if (iov)
      kfree(iov);

    return -ENOMEM;
  }

  usize offset = 0;

  for (usize i = 0; i < local.msg_iovlen; i++) {
    if (!iov[i].len)
      continue;

    memcpy(buffer + offset, iov[i].base, iov[i].len);

    offset += iov[i].len;
  }

  // Automatically allocate an ephemeral source port.
  if (sock->local.port == 0) {
    struct sockaddr_in addr = {0};

    addr.family = AF_INET;
    addr.port   = socket_alloc_ephemeral_port();

    if (!addr.port || socket_bind(sock, &addr) != 0) {

      kfree(buffer);

      if (iov)
        kfree(iov);

      return -EADDRINUSE;
    }
  }

  rc = socket_sendto(sock, buffer, total, &remote);

  kfree(buffer);

  if (iov)
    kfree(iov);

  // Existing socket_sendto returns a generic -1.
  if (rc == -1)
    return -EIO;

  return rc;
}

static long sys_net_ping(struct net_ping *req) {
  if (!user_buffer_ok(req, sizeof(*req), 1))
    return -EFAULT;

  struct net_ping local;
  memcpy(&local, req, sizeof(local));

  if (local.timeout_ms == 0 || local.timeout_ms > 60000u)
    return -EINVAL;

  u32 rtt_ms = 0;
  long rc    = icmp_ping(local.dst, local.ident, local.seq, local.timeout_ms, &rtt_ms);
  if (rc == 0)
    req->rtt_ms = rtt_ms;
  return rc;
}

static long sys_net_config(struct net_config *out) {
  if (!out || !user_buffer_ok(out, sizeof(*out), 1))
    return -EFAULT;

  struct net_config config = {0};

  struct netif *nif = netif_get();

  if (nif) {
    config.flags |= NET_CONFIG_PRESENT;

    memcpy(config.mac, nif->mac,
           sizeof(config.mac));

    memcpy(config.address, nif->ipv4, 4);
    memcpy(config.netmask, nif->netmask, 4);
    memcpy(config.gateway, nif->gateway, 4);

    const struct dhcp_lease *lease = dhcp_get_lease();

    if (lease) {
      config.flags |= NET_CONFIG_DHCP_BOUND;

      memcpy(config.server, lease->server, 4);

      config.dns_count = lease->dns_count;

      if (config.dns_count > NET_CONFIG_MAX_DNS)
        config.dns_count = NET_CONFIG_MAX_DNS;

      memcpy(config.dns, lease->dns,
             config.dns_count * sizeof(config.dns[0]));
    }
  }

  memcpy(out, &config, sizeof(config));

  return 0;
}

static long sys_arch_prctl(long code, u64 addr) {
  switch (code) {
  case 0x1001: /* ARCH_SET_GS: swapgs protects kernel cpu_local state. */
    if (addr >= USER_VA_MAX)
      return -EINVAL;
    task_current()->context->gs_base = addr;
    wrmsr(0xC0000102u, addr);
    return 0;
  case 0x1004: /* ARCH_GET_GS */
    if (!user_buffer_ok((void *)(uintptr_t)addr, 8, 1))
      return -EFAULT;
    *(u64 *)(uintptr_t)addr = task_current()->context->gs_base;
    return 0;
  case ARCH_SET_FS:
    if (addr >= USER_VA_MAX)
      return -EINVAL;
    return task_set_fs_base(addr);
  case ARCH_GET_FS:
    if (!user_buffer_ok((void *)(uintptr_t)addr, sizeof(u64), 1))
      return -EFAULT;
    *(u64 *)(uintptr_t)addr = task_get_fs_base();
    return 0;
  default:
    return -EINVAL;
  }
}

static long sys_thread_create(u64 entry, u64 user_stack, u64 u_arg) {
  struct task *t = task_spawn_thread(entry, user_stack);
  if (!t)
    return -EAGAIN;
  t->context->user_arg = u_arg;
  return t->pid;
}

static long sys_thread_exit(void) {
  struct task *t = task_current();
  if (!t || !t->vm || !t->vm->pml4_ref_count)
    return -EINVAL;

  /* Threads share one PML4, so the last one out frees it. The decrement
   * must be atomic: two threads exiting concurrently would otherwise both
   * read the same count and either double-free or leak the address space. */
  int new_count = __atomic_sub_fetch(t->vm->pml4_ref_count, 1, __ATOMIC_ACQ_REL);

  if (new_count <= 0) {
    kfree(t->vm->pml4_ref_count);
    t->vm->pml4_ref_count = 0;
    task_exit(0); /* tears down the address space too */
  } else {
    /* Detach from the shared PML4 first , task_exit_thread must not
     * reap an address space its siblings are still running on. */
    t->vm->user_pml4      = 0;
    t->vm->pml4_ref_count = 0;
    task_exit_thread();
  }

  return 0;
}

static long sys_thread_join(long tid) {
  struct task *target = task_find((int)tid);
  if (!target)
    return -ESRCH;

  if (target->state == TASK_ZOMBIE) {
    return 0;
  }

  task_block((int)tid);
  return 0;
}

/* Block until *addr changes away from `expected`.
 *
 * The comparison and the block have to look atomic to userspace: if the value
 * changed between the caller's own check and ours, returning immediately is
 * what stops the caller sleeping through a wake it already missed. */
static long sys_futex_wait(u32 *addr, u32 expected) {
  struct task *t = task_current();
  if (!task_pml4(t))
    return -EINVAL;
  if (!addr)
    return -EFAULT;

  if ((u64)addr >= USER_VA_MAX)
    return -EFAULT;

  /* Futexes key on the physical frame, so two tasks with the same page
   * mapped at different VAs still queue on the same futex. */
  u64 phys = vmm_translate_in(t->vm->user_pml4, (u64)addr);
  if (!phys)
    return -EFAULT;
  phys &= VMM_ADDR_MASK;

  if (*addr != expected) {
    return -EAGAIN;
  }

  t->futex_addr = phys;
  task_block(0); /* 0 = indefinite; only a futex wake releases us */
  return 0;
}

/* Wake exactly one waiter. Callers needing wake-all must loop. */
static long sys_futex_wake(u32 *addr) {
  struct task *me = task_current();
  if (!task_pml4(me))
    return -EINVAL;
  if (!addr)
    return -EFAULT;

  u64 phys = vmm_translate_in(me->vm->user_pml4, (u64)addr);
  if (!phys)
    return -EFAULT;
  phys &= VMM_ADDR_MASK;

  return task_wake_futex(phys);
}

/* pread64 / pwrite64: positioned I/O on a regular file that leaves the file
 * position where it was. Pipes, sockets and the console have no position
 * (ESPIPE); directories are EISDIR. Seek, transfer and restore are three VFS
 * calls rather than one, so another descriptor sharing this open file (a dup
 * or an inherited copy) can observe the moved position in between. */
static struct vfs_file *positioned_file(struct task *t, int fd, long off, long *error) {
  *error = 0;
  if (fd < 0 || fd >= TASK_MAX_FDS || !fd_is_known(t, fd)) {
    *error = -EBADF;
    return 0;
  }
  if (task_fd_is_console(t, fd) || task_fd_pipe(t, fd, NULL) || task_fd_socket(t, fd)) {
    *error = -ESPIPE;
    return 0;
  }
  if (task_fd_is_dir(t, fd)) {
    *error = -EISDIR;
    return 0;
  }
  if (off < 0) {
    *error = -EINVAL;
    return 0;
  }
  return task_fd_file(t, fd);
}

static long sys_pread64(int fd, void *buf, usize n, long off) {
  long error;
  struct vfs_file *file = positioned_file(task_current(), fd, off, &error);
  if (!file)
    return error ? error : -EBADF;
  if (n == 0 || (u64)off >= file->size)
    return 0;
  usize transfer = file->size - (u64)off < n ? (usize)(file->size - (u64)off) : n;
  if (!buf || !user_buffer_ok(buf, transfer, 1))
    return -EFAULT;

  u64 saved = file->position;
  int rc    = vfs_seek(file, (u64)off);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;
  usize got = vfs_read(file, buf, transfer);
  int read_error = file->error;
  vfs_seek(file, saved);
  return got == 0 && read_error ? read_error : (long)got;
}

static long sys_pwrite64(int fd, const void *buf, usize n, long off) {
  long error;
  struct vfs_file *file = positioned_file(task_current(), fd, off, &error);
  if (!file)
    return error ? error : -EBADF;
  if (n == 0)
    return 0;
  if (!buf || !user_buffer_ok(buf, n, 0))
    return -EFAULT;

  u64 saved = file->position;
  int rc    = vfs_seek(file, (u64)off);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;
  usize put = vfs_write(file, buf, n);
  vfs_seek(file, saved);
  return put ? (long)put : -EIO;
}

/* Credentials. Gaia has no users: every process runs as uid 0, gid 0, and
 * the access policy (access_resolved) is the matching superuser one. These
 * report that model rather than invent a non-root id nothing enforces. */
static long sys_getuid(void) { return 0; }

static long sys_getppid(void) {
  struct task *t = task_current();
  return t ? t->parent_pid : 0;
}

/* Resource limits.
 *
 * Gaia enforces three limits, all fixed: the stack (USER_STACK_PAGES, mapped
 * at exec and never grown), the descriptor table (TASK_MAX_FDS) and the
 * process table (MAX_TASKS). Those report their real value as both soft and
 * hard limit, so a program sizing itself from them , GCC raising its stack
 * limit, for one , sees the truth. Everything else is not enforced and
 * reports RLIM_INFINITY, which is what "no limit" means. A set succeeds only
 * when it asks for what is already in force; anything else is EPERM, since
 * no limit here can move. */
#define RLIMIT_NPROC 6
#define RLIMIT_NOFILE 7
#define RLIMIT_STACK 3
#define RLIMIT_NLIMITS 16
#define RLIM_INFINITY (~0ULL)

struct linux_rlimit {
  u64 cur;
  u64 max;
};

static u64 rlimit_value(int resource) {
  switch (resource) {
  case RLIMIT_STACK:
    return (u64)USER_STACK_PAGES * 4096;
  case RLIMIT_NOFILE:
    return TASK_MAX_FDS;
  case RLIMIT_NPROC:
    return MAX_TASKS;
  default:
    return RLIM_INFINITY;
  }
}

static long sys_prlimit64(int pid, int resource, const struct linux_rlimit *next,
                          struct linux_rlimit *old) {
  struct task *t = task_current();
  if (pid != 0 && (!t || pid != t->pid))
    return task_find(pid) ? -EPERM : -ESRCH;
  if (resource < 0 || resource >= RLIMIT_NLIMITS)
    return -EINVAL;
  if (next && !user_buffer_ok(next, sizeof(*next), 0))
    return -EFAULT;
  if (old && !user_buffer_ok(old, sizeof(*old), 1))
    return -EFAULT;

  u64 value = rlimit_value(resource);
  if (next) {
    if (next->cur > next->max)
      return -EINVAL;
    if (next->cur != value || next->max != value)
      return -EPERM;
  }
  if (old) {
    old->cur = value;
    old->max = value;
  }
  return 0;
}

// #region EXEC + VFORK

extern void syscall_resume_frame(struct syscall_frame *f) NORETURN;

/* First kernel code a vfork child runs. Its frame is a copy of the parent's
 * at the clone/vfork call, with rax = 0 and the child's stack pointer. It
 * goes on this kernel stack before the heap copy is freed, and leaves
 * through the same validated iretq tail every syscall return uses. */
static void vfork_child_resume(void) {
  struct task *t = task_current();
  struct syscall_frame frame;
  memcpy(&frame, t->resume_frame, sizeof(frame));
  kfree(t->resume_frame);
  t->resume_frame = 0;
  if (syscall_prepare_return(&frame) != 0) {
    log_write("vfork: rejected invalid child return frame", KERNEL, LOG_ERROR);
    task_exit(-11);
  }
  syscall_resume_frame(&frame);
}

/* vfork semantics, for both vfork(2) and clone(CLONE_VM | CLONE_VFORK).
 *
 * The child is a real process with its own pid, descriptor table, cwd and
 * signal state, running on the parent's memory; the parent does not return
 * until the child has exec'd or exited. That is exactly the contract vfork
 * promises , the child may only call exec or _exit , and it is what musl's
 * posix_spawn, and so GCC's pex-unix, is built on. It needs no copy of the
 * address space, which Gaia has no copy-on-write to provide. */
static long vfork_from(struct syscall_frame *f, u64 child_rsp) {
  struct syscall_frame *copy = (struct syscall_frame *)kmalloc(sizeof(*copy));
  if (!copy)
    return -ENOMEM;
  memcpy(copy, f, sizeof(*copy));
  copy->rax = 0;
  copy->rsp = child_rsp;

  struct task *child = task_spawn_vfork(vfork_child_resume, copy);
  if (!child) {
    kfree(copy);
    return -EAGAIN;
  }
  int pid = child->pid;
  task_vfork_wait(pid);
  return pid;
}

/* clone(flags, stack, parent_tid, child_tid, tls).
 *
 * Only the vfork shape is supported: CLONE_VM | CLONE_VFORK plus an exit
 * signal of SIGCHLD or none. Thread creation (CLONE_THREAD and friends,
 * which musl's pthread_create asks for) and fork-style clones without
 * CLONE_VM (which need a copied address space) are ENOSYS, so callers fail
 * cleanly , pthread_create reports EAGAIN , instead of getting a child that
 * is not what they asked for. */
static long sys_clone(struct syscall_frame *f, u64 flags, u64 child_stack) {
  u64 signal = flags & CLONE_CSIGNAL;
  if ((flags & ~(u64)CLONE_CSIGNAL) != (CLONE_VM | CLONE_VFORK))
    return -ENOSYS;
  if (signal != 0 && signal != LINUX_SIGCHLD)
    return -ENOSYS;
  return vfork_from(f, child_stack ? child_stack : f->rsp);
}

/* Copy a NULL-terminated vector of user strings into kernel storage: `blob`
 * holds the bytes, `out` the pointers into it. Returns the count, or a
 * negative errno: EFAULT for an unreadable pointer or string, E2BIG when the
 * vector or its strings exceed the exec budget. */
static long copy_user_vector(char *const *user, char **out, char *blob, usize *used) {
  if (!user)
    return 0; /* Linux accepts a NULL argv or envp as empty */
  for (long count = 0;; count++) {
    if (!user_buffer_ok(&user[count], sizeof(user[count]), 0))
      return -EFAULT;
    const char *string = user[count];
    if (!string)
      return count;
    if (count >= EXEC_VECTOR_MAX || *used >= EXEC_STRINGS_MAX)
      return -E2BIG;
    long error = copy_user_string(string, blob + *used, EXEC_STRINGS_MAX - *used);
    if (error)
      return error == -ENAMETOOLONG ? -E2BIG : error;
    out[count] = blob + *used;
    *used += strlen(blob + *used) + 1;
  }
}

/* Linux x86-64 FXSAVE image after FNINIT and the ABI MXCSR: x87 control word
 * 0x37F, all exceptions masked, round to nearest. */
static void fx_reset(u8 *fx) {
  memset(fx, 0, 512);
  fx[0]     = 0x7f;
  fx[1]     = 0x03;
  u32 mxcsr = 0x1f80;
  memcpy(fx + 24, &mxcsr, sizeof(mxcsr));
}

/* execve(path, argv, envp).
 *
 * Everything that can fail happens before the old image is touched: the
 * path is checked (ENOENT, EACCES for directories and files with no execute
 * bit), the vectors are copied in, and the new image is built in its own
 * address space. Only then does the task switch over, and from there the
 * call cannot fail and does not return.
 *
 * What survives exec is what POSIX says survives: pid, parent, cwd, tty,
 * blocked and pending signals, ignored dispositions, and every descriptor
 * without FD_CLOEXEC. Caught signals revert to SIG_DFL, the FS/GS bases and
 * FPU state are reset, and a vfork parent is released. */
static long sys_execve(struct syscall_frame *f, const char *user_path, char *const *user_argv,
                       char *const *user_envp) {
  struct task *t = task_current();
  if (!t || !t->files || !t->context)
    return -ESRCH;

  char resolved[TASK_CWD_MAX];
  long error = resolve_user_path_at(AT_FDCWD, user_path, 0, resolved, sizeof(resolved));
  if (error)
    return error;
  struct vfs_stat st;
  int rc = vfs_stat(resolved, &st);
  if (rc != 0)
    return rc < 0 ? rc : -EIO;
  if (st.type != VFS_NODE_FILE || !(st.mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
    return -EACCES;

  char *blob  = (char *)kmalloc(EXEC_STRINGS_MAX);
  char **argv = (char **)kmalloc((EXEC_VECTOR_MAX + 1) * sizeof(char *));
  char **envp = (char **)kmalloc((EXEC_VECTOR_MAX + 1) * sizeof(char *));
  long result = -ENOMEM;
  if (!blob || !argv || !envp)
    goto out;

  usize used = 0;
  long argc  = copy_user_vector(user_argv, argv, blob, &used);
  if (argc < 0) {
    result = argc;
    goto out;
  }
  long envc = copy_user_vector(user_envp, envp, blob, &used);
  if (envc < 0) {
    result = envc;
    goto out;
  }

  u64 entry = 0, user_rsp = 0;
  result = process_execve(resolved, (int)argc, argv, (int)envc, envp, &entry, &user_rsp);
  if (result != 0)
    goto out;

  /* Point of no return passed. */
  for (int fd = 0; fd < TASK_MAX_FDS; fd++) {
    struct task_fd *slot = &t->files->fd[fd];
    if (slot->type != TASK_FD_UNUSED && (slot->flags & TASK_FD_CLOEXEC))
      task_fd_release(slot);
  }
  for (int sig = 0; sig < TASK_SIGNAL_COUNT; sig++) {
    struct task_signal_action *action = &t->context->signal_actions[sig];
    if (action->handler != 1) /* SIG_IGN survives exec; handlers cannot */
      memset(action, 0, sizeof(*action));
  }
  task_set_fs_base(0);
  wrmsr(0xC0000102u, t->context->gs_base); /* ring-3 GS, swapped out while here */
  fx_reset(t->context->user_fx);

  u64 rflags = f->rflags;
  memset(f, 0, offsetof(struct syscall_frame, rip));
  f->rip    = entry;
  f->rsp    = user_rsp;
  f->rflags = rflags;
  log_write_fmt(USER, LOG_INFO, "execve: pid=%d %s", t->pid, resolved);

out:
  if (blob)
    kfree(blob);
  if (argv)
    kfree(argv);
  if (envp)
    kfree(envp);
  return result;
}

// #endregion EXEC + VFORK

// #region DIAGNOSTICS

/* A syscall the dispatcher has no arm for, or one it recognises but will not
 * serve, is reported once per process and number: a program that probes a
 * call in a loop would otherwise drown the log. The table is a small ring,
 * so a long-running system eventually reports a pair again, which is fine.
 * Only the number is logged , no argument is dereferenced for it. */
#define SYSCALL_REPORTED_MAX 64
static struct {
  int pid;
  long num;
} syscall_reported[SYSCALL_REPORTED_MAX];
static unsigned syscall_reported_next;

static void report_syscall(long num, const char *category) {
  struct task *t = task_current();
  int pid        = t ? t->pid : 0;
  for (int i = 0; i < SYSCALL_REPORTED_MAX; i++)
    if (syscall_reported[i].pid == pid && syscall_reported[i].num == num)
      return;
  syscall_reported[syscall_reported_next % SYSCALL_REPORTED_MAX].pid = pid;
  syscall_reported[syscall_reported_next % SYSCALL_REPORTED_MAX].num = num;
  syscall_reported_next++;

  const char *process = t && t->name[0] ? t->name : "?";
  const char *name =
      num >= 0 && num < LINUX_SYSCALL_NAME_COUNT ? linux_syscall_names[num] : (const char *)0;
  if (name)
    log_write_fmt(
        KERNEL, LOG_WARN, "syscall: pid=%d %s: %s %s (%ld)", pid, process, category, name, num);
  else
    log_write_fmt(KERNEL,
                  LOG_WARN,
                  "syscall: pid=%d %s: %s non-Linux syscall %ld (0x%lx)",
                  pid,
                  process,
                  category,
                  num,
                  num);
}

#ifdef SYSCALL_TRACE
/* Debug builds only (-DSYSCALL_TRACE): log the first use of every Linux
 * syscall number by each process, which is the set a port needs. The
 * per-pid bitmaps are claimed on first use and recycled once their pid no
 * longer names a task. */
#define SYSCALL_TRACE_NUMBERS 512
static struct {
  int pid;
  u64 seen[SYSCALL_TRACE_NUMBERS / 64];
} syscall_trace[MAX_TASKS];

static void trace_syscall(long num) {
  struct task *t = task_current();
  if (!t || num < 0 || num >= SYSCALL_TRACE_NUMBERS)
    return;
  int slot = -1;
  for (int i = 0; i < MAX_TASKS && slot < 0; i++)
    if (syscall_trace[i].pid == t->pid)
      slot = i;
  for (int i = 0; i < MAX_TASKS && slot < 0; i++) {
    if (!syscall_trace[i].pid || !task_find(syscall_trace[i].pid)) {
      slot = i;
      memset(&syscall_trace[i], 0, sizeof(syscall_trace[i]));
      syscall_trace[i].pid = t->pid;
    }
  }
  if (slot < 0)
    return;
  u64 bit = 1ULL << (num % 64);
  if (syscall_trace[slot].seen[num / 64] & bit)
    return;
  syscall_trace[slot].seen[num / 64] |= bit;
  const char *name = num < LINUX_SYSCALL_NAME_COUNT ? linux_syscall_names[num] : (const char *)0;
  log_write_fmt(KERNEL,
                LOG_DEBUG,
                "syscall-trace: pid=%d %s first %s (%ld)",
                t->pid,
                t->name[0] ? t->name : "?",
                name ? name : "gaia",
                num);
}
#endif

// #endregion DIAGNOSTICS

long syscall_dispatch(struct syscall_frame *f) {
  long num = (long)f->rax;
  long a1  = (long)f->rdi;
  long a2  = (long)f->rsi;
  long a3  = (long)f->rdx;
  /* r10, not rcx: the syscall instruction clobbers rcx with the return RIP,
   * so the ABI substitutes r10 for the fourth argument. */
  long a4 = (long)f->r10;
  /* Six-argument calls (sendto, recvfrom) need these two; everything else
   * simply ignores them. */
  long a5 = (long)f->r8;
  long a6 = (long)f->r9;

  long ret = -ENOSYS;

#ifdef SYSCALL_TRACE
  trace_syscall(num);
#endif

  switch (num) {
  case SYS_WRITE:
    ret = sys_write((uintptr_t)a1, (const void *)(uintptr_t)a2, (uintptr_t)a3);
    break;
  case SYS_READV:
    ret = sys_readv((int)a1, (const struct linux_iovec *)(uintptr_t)a2, a3);
    break;
  case SYS_WRITEV:
    ret = sys_writev((int)a1, (const struct linux_iovec *)(uintptr_t)a2, a3);
    break;
  case SYS_POLL:
    ret = sys_poll((struct linux_pollfd *)(uintptr_t)a1, a2, a3);
    break;
  case SYS_READ:
    ret = sys_read((uintptr_t)a1, (void *)(uintptr_t)a2, (uintptr_t)a3);
    break;
  case SYS_OPENAT:
    ret = sys_openat((int)a1, (const char *)(uintptr_t)a2, (int)a3, (u32)a4);
    break;
  case SYS_OPEN:
    ret = sys_openat(AT_FDCWD, (const char *)(uintptr_t)a1, (int)a2, (u32)a3);
    break;
  case SYS_PREAD64:
    ret = sys_pread64((int)a1, (void *)(uintptr_t)a2, (usize)a3, a4);
    break;
  case SYS_PWRITE64:
    ret = sys_pwrite64((int)a1, (const void *)(uintptr_t)a2, (usize)a3, a4);
    break;
  case SYS_ACCESS:
    ret = sys_faccessat2(AT_FDCWD, (const char *)(uintptr_t)a1, (int)a2, 0);
    break;
  case SYS_FACCESSAT:
    ret = sys_faccessat2((int)a1, (const char *)(uintptr_t)a2, (int)a3, 0);
    break;
  case SYS_FACCESSAT2:
    ret = sys_faccessat2((int)a1, (const char *)(uintptr_t)a2, (int)a3, (int)a4);
    break;
  case SYS_READLINK:
    ret = sys_readlinkat(AT_FDCWD, (const char *)(uintptr_t)a1, (char *)(uintptr_t)a2, a3);
    break;
  case SYS_READLINKAT:
    ret = sys_readlinkat((int)a1, (const char *)(uintptr_t)a2, (char *)(uintptr_t)a3, a4);
    break;
  case SYS_UNLINKAT:
    ret = sys_unlinkat((int)a1, (const char *)(uintptr_t)a2, (int)a3);
    break;
  case SYS_MKDIRAT:
    ret = sys_mkdirat((int)a1, (const char *)(uintptr_t)a2, (u32)a3);
    break;
  case SYS_CHMOD:
    ret = sys_fchmodat(AT_FDCWD, (const char *)(uintptr_t)a1, (u32)a2);
    break;
  case SYS_FCHMODAT:
    ret = sys_fchmodat((int)a1, (const char *)(uintptr_t)a2, (u32)a3);
    break;
  case SYS_FCHMOD:
    ret = sys_fchmod((int)a1, (u32)a2);
    break;
  case SYS_UMASK:
    ret = sys_umask((u32)a1);
    break;
  case SYS_FCHDIR:
    ret = sys_fchdir((int)a1);
    break;
  case SYS_GETUID:
  case SYS_GETGID:
  case SYS_GETEUID:
  case SYS_GETEGID:
    ret = sys_getuid();
    break;
  case SYS_GETRLIMIT:
    ret = a2 ? sys_prlimit64(0, (int)a1, 0, (struct linux_rlimit *)(uintptr_t)a2) : -EFAULT;
    break;
  case SYS_PRLIMIT64:
    ret = sys_prlimit64((int)a1,
                        (int)a2,
                        (const struct linux_rlimit *)(uintptr_t)a3,
                        (struct linux_rlimit *)(uintptr_t)a4);
    break;
  case SYS_GETPPID:
    ret = sys_getppid();
    break;
  case SYS_CLONE:
    ret = sys_clone(f, (u64)a1, (u64)a2);
    break;
  case SYS_VFORK:
    ret = vfork_from(f, f->rsp);
    break;
  case SYS_FORK:
    /* A fork child needs its own copy of the address space, and there is no
     * copy-on-write to give it one. vfork and posix_spawn work. */
    report_syscall(num, "unsupported");
    ret = -ENOSYS;
    break;
  case SYS_EXECVE:
    ret = sys_execve(
        f, (const char *)(uintptr_t)a1, (char *const *)(uintptr_t)a2, (char *const *)(uintptr_t)a3);
    break;
  case SYS_MADVISE:
    ret = sys_madvise((u64)a1, a2, (int)a3);
    break;
  case SYS_MREMAP:
    /* No in-place growth or move for reservations yet. musl's realloc falls
     * back to allocate-copy-free when this fails. */
    report_syscall(num, "unsupported");
    ret = -ENOSYS;
    break;
  case SYS_CLOSE:
    ret = sys_close((uintptr_t)a1);
    break;
  case SYS_PIPE:
    ret = sys_pipe2((int *)(uintptr_t)a1, 0);
    break;
  case SYS_PIPE2:
    ret = sys_pipe2((int *)(uintptr_t)a1, (int)a2);
    break;
  case SYS_DUP:
    ret = sys_dup((int)a1);
    break;
  case SYS_DUP2:
    ret = sys_dup2((int)a1, (int)a2);
    break;
  case SYS_DUP3:
    ret = sys_dup3((int)a1, (int)a2, (int)a3);
    break;
  case SYS_WAIT4:
    ret = sys_wait4((int)a1, (int *)(uintptr_t)a2, (int)a3, (void *)(uintptr_t)a4);
    break;
  case SYS_LSEEK:
    ret = sys_lseek((uintptr_t)a1, (uintptr_t)a2, (uintptr_t)a3);
    break;
  case SYS_MMAP:
    ret = sys_mmap((u64)a1, a2, (int)a3, (int)a4, (int)a5, a6);
    break;
  case SYS_MPROTECT:
    ret = sys_mprotect((u64)a1, a2, (int)a3);
    break;
  case SYS_MUNMAP:
    ret = sys_munmap((u64)a1, a2);
    break;
  case SYS_BRK:
    ret = sys_brk((u64)(uintptr_t)a1);
    break;
  case SYS_RT_SIGACTION:
    ret = sys_rt_sigaction((int)a1,
                           (const struct task_signal_action *)(uintptr_t)a2,
                           (struct task_signal_action *)(uintptr_t)a3,
                           (usize)a4);
    break;
  case SYS_STAT:
  case SYS_LSTAT: /* no symlinks, so lstat is stat */
    ret = sys_stat((const char *)(uintptr_t)a1, (struct linux_kstat *)(uintptr_t)a2);
    break;
  case SYS_FSTAT:
    ret = sys_fstat((int)a1, (struct linux_kstat *)(uintptr_t)a2);
    break;
  case SYS_STAT_RAW:
    ret = sys_stat_raw((const char *)(uintptr_t)a1, (struct stat_user *)(uintptr_t)a2);
    break;
  case SYS_FSTAT_RAW:
    ret = sys_fstat_raw((int)a1, (struct stat_user *)(uintptr_t)a2);
    break;
  case SYS_FSTATAT:
    ret = sys_fstatat(
        (int)a1, (const char *)(uintptr_t)a2, (struct linux_kstat *)(uintptr_t)a3, (int)a4);
    break;
  /* 217 is getdents64 and nothing else. It used to also carry Gaia's
   * index-based walk, disambiguated by testing whether the first argument
   * looked like an fd , which is a guess about a pointer value, and exactly
   * the kind of overload that makes a libc built for Linux misbehave. The
   * Gaia form now has its own number. */
  case SYS_READDIR:
    ret = sys_getdents64((int)a1, (void *)(uintptr_t)a2, (usize)a3);
    break;
  case SYS_READDIR_INDEX:
    ret = sys_readdir((u32 *)(uintptr_t)a1, (char *)(uintptr_t)a2, a3);
    break;
  case SYS_READDIR_PATH:
    ret = sys_readdir_path(
        (const char *)(uintptr_t)a1, (u32 *)(uintptr_t)a2, (char *)(uintptr_t)a3, (usize)a4);
    break;
  case SYS_SET_TID_ADDRESS:
    ret = sys_set_tid_address((u64)(uintptr_t)a1);
    break;
  case SYS_CHDIR:
    ret = sys_chdir((const char *)(uintptr_t)a1);
    break;

  case SYS_GETCWD:
    ret = sys_getcwd((char *)(uintptr_t)a1, (usize)a2);
    break;
  case SYS_IOCTL:
    ret = sys_ioctl((int)a1, a2, (void *)(uintptr_t)a3);
    break;
  case SYS_FCNTL:
    ret = sys_fcntl((int)a1, (int)a2, a3);
    break;
  case SYS_CLOCK_GETTIME:
    ret = sys_clock_gettime(a1, (struct linux_timespec *)(uintptr_t)a2);
    break;
  case SYS_GETTIMEOFDAY:
    ret = sys_gettimeofday((struct linux_timeval *)(uintptr_t)a1, (void *)(uintptr_t)a2);
    break;
  case SYS_NANOSLEEP:
    ret = sys_nanosleep((const struct linux_timespec *)(uintptr_t)a1,
                        (struct linux_timespec *)(uintptr_t)a2);
    break;
  case SYS_LINUX_GETPID:
    ret = sys_get_pid();
    break;
  case SYS_UNAME:
    ret = sys_uname((struct linux_utsname *)(uintptr_t)a1);
    break;
  case SYS_EXIT:
    ret = sys_exit((uintptr_t)a1);
    break;
  case SYS_EXIT_GROUP:
    ret = sys_exit((uintptr_t)a1);
    break;
  case SYS_YIELD:
    ret = sys_yield();
    break;
  case SYS_MSG_GET:
    ret = sys_msg_get((struct msg *)(uintptr_t)a1);
    break;
  case SYS_MSG_PEEK:
    ret = sys_msg_peek((struct msg *)(uintptr_t)a1);
    break;
  case SYS_MOUSE_POS:
    ret = sys_mouse_pos((int32_t *)(uintptr_t)a1, (int32_t *)(uintptr_t)a2, (u8 *)(uintptr_t)a3);
    break;
  case SYS_CON_WRITE:
    ret = sys_con_write((const char *)(uintptr_t)a1, (uintptr_t)a2);
    break;
  case SYS_CON_ZOOM:
    ret = sys_con_zoom(a1);
    break;
  case SYS_AUDIO_OPEN:
    ret = sys_audio_open(a1, a2, a3);
    break;
  case SYS_AUDIO_WRITE:
    ret = sys_audio_write((const void *)(uintptr_t)a1, a2);
    break;
  case SYS_AUDIO_STATUS:
    ret = sys_audio_status((struct audio_status *)(uintptr_t)a1);
    break;
  case SYS_AUDIO_DRAIN:
    ret = sys_audio_drain();
    break;
  case SYS_AUDIO_CLOSE:
    ret = sys_audio_close();
    break;
  case SYS_AUDIO_SET_VOLUME:
    ret = sys_audio_set_volume(a1);
    break;
  case SYS_AUDIO_PAUSE:
    ret = sys_audio_pause();
    break;
  case SYS_AUDIO_RESUME:
    ret = sys_audio_resume();
    break;
  case SYS_ARCH_PRCTL:
    ret = sys_arch_prctl(a1, (u64)(uintptr_t)a2);
    break;
  case SYS_CON_CLEAR:
    ret = sys_con_clear();
    break;
  case SYS_SLEEP_TICKS:
    ret = sys_sleep_ticks((uintptr_t)a1);
    break;
    /* SYS_GET_PID is an alias for SYS_LINUX_GETPID (39) and dispatches
     * through that case; a second label would be a duplicate. */
  case SYS_IPC_SEND:
    ret = sys_ipc_send((uintptr_t)a1, (const struct ipc_msg *)(uintptr_t)a2);
    break;
  case SYS_IPC_RECV:
    ret = sys_ipc_recv((struct ipc_msg *)(uintptr_t)a1);
    break;
  case SYS_SHMEM_SHARE:
    ret = sys_shmem_share((uintptr_t)a1, (u64)(uintptr_t)a2, (uintptr_t)a3, (u64 *)(uintptr_t)a4);
    break;
  case SYS_SHMEM_UNSHARE:
    ret = sys_shmem_unshare((uintptr_t)a1, (u64)(uintptr_t)a2, (uintptr_t)a3);
    break;
  case SYS_WM_REGISTER:
    ret = sys_wm_register();
    break;
  case SYS_WM_PID:
    ret = sys_wm_pid();
    break;
  case SYS_TTY_DRAIN:
    ret = sys_tty_drain((long)a1, (char *)(uintptr_t)a2, (uintptr_t)a3);
    break;
  case SYS_TTY_INJECT:
    /* Push the ASCII char into channel a1's input ring. */
    tty_inject_input_ch((int)a1, (char)a2);
    ret = 0;
    break;
  case SYS_TTY_READ_INPUT:
    ret = sys_tty_read_input((char *)(uintptr_t)a1, (uintptr_t)a2);
    break;
  case SYS_TTY_ALLOC:
    ret = sys_tty_alloc();
    break;
  case SYS_TTY_FREE:
    ret = sys_tty_free((long)a1);
    break;
  case SYS_TTY_SPAWN:
    ret = sys_tty_spawn((const char *)(uintptr_t)a1, (char *const *)(uintptr_t)a2, (long)a3);
    break;
  case SYS_FB_INFO:
    ret = sys_fb_info((struct fb_info *)(uintptr_t)a1);
    break;
  case SYS_FB_MAP:
    ret = sys_fb_map();
    break;
  case SYS_FB_DAMAGE:
    framebuffer_mark_damage((u32)a1, (u32)a2, (u32)a3, (u32)a4);
    ret = 0;
    break;
  case SYS_FB_PRESENT:
    ret = sys_fb_present(
        (const void *)(uintptr_t)a1, (u64)a2, (const struct fb_rect *)(uintptr_t)a3, (u64)a4);
    break;
  case SYS_FB_REGISTER:
    ret = sys_fb_register((const void *)(uintptr_t)a1, (u64)a2);
    break;
  case SYS_FB_UNREGISTER:
    ret = sys_fb_unregister();
    break;
  case SYS_KBD_POLL:
    ret = sys_kbd_poll((int *)(uintptr_t)a1, (u16 *)(uintptr_t)a2);
    break;
  case SYS_GET_TICKS:
    ret = sys_get_ticks();
    break;
  case SYS_UNLINK:
    ret = sys_unlinkat(AT_FDCWD, (const char *)(uintptr_t)a1, 0);
    break;
  case SYS_RMDIR:
    ret = sys_unlinkat(AT_FDCWD, (const char *)(uintptr_t)a1, AT_REMOVEDIR);
    break;
  case SYS_MOUNT:
    ret = sys_mount((const char *)(uintptr_t)a1,
                    (const char *)(uintptr_t)a2,
                    (const char *)(uintptr_t)a3,
                    (u64)a4,
                    (const void *)(uintptr_t)a5);
    break;
  case SYS_UMOUNT:
    ret = sys_umount((const char *)(uintptr_t)a1, (u64)a2);
    break;
  case SYS_BLKDEV_LIST:
    ret = sys_blockdev_list((struct blockdev_info *)(uintptr_t)a1, (long)a2);
    break;
  case SYS_BLKDEV_READ:
    ret = sys_blockdev_read((const char *)(uintptr_t)a1, (u64)a2, (u64)a3, (void *)(uintptr_t)a4);
    break;
  case SYS_BLKDEV_WRITE:
    ret = sys_blockdev_write(
        (const char *)(uintptr_t)a1, (u64)a2, (u64)a3, (const void *)(uintptr_t)a4);
    break;
  case SYS_BLKDEV_FLUSH:
    ret = sys_blockdev_flush((const char *)(uintptr_t)a1);
    break;
  case SYS_FS_SYNC:
    ret = vfs_sync_all();
    break;
  case SYS_MOUNT_LIST:
    ret = sys_mount_list((struct mount_info *)(uintptr_t)a1, (long)a2);
    break;
  case SYS_MKDIR:
    ret = sys_mkdirat(AT_FDCWD, (const char *)(uintptr_t)a1, (u32)a2);
    break;
  case SYS_EXEC:
    ret = sys_exec((const char *)(uintptr_t)a1, (char *const *)(uintptr_t)a2);
    break;
  case SYS_SPAWN:
    ret = sys_spawn((const char *)(uintptr_t)a1, (char *const *)(uintptr_t)a2);
    break;
  case SYS_KILL:
    ret = sys_kill((long)a1, (int)a2);
    break;
  case SYS_TKILL:
    /* A Gaia tid is a pid, so a thread-directed signal is a kill. */
    ret = sys_kill((long)a1, (int)a2);
    break;
  case SYS_TGKILL:
    ret = sys_kill((long)a2, (int)a3);
    break;
  case SYS_GETTID:
    ret = sys_get_pid();
    break;
  case SYS_RT_SIGPROCMASK:
    ret = signal_sigprocmask((int)a1, (const u64 *)(uintptr_t)a2, (u64 *)(uintptr_t)a3, (usize)a4);
    break;
  case SYS_RT_SIGPENDING:
    ret = signal_sigpending((u64 *)(uintptr_t)a1, (usize)a2);
    break;
  case SYS_RT_SIGRETURN:
    ret = signal_sigreturn(f);
    break;
  case SYS_SHUTDOWN:
    ret = sys_shutdown((uintptr_t)a1, (const char *)(uintptr_t)a2);
    break;
  case SYS_REBOOT:
    ret = sys_reboot((uintptr_t)a1);
    break;
  case SYS_PROC_LIST:
    ret = sys_proc_list((struct proc_info *)(uintptr_t)a1, (long)a2);
    break;
  case SYS_MEM_STATS:
    ret = sys_mem_stats((struct mem_stats *)(uintptr_t)a1);
    break;
  case SYS_CON_PUSH:
    ret = sys_con_push();
    break;
  case SYS_CON_POP:
    ret = sys_con_pop();
    break;
  case SYS_PE_MODULE:
  case SYS_PE_SYMBOL: {
    struct task *t    = task_current();
    const char *input = (const char *)(uintptr_t)(num == SYS_PE_MODULE ? a1 : a2);
    char name[128];
    usize i = 0;
    if (input) {
      for (; i < sizeof(name); i++) {
        if (!user_buffer_ok(input + i, 1, 0))
          break;
        name[i] = input[i];
        if (!name[i])
          break;
      }
      if (i == sizeof(name) || !user_buffer_ok(input + i, 1, 0)) {
        ret = -EFAULT;
        break;
      }
    }
    if (!t || !t->vm || !t->vm->pe_process) {
      ret = -EINVAL;
      break;
    }
    ret = num == SYS_PE_MODULE
              ? (long)pe_process_module(t->vm->pe_process, input ? name : 0, (int)a2)
              : (long)pe_process_symbol(t->vm->pe_process, (u64)a1, input ? name : 0, (u32)a3);
    break;
  }
  case SYS_THREAD_CREATE:
    ret = sys_thread_create((uintptr_t)a1, (uintptr_t)a2, (uintptr_t)a3);
    break;
  case SYS_THREAD_EXIT:
    ret = sys_thread_exit();
    break;
  case SYS_THREAD_JOIN:
    ret = sys_thread_join((uintptr_t)a1);
    break;
  case SYS_FUTEX:
    ret = sys_linux_futex(
        (u32 *)(uintptr_t)a1, (int)a2, (u32)a3, (const struct linux_timespec *)(uintptr_t)a4);
    break;
  case SYS_FUTEX_WAIT:
    ret = sys_futex_wait((u32 *)(uintptr_t)a1, (u32)a2);
    break;
  case SYS_FUTEX_WAKE:
    ret = sys_futex_wake((u32 *)(uintptr_t)a1);
    break;
  case SYS_NET_STATS:
    ret = sys_net_stats((struct net_stats *)(uintptr_t)a1);
    break;
  case SYS_NET_CAPTURE:
    ret = sys_net_capture((u64 *)(uintptr_t)a1, (struct net_frame *)(uintptr_t)a2, (long)a3);
    break;
  case SYS_NET_PING:
    ret = sys_net_ping((struct net_ping *)(uintptr_t)a1);
    break;
  case SYS_NET_CONFIG:
    ret = sys_net_config(
        (struct net_config *)(uintptr_t)a1
    );
    break;
  case SYS_SOCKET:
    ret = sys_socket((int)a1, (int)a2, (int)a3);
    break;
  case SYS_BIND:
    ret = sys_bind((int)a1, (const struct sockaddr_in *)(uintptr_t)a2, (u32)a3);
    break;
  case SYS_SENDTO:
    ret = sys_sendto((int)a1,
                     (const void *)(uintptr_t)a2,
                     (usize)a3,
                     (int)a4,
                     (const struct sockaddr_in *)(uintptr_t)a5,
                     (u32)a6);
    break;
  case SYS_RECVFROM:
    ret = sys_recvfrom((int)a1,
                       (void *)(uintptr_t)a2,
                       (usize)a3,
                       (int)a4,
                       (struct sockaddr_in *)(uintptr_t)a5,
                       (u32 *)(uintptr_t)a6);
    break;
  case SYS_RECVMSG:
    ret = sys_recvmsg((int)a1, (struct linux_msghdr *)(uintptr_t)a2, (int)a3);
    break;

  case SYS_SENDMSG:
    ret = sys_sendmsg((int)a1, (const struct linux_msghdr *)(uintptr_t)a2, (int)a3);
    break;
  default:
    report_syscall(num, "unimplemented");
  }
  f->rax = (u64)ret;
  /* Before validation: a handler redirect rewrites RIP and RSP, and those
   * are exactly what syscall_prepare_return checks. */
  signal_deliver_syscall(f);
  if (syscall_prepare_return(f) != 0) {
    log_write("syscall: rejected invalid ring-3 return frame", KERNEL, LOG_ERROR);
    task_exit(-11);
  }
  return ret;
}
