# SPDX-License-Identifier: GPL-2.0
# Userspace build of the [2] decision policy (same header as the kernel).
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=gnu11
HDR := ../../../include/linux/pipe_adapt_policy.h

all: test_policy pipesim

test_policy: test_policy.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $<

pipesim: pipesim.c $(HDR)
	$(CC) $(CFLAGS) -o $@ $<

test: test_policy
	./test_policy

clean:
	rm -f test_policy pipesim

.PHONY: all test clean
