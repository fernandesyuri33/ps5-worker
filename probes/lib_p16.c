/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* The shared library that probe 16 loads at run time. */

#include <string.h>
#include <unistd.h>

int p16_answer(void) { return 42; }

int p16_length(const char *s) { return (int)strlen(s); }

int p16_pid(void) { return (int)getpid(); }
