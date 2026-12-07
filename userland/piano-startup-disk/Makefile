# SPDX-License-Identifier: BSD-2-Clause-Patent
OUT ?= ../../out/switch-apple-ui/startup-disk
SCRATCH = $(abspath $(OUT))/swift
APP = $(OUT)/Piano Startup Disk.app
BOOTFLAG = ../../tooling/switch/bootflag.sh
ICONS = PianoStartupDisk_PianoStartupDisk.bundle

.PHONY: app test preview
app:
	swift build --scratch-path "$(SCRATCH)" -c release
	mkdir -p "$(APP)/Contents/MacOS" "$(APP)/Contents/Resources"
	install -m 755 "$(SCRATCH)/release/PianoStartupDisk" "$(APP)/Contents/MacOS/PianoStartupDisk"
	install -m 644 "$(BOOTFLAG)" "$(APP)/Contents/Resources/bootflag.sh"
	ditto "$(SCRATCH)/release/$(ICONS)" "$(APP)/Contents/Resources/$(ICONS)"
	install -m 644 Info.plist "$(APP)/Contents/Info.plist"
	codesign --force --sign - "$(APP)"

test:
	swift test --scratch-path "$(SCRATCH)"

preview: app
	test -n "$(DEST)"
	mkdir -p "$(DEST)"
	"$(APP)/Contents/MacOS/PianoStartupDisk" --preview "$(DEST)/macos-startup-disk.png"
	swift verify-preview.swift "$(DEST)/macos-startup-disk.png"
