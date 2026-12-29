# ADR-002: WAL Record Format and Durability Boundary

**Type:** Architecture Decision Record (ADR)
**Status:** Accepted

## Context

Every write to the KV store must survive a crash. The MemTable is in memory;
a process crash loses it. The WAL is the durable record of every command
applied — on restart, recovery replays the WAL to reconstruct the MemTable.

The WAL has to satisfy three constraints simultaneously:

1. **Durability** — an acknowledged write must be on disk before success is
   returned to the client.
2. **Recoverability** — after a crash at any point, recovery must distinguish
   records that were fully written from records interrupted mid-write, and
   must refuse to proceed if the bytes on disk were corrupted.
3. **Self-description** — recovery reads the file back without external
   metadata; record boundaries, integrity, and type must be recoverable from
   the bytes alone.


## Decision

**Record format (13-byte header + variable payload):**

offset size field
0 4 magic "WPL1" — record start, format version
4 4 crc32c LE uint32 — integrity, covers bytes [8..end)
8 4 length LE uint32 — payload size, max 16 MiB
12 1 type 0x01 apply / 0x02 noop
13 N payload type-specific; see below


**CRC coverage is exactly bytes [8..end)** — length + type + payload. Not the
magic (it has its own check). Not the CRC field itself (a checksum cannot
cover itself).

**Two payload types:**

- `kRaftApply` (0x01) — `[raft_index:8][client_id_len:2][client_id:N][client_seq:8][command_type:1][key_len:4][key:K][value_len:4][value:V]`
- `kRaftNoop` (0x02) — `[raft_index:8]` only

**Field widths are fixed, not varint.** `uint16_t` for `client_id_len`,
`uint32_t` for `key_len` / `value_len` / `length`, `uint64_t` for
`raft_index` / `client_seq`. No variable-length encoding in the WAL, unlike
`InternalKey`.

**Limits enforced at encode and decode:** `client_id ≤ 64 B`, `key ≤ 4 KiB`,
`value ≤ 1 MiB`, `record ≤ 16 MiB`.

**Filename:** `wal-<6-digit zero-padded log_number>.log`. The number is parsed
by `WALWriter::Open` and returned by `log_number()`. Discovery via `readdir`.

**Durability boundary:** `Append` returns `Status::ok()` only after
`fdatasync(fd)` (Linux) / `fsync(fd)` (macOS) has completed for the record
just written. The platform choice is wrapped in a `SyncToDisk()` helper.

**Recovery contract:** `RecoverWAL` returns `Status`:

- `kOk` — every complete record was decoded; `*out_last_valid_offset` is the
  offset just past the last complete record (== file size when there is no
  incomplete tail).
- `kCorruption` — a complete record failed validation (bad magic, bad CRC,
  length > 16 MiB, unknown type, decode failure). The caller must refuse to
  open the engine. Silent skipping is forbidden.

An **incomplete tail** — the file ends partway through a record — is discarded
with `kOk`. It is not corruption. It means the process crashed mid-append
before the client received success.

## Alternatives considered

- **`fsync` everywhere.** Same data durability as `fdatasync`; flushes
  additional metadata (`st_mtime`, `st_atime`) that recovery never reads.
  Rejected for Linux: extra metadata writes are pure cost for an append-heavy
  WAL. Accepted for macOS: `fdatasync` is not in `<unistd.h>` there and the
  distinction is meaningless on APFS. Handled by `SyncToDisk()` with
  `#ifdef __APPLE__` — Linux gets the optimization, macOS gets a portable
  equivalent.

- **Varint for lengths (as `InternalKey` uses).** Rejected. WAL records are
  large (payload dominates); the 3–7 bytes saved per field on a 50-byte record
  is noise. Varint's complexity (7-bit continuation, decode loop) buys nothing
  here. `InternalKey` uses varint because it is stored per-entry in SSTables
  at millions of entries — the 3 bytes saved per key matters there, not in
  the WAL.

- **CRC covering the whole record including the magic.** Rejected. The magic
  check is O(1); the CRC is O(N) over the payload. If the CRC covered magic,
  a corrupted magic would be detected only after computing the CRC over the
  whole record — paying N bytes of work to detect something a 4-byte compare
  catches instantly.

- **CRC at the end of the record, not at offset 4.** Rejected. Offset 4 makes
  the header fixed-size and parseable in one pass. If CRC were at the end,
  recovery would need to read the whole record before knowing whether it is
  valid — same work, worse cache locality, and harder to seek through records.

- **Block-level checksum (CRC per 4 KiB block) instead of per record.**
  Rejected. Each WAL record is itself a durability boundary — the client
  received success for this record, not for a block. Corruption in record 5
  must be caught when reading record 5, not discovered later.

- **No `type` byte; infer from payload size or magic version.** Rejected.
  `kRaftApply` and `kRaftNoop` have completely different payload layouts.
  Without a type byte, decoding requires reading the whole payload before
  knowing how to decode it — and a corrupt payload would produce a
  type-inference collision.

## Consequences

- **Every append is durable.** `Append` latency is dominated by the fsync
  (fdatasync ~10–100 µs on SSD, ~1 ms on HDD). This is the durability
  contract; not negotiable in the current scope.
- **Recovery is linear in file size.** `RecoverWAL` scans from offset 0,
  stops at the first incomplete tail, refuses on the first corruption. No
  seeking, no random reads — sequential read of the whole file.
- **Corruption is fail-closed.** A bad CRC, bad magic, or bad length in a
  complete record returns `kCorruption`. The caller (`StorageEngine::Open`,
  refuses to open. No silent data loss.
- **Crash at any point before the tail leaves the prior records intact.**
  The tail itself is discarded. The WAL is a prefix of committed history,
  possibly cut short.
- **Records are 13 bytes of frame + up to 1 MiB of payload.** A record's disk
  footprint is bounded; the file can accumulate many records until the
  memtable flushes and the WAL is retired.

## Trade-offs

- **Latency vs throughput.** One fsync per append is slow for batch workloads.
  A batched `Sync()` (buffer several `Append`s, one fsync) would improve
  throughput at the cost of delaying durability per record. `WALWriter::Sync()`
  exists for that optimization; deliberately deferred. Correctness first,
  throughput later (measure, then optimize).
- **Fixed-width vs variable-width fields.** Fixed widths waste ~6–10 bytes per
  record compared to varint. Accepted: WAL records are large, the savings are
  not worth the decode loop.
- **Per-record CRC vs per-block.** Per-record is more checksum bytes (4 per
  record vs amortized per block). Accepted: durability granularity is per
  record, so integrity granularity must match.
- **`fdatasync` on Linux only.** Trade portability for throughput. Accepted:
  the `SyncToDisk` wrapper isolates the platform difference.

