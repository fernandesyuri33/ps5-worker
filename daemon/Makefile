# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes

PS5_PAYLOAD_SDK ?= $(abspath ../vendor/sdk-dl/ps5-payload-sdk)
export PS5_PAYLOAD_SDK

# PS5 targets need the SDK; `make host` and `make test` do not.
ifneq ($(wildcard $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk),)
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
CC = $(error ps5-payload-sdk not found in $(PS5_PAYLOAD_SDK): run scripts/fetch-sdk.sh)
PS5_DEPLOY = $(CC)
endif

# The console's address is local configuration: PS5_HOST comes from the
# environment or from ../.env (not committed; see ../.env.example).
-include ../.env
PS5_HOST ?=
PS5_PORT ?= 9021

QJS_DIR := ../vendor/quickjs

ELF  := daemon.elf
HOST := ps5d-host
SRCS := main.c script.c
HDRS := daemon.h protocol.h
QJS_SRCS := dtoa.c libregexp.c libunicode.c quickjs.c

CFLAGS     := -Wall -Wextra -O2 -g -I$(QJS_DIR)
# -w: third-party code, its warnings are not ours to fix.
QJS_CFLAGS := -O2 -g -w -D_GNU_SOURCE

OBJ_NAMES := $(SRCS:.c=.o) $(addprefix qjs-,$(QJS_SRCS:.c=.o))
PS5_OBJS  := $(addprefix build/ps5/,$(OBJ_NAMES))
HOST_OBJS := $(addprefix build/host/,$(OBJ_NAMES))

all: $(ELF)

$(ELF): $(PS5_OBJS)
	$(CC) -o $@ $^ -lpthread

# Native build of the same source, for testing the protocol on the PC.
host: $(HOST)

$(HOST): $(HOST_OBJS)
	cc -o $@ $^ -lm -lpthread

build/ps5/%.o: %.c $(HDRS) | build/ps5
	$(CC) $(CFLAGS) -c -o $@ $<

build/ps5/qjs-%.o: $(QJS_DIR)/%.c | build/ps5
	$(CC) $(QJS_CFLAGS) -c -o $@ $<

build/host/%.o: %.c $(HDRS) | build/host
	cc $(CFLAGS) -c -o $@ $<

build/host/qjs-%.o: $(QJS_DIR)/%.c | build/host
	cc $(QJS_CFLAGS) -c -o $@ $<

build/ps5 build/host:
	mkdir -p $@

test: $(HOST)
	./test_host.py

deploy: $(ELF)
	@test -n "$(PS5_HOST)" || { echo "PS5_HOST is not set: copy .env.example to .env and edit it"; exit 1; }
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)

# Deploy, then run the tests that need the real console.
console-test: deploy
	$(MAKE) -C ../probes
	PS5_HOST=$(PS5_HOST) ./test_console.py

clean:
	rm -rf build $(ELF) $(HOST)

.PHONY: all host test deploy console-test clean
