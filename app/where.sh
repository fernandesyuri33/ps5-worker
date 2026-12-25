#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# where.sh < OUTPUT: names the functions behind the "offset" values that the
# app prints when it crashes. Needs the build/ the app came from.
set -euo pipefail
cd "$(dirname "$(realpath "$0")")"
start=$(nm build/llvm.elf | awk '$3 == "_start" { print $1 }')
grep -oE 'offset [0-9a-f]+' | while read -r _ o; do printf '0x%x\n' $((0x$o + 0x$start)); done \
  | addr2line -Cfe build/llvm.elf 2>/dev/null | paste - -
