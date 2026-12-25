/* SPDX-License-Identifier: MIT
   Copyright (C) 2026 Yuri Fernandes */
#ifndef TITLE_MEM_H
#define TITLE_MEM_H
#include <stddef.h>

struct title_mem_stats {
  size_t arena, backed, peak_backed, committed, peak_committed; /* bytes */
  unsigned long map_calls, unmap_calls, protect_calls, exec_calls, refused,
      reclaimed;
  int reserve_error, last_error; /* the console's error codes */
};

#ifdef __cplusplus
extern "C" {
#endif
/* Like an anonymous mmap(), with an alignment in bytes; NULL when refused. */
void *title_mem_allocate(size_t size, size_t align, int prot);
void title_mem_get_stats(struct title_mem_stats *out);
#ifdef __cplusplus
}
#endif
#endif
