# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes

PS5_PAYLOAD_SDK ?= $(abspath ../vendor/sdk-dl/ps5-payload-sdk)
export PS5_PAYLOAD_SDK

ifeq ($(wildcard $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk),)
$(error ps5-payload-sdk not found in $(PS5_PAYLOAD_SDK): run scripts/fetch-sdk.sh)
endif
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

SRCS := $(wildcard *.c)
ELFS := $(SRCS:.c=.elf)

CFLAGS := -Wall -O2 -g

all: $(ELFS)

%.elf: %.c
	$(CC) $(CFLAGS) -o $@ $< -lpthread

clean:
	rm -f $(ELFS)
