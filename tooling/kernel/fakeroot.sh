# SPDX-License-Identifier: GPL-2.0-or-later
# Shared Apple OSS fakeroot recipe. The source checkouts and products belong to WORK.
# See tooling/kernel/UPSTREAM for the source and applicable notices.
stage_apple_fakeroot() {
  printf "%s\n" "== fakeroot (Apple OSS headers, libfirehose_kernel from source)"
  local FR=$1 S=$WORK/src T=$2 KDKROOT_DIR=$3
  if [ -f "$FR/usr/local/lib/kernel/libfirehose_kernel.a" ]; then echo "fakeroot is there"; return 0; fi
  mkdir -p "$S" "$FR/usr/local/include/os" "$FR/AppleInternal" \
    "$FR/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform"
  make -C "$S/AvailabilityVersions" install -j"$JOBS" OBJROOT="$WORK/build/availability" SYMROOT="$WORK/build/availability" \
    DSTROOT="$FR" > "$WORK/availability.log" 2>&1 || { tail -20 "$WORK/availability.log"; exit 1; }
  cp -R "$S/libplatform/include/." "$FR/usr/local/include/"
  cp -R "$S/libplatform/private/." "$FR/usr/local/include/"
  cp -R "$S/libplatform/private/platform/." "$FR/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform/"
  local h
  for h in "$S"/libdispatch/os/*.h; do
    unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI \
      -o "$FR/usr/local/include/os/$(basename "$h")" "$h" || [ $? -eq 1 ]
  done
  # Install XNU headers with the same SDK and board configuration as the native build.
  KERNEL_SDKROOT=$FR XNU_AVAILABILITY_PL=$FR/usr/local/libexec/availability.pl make -C "$T" installhdrs SDKROOT=macosx ARCH_CONFIGS=ARM64 MACHINE_CONFIGS=BCM2837 KERNEL_CONFIGS=DEVELOPMENT \
    RC_DARWIN_KERNEL_VERSION=27.0.0 RC_ProjectSourceVersion=12377.121.6 MAKEJOBS=-j"$JOBS" \
    OBJROOT="$WORK/build/k27-hdr-obj" SYMROOT="$WORK/build/k27-hdr-sym" DSTROOT="$FR" \
    ${KDKROOT_DIR:+KDKROOT=$KDKROOT_DIR} \
    > "$WORK/installhdrs.log" 2>&1 || { tail -30 "$WORK/installhdrs.log"; exit 1; }
  touch "$FR/.k27-headers"
  # libfirehose_kernel: UniXNU scripts/build-firehose.sh's macOS path (the libfirehose_kernel target of libdispatch's project, its
  # xcconfig pointed at the fakeroot), arm64e as the kernel links it
  python3 - "$S/libdispatch/xcodeconfig/libfirehose_kernel.xcconfig" <<'PY'
import sys
from pathlib import Path
p = Path(sys.argv[1]); s = p.read_text()
s = s.replace('$(SDKROOT)/System/Library/Frameworks/Kernel.framework', '$(FAKEROOT_DIR)/System/Library/Frameworks/Kernel.framework')
s = s.replace('$(SDKROOT)/usr/local/include', '$(FAKEROOT_DIR)/usr/local/include')
lines = s.splitlines()
for i, line in enumerate(lines):
    if line.startswith('HEADER_SEARCH_PATHS =') and '$(SDKROOT)/usr/include' not in line:
        lines[i] += ' $(SDKROOT)/usr/include $(FAKEROOT_DIR)/usr/local/include $(XNU_SRC)/EXTERNAL_HEADERS'
p.write_text('\n'.join(lines) + '\n')
PY
  xcodebuild install -project "$S/libdispatch/libdispatch.xcodeproj" -target libfirehose_kernel -configuration Release -sdk iphoneos \
    -jobs "$JOBS" ARCHS=arm64e VALID_ARCHS=arm64e ONLY_ACTIVE_ARCH=NO IPHONEOS_DEPLOYMENT_TARGET=26.0 CODE_SIGNING_ALLOWED=NO \
    GCC_TREAT_WARNINGS_AS_ERRORS=NO OBJROOT="$WORK/build/firehose/obj" SYMROOT="$WORK/build/firehose/sym" DSTROOT="$FR" \
    FAKEROOT_DIR="$FR" XNU_SRC="$T" > "$WORK/firehose.log" 2>&1 || { tail -30 "$WORK/firehose.log"; exit 1; }
  if [ -f "$FR/usr/local/lib/kernel/liblibfirehose_kernel.a" ]; then
    cp "$FR/usr/local/lib/kernel/liblibfirehose_kernel.a" "$FR/usr/local/lib/kernel/libfirehose_kernel.a"
  fi
  lipo -info "$FR/usr/local/lib/kernel/libfirehose_kernel.a"
  shasum -a 256 "$FR/usr/local/lib/kernel/libfirehose_kernel.a"
}
