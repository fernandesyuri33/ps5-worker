/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Declarations shared between the server (main.c) and the script runner
   (script.c). */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* Job output, capped at PS5D_MAX_OUTPUT. */
struct outbuf {
  uint8_t *data;
  size_t len, cap;
  int truncated;
  size_t sent; /* of a streaming job: how much the client already has */
};

void outbuf_append(struct outbuf *ob, const void *data, size_t n);
void outbuf_printf(struct outbuf *ob, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

int64_t ps5d_now_ms(void);

/* Directory that uploads and script file access are confined to, with a
   trailing slash. */
const char *ps5d_root(void);

/* True if path names a file strictly inside ps5d_root(). */
int ps5d_path_ok(const char *path);

/* Create the parent directories of path. Returns 0 on success. */
int ps5d_make_parents(const char *path);

struct script_opts {
  uint32_t timeout_ms;      /* 0 = no limit */
  size_t mem_limit;         /* bytes the script may allocate */
  int (*cancelled)(void *); /* polled while the script runs; non-zero stops it */
  void *cancel_arg;
};

struct script_outcome {
  int exit_code;  /* 0 ok, 1 uncaught error, 124 timed out */
  int timed_out;
  int cancelled;  /* stopped by opts->cancelled; no result is owed */
};

/* Run JavaScript source (src[len] must be '\0'). Everything the script
   prints, and any uncaught error, is appended to out. */
void script_run(const char *src, size_t len, const struct script_opts *opts,
                struct outbuf *out, struct script_outcome *res);

/* Version of the embedded JavaScript engine. */
const char *script_engine_version(void);
