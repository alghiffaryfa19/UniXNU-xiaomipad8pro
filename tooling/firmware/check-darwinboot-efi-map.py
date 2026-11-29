#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-test the patched DarwinBoot tree passed as argv[1] and decode its synthetic ioreg data."""
import ctypes
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TREE = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(ROOT / 'tooling/adt'))
import boot_args as ba

src = (TREE / 'DarwinBootPkg/Driver/DarwinBoot.c').read_text()
adt = src[src.index('STATIC\nBOOLEAN\nAdtNode'):src.index('STATIC\nBOOLEAN\nValidTrustCaches')]
start = src.index('  for (Attempt = 0;', src.index('Exiting boot services.'))
ebs = src[start:src.index('\nFail:', start)]

# Reuse the existing host harness for the loader's ADT walker.
adt_test = (TREE / 'Test/test-extra-ram-adt.py').read_text()
ns = {'__file__': str(TREE / 'Test/test-extra-ram-adt.py')}
exec(adt_test[:adt_test.index('with tempfile.TemporaryDirectory() as tmp:')], ns)
pre = ns['pre'].replace('#define DARWIN_EFI_AUDIT_NAME "piano-efi-map-audit"\n', '').replace(
    '#define DARWIN_EFI_AUDIT_BYTES 32768U\n', ''
)

