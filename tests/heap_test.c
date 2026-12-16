/* Kernel heap growth and rollback, on a real host mapping.
 *
 * kernel/memory/heap.c is compiled with HEAP_BASE and LARGE_ALLOC_VBASE moved
 * into a reserved PROT_NONE range of this process. The VMM stand-in makes a
 * page accessible only while it is mapped, so a heap that touched a page it
 * had rolled back would fault here just as it would in the kernel. The PMM
 * stand-in is a finite pool, so "out of memory" is a real condition.
 *
 * The regression: an allocation bigger than free memory used to map frames
 * until the PMM ran dry and then keep them, so every later allocation , and
 * everything else wanting a frame , failed. Linux-only (mmap/mprotect).
 */
#define _GNU_SOURCE
#include <memory/heap.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define POOL_FRAMES 2048u /* 8 MiB of "physical" memory */
#define RANGE (1ull << 32)

static unsigned used_frames;
static unsigned char frame_used[POOL_FRAMES];
static unsigned page_tables; /* growth that would need new tables, for info */

uint64_t pmm_alloc_frame(void) {
  for (unsigned i = 0; i < POOL_FRAMES; i++)
    if (!frame_used[i]) {
      frame_used[i] = 1;
      used_frames++;
      return (uint64_t)(i + 1) * 4096;
    }
  return 0;
}
void pmm_free_frame(uint64_t phys) {
  unsigned i = (unsigned)(phys / 4096) - 1;
  if (i >= POOL_FRAMES || !frame_used[i]) {
    fprintf(stderr, "FAIL: bad frame free %llx\n", (unsigned long long)phys);
    exit(1);
  }
  frame_used[i] = 0;
  used_frames--;
}

/* Virtual page -> frame, for the two host ranges. */
static uint64_t *page_map;
static uint64_t range_base;

static uint64_t *slot(uint64_t virt) {
  if (virt < range_base || virt >= range_base + 2 * RANGE) {
    fprintf(stderr, "FAIL: mapping outside the test ranges %llx\n", (unsigned long long)virt);
    exit(1);
  }
  return &page_map[(virt - range_base) / 4096];
}
int vmm_map(uint64_t virt, uint64_t phys, uint64_t flags) {
  (void)flags;
  if (*slot(virt)) {
    fprintf(stderr, "FAIL: double map %llx\n", (unsigned long long)virt);
    exit(1);
  }
  if ((virt & ((1u << 21) - 1)) == 0)
    page_tables++;
  *slot(virt) = phys;
  return mprotect((void *)virt, 4096, PROT_READ | PROT_WRITE);
}
int vmm_unmap(uint64_t virt) {
  *slot(virt) = 0;
  madvise((void *)virt, 4096, MADV_DONTNEED);
  return mprotect((void *)virt, 4096, PROT_NONE);
}
uint64_t vmm_translate(uint64_t virt) { return *slot(virt); }
void log_write(const char *message, uint8_t type, uint8_t level) {
  (void)message;
  (void)type;
  (void)level;
}

static int failures;
static void check(int condition, const char *message) {
  if (!condition) {
    printf("FAIL: %s\n", message);
    failures++;
  }
}

int main(void) {
  range_base = HEAP_BASE;
  if (LARGE_ALLOC_VBASE != HEAP_BASE + RANGE) {
    fprintf(stderr, "test ranges misconfigured\n");
    return 2;
  }
  void *reserved = mmap((void *)(uintptr_t)range_base, 2 * RANGE, PROT_NONE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  page_map = calloc(2 * RANGE / 4096, sizeof(uint64_t));
  if (reserved == MAP_FAILED || !page_map) {
    perror("reserve test range");
    return 2;
  }

  heap_init();
  unsigned after_init = used_frames;
  printf("heap_init: %u frames\n", after_init);

  char *small = kmalloc(100);
  check(small != NULL, "small allocation");
  memset(small, 0xAB, 100);
  unsigned before = used_frames;

  /* Far more than the pool: must fail and give every frame back. */
  check(kmalloc(64u << 20) == NULL, "allocation beyond physical memory fails");
  check(used_frames == before, "failed growth returns every frame to the PMM");

  /* Overflowing sizes are refused before any arithmetic can wrap. */
  check(kmalloc(SIZE_MAX) == NULL && kmalloc(SIZE_MAX - 8) == NULL, "SIZE_MAX is refused");
  check(used_frames == before, "overflowing request takes no frames");

  /* The heap still works, including a growth that needs most of the pool. */
  size_t big = (size_t)(POOL_FRAMES - used_frames - 16) * 4096;
  char *grown = kmalloc(big);
  check(grown != NULL, "a large allocation that fits still succeeds after a failure");
  if (grown) {
    memset(grown, 0x5A, big); /* every page must really be mapped */
    kfree(grown);
  }
  check(small[0] == (char)0xAB && small[99] == (char)0xAB, "earlier allocation intact");

  /* With memory now held by the (free) heap tail, a too-big request must
   * still fail cleanly and leave the tail usable. */
  unsigned held = used_frames;
  check(kmalloc((size_t)POOL_FRAMES * 4096 * 2) == NULL, "second oversized request fails");
  check(used_frames == held, "second failure also keeps no frames");
  char *reuse = kmalloc(big / 2);
  check(reuse != NULL, "the free tail is reused after a failed growth");
  if (reuse)
    memset(reuse, 1, big / 2);
  kfree(reuse);

  /* large_alloc: same all-or-nothing rule. */
  unsigned before_large = used_frames;
  check(large_alloc((size_t)POOL_FRAMES * 4096) == NULL, "oversized large_alloc fails");
  check(used_frames == before_large, "failed large_alloc returns every frame");
  char *page = large_alloc(8192);
  check(page != NULL, "small large_alloc succeeds after a failure");
  if (page)
    memset(page, 7, 8192);

  /* Exhaust the pool through many small allocations, then recover. */
  void *blocks[4096];
  int count = 0;
  while (count < 4096 && (blocks[count] = kmalloc(16 * 1024)) != NULL)
    count++;
  check(count > 0 && count < 4096, "small allocations eventually exhaust the pool");
  while (count)
    kfree(blocks[--count]);
  check(kmalloc(16 * 1024) != NULL, "heap recovers after exhaustion");

  if (failures) {
    printf("heap_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("heap_test: all checks passed\n");
  return 0;
}
