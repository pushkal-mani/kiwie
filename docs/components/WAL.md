# WAL (Write-Ahead Log)

## Purpose

The WAL is the durable record of every command the storage engine has applied.
The MemTable is in-memory; a process crash loses it. The WAL is what recovery
reads to rebuild the MemTable after a crash — without it, acknowledged writes
would be lost.

The WAL is **not** the queryable state. It holds commands (what the client
asked for, in order); the MemTable holds the resulting key-value state. The
two formats are different by design:

- **WAL record** — self-describing, with per-record CRC, magic, and full
  client metadata. Larger (13-byte header, plus `client_id`, `client_seq`
  for dedup).
- **InternalKey** — compact, no per-entry CRC. Used in MemTable and SSTables
  at millions of entries per file. Tiny per-entry overhead matters there.

The connection: `WalRecord.raft_index` becomes `InternalKey.sequence` when
the engine applies the record to the MemTable. Same number, different name.
That is the invariant that keeps the durable history and the queryable state
identical across replicas.

## Contract

- **Durability.** `Append(record)` returns `Status::ok()` only after
  `fdatasync(fd)` (Linux) or `fsync(fd)` (macOS) has completed for the
  record. A successful return means the record is on physical disk. A caller
  (`StorageEngine::Apply`) may return `kApplied` to the Raft layer after this.
- **Order.** Records are written in the order they are appended. `Append` is
  serialized by the caller (single apply worker per Raft group); the WAL
  does not lock internally.
- **Recovery contract.** `RecoverWAL(path, &records, &last_offset)`:
  - `kOk` — every complete record was decoded in order;
    `*out_last_valid_offset` is the byte offset just past the last complete
    record (== file size when there is no incomplete tail).
  - `kCorruption` — a complete record failed validation (bad magic, bad CRC,
    length > 16 MiB, unknown type, or payload decode failure). The caller
    must refuse to open the engine. Silent skipping is forbidden.
- **Tail vs corruption.** An **incomplete tail** — the file ends partway
  through a record — is discarded with `kOk`. A **complete** record that
  fails validation is corruption and returns `kCorruption`. The distinction
  is the most important recovery invariant.

## On-disk format

offset size field notes
0 4 magic "WPL1" — record start, format version
4 4 crc32c LE uint32 — covers bytes [8..end) = length + type + payload
8 4 length LE uint32 — payload size in bytes, max 16 MiB
12 1 type 0x01 = kRaftApply, 0x02 = kRaftNoop
13 N payload type-specific layout below


**CRC coverage.** Bytes [8..end) — `length` (4) + `type` (1) + `payload` (N)
= 5 + N bytes. Not the magic (it has its own check). Not the CRC field itself
(a checksum cannot cover itself).

### kRaftApply payload (type 0x01)

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | raft_index (LE uint64) |
| 8 | 2 | client_id_len (LE uint16) |
| 10 | C | client_id (raw bytes) |
| 10+C | 8 | client_seq (LE uint64) |
| 18+C | 1 | command_type — 0x01 PUT, 0x02 DELETE |
| 19+C | 4 | key_len (LE uint32) |
| 23+C | K | key (raw bytes) |
| 23+C+K | 4 | value_len (LE uint32) |
| 27+C+K | V | value (raw bytes) |

### kRaftNoop payload (type 0x02)

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | raft_index (LE uint64) |

A no-op advances the applied index without mutating the MemTable or the dedup
map. Used by the Raft layer when a new leader takes over (current-term
commitment rule).

### Limits

Enforced at encode and decode. Any field over the limit returns
`kInvalidArgument` from `Append` (before writing) or causes decode failure
in `RecoverWAL` (treated as corruption).

- client_id_len ≤ 64 B
- key_len ≤ 4096 B (4 KiB)
- value_len ≤ 1 MiB (1,048,576 B)
- record length ≤ 16 MiB (16,777,216 B)

### Filename

`wal-<6-digit zero-padded log_number>.log` — e.g. `wal-000001.log`,
`wal-000042.log`. The `log_number` is parsed by `WALWriter::Open` and
returned by `log_number()`. `wal-<anything else>` fails open with
`kInvalidArgument`.