firmware = pre + r'''
#include <assert.h>
#include <setjmp.h>

typedef void VOID;
typedef struct {
  UINT32 Type;
  UINT64 PhysicalStart;
  UINT64 VirtualStart;
  UINT64 NumberOfPages;
  UINT64 Attribute;
} EFI_MEMORY_DESCRIPTOR;
enum { EfiRuntimeServicesCode = 5, EfiRuntimeServicesData = 6, EfiConventionalMemory = 7 };
#define EFI_MEMORY_WB 8ULL
#define EFI_MEMORY_RUNTIME (1ULL << 63)
#define EFI_MEMORY_DESCRIPTOR_VERSION 1
#define EFI_PAGE_SIZE 4096
#define MAX_UINT64 UINT64_MAX
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define CopyMem memcpy
#include "EfiMapAudit.h"
''' + adt + r'''

long long slot(const UINT8 *p, UINTN n, const char *args) {
  UINTN off = 0, r = MAX_UINTN, t = MAX_UINTN, a = MAX_UINTN, pol = MAX_UINTN, x = MAX_UINTN, e = MAX_UINTN;
  UINT64 w = 0;
  BOOLEAN kp = FALSE;
  if (!AdtNode(p, n, &off, 0, 3, &r, &t, &a, &pol, &w, &kp, &x, DarwinEfiAuditRequested(args) ? &e : NULL)
      || off != n) { return -2; }
  return e == MAX_UINTN ? -1 : (long long)e;
}

typedef int EFI_STATUS;
#define EFI_INVALID_PARAMETER 2
#define EFI_ABORTED 21
#define EFI_ERROR(s) ((s) != 0)
#define mImage 0
#define CpuDeadLoop() assert(0)
static jmp_buf entered;
static UINT8 *destination;
static unsigned calls, mode;
static const EFI_MEMORY_DESCRIPTOR map[] = {
  { 7, 0xe3900000, 0, 256, 8 },               // clean slab, second half arrives first
  { 7, 0xe3800000, 0, 256, 8 },
  { 5, 0xe3a00000, 0, 512, 8 },               // runtime code without EFI_MEMORY_RUNTIME
  { 7, 0xbda00000, 0, 512, EFI_MEMORY_RUNTIME }, // runtime attribute without runtime type
  { 4, 0xbdc00000, 0, 256, 8 },               // duplicate half leaves a gap
  { 4, 0xbdc00000, 0, 256, 8 },
  { 7, 0xa7600000, 0, 1, 8 },
  { 6, 0xa7601000, 0, 1, EFI_MEMORY_RUNTIME | 8 },
  { 7, 0xa7602000, 0, 510, 8 },
  { 0, 0x100000000, 0, 256, 0 },              // a descriptor outside any candidate
  { 0, 0xa7800000, 0, 512, 1 },              // full but neither conventional nor WB
  { 0, 0xa8000000, 0, 512, 0x100f },          // format 2: a reserved, WB Kernel-area slab
  { 5, 0xd6400000, 0, 16, EFI_MEMORY_RUNTIME | 8 }, // format 2: runtime code in the DXE tail
};
enum { STRIDE = 56 };

static EFI_STATUS getMap(UINTN *size, EFI_MEMORY_DESCRIPTOR *out, UINTN *key, UINTN *stride, UINT32 *version) {
  assert(*size >= sizeof(map) / sizeof(*map) * STRIDE);
  *stride = STRIDE;
  *key = 0x50 + calls;
  *version = mode == 1 ? 2 : 1;
  *size = (calls == 0 ? 1 : sizeof(map) / sizeof(*map)) * STRIDE;
  for (UINTN i = 0; i < *size / STRIDE; ++i) {
    EFI_MEMORY_DESCRIPTOR desc = map[i];
    if (calls == 0) desc = (EFI_MEMORY_DESCRIPTOR){ 0, 0x1000, 0, 1, 0 };
    if (mode == 2) desc.NumberOfPages = UINT64_MAX;
    memset((UINT8 *)out + i * STRIDE, 0xab, STRIDE);
    memcpy((UINT8 *)out + i * STRIDE, &desc, sizeof(desc));
  }
  return 0;
}

static EFI_STATUS exitBootServices(int handle, UINTN key) {
  assert(handle == mImage && key == 0x50 + calls && calls < 2);
  for (unsigned i = 0; i < DARWIN_EFI_AUDIT_BYTES; ++i) assert(destination[i] == 0);
  return calls++ == 0 ? EFI_INVALID_PARAMETER : 0;
}

static struct {
  EFI_STATUS (*GetMemoryMap)(UINTN *, EFI_MEMORY_DESCRIPTOR *, UINTN *, UINTN *, UINT32 *);
  EFI_STATUS (*ExitBootServices)(int, UINTN);
} services = { getMap, exitBootServices }, *gBS = &services;

// firmware/patches/darwinboot/0005 (stage 3) inside the same loop: off here (no placeholder), or the fail-closed case (extraMode 1:
// stage 3 on this map, whose duplicate descriptor makes it malformed, so no record and the plain DarwinEnter).
typedef intptr_t INTN;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
static unsigned extraMode, dmaReads;
static UINT8 extraSlot[DARWIN_EXTRA_RAM_PROP_BYTES];
static INTN ExtraRamInheritedDma(UINT64 *dma, INTN count, int mayMap, int final) {
  (void)dma;
  assert(extraMode && !mayMap && final);
  dmaReads++;
  return count;
}
static void DarwinEnterExtra(UINT64 args, UINT64 entry, UINT64 base, UINT64 window, UINT64 video, UINT64 bytes, UINT64 records,
                             UINT64 count) {
  (void)args; (void)entry; (void)base; (void)window; (void)video; (void)bytes; (void)records; (void)count;
  assert(0);
}

static void DarwinEnter(UINT64 args, UINT64 entry, UINT64 base, UINT64 window, UINT64 video, UINT64 bytes) {
  assert(calls == 2 && args == 11 && entry == 12 && base == 14 && window == 15);
  assert(video == 0xa77ff000 && bytes == 4096);
  longjmp(entered, 1);
}

static EFI_STATUS boot(UINTN TreeAddress, UINTN AuditOffset) {
  EFI_MEMORY_DESCRIPTOR buffer[32];
  EFI_MEMORY_DESCRIPTOR *Map = buffer;
  UINTN Capacity = sizeof(buffer), MapSize, Key, Stride, Attempt;
  UINT32 Version;
  EFI_STATUS Status;
  UINT64 ArgsAddress = 11, Address = 14, WindowSize = 15;
  UINT64 Video[] = {0xa77ff000, 0, 4096, 0, 1};
  struct { UINT64 Base, Entry; } Kernel = {22, 20};
  DARWIN_EXTRA_RUN ExtraRuns[DARWIN_EXTRA_RAM_MAX_RUNS];
  UINT64 ExtraDma[2 * DARWIN_EXTRA_RAM_MAX_DMA];
  UINTN ExtraOffset = extraMode ? (UINTN)(extraSlot - (UINT8 *)TreeAddress) : MAX_UINTN, ExtraCount = 0;
  UINTN ExtraStage = extraMode ? 3 : 0;
  INTN ExtraDmaCount = 0;
  memset(extraSlot, 0xee, sizeof extraSlot);
''' + ebs + r'''
Fail:
  assert(0);
  return EFI_ABORTED;
}

void run(UINT8 *tree, UINTN size, const char *args, unsigned testMode) {
  const long long off = slot(tree, size, args);
  mode = testMode;
  calls = 0;
  assert(size >= DARWIN_EFI_AUDIT_BYTES && off != -2);
  destination = tree + size - DARWIN_EFI_AUDIT_BYTES;
  if (setjmp(entered) == 0) {
    boot((UINTN)tree, off < 0 ? MAX_UINTN : (UINTN)off);
    assert(0);
  }
}

// Stage 3 on the synthetic map: the post-ExitBootServices pass runs once, after the successful call, and (the map is malformed)
// writes an all-zero placeholder and takes the plain DarwinEnter. Returns the DMA reads, -1 when the slot was not rewritten.
int runExtra(UINT8 *tree, UINTN size, const char *args) {
  extraMode = 1;
  dmaReads = 0;
  run(tree, size, args, 0);
  extraMode = 0;
  for (unsigned i = 0; i < sizeof extraSlot; ++i) { if (extraSlot[i]) { return -1; } }
  return (int)dmaReads;
}

void capacity(UINT8 *out) {
  DarwinEfiAuditRecord(out, NULL, STRIDE * 1200, STRIDE, 1, 0x51, 2, 0, 0);
}
'''

