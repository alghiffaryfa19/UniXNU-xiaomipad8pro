CC = xcrun clang
CFLAGS = -O2 -Wall -Wextra -Werror
OUT = ../../../out/piano-osk

.PHONY: all test
all: $(OUT)/piano-osk-watch

# The same flags as configs/userland.toml's unit (tooling/userland/stage.py's cc build).
$(OUT)/piano-osk-watch: piano-osk-watch.m OskPolicy.h
	mkdir -p $(OUT)
	$(CC) -arch arm64 -mmacosx-version-min=14.0 $(CFLAGS) -fobjc-arc piano-osk-watch.m -framework Foundation -framework IOKit -o $@

test: all
	bash tests/run-osk-host.sh
