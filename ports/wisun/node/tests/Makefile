# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# Host unit tests for the Wi-SUN adapter's pure-policy headers.
#
#   make -C ports/wisun/node/tests
#
# These compile against the host C compiler with no SDK, no RTOS and no stubs:
# a header belongs here only if it is a total function of its arguments.

CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -pedantic -O1
BUILD   := build

TESTS := test_net_mon_policy test_net_wisun_cred_policy

.PHONY: all test clean
all: test

test: $(TESTS:%=$(BUILD)/%)
	@set -e; for t in $^; do ./$$t; done

$(BUILD)/%: %.c ../net_mon_policy.h ../net_wisun_cred_policy.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD)
