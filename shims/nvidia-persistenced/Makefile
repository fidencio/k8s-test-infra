# Copyright 2026 NVIDIA CORPORATION
# SPDX-License-Identifier: Apache-2.0

CC     ?= gcc
CFLAGS ?= -O2 -Wall

.PHONY: all clean

all: nvidia-persistenced

nvidia-persistenced: nvidia-persistenced.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f nvidia-persistenced
