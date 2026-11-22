CC = xcrun clang
CFLAGS = -O2 -Wall -Wextra -Werror
OUT = ../../../out/piano-micmode

.PHONY: all test
all: $(OUT)/piano-micmode

# arm64, macOS 14+, ad-hoc signed with a fixed identifier (the embedded Info.plist names it; it records nothing, so it needs no
# microphone grant). AVFCapture and libMobileGestalt are resolved at run time (dlopen/dlsym), never linked.
$(OUT)/piano-micmode: piano-micmode.m Info.plist
	mkdir -p $(OUT)
	$(CC) -arch arm64 -mmacosx-version-min=14.0 $(CFLAGS) -fobjc-arc piano-micmode.m -sectcreate __TEXT __info_plist Info.plist \
	    -framework AVFoundation -framework Foundation -o $@
	codesign -f -s - -i com.unixnu.piano-micmode $@

# Host-only: every symbol resolves, a set/readback round trip on a throw-away bundle id restores Standard, usage errors exit 2.
test: all
	sh ./test-micmode.sh $(OUT)/piano-micmode
