/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Script jobs: runs JavaScript in an embedded QuickJS runtime.

   Each job gets its own runtime, created and destroyed on the calling
   thread, so jobs share nothing and can run concurrently.

   What a script sees beyond standard ECMAScript:

     print(...), console.log/info/debug/warn/error(...)
         Append a line to the job output. Objects are shown as JSON.

     ps5.dataDir                 The directory file access is confined to.
     ps5.readFile(path)          File contents as a string (UTF-8).
     ps5.readFileBytes(path)     File contents as a Uint8Array.
     ps5.writeFile(path, data)   data: string, ArrayBuffer or typed array.
                                 Parent directories are created.

   Top-level await is allowed. There is no event loop: no timers, no
   network, no module imports. */

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

#include "quickjs.h"

#include "daemon.h"

#define MAX_REJECTED 8
#define CANCEL_POLL_MS 250
/* How often a running script lets go of its CPU, and for how long. On the
   console threads are SCHED_FIFO, and a script runs at a priority just
   above something the network path needs (see JOB_PRIORITY in main.c): on
   a CPU that a script keeps busy, that would never run, and new
   connections stalled until a job ended. A short sleep gives it a turn,
   and lets two scripts that share a CPU take turns too. A 1 ms sleep takes
   about 1.2 ms there (probe 11), so this costs a script about 6% of its
   time. On the PC a yield is enough. */
#define YIELD_MS 20
#define PAUSE_US 1000

struct job {
  struct outbuf *out;
  const struct script_opts *opts;
  int64_t deadline; /* -1 = none */
  int64_t next_cancel_poll;
  int64_t next_yield;
  int timed_out;
  int cancelled;

  /* Promises rejected with no handler attached (yet). */
  struct {
    JSValue promise;
    JSValue reason;
  } rejected[MAX_REJECTED];
  int n_rejected;
};

const char *script_engine_version(void) { return JS_GetVersion(); }

static struct job *job_of(JSContext *ctx) { return JS_GetContextOpaque(ctx); }

/* ------------------------------------------------------------ limits */

static int on_interrupt(JSContext *ctx, void *opaque) {
  struct job *job = opaque;
  int64_t now;

  (void)ctx;
  if (job->timed_out || job->cancelled) return 1;

  now = ps5d_now_ms();
  if (job->deadline >= 0 && now >= job->deadline) {
    job->timed_out = 1;
    return 1;
  }
  if (now >= job->next_yield) {
    job->next_yield = now + YIELD_MS;
#ifdef __PROSPERO__
    usleep(PAUSE_US);
#else
    sched_yield();
#endif
  }
  if (job->opts->cancelled && now >= job->next_cancel_poll) {
    job->next_cancel_poll = now + CANCEL_POLL_MS;
    if (job->opts->cancelled(job->opts->cancel_arg)) {
      job->cancelled = 1;
      return 1;
    }
  }
  return 0;
}

/* ------------------------------------------------------------ output */

static void drop_exception(JSContext *ctx) {
  JS_FreeValue(ctx, JS_GetException(ctx));
}

static void append_plain(JSContext *ctx, struct outbuf *out, JSValueConst val) {
  size_t len;
  const char *s = JS_ToCStringLen(ctx, &len, val);

  if (!s) {
    drop_exception(ctx);
    outbuf_printf(out, "[unprintable]");
    return;
  }
  outbuf_append(out, s, len);
  JS_FreeCString(ctx, s);
}

static void append_error(JSContext *ctx, struct outbuf *out, JSValueConst err) {
  JSValue stack;

  append_plain(ctx, out, err); /* "TypeError: message" */
  stack = JS_GetPropertyStr(ctx, err, "stack");
  if (JS_IsException(stack)) {
    drop_exception(ctx);
  } else if (JS_IsString(stack)) {
    size_t len;
    const char *s = JS_ToCStringLen(ctx, &len, stack);
    if (s) {
      while (len && s[len - 1] == '\n') len--;
      if (len) {
        outbuf_append(out, "\n", 1);
        outbuf_append(out, s, len);
      }
      JS_FreeCString(ctx, s);
    } else {
      drop_exception(ctx);
    }
  }
  JS_FreeValue(ctx, stack);
}

