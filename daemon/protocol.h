/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Wire protocol between the PC client and the PS5 job daemon.

   Every message, in both directions, is framed as:

     [4 bytes: length, big-endian][1 byte: type][payload]

   `length` counts the bytes that follow it (type + payload), so it is
   always >= 1. All multi-byte integers are big-endian.

   A connection carries any number of request/response pairs, one at a
   time. The daemon closes a connection that stays idle for
   PS5D_IDLE_TIMEOUT_S seconds.

   The daemon serves PS5D_MAX_CONNS connections at a time. While that many
   are open, up to PS5D_STATUS_CONNS more are accepted for PS5D_STATUS and
   PS5D_SHUTDOWN only: any other request on them is answered with
   PS5D_ERROR ("busy: ...") and the connection is closed, as is any
   connection beyond those.

   Requests (PC -> PS5)

     PS5D_EXEC      [u32 timeout_ms][ELF bytes]
                    Run the ELF through the console's ELF loader, as a
                    process of its own. timeout_ms == 0 means no limit.
                    Half a second after it starts, the daemon moves the
                    process to the priority that script jobs run at.
                    The job is over when its process exits. On timeout, or
                    if the client closes (or half-closes) the connection,
                    the daemon kills the process. See PS5D_RESULT for the
                    case where the daemon cannot tell which process it is.
                    Reply: PS5D_RESULT.

     PS5D_SCRIPT    [u32 timeout_ms][u32 mem_limit_mb][JavaScript source, UTF-8]
                    Run the script inside the daemon (see script.c for what
                    a script can use). timeout_ms == 0 means no limit;
                    mem_limit_mb == 0 means PS5D_SCRIPT_MEM_DEFAULT_MB.
                    Closing the connection stops the script; that includes
                    half-closing it, so keep the write side open until the
                    reply arrives.
                    Reply: PS5D_RESULT with an exit code: 0 success,
                    1 uncaught error, 124 timed out.

     PS5D_EXEC_STREAM, PS5D_SCRIPT_STREAM
                    The same payloads as PS5D_EXEC and PS5D_SCRIPT, and the
                    same jobs. The difference is the reply: the job's
                    output is sent while the job runs, in any number of
                    PS5D_OUTPUT messages, and PS5D_RESULT then carries
                    only what had not been sent yet. A script's output
                    goes out about four times a second.

     PS5D_EXEC_FILE, PS5D_EXEC_FILE_STREAM
                    [u32 timeout_ms][u16 path_len][path][argument block]
                    Run an ELF that is already on the console, the way
                    PS5D_EXEC and PS5D_EXEC_STREAM run one that they are
                    sent. `path` follows the rules of PS5D_UPLOAD and must
                    name a regular file of at most PS5D_MAX_MSG bytes.
                    The argument block is the rest of the payload, at most
                    PS5D_MAX_JOB_ARGS bytes, and may be empty. The loader
                    gives a job no arguments and no environment, so the
                    daemon leaves the block in a file for the job:
                    /data/ps5-worker/jobs/<port>.args, where <port> is the
                    local port, in decimal, of the daemon's connection to
                    the loader. That connection is the job's standard
                    input, output and error, so a job finds its file by
                    asking for the port at the other end of its descriptor
                    1 (getpeername). The file is in place before the job
                    starts and is removed when the job is over. A job
                    without arguments has no file. The daemon does not
                    look inside the block; by convention it is text, one
                    argument per line.
                    Reply: as for PS5D_EXEC and PS5D_EXEC_STREAM.

     PS5D_UPLOAD    [u16 path_len][path][file bytes]
                    Write a file. `path` must be absolute, inside /data/,
                    with no "." or ".." components. Missing parent
                    directories are created.
                    Reply: PS5D_RESULT with exit code 0.

     PS5D_DOWNLOAD  [u16 path_len][path]
                    Read a file. `path` follows the rules of PS5D_UPLOAD
                    and must name a regular file of at most
                    PS5D_MAX_DOWNLOAD bytes.
                    Reply: PS5D_FILE.

     PS5D_STATUS    (no payload)
                    Reply: PS5D_STATUS_RESP.

     PS5D_SHUTDOWN  (no payload)
                    Stop the daemon. Reply: PS5D_RESULT with exit code 0.

   Responses (PS5 -> PC)

     PS5D_RESULT       [u8 flags][i32 exit_code][output bytes]
                       `exit_code` is meaningful only when PS5D_RES_EXIT_KNOWN
                       is set. A job that timed out and was stopped has
                       exit code 124. For an ELF job the code is the
                       process's own, or 128 plus the signal that ended it;
                       it is known only when the daemon could tell which
                       process the loader started for the job. If it could
                       not, a job that times out is left running and
                       PS5D_RES_STILL_RUNNING is set.
                       `output` is what the job printed (for ELF jobs,
                       stdout and stderr interleaved).

     PS5D_OUTPUT       [output]
                       Part of the output of a job started with one of the
                       _STREAM requests; never empty. The job's output is
                       these parts in order, followed by the output in its
                       PS5D_RESULT. PS5D_MAX_OUTPUT limits the total.

     PS5D_FILE         The bytes of the file, all of them. If the file gets
                       shorter while it is being sent, the daemon closes
                       the connection instead of completing the reply.

     PS5D_STATUS_RESP  UTF-8 JSON object. A value is null when the console
                       did not provide it. Keys: version, quickjs, pid, uptime_s, ncpu,
                       ncpu_usable (CPUs that jobs may run on), fast_slots
                       (script jobs that get full-speed CPUs at a time; the
                       jobs beyond that run on whatever CPU is free, which
                       may be a slow one; null when the CPUs are alike),
                       fast_slots_busy,
                       cpu_temp_c, soc_temp_c, cpu_freq_mhz, load (array of
                       3), mem_total, mem_free (bytes), conns_active,
                       jobs_active, jobs_total. On the console mem_total and
                       mem_free are the flexible memory budget of a payload
                       process, and load is always null.

     PS5D_ERROR        UTF-8 message. The request was not carried out. */

