# piano-top - build the CLI for the tablet (arm64) and run its host tests on this Mac.
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
OUT ?= ../../../out/piano-top
CFLAGS += -std=c11 -Wall -Wextra -Werror
MACOS_MIN = 13.0

.PHONY: all test clean

all: $(OUT)/piano-top-arm64 $(OUT)/piano-top

# the tablet's binary (the staged unit builds the same way)
$(OUT)/piano-top-arm64: piano-top.c monitor_parse.h tests/fixtures
	mkdir -p "$(OUT)"
	$(CC) $(CFLAGS) -O2 -arch arm64 -mmacosx-version-min=$(MACOS_MIN) \
		-framework CoreFoundation -framework IOKit piano-top.c -o "$@"

# the host binary for the tests (this Mac's arch)
$(OUT)/piano-top: piano-top.c monitor_parse.h tests/fixtures
	mkdir -p "$(OUT)"
	$(CC) $(CFLAGS) -O2 -D_DARWIN_C_SOURCE \
		-framework CoreFoundation -framework IOKit piano-top.c -o "$@"

test: all
	"$(OUT)/piano-top" --selftest --fixtures tests/fixtures
	@echo "--- --ireg over the captured dump (the debug path) ---"
	"$(OUT)/piano-top" --once --json --ireg tests/fixtures/ireg-s1.txt | python3 -m json.tool > /dev/null && echo "ireg json: valid"
	@echo "--- --once on this Mac (its own battery; the sysctls are the tablet's) ---"
	"$(OUT)/piano-top" --once --json | python3 -m json.tool > /dev/null && echo "json: valid"

clean:
	rm -rf "$(OUT)"
