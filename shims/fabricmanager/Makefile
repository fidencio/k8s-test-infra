# Copyright 2026 NVIDIA CORPORATION
# SPDX-License-Identifier: Apache-2.0

CC     ?= gcc
CFLAGS ?= -O2 -Wall

.PHONY: all clean

all: nv-fabricmanager libnvfm.so.1

nv-fabricmanager: nv-fabricmanager.c fabric.h
	$(CC) $(CFLAGS) -o $@ $<

# Only the calls of the real library are visible, as a client resolves them
# by name.
libnvfm.so.1: libnvfm.c fabric.h nvfm.h
	$(CC) $(CFLAGS) -fPIC -fvisibility=hidden -shared -Wl,-soname,$@ -o $@ $<

clean:
	rm -f nv-fabricmanager libnvfm.so.1
