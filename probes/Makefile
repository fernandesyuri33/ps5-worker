# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes

PS5_PAYLOAD_SDK ?= $(abspath ../vendor/sdk-dl/ps5-payload-sdk)
export PS5_PAYLOAD_SDK

ifeq ($(wildcard $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk),)
$(error ps5-payload-sdk not found in $(PS5_PAYLOAD_SDK): run scripts/fetch-sdk.sh)
endif
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

# lib_*.c are shared libraries that a probe loads at run time.
LIB_SRCS := $(wildcard lib_*.c)
LIBS := $(LIB_SRCS:.c=.so)
SRCS := $(filter-out $(LIB_SRCS),$(wildcard *.c))
ELFS := $(SRCS:.c=.elf)

CFLAGS := -Wall -O2 -g

all: $(ELFS) $(LIBS)

%.elf: %.c
	$(CC) $(CFLAGS) -o $@ $< -lpthread

lib_%.so: lib_%.c
	$(CC) $(CFLAGS) -shared -o $@ $< -Wl,-soname=/data/ps5-worker/$@

clean:
	rm -f $(ELFS) $(LIBS)
