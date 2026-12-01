# SPDX-License-Identifier: BSD-2-Clause-Patent
OUT ?= ../../out/switch-apple-ui/bootmenu
CLANG ?= clang
LLVM_OBJDUMP ?= $(shell command -v llvm-objdump 2>/dev/null || xcrun --find llvm-objdump 2>/dev/null || printf '%s\n' llvm-objdump)
WARN = -Wall -Wextra -Werror
FREESTANDING = -std=c11 $(WARN) -pedantic -ffreestanding -fno-builtin
SANITIZE = -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all
AARCH64 = --target=aarch64-unknown-windows-msvc -mgeneral-regs-only -mno-implicit-float
MOCK = -Itest/uefi
MOCK_HEADERS = $(wildcard test/uefi/*.h test/uefi/*/*.h)
GLUE_HEADERS = uefi_picker_glue.h apple_picker.h $(MOCK_HEADERS)
DISK_HEADERS = uefi_picker_disk_detect.h $(MOCK_HEADERS)
POGO_HEADERS = pogo_uefi_kb.h apple_picker.h test/uefi/Uefi.h
SM8750_HEADERS = pogo_sm8750_backend.h $(POGO_HEADERS)
PLATFORM_HEADERS = pogo_uefi_platform.h $(SM8750_HEADERS) $(MOCK_HEADERS)
TOOLS_HEADERS = piano_tools_logic.h ../selector/bootflag.h ../selector/bootguard_sdam.h
RECORD_HEADERS = uefi_picker_record.h apple_picker.h
UEFI_SOURCES = apple_picker.c uefi_picker_disk_detect.c uefi_picker_glue.c pogo_uefi_kb.c pogo_sm8750_backend.c pogo_uefi_platform.c piano_tools_logic.c uefi_picker_record.c
AARCH64_OBJECTS = $(UEFI_SOURCES:%.c=$(OUT)/%-aarch64.o)
OBJECTS = $(UEFI_SOURCES:%.c=$(OUT)/%.o) $(AARCH64_OBJECTS)
SRC = apple_picker.c host_preview.c
HEADERS = apple_picker.h picker_font.h picker_sprites.h

ifneq ($(PRIVATE_SPRITE_DIR),)
CPPFLAGS += -DPICKER_PRIVATE_SPRITES -I"$(PRIVATE_SPRITE_DIR)"
HEADERS += $(PRIVATE_SPRITE_DIR)/picker_private_sprites.h
else
PREVIEW_CHECK = --neutral-exact
endif

.DEFAULT_GOAL := test
.PHONY: all clean test previews check-aarch64
all: $(OBJECTS) $(OUT)/host-preview $(OUT)/uefi-picker-test $(OUT)/pogo-uefi-kb-test $(OUT)/pogo-sm8750-test $(OUT)/pogo-uefi-platform-test $(OUT)/piano-tools-test

clean:
	rm -f $(OBJECTS) "$(OUT)/host-preview" "$(OUT)/host-preview-sanitized" \
	  "$(OUT)/uefi-picker-test" "$(OUT)/pogo-uefi-kb-test" "$(OUT)/pogo-sm8750-test" \
	  "$(OUT)/pogo-uefi-platform-test" "$(OUT)/piano-tools-test"

test: all $(OUT)/host-preview-sanitized check-aarch64
	$(OUT)/host-preview
	$(OUT)/host-preview-sanitized
	$(OUT)/uefi-picker-test
	$(OUT)/pogo-uefi-kb-test
	$(OUT)/pogo-sm8750-test
	$(OUT)/pogo-uefi-platform-test
	$(OUT)/piano-tools-test

# With these features disabled, LLVM prints FP/SIMD instructions as <unknown>.
check-aarch64: $(AARCH64_OBJECTS)
	@for object in $(AARCH64_OBJECTS); do \
	  disassembly=$$("$(LLVM_OBJDUMP)" -d --no-show-raw-insn --mattr=-fp-armv8,-neon,-sve,-sme "$$object") || exit 1; \
	  if ! printf '%s\n' "$$disassembly" | awk ' \
	    /^[[:space:]]*[[:xdigit:]]+:/ { \
	      count++; \
	      if (/<unknown>|[[:space:],{]([bhsdqvzp][0-9]+|fpcr|fpsr|s3_3_c4_c4_[01])([[:space:],.}\[]|$$)/) \
	        { bad = 1; print } \
	    } \
	    END { exit (!count || bad) }'; then \
	    echo "FAIL: $$object contains FP/SIMD or undecoded instructions, or has no code"; exit 1; \
	  fi; \
	done
	@echo "PASS: AArch64 picker and keyboard disassembly uses general registers only"

previews: $(OUT)/host-preview-sanitized
	test -n "$(DEST)"
	mkdir -p "$(DEST)"
	$(OUT)/host-preview-sanitized "$(DEST)"
	python3 verify_previews.py "$(DEST)" $(PREVIEW_CHECK)

$(OUT):
	mkdir -p "$@"

$(OUT)/apple_picker.o: apple_picker.c $(HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/host-preview: $(SRC) $(HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) -std=c11 $(WARN) -O2 $(SRC) -lz -o $@

$(OUT)/host-preview-sanitized: $(SRC) $(HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) -std=c11 $(WARN) $(SANITIZE) $(SRC) -lz -o $@

$(OUT)/uefi_picker_glue.o: uefi_picker_glue.c $(GLUE_HEADERS) $(SM8750_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_disk_detect.o: uefi_picker_disk_detect.c $(DISK_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_uefi_kb.o: pogo_uefi_kb.c $(POGO_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_sm8750_backend.o: pogo_sm8750_backend.c $(SM8750_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_uefi_platform.o: pogo_uefi_platform.c $(PLATFORM_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/piano_tools_logic.o: piano_tools_logic.c $(TOOLS_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_record.o: uefi_picker_record.c $(RECORD_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/apple_picker-aarch64.o: apple_picker.c $(HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_glue-aarch64.o: uefi_picker_glue.c $(GLUE_HEADERS) $(SM8750_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_disk_detect-aarch64.o: uefi_picker_disk_detect.c $(DISK_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_uefi_kb-aarch64.o: pogo_uefi_kb.c $(POGO_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_sm8750_backend-aarch64.o: pogo_sm8750_backend.c $(SM8750_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_uefi_platform-aarch64.o: pogo_uefi_platform.c $(PLATFORM_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/piano_tools_logic-aarch64.o: piano_tools_logic.c $(TOOLS_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_record-aarch64.o: uefi_picker_record.c $(RECORD_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi-picker-test: test/uefi_picker_test.c apple_picker.c uefi_picker_disk_detect.c uefi_picker_glue.c pogo_uefi_kb.c pogo_sm8750_backend.c uefi_picker_record.c $(HEADERS) $(GLUE_HEADERS) $(DISK_HEADERS) $(SM8750_HEADERS) $(RECORD_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/pogo-uefi-kb-test: test/pogo_uefi_kb_test.c pogo_uefi_kb.c apple_picker.c $(POGO_HEADERS) $(HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/pogo-sm8750-test: test/pogo_sm8750_test.c pogo_sm8750_backend.c pogo_uefi_kb.c uefi_picker_glue.c apple_picker.c $(HEADERS) $(GLUE_HEADERS) $(SM8750_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/pogo-uefi-platform-test: test/pogo_uefi_platform_test.c pogo_uefi_platform.c pogo_sm8750_backend.c pogo_uefi_kb.c uefi_picker_glue.c apple_picker.c $(HEADERS) $(PLATFORM_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/piano-tools-test: test/piano_tools_test.c piano_tools_logic.c $(TOOLS_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@
