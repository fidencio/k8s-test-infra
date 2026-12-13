# Copyright 2026 NVIDIA CORPORATION
# SPDX-License-Identifier: Apache-2.0

CC     ?= gcc
CFLAGS ?= -O2 -Wall

.PHONY: all clean

all: nvlsm

nvlsm: nvlsm.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f nvlsm