with tempfile.TemporaryDirectory(prefix='darwinboot-efi-audit-') as directory:
    tmp = Path(directory)
    c = tmp / 'audit.c'
    c.write_text(firmware)
    libpath = tmp / 'audit.so'
    subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC',
                    '-I', str(TREE / 'DarwinBootPkg/Driver'), str(c), '-o', str(libpath)], check=True)
    lib = ctypes.CDLL(str(libpath))
    lib.slot.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p)
    lib.slot.restype = ctypes.c_longlong
    lib.run.argtypes = (*lib.slot.argtypes, ctypes.c_uint)
    lib.run.restype = None
    lib.capacity.argtypes = (ctypes.c_void_p,)
    lib.capacity.restype = None
    prop, node = ns['prop'], ns['node']
    name = ba.EFI_MAP_AUDIT
    enabled, disabled = f'{name}=1', f'{name}=0'
    base, tail = ba.fit([enabled, 'piano-usb=2'], 'ram', force=True)
    assert base == [enabled, 'piano-boot-args=ram'] and tail == ['piano-usb=2']
    empty = bytes(ba.EFI_MAP_AUDIT_BYTES)
    chosen = lambda *p: node([prop('name', b'chosen\0'), *p])
    root = lambda *n: node([prop('name', b'device-tree\0')], n)
    plain = root(chosen())
    staged = ba.with_efi_map_audit_slot(plain)
    assert ba.with_efi_map_audit_slot(staged) == staged
    assert staged == root(chosen(prop(name, empty)))

    def slot(tree, args=enabled):
        return lib.slot(ctypes.create_string_buffer(tree), len(tree), args.encode())

    assert slot(staged) == len(staged) - len(empty)
    assert slot(plain) == -1
    for args in ('', disabled, name, f'x{enabled}', f'{name}=10', f'{enabled} {disabled}'):
        assert slot(staged, args) == -1, args
    assert slot(staged, f'{disabled}\t{enabled}') > 0
    assert slot(root(chosen(prop(name, bytes(12))))) == 0
    assert slot(root(chosen(prop(name, empty), prop(name, empty)))) == 0
    assert slot(root(chosen(prop(name, b'\x01' + empty[1:])))) == 0
    assert slot(root(chosen(), node([prop('name', b'cpus\0'), prop(name, empty)]))) == -1

    def read(record):
        prop_line = f'    |   "{name}" = <{record.hex()}>\n' if record is not None else ''
        return subprocess.run([sys.executable, str(ROOT / 'tooling/adt/read-efi-map-audit.py')],
                              input=prop_line.encode(), capture_output=True)

    def capture(args=enabled, mode=0):
        tree = ctypes.create_string_buffer(staged)
        lib.run(tree, len(staged), args.encode(), mode)
        return tree.raw[len(staged) - len(empty):len(staged)]

    record = capture()
    lib.runExtra.argtypes = lib.slot.argtypes
    lib.runExtra.restype = ctypes.c_int
    assert lib.runExtra(ctypes.create_string_buffer(staged), len(staged), enabled.encode()) == 1
    assert capture() == record                  # the recorder's slot is the same with stage 3 in the loop
    print('PASS: 0005 stage 3 runs once after the successful ExitBootServices; a malformed final map publishes nothing')
    result = read(record)
    assert result.returncode == 0, result.stderr
    lines = result.stdout.decode().splitlines()
    assert lines[0] == 'EFI_MAP status=complete attempt=2 key=0x51 map_bytes=728 stride=56 version=1 descriptors=13 slabs=472'
    assert record[:8] == b'PIEFAUD2'
    assert sum(line.startswith('EFI_DESC ') for line in lines) == 13
    assert sum(line.startswith('SLAB ') for line in lines) == 472
    assert 'EFI_DESC index=9 type=0 base=0x100000000 pages=0x100 attr=0x0000000000000000' in lines
    positive = (
        'SLAB range=CMA base=0xe3800000 end=0xe3a00000 efi=non-runtime '
        'runtime_type=0 runtime_attr=0 gap=0 overlap=0 conventional=1 wb=1 gop_overlap=0',
        'SLAB range=FD base=0xa7600000 end=0xa7800000 efi=runtime '
        'runtime_type=1 runtime_attr=1 gap=0 overlap=0 conventional=0 wb=1 gop_overlap=1',
        'SLAB range=KERNEL base=0xa8000000 end=0xa8200000 efi=non-runtime '
        'runtime_type=0 runtime_attr=0 gap=0 overlap=0 conventional=0 wb=1 gop_overlap=0',
        'SLAB range=DXETAIL base=0xd6400000 end=0xd6600000 efi=runtime '
        'runtime_type=1 runtime_attr=1 gap=1 overlap=0 conventional=0 wb=0 gop_overlap=0',
    )
    for line in positive:
        assert line in lines
        print(f'SYNTHETIC {line}')
    assert 'SLAB range=FD base=0xa7800000 end=0xa7a00000 efi=non-runtime runtime_type=0 runtime_attr=0 gap=0 overlap=0 conventional=0 wb=0 gop_overlap=0' in lines
    assert any('base=0xe3a00000 end=0xe3c00000 efi=runtime runtime_type=1 runtime_attr=0' in line for line in lines)
    assert any('base=0xbda00000 end=0xbdc00000 efi=runtime runtime_type=0 runtime_attr=1' in line for line in lines)
    assert any('base=0xbdc00000 end=0xbde00000 efi=unknown runtime_type=0 runtime_attr=0 gap=1 overlap=1' in line for line in lines)
    assert 'SUMMARY range=CMA slabs=128 non_runtime=1 runtime=1 unknown=126 gop_overlap=0' in lines
    assert 'SUMMARY range=DXE slabs=186 non_runtime=0 runtime=1 unknown=185 gop_overlap=0' in lines
    assert 'OWNER kind=secure-world state=unknown' in lines and 'OWNER kind=vm state=unknown' in lines
    assert any(line.startswith('SLAB range=DXE base=0xd4c00000 end=0xd4e00000 ') for line in lines)
    assert not any(line.startswith('SLAB range=DXE base=0xd4e00000 ') for line in lines)
    # Format 2 keeps format 1's slab order and appends the two S4 ranges.
    order = [line.split()[1] for line in lines if line.startswith('SUMMARY ')]
    assert order == ['range=CMA', 'range=DXE', 'range=FD', 'range=KERNEL', 'range=DXETAIL'], order
    assert 'SUMMARY range=KERNEL slabs=128 non_runtime=1 runtime=0 unknown=127 gop_overlap=0' in lines
    assert 'SUMMARY range=DXETAIL slabs=22 non_runtime=0 runtime=1 unknown=21 gop_overlap=0' in lines
    assert any(line.startswith('SLAB range=DXETAIL base=0xd5200000 end=0xd5400000 ') for line in lines)
    assert any(line.startswith('SLAB range=DXETAIL base=0xd7c00000 end=0xd7e00000 ') for line in lines)
    assert not any(' base=0xd7e00000 ' in line or ' base=0xd5000000 ' in line or ' base=0xb8000000 ' in line
                   for line in lines if line.startswith('SLAB '))
    first = [line.split()[2] for line in lines if line.startswith('SLAB ')]
    assert first[321] == 'base=0xa7e00000' and first[322] == 'base=0xa8000000' and first[-1] == 'base=0xd7c00000'

    # A format 1 record (11-26/27 captures) still decodes with its 322 slabs and no S4 rows.
    v1 = bytearray(len(empty))
    struct.pack_into('<8sIIQQQIIQQ', v1, 0, b'PIEFAUD1', 1, 1, 0x7, 56, 56, 1, 322, 0, 0)
    struct.pack_into('<IQQQ', v1, 64, 7, 0xe3800000, 512, 8)
    result = read(bytes(v1))
    assert result.returncode == 0, result.stderr
    v1_lines = result.stdout.decode().splitlines()
    assert v1_lines[0] == 'EFI_MAP status=complete attempt=1 key=0x7 map_bytes=56 stride=56 version=1 descriptors=1 slabs=322'
    assert sum(line.startswith('SLAB ') for line in v1_lines) == 322
    assert not any('range=KERNEL' in line or 'range=DXETAIL' in line for line in v1_lines)
    struct.pack_into('<I', v1, 44, 472)
    assert read(bytes(v1)).stderr.startswith(b'EFI_MAP status=invalid reason=metadata')
    v2_as_v1 = bytearray(record)
    v2_as_v1[:8] = b'PIEFAUD1'
    assert read(bytes(v2_as_v1)).stderr.startswith(b'EFI_MAP status=invalid reason=metadata')

    capacity = ctypes.create_string_buffer(len(empty))
    lib.capacity(capacity)
    corrupt = bytearray(record)
    struct.pack_into('<Q', corrupt, 24, 56 * 65536)
    assert capture(disabled) == empty
    for data, status in ((None, 'not-recorded reason=absent'), (empty, 'not-recorded reason=blank-slot'),
                         (capture(mode=1), 'invalid-map'), (capacity.raw, 'capacity'),
                         (capture(mode=2), 'invalid-descriptor'), (bytes(corrupt), 'invalid reason=extent')):
        result = read(data)
        assert result.returncode != 0 and not result.stdout and result.stderr.startswith(f'EFI_MAP status={status}'.encode())
print('PASS: missing and disabled slots, EBS retry, full map and 472 slabs (format 2; format 1 still decoded), GOP overlap, '
      'invalid/capacity states and known-positive rows')
