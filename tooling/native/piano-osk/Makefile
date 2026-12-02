CC = xcrun clang
CFLAGS = -O2 -Wall -Wextra -Werror
OUT = ../../../out/piano-osk

.PHONY: all test
all: $(OUT)/piano-osk-watch

# The same build as configs/userland.toml's unit (tooling/userland/stage.py runs tooling/native/piano-osk/build.sh),
# so the host make and the staged file share one path: thin arm64, AppKit for the floating button, signed ad hoc with
# piano-osk-watch.entitlements (com.apple.private.SkyLight.accessibility.ui) whose CDHash the trust cache carries.
$(OUT)/piano-osk-watch: piano-osk-watch.m OskPolicy.h piano-osk-watch.entitlements build.sh
	bash build.sh $(OUT)

test: all
	bash tests/run-osk-host.sh
