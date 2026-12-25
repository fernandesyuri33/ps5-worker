#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# update.sh: puts a newly built program in the installed app, which must be
# open, and has the app start again with it.
set -euo pipefail
. "$(dirname "$(realpath "$0")")/env.sh"
need_console
PROGRAM=$APP/dist/$ID/eboot.bin
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
gzip -1c "$PROGRAM" > "$TMP/eboot.gz"
ctl upload "$TMP/eboot.gz" "$SCRATCH/eboot.gz" | tail -1
ctl upload "$APP/update.js" "$SCRATCH/app-update.js" | tail -1
node_payload "$SCRATCH/app-update.js" "$HOMEBREW/$ID" "$SCRATCH/eboot.gz" "$(sha256sum "$PROGRAM" | cut -d' ' -f1)" \
  | tee "$TMP/said" | tail -3
grep -q '^updated ' "$TMP/said"
python3 "$APP/job.py" -t 20 --title-reload
