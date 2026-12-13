# Copyright 2026 NVIDIA CORPORATION
# SPDX-License-Identifier: Apache-2.0

CC     ?= gcc
CFLAGS ?= -O2 -Wall

.PHONY: all clean

all: nv-fabricmanager

nv-fabricmanager: nv-fabricmanager.c fabric.h
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f nv-fabricmanager
