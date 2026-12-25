#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# install.sh [new|replace]: puts the app in dist/ on the console. Needs the
# daemon running and the Node payload of ps5-node-port stored on the console.
set -euo pipefail
. "$(dirname "$(realpath "$0")")/env.sh"
need_console
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
(cd "$APP/dist/$ID" && find . -type f -printf '%P\n' | sort | xargs sha256sum) > "$TMP/app.sha256"
tar -C "$APP/dist" -czf "$TMP/app.tar.gz" "$ID"
ctl upload "$TMP/app.tar.gz" "$SCRATCH/app-$ID.tar.gz" | tail -1
ctl upload "$TMP/app.sha256" "$SCRATCH/app-$ID.sha256" | tail -1
ctl upload "$PS5_NODE_PORT/tools/unpack.js" "$SCRATCH/unpack.js" | tail -1
ctl upload "$APP/install.js" "$SCRATCH/app-install.js" | tail -1
node_payload "$SCRATCH/unpack.js" "$SCRATCH/app-$ID.tar.gz" "$SCRATCH/app-$ID" | tail -3
node_payload "$SCRATCH/app-install.js" "$ID" "${1:-new}" "$SCRATCH" "$HOMEBREW" | tail -4
