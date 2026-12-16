#include <lib/syscall.h>

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <lib/array.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int cmd_df(int argc, char **argv);
static int cmd_free(int argc, char **argv);
static int cmd_du(int argc, char **argv);

struct command {
  const char *name;
  int (*entry)(int argc, char **argv);
};

static const struct command commands[] = {
    {"df",   cmd_df  },
    {"du",   cmd_du  },
    {"free", cmd_free},
};

#define COMMAND_COUNT (sizeof(commands) / sizeof(commands[0]))

static void format_size(char *buf, size_t cap, uint64_t bytes, int human) {
  if (!human) {
    snprintf(buf, cap, "%" PRIu64, bytes / 1024 + (bytes % 1024 != 0));
    return;
  }

  static const char *units[] = {"B", "K", "M", "G", "T", "P", "E"};
  double size                = (double)bytes;
  size_t unit                = 0;

  while (size >= 1024.0 && unit + 1 < sizeof(units) / sizeof(units[0])) {
    size /= 1024.0;
    unit++;
  }

  if (unit == 0)
    snprintf(buf, cap, "%" PRIu64 "B", bytes);
  else
    snprintf(buf, cap, "%.1f%s", size, units[unit]);
}

#define MAX_MOUNTS 32

static int cmd_df(int argc, char **argv) {
  int human     = 0;
  int show_type = 0;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-h"))
      human = 1;
    else if (!strcmp(argv[i], "-T"))
      show_type = 1;
    else if (!strcmp(argv[i], "-hT") || !strcmp(argv[i], "-Th")) {
      human     = 1;
      show_type = 1;
    } else {
      fprintf(stderr, "df: unknown option: %s\n", argv[i]);
      return 1;
    }
  }

  struct mount_info mounts[MAX_MOUNTS];

  long count = mount_list(mounts, MAX_MOUNTS);

  if (count < 0) {
    fprintf(stderr, "df: cannot enumerate mounts\n");
    return 1;
  }

  printf("%-16s ", "Filesystem");

  if (show_type)
    printf("%-8s ", "Type");

  printf(
      "%8s %8s %8s %5s %s\n", human ? "Size" : "1K-blocks", "Used", "Avail", "Use%", "Mounted on");

  for (long i = 0; i < count; i++) {
    struct mount_info *m = &mounts[i];

    uint64_t total = m->total_bytes;
    uint64_t avail = m->free_bytes > total ? total : m->free_bytes;
    uint64_t used  = total - avail;

    printf("%-16s ", m->source[0] ? m->source : "ramdisk");

    if (show_type)
      printf("%-8s ", m->fstype);

    if (!total) {
      printf("%8s %8s %8s %5s %s\n", "-", "-", "-", "-", m->target);
      continue;
    }

    unsigned percent = (unsigned)((double)used / total * 100.0);

    char size_buf[32];
    char used_buf[32];
    char avail_buf[32];

    format_size(size_buf, sizeof(size_buf), total, human);
    format_size(used_buf, sizeof(used_buf), used, human);
    format_size(avail_buf, sizeof(avail_buf), avail, human);

    printf("%8s %8s %8s %4u%% %s\n", size_buf, used_buf, avail_buf, percent, m->target);
  }

  return 0;
}

static int cmd_free(int argc, char **argv) {
  int human = 0;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-h"))
      human = 1;
    else {
      fprintf(stderr, "free: unknown option: %s\n", argv[i]);
      return 1;
    }
  }

  struct mem_stats mem = {0};

  if (mem_stats(&mem) != 0) {
    fprintf(stderr, "free: cannot read memory statistics\n");
    return 1;
  }

  uint64_t total = mem.total_frames * mem.frame_size;
  uint64_t used  = mem.used_frames * mem.frame_size;
  uint64_t avail = total >= used ? total - used : 0;

  char total_buf[32];
  char used_buf[32];
  char avail_buf[32];
  char zero_buf[32];

  format_size(total_buf, sizeof(total_buf), total, human);
  format_size(used_buf, sizeof(used_buf), used, human);
  format_size(avail_buf, sizeof(avail_buf), avail, human);
  format_size(zero_buf, sizeof(zero_buf), 0, human);

  printf("%-8s %12s %12s %12s\n", "", "total", "used", "free");

  printf("%-8s %12s %12s %12s\n", "Mem:", total_buf, used_buf, avail_buf);

  printf("%-8s %12s %12s %12s\n", "Swap:", zero_buf, zero_buf, zero_buf);

  return 0;
}

struct du_options {
  int human;
  int summary;
  int all;
  int apparent;
  int max_depth;
  int failed;
};

struct du_frame {
  char path[512];
  DIR *dir;
  uint64_t total;
  int depth;
  int started;
  int directory;
};

static void du_print(const char *path, uint64_t bytes, const struct du_options *opts) {
  char buf[32];

  format_size(buf, sizeof(buf), bytes, opts->human);

  printf("%s\t%s\n", buf, path);
}

