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

# p29 is built four ways: see the top of p29_loadcost.c.
all: p29_big.elf p29_text.elf p29_rela.elf
p29_big.elf: p29_loadcost.c
	$(CC) $(CFLAGS) -DPAD_MIB=96 -o $@ $<
p29_text.elf: p29_loadcost.c
	$(CC) $(CFLAGS) -DPAD_MIB=36 -DPAD_EXEC -o $@ $<
p29_rela.elf: p29_loadcost.c
	$(CC) $(CFLAGS) -DRELOCS=100000 -o $@ $<

# p30 is built two ways: see the top of p30_speedstate.c.
all: p30_clock.elf
p30_clock.elf: p30_speedstate.c
	$(CC) $(CFLAGS) -DREAD_CLOCK -o $@ $<

lib_%.so: lib_%.c
	$(CC) $(CFLAGS) -shared -o $@ $< -Wl,-soname=/data/ps5-worker/$@

clean:
	rm -f $(ELFS) $(LIBS) p29_big.elf p29_text.elf p29_rela.elf p30_clock.elf
