#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# log.sh [LINES]: the end of the app's own log, read through the daemon.
set -euo pipefail
. "$(dirname "$(realpath "$0")")/env.sh"
need_console
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
ctl download /data/ps5-worker/app/app.log "$TMP/app.log" > "$TMP/said" || { cat "$TMP/said" >&2; exit 1; }
tail -n "${1:-20}" "$TMP/app.log" | hide
