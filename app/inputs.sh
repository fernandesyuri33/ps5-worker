#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# inputs.sh NODE.D: prints the objects and archives of a Node build, in link
# order, from the command its makefiles recorded.
set -euo pipefail
head -1 "$1" | tr ' ' '\n' | sed '1,/node_text_start.o/{/node_text_start.o/!d}' \
  | sed -E 's/^-Wl,(.*)$/\1/; s/,/\n/g' | grep -vE '^(-pthread|-m64|-l.*|-z|noexecstack|relro|now|)$'
