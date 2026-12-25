#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# Runs the memory layer's test on the PC, no console needed.
set -euo pipefail
cd "$(dirname "$(realpath "$0")")/.."
mkdir -p build
clang -O1 -g -Wall -Wextra -fsanitize=undefined -D_GNU_SOURCE test/mem-test.c src/title-mem.c -lpthread -o build/mem-test
build/mem-test
