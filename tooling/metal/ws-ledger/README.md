# WindowServer composition ledger

This host-only C++20 library defines a CPU-side diagnostic channel. A producer
latches a nullable sink at its recording boundary and builds each payload
inside the callable passed to `record()`. A null sink skips payload
construction and ring access. The `record<false>()` specialization compiles
out the sink check. Gate attribution state and counters at the same boundary.
The headers have no dependency on Metal, Vulkan, Turnip, or the native ABI.

```sh
python3 tooling/metal/test-ws-ledger.py
python3 tooling/metal/analyze-ws-ledger.py phase.bin --format markdown
python3 tooling/metal/analyze-ws-ledger.py phase.bin --format json
```

The analyzer defaults to Markdown followed by fenced JSON. The test runner
is discovered by the repository's Python self-test rule and builds the
synthetic writer with ASan and UBSan.

## Wire format v1

[The schema](schema.h) defines the field order and width. The file consists of
one 128-byte little-endian header and the stated number of 128-byte slots.
Each slot starts with the zero-based 64-bit sequence, then a 24-byte record
prefix, then a 96-byte payload padded with zeroes. The on-disk sequence is the
accepted ring reservation order. The file contains the stored prefix of that
sequence. Capture metadata includes build UUID, process generation and role,
phase epoch, CPU uptime bounds in nanoseconds, feature bits, and active arm.

The ring has one consumer and up to 16,384 slots (2 MiB). Producers release
the written generation and the consumer acquires that generation before
reading the record. The consumer releases the slot after copying it.
Contention and capacity failures both increment the drop counter. Use a new
ring for each phase. [CaptureWriter](ledger.h) drains it to a fresh, seekable
binary stream from a low-priority consumer thread. Quiesce the producers
before finalizing the header. The default file cap is 8 MiB, including the
header. The final accounting is `attempted = records + dropped + omitted`.
The cap counts accepted records that were drained past the file limit.
Pass the number of producer counter saturations to `finish()`.

Publish feature bits for producers with complete coverage for the phase.
Zero count is meaningful only under the corresponding feature bit.
`slice_fence` describes support for those operations. Set the crossing,
unknown, or truncated record flag when an observation has that condition.
For the optional meter counts, pass counts, attachment counts, or effective
operation counts, `UINT32_MAX` means unknown. A zero optional timestamp or
foreign ID means unavailable. Store process-local opaque serials and
fixed callsite categories. IDs are unique within each capture and identity
namespace. A mixed-role collector translates producer-local IDs into that
namespace. Scope carries the window ID on a window row and
the frame ID on all other rows. A frame explicitly names its window. Frame
membership comes from these IDs, so asynchronous observations can retain
their original frame while carrying their actual event time.

### Layer joins

- Allocate a new Metal CB ID before encoding and a new Vulkan recording
  ID for each begin, including CB reuse and generated recordings. The
  bridge supplies the Vulkan-recording-to-Metal-CB and Vulkan-to-Metal
  logical pass edges. Keep secondary executions and suspend/resume edges
  distinct. A resumed Vulkan pass can reference an existing Metal pass.
- Preserve each input submit-info identity before Vulkan grouping, then
  assign a merged submit ID. Partition its top-level IB list into
  half-open owner intervals identifying the recording and input info.
  Each submitted pass segment has a pass-use ID, top-level IB index, and
  explicit execution ordinal and multiplicity. Use the execution edge
  when the segment belongs to a child recording under that IB. A pass
  spanning chunks has separate segments attached to the actual IBs.
- Record the observed native outcome for each chunk or attempt.
  Successful chunks have at most 128 IBs. An empty submit has zero
  chunks and an empty interval, and carries the existing fence or zero
  if the queue has issued none. Distinguish retry and failure rows.
  Advance the fence tracker in successful native issue order for each
  client/queue era, with forward distances under half the 32-bit range.
  Keep the extended key with the job for a separate retire record in
  its original frame. Start a new client epoch when the queue is
  reopened or its fence state resets.
- Metal and Vulkan attachment rows preserve declared actions separately
  from store overrides, effective actions, and actual emitted
  clear/store/resolve/copy counts. Backing rows identify the plane,
  independent Metal storage, physical backing, tiling, UBWC, BO tier,
  and the format list state and bounded list contents. Optional map/copy
  rows carry aggregate operations, bytes, and regions.

### Flush counts

[Attribution](attribution.h) mirrors the baseline accumulator without
controlling it. Supply the baseline's surviving pending/ready masks and
promoted bits at each transition. Merge precisely the bits transferred
by a cache handoff, secondary execute, or suspended/resumed chain.
Reset with the recording. Query the ready causes at an actual branch.
For a prerequisite CCU clean, combine the selected invalidate effect
and any independently selected clean effect. Missing contributor data
adds the unknown bit, including when another contributor is known.

Publish each physical branch once per submitted path, grouping counts
only when the operation, branch, condition, and contributor mask
match. The encoded count describes the branch in the stream for that
path. The effective count incorporates the observed mode, patch outcome,
and replay multiplicity. Supply the effective count for multiple
executions of an encoded operation and use the unknown sentinel when
the conditions cannot be resolved. Record built and active WAIT_FOR_BR
handshakes under their logical operation, and the emitted register-memory
waits under their own opcode bucket. Patch 0007 has independent
qualifying, suppressed, and block counts. Its PM4 rows carry a dedicated
branch and cause under the sysmem condition.

The analyzer shows native job counts and ratios alongside Metal/Vulkan
ownership, IB coverage, and independent frame or window meter counts
when available. WFI and packet shares use effective WindowServer counts.
Each operation contributes once to one attribution bucket. Where causes
cross groups, the operation contributes to the shared share. The packet
denominator includes tracked PM4 packets and excludes the logical BR
handshake. An unresolved origin or execution count withholds the
corresponding shares. A capped or lossy phase retains observed rows and
withholds exact ratios and shares for all its windows.