#pragma once

#define PS5D_VERSION "0.8.0"

#define PS5D_PORT 9078
#define PS5D_LOADER_PORT 9021

#define PS5D_EXEC 0x01
#define PS5D_UPLOAD 0x02
#define PS5D_STATUS 0x03
#define PS5D_RESULT 0x04
#define PS5D_STATUS_RESP 0x05
#define PS5D_SHUTDOWN 0x06
#define PS5D_SCRIPT 0x07
#define PS5D_DOWNLOAD 0x08
#define PS5D_FILE 0x09
#define PS5D_OUTPUT 0x0a
#define PS5D_EXEC_STREAM 0x0b
#define PS5D_SCRIPT_STREAM 0x0c
#define PS5D_EXEC_FILE 0x0d
#define PS5D_EXEC_FILE_STREAM 0x0e
#define PS5D_ERROR 0x7f

#define PS5D_RES_EXIT_KNOWN 0x01 /* exit_code field is valid */
#define PS5D_RES_TIMED_OUT 0x02  /* job exceeded timeout_ms; output is partial */
#define PS5D_RES_TRUNCATED 0x04  /* output exceeded PS5D_MAX_OUTPUT */
#define PS5D_RES_STILL_RUNNING 0x08 /* timed out and could not be stopped */

#define PS5D_MAX_MSG (512u << 20)   /* largest accepted request */
#define PS5D_MAX_DOWNLOAD (512u << 20) /* largest file sent back */
#define PS5D_MAX_OUTPUT (8u << 20)  /* job output kept per result */
#define PS5D_MAX_SCRIPT (32u << 20)  /* largest script source */
#define PS5D_SCRIPT_MEM_DEFAULT_MB 1024
#define PS5D_SCRIPT_MEM_MAX_MB 4096
#define PS5D_MAX_PATH 1024
#define PS5D_MAX_JOB_ARGS (1u << 20) /* largest argument block of a job */
#define PS5D_JOB_DIR "ps5-worker/jobs" /* argument files, below the upload root */
#define PS5D_MAX_CONNS 16
#define PS5D_STATUS_CONNS 4 /* more, for status and shutdown only */
#define PS5D_IDLE_TIMEOUT_S 30