Discovery of all WAL files (multi-file recovery) uses `readdir` + filename
filter — part of `StorageEngine::Open`, deferred to Week 9.

## Write path

WalRecord (type, raft_index, client_id, client_seq, command_type, key, value)
|
+- 1. Validate
| type in {kRaftApply, kRaftNoop}
| if apply: client_id <= 64, key <= 4096, value <= 1 MiB
| -> Error{kInvalidArgument} on violation, before any disk write
|
+- 2. EncodePayload(record) -> std::string payload
| type-specific layout, fixed-width LE fields + raw strings
|
+- 3. Build buffer (one allocation)
| magic(4) + CRC placeholder(4) + length(4) + type(1) + payload(N)
| -> std::string buffer, size = 13 + N
|
+- 4. Compute Crc32c over buffer[8..end) = length + type + payload
|
+- 5. Write CRC into bytes 4..7 (LE)
|
+- 6. write(2) in a loop until all bytes are written
| partial write: advance pointer, shrink remaining
| EINTR: retry same call
| other error: return kIOError, do not close fd (destructor will)
|
+- 7. SyncToDisk(fd_) — fdatasync on Linux, fsync on macOS
<- the durability boundary
return kOk only after this succeeds



**Why one buffer, not five write(2) calls.** O_APPEND makes each write atomic
in terms of offset, but a crash between two writes leaves a partial record.
One write of the whole buffer means the record lands as one contiguous run
of bytes — recovery sees either the whole record or a tail ending at the last
byte written. Five writes would give five distinct crash windows, each a
different partial state to reason about.

**Why fdatasync on Linux.** `fdatasync` flushes data plus the metadata needed
to read it back — including st_size (which changes on every append). It skips
st_mtime / st_atime, which recovery never reads. For an append-only WAL, that
is the minimal correct sync. On macOS, `<unistd.h>` does not declare
`fdatasync` and APFS has no equivalent optimization — `SyncToDisk` falls back
to `fsync`.

## Recovery path

`RecoverWAL(path, &out_records, &out_last_valid_offset)`:

pos = 0
while pos < data.size():
if data.size() - pos < 13: -> incomplete tail, break
if magic at pos != "WPL1": -> kCorruption
length = LE32 at pos + 8
if length > 16 MiB: -> kCorruption
if data.size() - pos < 13 + length: -> incomplete tail, break
stored_crc = LE32 at pos + 4
computed = Crc32c(data[pos+8 .. pos+13+length))
if stored != computed: -> kCorruption
type = byte at pos + 12
if type not in {0x01, 0x02}: -> kCorruption
payload = data.substr(pos + 13, length)
if !DecodePayload(type, payload, &rec): -> kCorruption
out_records->push_back(rec)
pos += 13 + length
*out_last_valid_offset = pos
return kOk


**Order of checks — why this order:**

1. Header fits — cheapest check, catches tail (file ends mid-header).
2. Magic — 4-byte compare; catches wrong file, misaligned read, non-WAL data.
3. Length <= 16 MiB — catches corrupt length claiming gigabytes.
4. Header + payload fits — catches tail (file ends mid-payload).
5. CRC — O(N) over payload; catches bit flips in the payload or type.
6. Type valid — catches corrupt type byte.
7. DecodePayload — catches internal payload corruption.

Steps 1 and 4 are tail (discard, OK). Steps 2, 3, 5, 6, 7 are corruption
(refuse). The distinction is in the reason the record did not complete:
file ended (tail) vs bytes are wrong (corruption).

**Cheap checks before expensive:** magic compare (4 bytes) before CRC (O(N)).
Fail fast on the cheap checks before paying the CRC cost.

**CRC before decode:** if CRC passes, the payload is intact — decode is not
going to fail on bit flips. If CRC fails, decode is skipped entirely (paying
N bytes of decode work on corrupt data is waste).

## Corruption policy

`RecoverWAL` returns false for any inconsistency in a **complete** record.
The caller treats false as corruption and refuses to open.

