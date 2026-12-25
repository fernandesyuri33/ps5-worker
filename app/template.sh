#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# Fetches the native app template this app is built with, at the commit it was
# written against, and builds the template's converter and runtime module.
# The template downloads its own pinned dependencies (an SDK and zlib).
set -euo pipefail
. "$(dirname "$(realpath "$0")")/env.sh"

URL=https://github.com/drakmor/ps5-native-app-boilerplate
COMMIT=470695e0c557f99ff2df0e36e4df713c5e636526

if [ ! -e "$TEMPLATE" ]; then
  git clone --quiet "$URL" "$TEMPLATE"
  git -C "$TEMPLATE" checkout --quiet "$COMMIT"
  git -C "$TEMPLATE" apply "$APP/template.patch"
fi
env -u PS5_PAYLOAD_SDK make -C "$TEMPLATE"
ls "$TEMPLATE/build/host/ps5-native-tool" "$TEMPLATE/runtime/libc.prx"
