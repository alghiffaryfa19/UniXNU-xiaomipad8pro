#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Native make flags from the maintainer's k27-tree overlay. See UPSTREAM.
set -euo pipefail

mode=$1
xnu=$2
root=$3
fakeroot=$4
kdk=$5
layout=$6
platform=$root/platform
obj=$root/obj
dt=$platform/ArmDTPlatform/libArmDTPlatform.a
cpu=$platform/ArmCpu/libArmCpu.a

export KERNEL_SDKROOT=$fakeroot
export XNU_AVAILABILITY_PL=$fakeroot/usr/local/libexec/availability.pl
export CCC_OVERRIDE_OPTIONS='+-Wno-error=missing-designated-field-initializers'
ld="-B$root/linker -Wl,-no_fixup_chains -Wl,-threaded_starts_section"
ld+=" -L$fakeroot/usr/local/lib/kernel -lfirehose_kernel -Wl,-force_load,$dt -Wl,-force_load,$cpu"
archives=
if [ "$mode" = link ]; then archives="$dt $cpu"; fi
owner="-DXNU_NATIVE_RAM_BLOCK=1 -DXNU_OWNER_DATA_MOUNT=1 -DXNU_OWNER_CACHE_MOUNT=1 -DXNU_OWNER_UNION_SYSTEMOS=1 -DXNU_OWNER_BOOT_MANIFEST=1 -DXNU_OWNER_CACHE_STARTUP=1"
warnings="-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding"
cflags="$warnings -DXNU_VM_GUEST=0 -DXNU_NATIVE_CS_HASH_CACHE=1 $owner -DXNU_ARM_DT_PLATFORM=1 -DXNU_ARMCPU=1 -DXNU_NATIVE_PAN=1 -DXNU_SOURCE_CORECRYPTO14=0 -DXNU_NATIVE_TRUST_CACHE=1"
segments=$(bash "$layout")
make -C "$xnu" build SDKROOT=iphoneos ARCH_CONFIGS=ARM64 MACHINE_CONFIGS=BCM2837 KERNEL_CONFIGS=DEVELOPMENT \
  ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY \
  ARM64_LINK_ADDR=0xfffffff007004000 ARM64_PLKSEG_ADDR=0xfffffff004004000 \
  DEPLOYMENT_TARGET_FLAGS="-miphoneos-version-min=26.0 -DXNU_TARGET_OS_OSX" \
  DEPLOYMENT_LINKER_FLAGS="-Wl,-ios_version_min,26.0" \
  RC_DARWIN_KERNEL_VERSION=27.0.0 RC_ProjectSourceVersion=12377.121.6 \
  BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 MAKEJOBS=-j"${JOBS:-10}" \
  KDKROOT="$kdk" CFLAGS_EXTRA="$cflags" LD_KERNEL_ARCHIVES="$ld" XNU_EXTERNAL_KERNEL_ARCHIVES="$archives" \
  "pe_init.o_CFLAGS_ADD=-DXNU_DT_PANIC_REGION=1" "start.o_SFLAGS_ADD=-DXNU_NATIVE_ARCH_TIMER=1" \
  "copyio.o_CFLAGS_ADD=-march=armv8.1-a" "pcb.o_CFLAGS_ADD=-march=armv8.1-a" "platform_tests.o_CFLAGS_ADD=-march=armv8.1-a" \
  XNU_KC_SEGADDRS="$segments" OBJROOT="$obj" SYMROOT="$root/sym" DSTROOT="$root/dst"