Rejected inputs (all return `kCorruption`):

- Magic at record boundary is not "WPL1".
- length > 16 MiB (a valid record's payload cannot exceed the limit).
- Stored CRC differs from computed CRC (payload or type was corrupted).
- Type byte is not 0x01 or 0x02 (unknown type — no decoder exists).
- DecodePayload returns false (internal field corruption: length exceeding
  remaining payload, unknown type-specific layout, trailing bytes).

**Not rejected** (return kOk with records discarded):

- File ends before a complete header (bytes [pos, pos+13) do not exist).
- File ends partway through the payload (data.size() - pos < 13 + length).

A **partial record at EOF** is the result of a crash mid-append. The client
never received success — no record was acknowledged. Discarding it is correct.

A **complete record with a bad CRC** is corruption — the bytes were written,
possibly acknowledged, then changed. Refusing to open is the only safe answer.

## Design notes

**Fixed-width fields, not varint.** WAL records are bounded (<= 16 MiB) and
payload-dominated. The 3–7 bytes varint could save per field is noise on a
50-byte record. `InternalKey` uses varint because it is stored per-entry in
SSTables at millions of entries — the 3 bytes saved per key x millions of
entries matters there. WAL: fixed width. InternalKey: varint. Same project,
different tradeoff, both correct.

**`static_cast<char>` on every push_back.** `std::string::push_back` takes
char. `PutFixed*LE` and byte extraction produce wider integers. The cast
narrows — explicit, intentional, compiler-verified. Without it, -Werror fails.

**`static_cast<uint8_t>` before widening in GetFixed*LE.** char is signed on
most platforms. Byte 0xAB (171) as char is -85. Widening -85 to uint64_t
sign-extends to 0xFFFFFFFFFFFFFFAB — corrupts the value. Two-step cast:
`static_cast<uint8_t>` first (unsigned 0..255), then `static_cast<uint64_t>`
(high bits fill with 0). Without it, every byte >= 0x80 would corrupt the
sequence number on read.

**Why magic has its own check, not CRC coverage.** A corrupted magic is caught
by the 4-byte compare — O(1). Covering it with the CRC would catch the same
corruption only after computing CRC over the whole record — O(N) work for a
check that costs 4 bytes. Two checks, each at its natural granularity.

**O_APPEND on the fd.** The kernel atomically seeks to end before each write.
This is the WAL property: every record is appended at the end, in order,
without a seek. Combined with single-process ownership (one WALWriter per
file), no concurrent writers, no offset races.

**One WALWriter per file, non-copyable.** `WALWriter(const WALWriter&) = delete`
and the assignment operator are deleted. Copying would give two objects the
same fd -> double close or interleaved writes. Ownership is unique via
`std::unique_ptr<WALWriter>` returned by Open.

**Sync() exists but is unused.** Separate fsync without append. Designed for
a future optimization: buffer several Appends, one Sync for the batch.
Deferred. Today, every Append fsyncs.

## Changing this file

The on-disk format is a contract between the writer (Append) and the reader
(RecoverWAL) — and, through the record payload, with the future
`StorageEngine::Apply` (Week 10) and the dedup logic.

Any change to the format requires:

1. Change both Append and RecoverWAL in lockstep. The CRC coverage, field
   order, and length meaning are shared. A change on one side only means
   every record fails to recover.
2. Bump the magic version ("WPL1" -> "WPL2") if the change is not
   backward-compatible. Old readers refuse new files; new readers refuse old.
   No silent misparse.
3. Review the payload schema (kRaftApply / kRaftNoop) — the field order in
   EncodePayload / DecodePayload is one format, not two.
4. Review kMaxRecordLength, kMaxClientIdLength, kMaxKeyLength,
   kMaxValueLength — these are enforced at both ends. Changing a limit
   requires a decoder that still handles old files within the old limit.
5. If you add a new record type, append it to WalRecordType, add a payload
   branch in EncodePayload and DecodePayload, and update the type-byte
   validation in RecoverWAL. Old readers will reject the new type as
   kCorruption — correct: they cannot decode what they do not understand.
