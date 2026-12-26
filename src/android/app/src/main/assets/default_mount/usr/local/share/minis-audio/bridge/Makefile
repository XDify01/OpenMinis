# Builds minis-audio-bridge and minis-audio-tool inside the sandbox
# (minis-audio setup).
# SPDX-License-Identifier: GPL-3.0-or-later
CC ?= gcc
PREFIX ?= /usr/local
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
PW_CFLAGS := $(shell pkg-config --cflags libpipewire-0.3)
PW_LIBS := $(shell pkg-config --libs libpipewire-0.3)

all: minis-audio-bridge minis-audio-tool

minis-audio-bridge: minis-audio-bridge.c minis_audio_proto.h mau_ring.h
	$(CC) $(CFLAGS) $(PW_CFLAGS) -o $@ minis-audio-bridge.c $(PW_LIBS) -lm

minis-audio-tool: minis-audio-tool.c
	$(CC) $(CFLAGS) -o $@ minis-audio-tool.c -lm

install: minis-audio-bridge minis-audio-tool
	install -Dm755 minis-audio-bridge $(DESTDIR)$(PREFIX)/bin/minis-audio-bridge
	install -Dm755 minis-audio-tool $(DESTDIR)$(PREFIX)/bin/minis-audio-tool

clean:
	rm -f minis-audio-bridge minis-audio-tool

.PHONY: all install clean