/* Strings as they are, errors with their stack, other objects as JSON. */
static void append_value(JSContext *ctx, struct outbuf *out, JSValueConst val) {
  if (JS_IsError(val)) {
    append_error(ctx, out, val);
    return;
  }
  if (JS_IsObject(val) && !JS_IsFunction(ctx, val)) {
    JSValue json = JS_JSONStringify(ctx, val, JS_UNDEFINED, JS_UNDEFINED);
    if (JS_IsException(json)) {
      drop_exception(ctx);
    } else if (JS_IsString(json)) {
      append_plain(ctx, out, json);
      JS_FreeValue(ctx, json);
      return;
    } else {
      JS_FreeValue(ctx, json);
    }
  }
  append_plain(ctx, out, val);
}

static JSValue js_print(JSContext *ctx, JSValueConst this_val, int argc,
                        JSValueConst *argv) {
  struct outbuf *out = job_of(ctx)->out;
  int i;

  (void)this_val;
  for (i = 0; i < argc; i++) {
    if (i) outbuf_append(out, " ", 1);
    append_value(ctx, out, argv[i]);
  }
  outbuf_append(out, "\n", 1);
  return JS_UNDEFINED;
}

/* ------------------------------------------------------------- files */

/* Returns a path owned by the context (free with JS_FreeCString), or NULL
   with an exception pending. */
static const char *checked_path(JSContext *ctx, JSValueConst arg) {
  const char *path = JS_ToCString(ctx, arg);

  if (!path) return NULL;
  if (!ps5d_path_ok(path)) {
    JS_ThrowRangeError(ctx, "path must be a file inside %s", ps5d_root());
    JS_FreeCString(ctx, path);
    return NULL;
  }
  return path;
}

static JSValue read_file(JSContext *ctx, JSValueConst arg, int as_bytes) {
  const char *path = checked_path(ctx, arg);
  JSValue ret = JS_EXCEPTION;
  uint8_t *buf = NULL;
  struct stat st;
  size_t size, got = 0;
  int fd;

  if (!path) return JS_EXCEPTION;

  fd = open(path, O_RDONLY);
  if (fd < 0 || fstat(fd, &st)) {
    JS_ThrowPlainError(ctx, "cannot read %s: %s", path, strerror(errno));
    goto done;
  }
  size = (size_t)st.st_size;
  buf = malloc(size ? size : 1);
  if (!buf) {
    JS_ThrowOutOfMemory(ctx);
    goto done;
  }
  while (got < size) {
    ssize_t r = read(fd, buf + got, size - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      JS_ThrowPlainError(ctx, "cannot read %s: %s", path, strerror(errno));
      goto done;
    }
    if (r == 0) break;
    got += r;
  }
  ret = as_bytes ? JS_NewUint8ArrayCopy(ctx, buf, got)
                 : JS_NewStringLen(ctx, (const char *)buf, got);

done:
  if (fd >= 0) close(fd);
  free(buf);
  JS_FreeCString(ctx, path);
  return ret;
}

static JSValue js_read_file(JSContext *ctx, JSValueConst this_val, int argc,
                            JSValueConst *argv) {
  (void)this_val;
  (void)argc;
  return read_file(ctx, argv[0], 0);
}

static JSValue js_read_file_bytes(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv) {
  (void)this_val;
  (void)argc;
  return read_file(ctx, argv[0], 1);
}

