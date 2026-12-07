# PianoSensors S6 persist reader

B13's S6 host deliverables are [PersistExt4Ro.h](PersistExt4Ro.h) and
[PersistExt4Verify.h](PersistExt4Verify.h). The runtime preload uses
[PersistExt4Pack.h](PersistExt4Pack.h) with `piano-sensors-persist=1`.
The default `0` uses the RAM addon's pack or the ESP's
`EFI/UniXNU/piano-sensors.pack`. [Hardware qualification gate](../../docs/drivers/sensors.md#fix-image-gate)

## Runtime preload

The exact opt-in reads the GPT partition named `persist` through NativeUfs's
read API and bounds every translated byte range to that partition. It starts
with a valid addon or ESP pack and replaces the registry subtree in memory.
The measurement pass bounds the output to the existing pack limits. The
second pass copies the registry files into one exactly sized output buffer,
adds pack metadata and checks the resulting table with the SSC pack parser.
Temporary memory is bounded by the original and replacement pack buffers,
one UFS sector cache, one reader cache and a fixed traversal stack. Only the
finished pack remains after preload. The service requires an inner registry
file and an outer `sns_reg_version` file. Preload failure blocks DSP attach
when S6 is requested. All SSC callbacks continue to use the in-memory pack.

## Reader contract

Use a `persist_ext4::Reader` with a stable, immutable ext4 partition image
starting at byte zero. Supply the image length and a
`bool readBlocks(const void *ctx, uint64_t offset, size_t len, void *out)`
callback. The callback copies exactly `len` bytes into `out` and reports
failure on a short read. Offsets and lengths are in bytes and can be
unaligned. The reader has one 4 KiB block cache, uses fixed-size local
storage, and performs no allocation, mounting, journal reads or replay,
or filesystem writes. Serialize operations on a reader and obtain fresh
inode handles and directory cursors after reopening it.

`lookup` resolves a canonical absolute path with an explicit byte length.
`read` extracts an exact range of a regular file, including empty ranges
and reads across block boundaries. On error the caller discards the output,
which can contain a partial read. `next` enumerates a directory using a
cursor initialized to zero. Results distinguish missing paths, end of
directory, malformed data, unsupported formats, I/O failures, and bounds
on work. Symlinks and special files are refused by inode mode.

## On-disk subset and bounds

- The primary superblock starts at byte 1024. The reader checks the magic,
  Linux dynamic revision, an ext4 format feature, clean state, block and inode geometry, group counts, and
  descriptor layout. It accepts 1, 2 and 4 KiB blocks and power-of-two
  inode sizes from 128 bytes through one block. The contiguous primary
  group descriptor table uses 32-byte descriptors or 64-byte descriptors
  with the 64-bit feature. Inode tables can reside outside their own
  block group on flexible block group filesystems.
- Images marked as needing recovery, with a pending orphan cleanup, or
  with unsupported incompatibility or read-only compatibility flags are
  refused. This includes alternate descriptor layouts (`meta_bg`),
  bigalloc, encryption, and casefolding. Clean images may carry a journal.
  Inline files use the inode's 60-byte data field and an inode-local
  `system.data` value, which may be empty. Inline directories check the
  parent inode and parse the two regions independently. Xattr entries,
  terminator and local value ranges must fit in the inode. The reader
  follows no external xattr values. Allocation bitmaps are outside the
  read path. [Inline-data layout](https://www.kernel.org/doc/html/latest/filesystems/ext4/inlinedata.html) ·
  [Xattr layout](https://www.kernel.org/doc/html/latest/filesystems/ext4/attributes.html)
- Extent trees use the inode root and up to four external levels. Each
  visited node is checked for magic, depth, capacity, ordering, logical
  ranges inherited from its parent, and physical bounds before binary
  search. No run in a visited node may overlap its ancestor blocks. Sparse holes and
  unwritten extents yield zeros. Without extent mapping, twelve direct
  pointers and the single-, double-, and triple-indirect maps are
  supported. A zero pointer means a hole. Repeated blocks on the selected
  indirection path are refused.
- Directories are scanned using ext4 directory records. For indexed
  directories, enumeration first checks the root and up to one interior
  level. It refuses out-of-range, duplicate, cyclic and missing block
  references. It then scans ordinary leaf records in logical order.
  Lookup compares directory names byte for byte. Record
  lengths are aligned and contained within their blocks. Invalid live
  names, out-of-range inode numbers, directory holes, ambiguous matches,
  and ancestor cycles encountered during lookup are errors. Lookup limits
  are 255 bytes per component, 4096 bytes per path, 32 components, and
  4 MiB scanned per directory.
- Little-endian fields are decoded from bytes. The declared filesystem
  fits the image before block numbers are scaled to byte offsets. The
  primary descriptor span, full inode table, extent runs, and pointer
  blocks fit before use. Every callback span is checked against the
  filesystem or, for the initial superblock, the image. File ranges are
  checked against EOF using subtraction to avoid overflow.
- With `metadata_csum`, the reader verifies CRC32C for the primary
  superblock and the group descriptors, Linux inodes, external extents,
  directory leaves, and htree nodes it reads. It supports UUID-derived and
  stored checksum seeds. With legacy `gdt_csum`, it verifies group descriptors
  using CRC16. Allocation ownership, bitmaps, and unvisited subtrees are
  outside the validation scope. [Linux ext4 checksums](https://www.kernel.org/doc/html/latest/filesystems/ext4/checksums.html),
  [superblock](https://www.kernel.org/doc/html/latest/filesystems/ext4/super.html),
  [group descriptors](https://www.kernel.org/doc/html/latest/filesystems/ext4/group_descr.html),
  [block maps](https://www.kernel.org/doc/html/latest/filesystems/ext4/ifork.html),
  and [directory records](https://www.kernel.org/doc/html/latest/filesystems/ext4/directory.html)
  describe the on-disk layouts.

## Registry equivalence

Call `verifyRegistry(reader, packBytes, packSize)` with an open image and an
in-memory pack. Link the host caller with [SensorsPack.c](SensorsPack.c).
The verifier uses the existing `SSCPACK1` parser and PianoSensors' 4 MiB
pack limit. It walks `/sensors/registry` in the image and maps its descendants
to `/mnt/vendor/persist/sensors/registry` in the pack, including the inner
`registry` tree and outer files such as `sns_reg_version`. Both sides must
contain the same nonempty set of regular-file paths, with identical sizes
and bytes. An empty file is a valid entry. An empty directory contributes
no files, matching how the pack producer derives directories from file
paths. Other pack content, such as vendor configuration and SoC metadata,
is outside the comparison.

The verifier checks for malformed packs, missing or extra files, repeated
matched paths, directory cycles and read errors. It compares in 4 KiB chunks
and bounds traversal to 8192 live entries and 16 MiB of directory data, with
the reader's depth limit and the pack's 255-byte path limit. Its result
contains only a status code.

The [host suite](tests/persist_ext4_ro_host.cpp) builds synthetic images in
memory and encodes expected pack entries independently of reader output. It
exercises block sizes, descriptor widths, high block addresses, extent depths,
legacy block maps, sparse content, indexed and inline directories, inline file
ranges, byte equivalence, checksum corruption, and malformed or truncated
inputs under ASan and UBSan.
The [PianoSensors host runner](tests/run-host-tests.py) also feeds the
synthetic registry tar and ROM configuration to
[make-sensor-pack.py](tools/make-sensor-pack.py) and compares the resulting
pack with the ext4 fixture. It checks the runtime preload against every
parsed entry and payload in that pack, using a configuration-only base pack.
When `mke2fs` is available the same check runs on a synthetic image made
with `inline_data`. The CI runner discovers both the Python runner and the
C++ inline build command.

```sh
python3 scripts/ci/self-tests.py --only persist_ext4_ro_host
python3 package/PianoSensors/tests/run-host-tests.py --only persist
python3 scripts/ci/self-tests.py --only package/PianoSensors/
```
