#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define ARRAY_CAPACITY 4096

static __attribute__((noinline, noreturn)) void bounds_trap(size_t idx,
                                                            size_t cap) {
  fprintf(stderr, "bounds check failed: idx=%zu cap=%zu\n", idx, cap);
  abort();
}

static __attribute__((noinline, noreturn)) void null_trap(void) {
  fprintf(stderr, "unexpected null pointer\n");
  abort();
}

/// Tight loop performing defensive bounds checks and redundant null guards
/// after a dominating precondition establishes data != NULL and n <= cap.
static __attribute__((noinline)) uint64_t
guarded_sum(const int32_t *data, size_t n, size_t cap, uint64_t outer_iters) {
  if (data == NULL) {
    null_trap();
  }
  if (n > cap) {
    bounds_trap(n, cap);
  }

  uint64_t total = 0;
  for (uint64_t r = 0; r < outer_iters; ++r) {
    for (size_t i = 0; i < n; ++i) {
      /* Redundant defensive pointer guard dominated by entry check */
      if (data == NULL) {
        null_trap();
      }
      /* Redundant defensive bounds check implied by (i < n) && (n <= cap) */
      if (i >= cap) {
        bounds_trap(i, cap);
      }
      /* Secondary looser bound check implied by the primary bounds check */
      if (i >= cap + 64) {
        bounds_trap(i, cap + 64);
      }
      total += (uint64_t)(uint32_t)(data[i] + (int32_t)(r & 0x7U));
    }
  }
  return total;
}

int main(int argc, char **argv) {
  size_t n = ARRAY_CAPACITY;
  uint64_t iters = 50000ULL;

  if (argc >= 2) {
    long parsed = strtol(argv[1], NULL, 10);
    if (parsed > 0 && (size_t)parsed <= ARRAY_CAPACITY) {
      n = (size_t)parsed;
    }
  }
  if (argc >= 3) {
    long long parsed_iters = strtoll(argv[2], NULL, 10);
    if (parsed_iters > 0) {
      iters = (uint64_t)parsed_iters;
    }
  }

  int32_t *buf = (int32_t *)malloc(ARRAY_CAPACITY * sizeof(int32_t));
  if (!buf) {
    return 1;
  }

  for (size_t i = 0; i < ARRAY_CAPACITY; ++i) {
    buf[i] = (int32_t)((i * 2654435761U) & 0xFFU);
  }

  uint64_t result = guarded_sum(buf, n, ARRAY_CAPACITY, iters);
  printf("checksum=%llu\n", (unsigned long long)result);

  free(buf);
  return 0;
}