static JSValue js_write_file(JSContext *ctx, JSValueConst this_val, int argc,
                             JSValueConst *argv) {
  const char *path;
  const char *str = NULL;
  JSValue backing = JS_UNDEFINED;
  JSValue ret = JS_EXCEPTION;
  const uint8_t *data;
  size_t len, off = 0;
  int fd = -1;

  (void)this_val;
  (void)argc;
  if (JS_IsUndefined(argv[1]) || JS_IsNull(argv[1]))
    return JS_ThrowTypeError(ctx, "writeFile needs the data to write");
  path = checked_path(ctx, argv[0]);
  if (!path) return JS_EXCEPTION;

  if (JS_IsArrayBuffer(argv[1])) {
    data = JS_GetArrayBuffer(ctx, &len, argv[1]);
    if (!data) goto done;
  } else if (JS_GetTypedArrayType(argv[1]) >= 0) {
    size_t byte_off, byte_len, total;
    backing = JS_GetTypedArrayBuffer(ctx, argv[1], &byte_off, &byte_len, NULL);
    if (JS_IsException(backing)) goto done;
    data = JS_GetArrayBuffer(ctx, &total, backing);
    if (!data) goto done;
    data += byte_off;
    len = byte_len;
  } else {
    str = JS_ToCStringLen(ctx, &len, argv[1]);
    if (!str) goto done;
    data = (const uint8_t *)str;
  }

  if (ps5d_make_parents(path) ||
      (fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
    JS_ThrowPlainError(ctx, "cannot write %s: %s", path, strerror(errno));
    goto done;
  }
  while (off < len) {
    ssize_t w = write(fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      JS_ThrowPlainError(ctx, "cannot write %s: %s", path, strerror(errno));
      goto done;
    }
    off += w;
  }
  ret = JS_UNDEFINED;

done:
  if (fd >= 0) close(fd);
  if (str) JS_FreeCString(ctx, str);
  JS_FreeValue(ctx, backing);
  JS_FreeCString(ctx, path);
  return ret;
}

static void install_globals(JSContext *ctx) {
  static const char *const console_methods[] = {"log", "info", "debug", "warn",
                                                "error"};
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue console = JS_NewObject(ctx);
  JSValue ps5 = JS_NewObject(ctx);
  size_t i;

  JS_SetPropertyStr(ctx, global, "print",
                    JS_NewCFunction(ctx, js_print, "print", 1));
  for (i = 0; i < sizeof(console_methods) / sizeof(console_methods[0]); i++)
    JS_SetPropertyStr(ctx, console, console_methods[i],
                      JS_NewCFunction(ctx, js_print, console_methods[i], 1));
  JS_SetPropertyStr(ctx, global, "console", console);

  JS_SetPropertyStr(ctx, ps5, "dataDir", JS_NewString(ctx, ps5d_root()));
  JS_SetPropertyStr(ctx, ps5, "readFile",
                    JS_NewCFunction(ctx, js_read_file, "readFile", 1));
  JS_SetPropertyStr(ctx, ps5, "readFileBytes",
                    JS_NewCFunction(ctx, js_read_file_bytes, "readFileBytes", 1));
  JS_SetPropertyStr(ctx, ps5, "writeFile",
                    JS_NewCFunction(ctx, js_write_file, "writeFile", 2));
  JS_SetPropertyStr(ctx, global, "ps5", ps5);

  JS_FreeValue(ctx, global);
}

/* -------------------------------------------------------- rejections */

/* QuickJS reports a promise rejected with no handler, and reports it again
   if a handler is attached afterwards. Whatever is still listed when the
   job queue drains was never handled. */
static void on_rejection(JSContext *ctx, JSValueConst promise,
                         JSValueConst reason, bool is_handled, void *opaque) {
  struct job *job = opaque;
  int i;

  for (i = 0; i < job->n_rejected; i++) {
    if (JS_IsSameValue(ctx, job->rejected[i].promise, promise)) break;
  }

  if (is_handled) {
    if (i == job->n_rejected) return;
    JS_FreeValue(ctx, job->rejected[i].promise);
    JS_FreeValue(ctx, job->rejected[i].reason);
    job->rejected[i] = job->rejected[--job->n_rejected];
  } else if (i == job->n_rejected && job->n_rejected < MAX_REJECTED) {
    job->rejected[i].promise = JS_DupValue(ctx, promise);
    job->rejected[i].reason = JS_DupValue(ctx, reason);
    job->n_rejected++;
  }
}

/* --------------------------------------------------------------- run */

static void report_uncaught(JSContext *ctx, struct outbuf *out,
                            const char *label, JSValueConst reason) {
  if (out->len && out->data[out->len - 1] != '\n') outbuf_append(out, "\n", 1);
  outbuf_printf(out, "%s: ", label);
  append_value(ctx, out, reason);
  outbuf_append(out, "\n", 1);
}

void script_run(const char *src, size_t len, const struct script_opts *opts,
                struct outbuf *out, struct script_outcome *res) {
  struct job job;
  JSRuntime *rt;
  JSContext *ctx = NULL;
  JSValue result = JS_UNDEFINED;
  int failed = 0;
  int i;

  memset(res, 0, sizeof(*res));
  memset(&job, 0, sizeof(job));
  job.out = out;
  job.opts = opts;
  job.deadline = opts->timeout_ms ? ps5d_now_ms() + opts->timeout_ms : -1;

  rt = JS_NewRuntime();
  if (rt) ctx = JS_NewContext(rt);
  if (!ctx) {
    if (rt) JS_FreeRuntime(rt);
    outbuf_printf(out, "error: cannot create a JavaScript runtime\n");
    res->exit_code = 1;
    return;
  }
  JS_SetContextOpaque(ctx, &job);
  JS_SetMemoryLimit(rt, opts->mem_limit);
  JS_SetInterruptHandler(rt, on_interrupt, &job);
  JS_SetHostPromiseRejectionTracker(rt, on_rejection, &job);
  install_globals(ctx);

  /* JS_EVAL_FLAG_ASYNC makes the script body awaitable: the result is a
     promise that settles when the script, including any top-level await,
     has finished. */
  result = JS_Eval(ctx, src, len, "<job>",
                   JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_ASYNC);
  if (JS_IsException(result)) {
    JSValue err = JS_GetException(ctx);
    if (!job.timed_out && !job.cancelled)
      report_uncaught(ctx, out, "Uncaught", err);
    JS_FreeValue(ctx, err);
    failed = 1;
  } else {
    /* Run promise reactions until none are left. */
    while (!job.timed_out && !job.cancelled) {
      JSContext *job_ctx;
      int r = JS_ExecutePendingJob(rt, &job_ctx);
      if (r == 0) break;
      if (r < 0) {
        JSValue err = JS_GetException(job_ctx);
        if (!job.timed_out && !job.cancelled)
          report_uncaught(job_ctx, out, "Uncaught", err);
        JS_FreeValue(job_ctx, err);
        failed = 1;
        break;
      }
    }

    if (!job.timed_out && !job.cancelled) {
      for (i = 0; i < job.n_rejected; i++) {
        int is_main = JS_IsSameValue(ctx, job.rejected[i].promise, result);
        report_uncaught(ctx, out,
                        is_main ? "Uncaught" : "Unhandled promise rejection",
                        job.rejected[i].reason);
        failed = 1;
      }
      if (!failed && JS_PromiseState(ctx, result) == JS_PROMISE_PENDING) {
        outbuf_printf(out,
                      "error: the script is still waiting on a promise that "
                      "nothing can settle (this runtime has no timers or I/O "
                      "events)\n");
        failed = 1;
      }
    }
  }

  for (i = 0; i < job.n_rejected; i++) {
    JS_FreeValue(ctx, job.rejected[i].promise);
    JS_FreeValue(ctx, job.rejected[i].reason);
  }
  job.n_rejected = 0;
  JS_FreeValue(ctx, result);
  JS_FreeContext(ctx);
  JS_FreeRuntime(rt);

  res->timed_out = job.timed_out;
  res->cancelled = job.cancelled;
  res->exit_code = job.timed_out ? 124 : failed ? 1 : 0;
}
