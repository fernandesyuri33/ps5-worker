/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* The app: a screen on the main thread, one job on a thread of its own. */

#include <pthread.h>
#include <sys/mman.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "demo_renderer.hpp"
#include "title-mem.h"

extern "C" char title_status[8][100];
extern "C" void *title_job(void *);
extern "C" void *title_supervisor(void *);

/* V8's ready-made routines, linked in as plain data (see build.sh), copied
   to memory that can be both read and executed. */
extern "C" const uint8_t v8_Default_embedded_blob_code_[];
extern "C" const uint32_t v8_Default_embedded_blob_code_size_;
extern "C" void title_log(const char *, ...);

extern "C" const uint8_t *ps5_v8_embedded_code() {
  static const uint8_t *copy;
  static pthread_once_t once = PTHREAD_ONCE_INIT;

  pthread_once(&once, [] {
    const size_t size = v8_Default_embedded_blob_code_size_;
    void *to = title_mem_allocate(size, size_t{2} << 20,
                                  PROT_READ | PROT_WRITE | PROT_EXEC);
    title_log("builtins: %zu bytes, copied to %p", size, to);
    if (to == nullptr) abort();
    memcpy(to, v8_Default_embedded_blob_code_, size);
    copy = static_cast<const uint8_t *>(to);
  });
  return copy;
}

namespace {
constexpr size_t kJobStack = size_t{16} << 20;

void draw_scene(ps5::demo::Canvas &canvas) noexcept {
  using ps5::demo::Color;
  title_mem_stats memory;
  char line[100];

  canvas.clear(Color::background);
  canvas.text(60, 60, "PS5 WORKER", 10, Color::white);
  for (unsigned i = 0; i < 4; i++) {
    canvas.text(60, 220 + 50 * i, title_status[i], 4, Color::cyan);
  }
  title_mem_get_stats(&memory);
  snprintf(line, sizeof line, "MEMORY IN USE: %zu MB OF %zu MB",
           memory.committed >> 20, memory.arena >> 20);
  canvas.text(60, 460, line, 4, Color::white);
}
}  // namespace

extern "C" int title_main(int, char **, char **) {
  pthread_attr_t attributes;
  pthread_t thread;

  snprintf(title_status[0], sizeof title_status[0], "NODE 24.11.1");
  pthread_attr_init(&attributes);
  pthread_attr_setstacksize(&attributes, 1 << 20);
  pthread_create(&thread, &attributes, title_supervisor, nullptr);

  /* Node wants more stack than a title's main thread has. */
  void *stack = title_mem_allocate(kJobStack, 16384, PROT_READ | PROT_WRITE);
  int rc = stack == nullptr
               ? -1
               : pthread_attr_setstack(&attributes, stack, kJobStack);
  if (rc == 0) rc = pthread_create(&thread, &attributes, title_job, nullptr);
  if (rc != 0) {
    snprintf(title_status[1], sizeof title_status[1],
             "COULD NOT START A THREAD: %d", rc);
  }
  ps5::demo::run(draw_scene, "PS5 Worker is open");
}