static uint64_t du_walk(const char *path, int depth, struct du_options *opts) {
  struct array stack;
  array_init(&stack, sizeof(struct du_frame));

  struct du_frame root = {.depth = depth};

  if (strlen(path) >= sizeof(root.path)) {
    fprintf(stderr, "du: path too long\n");
    opts->failed = 1;
    return 0;
  }

  strcpy(root.path, path);

  if (array_push(&stack, &root) != 0) {
    fprintf(stderr, "du: allocation failed\n");
    opts->failed = 1;
    array_destroy(&stack);
    return 0;
  }

  uint64_t result = 0;

  while (stack.count > 0) {
    struct du_frame *frame = ARRAY_AT(struct du_frame, &stack, stack.count - 1);

    if (!frame->started) {
      struct stat st;

      frame->started = 1;

      if (lstat(frame->path, &st) != 0) {
        fprintf(stderr, "du: %s: %s\n", frame->path, strerror(errno));

        opts->failed = 1;
        array_pop(&stack, NULL);
        continue;
      }

      frame->total = opts->apparent ? (uint64_t)st.st_size : (uint64_t)st.st_blocks * 512;

      frame->directory = S_ISDIR(st.st_mode);

      if (frame->directory) {
        frame->dir = opendir(frame->path);

        if (!frame->dir) {
          fprintf(stderr, "du: %s: %s\n", frame->path, strerror(errno));

          opts->failed = 1;
        }
      }
    }

    if (frame->dir) {
      errno = 0;

      struct dirent *entry = readdir(frame->dir);

      if (entry) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
          continue;

        struct du_frame child = {.depth = frame->depth + 1};

        int n = snprintf(child.path,
                         sizeof(child.path),
                         "%s%s%s",
                         frame->path,
                         frame->path[strlen(frame->path) - 1] == '/' ? "" : "/",
                         entry->d_name);

        if (n < 0 || (size_t)n >= sizeof(child.path)) {
          fprintf(stderr, "du: path too long\n");
          opts->failed = 1;
          continue;
        }

        if (array_push(&stack, &child) != 0) {
          fprintf(stderr, "du: allocation failed\n");
          opts->failed = 1;
          break;
        }

        continue;
      }

      if (errno) {
        fprintf(stderr, "du: %s: %s\n", frame->path, strerror(errno));

        opts->failed = 1;
      }

      closedir(frame->dir);
      frame->dir = NULL;
    }

    if (frame->depth == depth ||
        (!opts->summary && frame->depth <= opts->max_depth && (frame->directory || opts->all))) {
      du_print(frame->path, frame->total, opts);
    }

    uint64_t total = frame->total;

    array_pop(&stack, NULL);

    if (stack.count > 0) {
      struct du_frame *parent = ARRAY_AT(struct du_frame, &stack, stack.count - 1);

      parent->total += total;
    } else {
      result = total;
    }
  }

  // Release any open directories after an aborted traversal.
  while (stack.count > 0) {
    struct du_frame frame;

    array_pop(&stack, &frame);

    if (frame.dir)
      closedir(frame.dir);
  }

  array_destroy(&stack);

  return result;
}

static int cmd_du(int argc, char **argv) {
  struct du_options opts = {
      .human = 0, .summary = 0, .all = 0, .apparent = 0, .max_depth = INT32_MAX, .failed = 0};

  int i = 1;

  for (; i < argc; i++) {
    const char *arg = argv[i];

    if (!strcmp(arg, "--")) {
      i++;
      break;
    }

    if (arg[0] != '-' || !arg[1])
      break;

    if (!strcmp(arg, "--apparent-size")) {
      opts.apparent = 1;
    } else if (!strncmp(arg, "--max-depth=", 12)) {
      char *end;
      errno = 0;

      long depth = strtol(arg + 12, &end, 10);

      if (errno || end == arg + 12 || *end || depth < 0 || depth > INT32_MAX) {
        fprintf(stderr, "du: invalid depth\n");
        return 1;
      }

      opts.max_depth = (int)depth;
    } else {
      for (const char *p = arg + 1; *p; p++) {
        switch (*p) {
        case 'h':
          opts.human = 1;
          break;
        case 's':
          opts.summary = 1;
          break;
        case 'a':
          opts.all = 1;
          break;
        default:
          fprintf(stderr, "du: unknown option: -%c\n", *p);
          return 1;
        }
      }
    }
  }

  if (i == argc) {
    du_walk(".", 0, &opts);
  } else {
    for (; i < argc; i++) {
      if (!argv[i][0]) {
        opts.failed = 1;
        continue;
      }

      du_walk(argv[i], 0, &opts);
    }
  }

  return opts.failed ? 1 : 0;
}

static int command_matches(const char *name, const char *command) {
  const char *base = strrchr(name, '/');

  base = base ? base + 1 : name;

  size_t len = strlen(command);

  if (strncmp(base, command, len))
    return 0;

  return base[len] == '\0' || !strcmp(base + len, ".elf");
}

int main(int argc, char **argv) {
  if (argc < 1 || !argv[0])
    return 1;

  const size_t count = sizeof(commands) / sizeof(commands[0]);

  // Multi-call invocation: df, du, free.
  for (size_t i = 0; i < count; i++) {
    if (command_matches(argv[0], commands[i].name))
      return commands[i].entry(argc, argv);
  }

  // Direct invocation: sysinfo df, sysinfo du, etc.
  if (argc >= 2) {
    for (size_t i = 0; i < count; i++) {
      if (!strcmp(argv[1], commands[i].name))
        return commands[i].entry(argc - 1, argv + 1);
    }
  }

  printf("Usage: sysinfo <command> [options]\n\n");

  printf("Commands:\n");
  printf("  df    Display filesystem capacity\n");
  printf("  du    Calculate directory disk usage\n");
  printf("  free  Display physical memory usage\n");

  return argc > 1 ? 1 : 0;
}
